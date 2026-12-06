// Original native desktop identity, isolated machine files and synthetic SPI
// results only. No test writes wallpaper or uses registry-history fallbacks.
#define NOMINMAX
#include "chast/control_cleanup_wallpaper.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "../src/host/shared_wallpaper.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace chast;
using Bytes = std::vector<uint8_t>;
int failures = 0;
void check(bool value, const char* message) { std::cout << (value ? "PASS " : "FAIL ") << message << '\n'; if (!value) ++failures; }
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupWallpaperJournal> wallpaper;
    std::shared_ptr<IObservedWallpaperRemoval> original;
    Fixture(ControlCleanupJournalOptions options = {}) {
        wchar_t temp[32768]{}; const auto size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!size || size >= std::size(temp)) { check(false, "wallpaper fixture obtains its isolated root path"); return; }
        base = std::filesystem::path(temp) / ("cleanup-wallpaper-" + random_token(16)); root = base / "journal";
        std::error_code ec; std::filesystem::create_directories(base, ec); std::string error;
        context.store.host_id = "wallpaper-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(root.wstring(), &error)) {
            std::cout << "fixture: " << error << '\n'; check(false, "wallpaper fixture captures/protects the original context"); return;
        }
        journal = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (!journal || !journal->begin(context, &error) || !journal->prepare(context.session_id, 28,
            ControlCleanupResourceKind::Wallpaper, {'C', 'S', 'P', '1', 12}, &error) ||
            !journal->effect_intent(context.session_id, 28, 1, {'C', 'S', 'I', '1', 12}, &error)) {
            std::cout << "fixture: " << error << '\n'; check(false, "wallpaper fixture publishes its original scope"); journal.reset(); return;
        }
        wallpaper = ControlCleanupWallpaperJournal::allocate(journal, context, 64, &error);
        if (!wallpaper) { std::cout << "fixture: " << error << '\n'; check(false, "wallpaper fixture allocates its actual object"); }
    }
    ~Fixture() { original.reset(); wallpaper.reset(); journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
    WallpaperObserver observer() {
        auto observer = wallpaper->observer(); observer.retain_original = [this](auto backend) {
            if (original || !wallpaper->bind_original()) return false;
            original = std::move(backend); return true;
        }; return observer;
    }
    ControlCleanupResource resource() const {
        const auto sessions = journal->sessions(); if (sessions.empty()) return {};
        const auto found = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 64; });
        return found == sessions[0].resources.end() ? ControlCleanupResource{} : *found;
    }
    bool exact(const WallpaperIntent& i) {
        Bytes data; std::string error; const auto r = resource();
        return original && encode_control_cleanup_wallpaper_intent(i, data, &error) && r.effect_pending &&
            r.effect_sequence == i.sequence && r.effect_intent == data && i.object_id == wallpaper->object_id();
    }
};
struct Desktop {
    std::wstring baseline = L"C:\\photos\\\u539f\u56fe-\U0001f30a.jpg", current = baseline;
    bool query_failed = false, remove_failed = false, restore_failed = false, noop_restore = false;
    bool exact = true;
    unsigned capture_calls = 0, remove_calls = 0, query_calls = 0, restore_calls = 0;
    std::vector<WallpaperIntent> calls;
    WallpaperApiReturn call(Fixture& f, const WallpaperIntent& i) {
        exact = exact && f.exact(i); calls.push_back(i);
        switch (i.api) {
        case WallpaperApi::Capture: ++capture_calls; return {2, 0, current};
        case WallpaperApi::Remove: ++remove_calls; current.clear(); return {remove_failed ? 0u : 2u, remove_failed ? 5u : 0u, {}};
        case WallpaperApi::QueryCurrent: ++query_calls; return {query_failed ? 0u : 2u, query_failed ? 5u : 0u, query_failed ? L"" : current};
        case WallpaperApi::Restore: ++restore_calls;
            if (restore_failed) return {0, 5, {}};
            if (!noop_restore) current = i.target;
            return {2, 0, {}};
        }
        throw std::runtime_error("unexpected wallpaper API");
    }
};
void test_actual_boundary_identity_and_reopen() {
    Fixture f; if (!f.wallpaper) { check(false, "wallpaper fixture prepares"); return; }
    Desktop d; std::string error;
    auto original = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
    check(original && original == f.original && error.empty() && d.exact && d.calls.size() == 2 && d.current.empty(),
        "original wallpaper owner is retained and every exact query/set intent precedes its synthetic SPI API");
    if (!original) return;
    check(f.resource().prepared.size() > 60 && f.resource().prepared[2] == 'L' && f.resource().cleanup_records_remaining == 64,
        "original process/SID/window-station/desktop locator has independent cleanup capacity");
    auto other = f.context; ++other.process_created;
    check(!ControlCleanupWallpaperJournal::allocate(f.journal, other, 65, &error) &&
        !ControlCleanupWallpaperJournal::allocate(f.journal, f.context, 64, &error),
        "a different original context or reused actual-resource ID cannot replace the baseline");
    const auto status = original->durable_cleanup();
    check(status.complete() && status.restoration_required && status.restored && !status.external_change && d.exact &&
        d.calls.size() == 5 && d.current == d.baseline && d.calls[3].target == d.baseline,
        "cleanup restores the exact original Unicode path and verifies the returned live wallpaper");
    auto wrong = status; wrong.object_id[0] = wrong.object_id[0] == 'a' ? 'b' : 'a';
    check(!f.wallpaper->complete_retirement(wrong, &error), "another object cannot settle the original wallpaper");
    wrong = status; ++wrong.api_sequence;
    check(!f.wallpaper->complete_retirement(wrong, &error), "a different API sequence cannot settle the original wallpaper");
    wrong = status; wrong.desktop.desktop += "-other";
    check(!f.wallpaper->complete_retirement(wrong, &error), "a different desktop cannot supply the original wallpaper proof");
    wrong = status; wrong.restored = false; wrong.external_change = true;
    check(!f.wallpaper->complete_retirement(wrong, &error), "external-change evidence cannot be invented from a restored result");
    check(f.wallpaper->complete_retirement(status, &error), "actual backend and saved live query verify the original wallpaper object");
    Bytes result; encode_control_cleanup_wallpaper_result({5, WallpaperApi::QueryCurrent, 2, 0, d.baseline}, result, &error);
    check(f.resource().effect_result == result && f.resource().disposition == ControlCleanupDisposition::Verified,
        "exact BOOL bits and UTF-16 query output remain durable without structure padding");
    const auto calls = d.calls.size(); original.reset(); f.original.reset(); f.wallpaper.reset(); f.journal.reset();
    auto reopened = ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error);
    check(reopened && reopened->sessions()[0].context == f.context && reopened->sessions()[0].resources[1].effect_result == result && d.calls.size() == calls,
        "reopen preserves original context/outcome and never replays a wallpaper API");
}
void test_result_write_failures() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published})
    for (unsigned failed_call = 1; failed_call <= 5; ++failed_call) {
        bool fault = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.wallpaper) { check(false, "wallpaper result failure fixture prepares"); continue; }
        Desktop d; std::string error;
        auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) {
            auto raw = d.call(f, i); if (d.calls.size() == failed_call) fault = true; return raw;
        });
        if (!backend) { check(false, "wallpaper result failure retains backend"); continue; }
        const auto pending = backend->durable_cleanup();
        check(!pending.complete() && !pending.effects_known && d.calls.size() == failed_call && d.exact,
            "lost Capture/Remove/Query/Restore result preserves exact original evidence and closes further API calls");
        const auto calls = d.calls.size(); backend->durable_cleanup();
        check(d.calls.size() == calls, "continued storage failure never replays the original wallpaper API");
        fault = false; const auto status = backend->durable_cleanup();
        check(status.complete() && d.exact && f.wallpaper->complete_retirement(status, &error),
            "original cached wallpaper return reconciles and only remaining cleanup APIs can run");
        check(d.capture_calls == 1 && d.remove_calls == (failed_call == 1 ? 0u : 1u) && d.restore_calls <= 1,
            "result recovery never repeats Capture/Remove or a successful original Restore");
        if (failed_call == 5) check(d.calls.size() == calls, "lost final live query is saved without any further query/set");
    }
}
void test_prepare_acknowledgment_loss() {
    for (unsigned failed_call = 1; failed_call <= 5; ++failed_call)
    for (const bool published : {false, true}) {
        Fixture f; if (!f.wallpaper) continue;
        Desktop d; bool fault = true, fired = false; auto observer = f.observer(); const auto prepare = observer.prepare;
        observer.prepare = [&, prepare](const auto& i) {
            if (fault && i.sequence == failed_call) {
                fired = true; if (published && !prepare(i)) return false;
                throw std::runtime_error("wallpaper prepare acknowledgment lost");
            } return prepare(i);
        };
        std::string error; auto backend = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return d.call(f, i); });
        if (!backend) continue;
        auto pending = failed_call <= 2 ? backend->durable_status() : backend->durable_cleanup();
        check(fired && !pending.complete() && d.calls.size() == failed_call - 1,
            "prepare acknowledgment loss never authorizes the vetoed wallpaper API");
        fault = false; auto status = backend->durable_cleanup();
        check(status.complete() && d.exact && f.wallpaper->complete_retirement(status, &error),
            "exact original NotSubmitted evidence reconciles before remaining restoration");
    }
    for (const bool published : {false, true}) {
        Fixture f; if (!f.wallpaper) continue;
        Desktop d; auto observer = f.observer(); const auto prepare = observer.prepare_owner;
        observer.prepare_owner = [prepare, published](const auto& origin) {
            if (published && !prepare(origin)) return false;
            throw std::runtime_error("wallpaper owner preparation acknowledgment lost"); return false;
        };
        std::string error; auto backend = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return d.call(f, i); });
        const auto status = backend->durable_cleanup();
        check(status.complete() && d.calls.empty() && f.wallpaper->complete_retirement(status, &error),
            "lost owner preparation acknowledgment retires the retained never-used original without a query/set");
    }
}
void test_result_acknowledgment_loss() {
    for (unsigned failed_call = 1; failed_call <= 5; ++failed_call)
    for (const bool saved : {false, true}) {
        Fixture f; if (!f.wallpaper) continue;
        Desktop d; bool fault = true; auto observer = f.observer(); const auto complete = observer.complete;
        observer.complete = [&, complete](const auto& r) {
            if (fault && r.sequence == failed_call) {
                if (saved && !complete(r)) return false;
                throw std::runtime_error("wallpaper result acknowledgment lost");
            } return complete(r);
        };
        std::string error; auto backend = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return d.call(f, i); });
        const auto pending = failed_call <= 2 ? backend->durable_status() : backend->durable_cleanup();
        check(!pending.complete() && d.calls.size() == failed_call,
            "result acknowledgment loss retains the exact original query/set outcome");
        fault = false; const auto status = backend->durable_cleanup();
        check(status.complete() && d.exact && f.wallpaper->complete_retirement(status, &error) && d.remove_calls <= 1 && d.restore_calls <= 1,
            "saved or unsaved result acknowledgment recovery cannot repeat the original setter");
    }
}
void test_live_state_partial_effects_and_unknown_return() {
    for (const bool external : {false, true}) {
        Fixture f; if (!f.wallpaper) continue; Desktop d; std::string error;
        auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
        d.current = external ? L"operator-new.jpg" : d.baseline;
        const auto status = backend->durable_cleanup();
        check(status.complete() && status.external_change == external && status.restored != external && !d.restore_calls &&
            f.wallpaper->complete_retirement(status, &error),
            "live original/external wallpaper is preserved and the distinct outcome needs no setter");
    }
    Fixture f; if (!f.wallpaper) return; Desktop d; d.remove_failed = true; std::string error;
    auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
    d.query_failed = true;
    check(backend->active() && !backend->durable_cleanup().complete() && !d.restore_calls,
        "failed Remove with partial effects remains owned and an unreadable live desktop prevents Restore");
    d.query_failed = false; d.noop_restore = true;
    const auto unverified = backend->durable_cleanup();
    check(!unverified.complete() && !f.wallpaper->complete_retirement(unverified, &error) && d.restore_calls == 1,
        "a successful setter without matching live state cannot prove restoration");
    d.noop_restore = false;
    const auto status = backend->durable_cleanup();
    check(status.complete() && f.wallpaper->complete_retirement(status, &error),
        "later exact live restoration settles the original partial removal");
    for (const auto api : {WallpaperApi::Capture, WallpaperApi::Remove, WallpaperApi::Restore}) {
        Fixture unknown; if (!unknown.wallpaper) continue; Desktop desktop;
        auto owner = create_observed_wallpaper_removal(unknown.observer(), &error, [&](const auto& i) {
            auto raw = desktop.call(unknown, i); if (i.api == api) throw std::runtime_error("API outcome missing"); return raw;
        });
        auto result = owner->durable_cleanup(); const auto calls = desktop.calls.size();
        check(!result.complete() && !result.effects_known && !unknown.wallpaper->complete_retirement(result, &error),
            "a missing actual wallpaper API return stays unknown even if the visible desktop looks restored");
        owner->durable_cleanup(); owner.reset(); unknown.original.reset();
        check(desktop.calls.size() == calls && unknown.resource().effect_pending,
            "unknown return has no retry or unobserved destructor fallback and preserves pending bytes");
    }
}
void test_desktop_context_and_retention_gates() {
    Fixture f; if (!f.wallpaper) return; Desktop d; bool wrong = false; std::string error;
    auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); },
        [&](auto& out, auto* message) { if (!capture_wallpaper_desktop(out, message)) return false; if (wrong) out.desktop += "-other"; return true; });
    wrong = true;
    check(!backend->durable_cleanup().complete() && d.calls.size() == 2,
        "another desktop cannot execute the original wallpaper restoration query or setter");
    wrong = false; WallpaperObjectCleanupStatus status;
    std::thread restore([&] { status = backend->durable_cleanup(); }); restore.join();
    check(status.complete() && d.exact && f.wallpaper->complete_retirement(status, &error),
        "a later thread on the original process/SID/desktop can reconcile and restore the retained baseline");
    for (const bool retained : {false, true}) {
        Fixture loss; if (!loss.wallpaper) continue; Desktop desktop; auto observer = loss.observer(); const auto retain = observer.retain_original;
        observer.retain_original = [retain, retained](auto owner) { if (retained) retain(owner); throw std::runtime_error("retention acknowledgment lost"); return false; };
        auto owner = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return desktop.call(loss, i); });
        const auto cleanup = owner->durable_cleanup();
        check(desktop.calls.empty() && (retained ? cleanup.complete() && loss.wallpaper->complete_retirement(cleanup, &error) :
            cleanup.complete() && !loss.wallpaper->complete_retirement(cleanup, &error) && loss.wallpaper->retire_unused(&error)),
            "retention failure cannot start any wallpaper API or fabricate a bound original owner");
    }
    Fixture retired; if (!retired.wallpaper) return; Desktop desktop; auto observer = retired.observer(); const auto retain = observer.retain_original;
    observer.retain_original = [retain](auto owner) { if (!retain(owner)) return false; owner->durable_cleanup(); return true; };
    auto owner = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return desktop.call(retired, i); });
    check(desktop.calls.empty() && retired.wallpaper->complete_retirement(owner->durable_cleanup(), &error),
        "retirement after retention but before initialization cannot resurrect wallpaper queries or setters");
}
void test_prepare_publication_failures_and_ordinary_gate() {
    for (const auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        bool fault = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.wallpaper) continue; Desktop d; std::string error; fault = true;
        auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
        check(backend && !backend->durable_status().complete() && d.calls.empty(),
            "failed owner preparation publication cannot authorize even the original read-only API");
        fault = false;
        check(f.wallpaper->complete_retirement(backend->durable_cleanup(), &error) && d.calls.empty(),
            "original never-used owner reconciles absent or published preparation without replacing evidence");
    }
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published})
    for (unsigned failed_call = 1; failed_call <= 5; ++failed_call) {
        bool fault = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.wallpaper) continue; Desktop d; auto observer = f.observer(); const auto prepare = observer.prepare;
        observer.prepare = [&, prepare](const auto& i) { if (i.sequence == failed_call) fault = true; return prepare(i); };
        std::string error; auto backend = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return d.call(f, i); });
        const auto pending = failed_call <= 2 ? backend->durable_status() : backend->durable_cleanup();
        check(!pending.complete() && d.calls.size() == failed_call - 1,
            "failed actual wallpaper intent publication never submits its query or setter");
        fault = false;
        // The failing sequence has already been cached. Recovery does not
        // invoke its prepare callback again, so the fault cannot be rearmed.
        const auto status = backend->durable_cleanup();
        check(status.complete() && f.wallpaper->complete_retirement(status, &error) && d.exact,
            "original NotSubmitted reconciles a failed intent publication and permits only cleanup");
    }
    Fixture gate; if (!gate.wallpaper) return; Desktop d; auto observer = gate.observer(); const auto prepare = observer.prepare;
    observer.prepare = [&, prepare](const auto& i) {
        const auto allowed = prepare(i);
        if (i.api == WallpaperApi::Remove) gate.original->close_admission();
        return allowed;
    };
    std::string error; auto backend = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return d.call(gate, i); });
    const auto status = backend->durable_cleanup();
    check(d.calls.size() == 1 && gate.resource().effect_not_submitted && status.complete() &&
        gate.wallpaper->complete_retirement(status, &error),
        "retirement after durable Remove preparation vetoes the setter without poisoning the previous Capture result");
}
void test_shared_unsaved_read_is_not_a_restoration() {
    bool fault = false; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto at) { return !fault || at != ControlCleanupWritePoint::Published; };
    Fixture f(options); if (!f.wallpaper) return; Desktop d; SharedWallpaper pool; std::string error;
    auto lease = pool.acquire_observed([&](std::string* message) {
        return create_observed_wallpaper_removal(f.observer(), message, [&](const auto& i) {
            const auto raw = d.call(f, i); fault = true; return raw;
        });
    }, &error);
    check(lease && d.calls.size() == 1, "shared lease retains an unsaved initial read without inventing a desktop change");
    if (!lease) return;
    const auto observation = lease->observe(); lease->restore(&error); lease.reset();
    const auto pending = observation.status();
    check(!pending.complete() && pending.cleanup_pending && !pending.restoration_required && !pending.restored &&
        !pool.acquire_observed([](std::string*) { return std::shared_ptr<IObservedWallpaperRemoval>{}; }, &error),
        "an unsaved no-effect read keeps a cleanup obligation but never becomes a restored-wallpaper claim");
    fault = false;
    check(observation.retry() && observation.complete() && !observation.status().restoration_required &&
        !observation.status().restored && d.calls.size() == 1 && f.wallpaper->complete_retirement(observation.durable_status(), &error),
        "original read result reconciliation settles no effect without Remove/Restore or a fabricated restoration");
}
void test_no_effect_and_final_acknowledgment() {
    for (const bool failure : {false, true}) {
        Fixture f; if (!f.wallpaper) continue; std::string error; unsigned calls = 0;
        auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) {
            ++calls; check(f.exact(i), "no-effect capture is still durably authorized");
            return WallpaperApiReturn{failure ? 0u : 2u, failure ? 5u : 0u, {}};
        });
        const auto status = backend->durable_cleanup();
        check(status.complete() && !status.restoration_required && calls == 1 && f.wallpaper->complete_retirement(status, &error),
            "failed initial read or already-solid wallpaper settles as observed no effect without a setter");
    }
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        bool fault = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.wallpaper) continue; Desktop d; std::string error;
        auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
        const auto status = backend->durable_cleanup(); const auto calls = d.calls.size(); fault = true;
        check(!f.wallpaper->complete_retirement(status, &error), "lost wallpaper terminal publication does not report verified");
        fault = false;
        check(f.wallpaper->complete_retirement(status, &error) && f.wallpaper->verified() && d.calls.size() == calls,
            "terminal acknowledgment recovery verifies identical proof without any desktop API replay");
    }
}
void test_shared_leases_retain_original_baseline() {
    Fixture f; if (!f.wallpaper) return; Desktop d; SharedWallpaper pool; unsigned factories = 0; std::string error;
    auto factory = [&](std::string* message) { ++factories; return create_observed_wallpaper_removal(f.observer(), message,
        [&](const auto& i) { return d.call(f, i); }); };
    auto first = pool.acquire_observed(factory, &error), second = pool.acquire_observed(factory, &error);
    check(first && second && factories == 1 && d.remove_calls == 1, "shared durable leases retain exactly one actual wallpaper baseline owner");
    if (!first || !second) return;
    check(!pool.acquire([](std::string*) { return std::unique_ptr<WallpaperRemoval>{}; }, &error),
        "an active durable baseline cannot be silently shared through a legacy factory");
    const auto a = first->observe(), b = second->observe(); first.reset();
    check(a.complete() && !a.durable_status().complete() && d.restore_calls == 0 &&
        !f.wallpaper->complete_retirement(a.durable_status(), &error),
        "the first released lease cannot settle or restore the actual baseline under the remaining viewer");
    d.restore_failed = true; second->restore(&error); const auto attempts = b.status().restore_attempts; second.reset();
    check(!b.complete() && b.status().restore_attempts == attempts && !pool.acquire_observed(factory, &error),
        "last-lease failed restoration retains the original backend and prevents replacing its baseline");
    d.restore_failed = false;
    check(b.retry() && b.complete() && b.durable_status().complete() && d.restore_calls == 2 &&
        f.wallpaper->complete_retirement(b.durable_status(), &error),
        "retained last-lease observation restores and verifies the original object after both viewers leave");
}
void test_conflicting_evidence() {
    Fixture f; if (!f.wallpaper) return; Desktop d; std::string error;
    auto observer = f.observer(); auto backend = create_observed_wallpaper_removal(observer, &error, [&](const auto& i) { return d.call(f, i); });
    const auto r = f.resource();
    check(!observer.not_submitted(d.calls.back()), "a returned original wallpaper API cannot be rewritten as NotSubmitted");
    check(!f.wallpaper->complete_retirement(backend->durable_cleanup(), &error) && f.resource().effect_result == r.effect_result,
        "conflicting evidence never changes or verifies the durable original result");
    Fixture conflict; if (!conflict.wallpaper) return; Desktop desktop;
    auto callbacks = conflict.observer(); auto owner = create_observed_wallpaper_removal(callbacks, &error,
        [&](const auto& i) { return desktop.call(conflict, i); });
    const auto saved = conflict.resource().effect_result;
    check(!callbacks.complete({2, WallpaperApi::Remove, 3, 0, {}}) && conflict.resource().effect_result == saved,
        "a conflicting repeated BOOL cannot overwrite an already-saved wallpaper API return");
    check(!conflict.wallpaper->complete_retirement(owner->durable_cleanup(), &error),
        "a conflicting repeated result cannot become a successful wallpaper retirement");
}
void test_small_normal_quota_and_codec_bounds() {
    ControlCleanupJournalOptions options; options.max_records = 98; Fixture f(options);
    if (!f.wallpaper) { check(false, "small wallpaper quota fixture prepares"); return; }
    Desktop d; std::string error; auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
    uint64_t sequence = 1;
    while (f.journal->effect_intent(f.context.session_id, 28, sequence + 1, {1}, &error)) {
        ++sequence; if (!f.journal->effect_result(f.context.session_id, 28, sequence, {2}, &error)) break;
    }
    const auto cleanup = backend->durable_cleanup();
    check(cleanup.complete() && d.exact && f.wallpaper->complete_retirement(cleanup, &error),
        "exhausted ordinary record quota cannot consume the original wallpaper restoration credits");
    Bytes out; auto intent = d.calls.back(); intent.api = WallpaperApi::Restore; intent.target = std::wstring(15001, L'x');
    check(!encode_control_cleanup_wallpaper_intent(intent, out, &error), "oversized setter path is rejected before a durable API authorization");
    intent.target = L"new-baseline.jpg"; intent.api = WallpaperApi::Remove;
    check(!encode_control_cleanup_wallpaper_intent(intent, out, &error), "Remove cannot smuggle a replacement wallpaper target");
    WallpaperResult bad{1, WallpaperApi::Capture, 2, 0, std::wstring(1, static_cast<wchar_t>(0xd800))};
    check(!encode_control_cleanup_wallpaper_result(bad, out, &error), "query evidence rejects unpaired UTF-16 surrogates");
}
void test_cleanup_credit_exhaustion_preserves_pending() {
    Fixture f; if (!f.wallpaper) return; Desktop d; std::string error;
    auto backend = create_observed_wallpaper_removal(f.observer(), &error, [&](const auto& i) { return d.call(f, i); });
    d.query_failed = true;
    for (unsigned retry = 0; retry != 35; ++retry) backend->durable_cleanup();
    const auto calls = d.calls.size(); d.query_failed = false;
    const auto status = backend->durable_cleanup();
    check(!status.complete() && !f.wallpaper->complete_retirement(status, &error) && d.calls.size() == calls &&
        f.resource().cleanup_records_remaining == 0 && f.resource().disposition == ControlCleanupDisposition::Retiring,
        "exhausted cleanup credits retain pending original evidence without issuing unrecorded restoration APIs");
}
void test_inflight_api_closure_does_not_wait_or_lose_owner() {
    Fixture f; if (!f.wallpaper) return; Desktop d; std::mutex mutex; std::condition_variable wake;
    bool entered = false, proceed = false; std::string startup_error;
    std::shared_ptr<IObservedWallpaperRemoval> returned;
    std::thread startup([&] {
        returned = create_observed_wallpaper_removal(f.observer(), &startup_error, [&](const auto& i) {
            if (i.api == WallpaperApi::Remove) {
                std::unique_lock lock(mutex); entered = true; wake.notify_all(); wake.wait(lock, [&] { return proceed; });
            }
            return d.call(f, i);
        });
    });
    { std::unique_lock lock(mutex);
      if (!wake.wait_for(lock, std::chrono::seconds(5), [&] { return entered; })) {
          check(false, "wallpaper synthetic Remove entered"); proceed = true; wake.notify_all(); lock.unlock(); startup.join(); return;
      } }
    const auto start = std::chrono::steady_clock::now();
    const auto pending = f.original->durable_cleanup();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    check(!pending.complete() && pending.calling && !pending.effects_known && pending.ordinary_closed && elapsed < std::chrono::seconds(1),
        "closing an in-flight wallpaper owner returns pending immediately without waiting or invoking another API");
    std::string error; check(f.wallpaper->begin_retirement(&error), "in-flight original wallpaper journal can retire while preserving its pending effect");
    { std::lock_guard lock(mutex); proceed = true; } wake.notify_all(); startup.join();
    const auto status = returned->durable_cleanup();
    check(status.complete() && d.exact && d.remove_calls == 1 && d.restore_calls == 1 && f.wallpaper->complete_retirement(status, &error),
        "the actual in-flight API returns to its retained original owner and only the remaining restoration runs");
}
}
int main() {
    std::cout.setf(std::ios::unitbuf);
    test_actual_boundary_identity_and_reopen(); test_result_write_failures(); test_prepare_acknowledgment_loss();
    test_result_acknowledgment_loss(); test_live_state_partial_effects_and_unknown_return();
    test_desktop_context_and_retention_gates(); test_shared_leases_retain_original_baseline();
    test_prepare_publication_failures_and_ordinary_gate(); test_no_effect_and_final_acknowledgment();
    test_shared_unsaved_read_is_not_a_restoration();
    test_conflicting_evidence(); test_small_normal_quota_and_codec_bounds();
    test_cleanup_credit_exhaustion_preserves_pending();
    test_inflight_api_closure_does_not_wait_or_lose_owner();
    return failures ? 1 : 0;
}
