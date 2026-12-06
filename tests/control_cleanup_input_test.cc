#define NOMINMAX
#include "chast/control_cleanup_input.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include <windows.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <thread>
#include <stdexcept>

namespace {
using namespace chast;
using Bytes = std::vector<uint8_t>;
int failures = 0;
void check(bool good, const char* message) {
    std::cout << (good ? "PASS " : "FAIL ") << message << '\n'; if (!good) ++failures;
}
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    Fixture(ControlCleanupJournalOptions options = {}) {
        wchar_t temp[32768]{}; const auto size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!size || size >= std::size(temp)) return;
        const auto suffix = random_token(16); if (suffix.empty()) return;
        base = std::filesystem::path(temp) / ("cleanup-input-" + suffix); root = base / "journal";
        std::error_code ec; std::filesystem::create_directories(base, ec); std::string error;
        context.store.host_id = "input-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(root.wstring(), &error)) return;
        auto opened = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (opened && opened->begin(context, &error)) journal = std::move(opened);
        else std::cout << "fixture: " << error << '\n';
    }
    ~Fixture() {
        journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); }
    }
};
InputEvent key(bool down) { InputEvent e; e.kind = InputKind::Key; e.key = {down ? KeyAction::Down : KeyAction::Up, 0x04}; return e; }
InputSideEffectIntent keyboard_intent() {
    InputSideEffectIntent i; i.sequence = 1; i.api = InputSideEffectApi::SendInput; i.input_desktop_name = "Default";
    INPUT input{}; input.type = INPUT_KEYBOARD; input.ki.wVk = 'A'; input.ki.wScan = 0x1e;
    input.ki.dwFlags = 0; input.ki.time = 3; input.ki.dwExtraInfo = kInputInjectionTag; i.inputs.push_back(input); return i;
}
void test_codec() {
    std::string error; Bytes first, second;
    auto i = keyboard_intent(); INPUT a{}, b{};
    std::memset(&a, 0xaa, sizeof(a)); std::memset(&b, 0xbb, sizeof(b));
    a.type = b.type = INPUT_KEYBOARD;
    a.ki.wVk = b.ki.wVk = 'A'; a.ki.wScan = b.ki.wScan = 0x1e; a.ki.dwFlags = b.ki.dwFlags = 0;
    a.ki.time = b.ki.time = 4; a.ki.dwExtraInfo = b.ki.dwExtraInfo = kInputInjectionTag;
    i.inputs = {a}; check(encode_control_cleanup_input_intent(i, first, &error), "keyboard intent encodes exact fields");
    i.inputs = {b}; check(encode_control_cleanup_input_intent(i, second, &error) && first == second,
        "different Win32 padding and unused union bytes produce identical canonical input records");
    i.inputs[0].ki.wScan ^= 1;
    check(encode_control_cleanup_input_intent(i, second, &error) && first != second, "changing a real key field changes the canonical record");
    i = keyboard_intent(); i.input_desktop_name = "OtherDesktop";
    check(encode_control_cleanup_input_intent(i, second, &error) && first != second, "exact desktop identity is part of the prepared payload");
    i.input_desktop_name.clear(); check(!encode_control_cleanup_input_intent(i, second, &error) && second.empty(), "unknown desktop refuses input preparation");
    i = keyboard_intent(); i.touch_contacts.resize(1);
    check(!encode_control_cleanup_input_intent(i, second, &error), "mixed API payload vectors are refused");
    i = keyboard_intent(); i.inputs[0].type = 255;
    check(!encode_control_cleanup_input_intent(i, second, &error), "unknown INPUT union type is refused");
    i = keyboard_intent(); i.inputs.resize(257);
    check(!encode_control_cleanup_input_intent(i, second, &error), "excessive input batch is refused before storage");
    i = {}; i.sequence = 1; i.api = InputSideEffectApi::InjectTouchInput; i.input_desktop_name = "Default";
    POINTER_TOUCH_INFO touch{}; touch.pointerInfo.pointerType = PT_TOUCH; touch.pointerInfo.pointerId = 2;
    touch.pointerInfo.ptPixelLocation = {-10, 12}; touch.pointerInfo.pointerFlags = POINTER_FLAG_DOWN;
    touch.touchMask = TOUCH_MASK_PRESSURE; touch.pressure = 512; i.touch_contacts.push_back(touch);
    check(encode_control_cleanup_input_intent(i, first, &error), "touch API records pointer/contact fields including signed coordinates");
    i.touch_contacts[0].pressure = 513;
    check(encode_control_cleanup_input_intent(i, second, &error) && first != second, "changed contact pressure changes the touch record");
    i = {}; i.sequence = 1; i.api = InputSideEffectApi::InjectSyntheticPointerInput; i.input_desktop_name = "Default";
    POINTER_TYPE_INFO pen{}; pen.type = PT_PEN; pen.penInfo.pointerInfo.pointerType = PT_PEN;
    pen.penInfo.pointerInfo.pointerId = 3; pen.penInfo.penMask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X;
    pen.penInfo.pressure = 512; pen.penInfo.tiltX = -20; i.pointer_inputs.push_back(pen);
    check(encode_control_cleanup_input_intent(i, first, &error), "synthetic pen API records the discriminated pen fields");
    i.pointer_inputs[0].penInfo.pointerInfo.pointerType = PT_TOUCH;
    check(!encode_control_cleanup_input_intent(i, second, &error), "inconsistent synthetic pointer union is refused");
    InputSideEffectResult result{1, InputSideEffectApi::SendInput, 0, ERROR_ACCESS_DENIED, false};
    check(encode_control_cleanup_input_result(result, first, &error), "failed API return and Windows error remain explicit");
    result.api_succeeded = true;
    check(!encode_control_cleanup_input_result(result, second, &error), "inconsistent success flag cannot be persisted");
    result.return_value = 1; result.api_succeeded = false;
    check(encode_control_cleanup_input_result(result, second, &error), "partial SendInput return can preserve a nonzero count with failed batch status");
}
void test_partial_batch_result() {
    Fixture f; check(!!f.journal, "partial-batch fixture is provisioned"); if (!f.journal) return;
    std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
    check(!!owner, "partial-batch resource prepared"); if (!owner) return;
    auto observer = owner->observer(); auto intent = keyboard_intent(); intent.inputs.push_back(intent.inputs[0]);
    check(observer.prepare(intent) && observer.complete({1, InputSideEffectApi::SendInput, 1, ERROR_ACCESS_DENIED, false}),
        "partial SendInput result is matched to the exact original batch and persisted");
    const auto resource = f.journal->sessions()[0].resources[0]; Bytes encoded;
    encode_control_cleanup_input_result({1, InputSideEffectApi::SendInput, 1, ERROR_ACCESS_DENIED, false}, encoded, &error);
    check(!resource.effect_pending && resource.effect_result == encoded && !f.journal->sessions()[0].verified(),
        "partial batch result retains its failure/count and does not settle cleanup");
    intent.sequence = 2;
    check(observer.prepare(intent) && !observer.complete({2, InputSideEffectApi::SendInput, 1, ERROR_SUCCESS, true}),
        "a partial batch cannot claim full API success");
    check(f.journal->sessions()[0].resources[0].effect_pending, "invalid partial-batch acknowledgment retains the original pending intent");
}
void test_actual_injector_boundary() {
    Fixture f; check(!!f.journal, "isolated durable input session opens"); if (!f.journal) return;
    std::string error;
    auto wrong = f.context; wrong.runtime_id[0] = '3';
    check(!ControlCleanupInputJournal::create(f.journal, wrong, 1, &error), "another runtime cannot attach an input owner to the session");
    auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
    check(!!owner, "input owner prepares its resource durably"); if (!owner) return;
    std::atomic<unsigned> calls{0}; std::atomic<bool> prepared{true};
    auto injector = InputInjector::create(true, &error, {}, [] { return reinterpret_cast<HKL>(static_cast<uintptr_t>(0x04090409)); },
        [] { return false; }, {}, owner->observer(), [&](const InputSideEffectIntent& i) {
            const auto s = f.journal->sessions(); Bytes canonical; std::string local;
            if (!encode_control_cleanup_input_intent(i, canonical, &local) || s.size() != 1 || s[0].resources.size() != 1 ||
                !s[0].resources[0].effect_pending || s[0].resources[0].effect_sequence != i.sequence || s[0].resources[0].effect_intent != canonical)
                prepared = false;
            ++calls; return DryRunInputApiResult{1, ERROR_SUCCESS};
        });
    check(!!injector, "real injection thread starts with a synthetic API boundary"); if (!injector) return;
    check(injector->submit_and_wait(key(true)), "held-key injection succeeds only after durable intent");
    check(!f.journal->sessions()[0].verified(), "successful key API result is still an outstanding resource obligation");
    check(owner->begin_retirement(&error), "retirement is durable before original-thread key release");
    injector->stop(); const auto status = injector->cleanup_status();
    check(calls == 2 && prepared && status.complete(), "actual injector release also prepares before API and joins with no held state");
    check(owner->complete_retirement(status, &error) && f.journal->end(f.context.session_id, &error),
        "full owner cleanup proof settles the original input resource/session");
    check(f.journal->sessions()[0].verified() && !f.journal->sessions()[0].resources[0].retirement_evidence.empty(),
        "verified input proof remains available for the later signed receipt");
    injector.reset(); owner.reset(); f.journal.reset();
    auto reopened = ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error);
    check(reopened && reopened->sessions()[0].verified(), "input completion survives process-style store reopen");
}
void test_write_veto_and_unknown_result() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
    for (const bool fail_result : {false, true}) {
        std::atomic<bool> inject{false};
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !inject || at != point; };
        Fixture f(options); check(!!f.journal, "fault input fixture is provisioned"); if (!f.journal) continue;
        std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
        check(!!owner, "fault input resource prepared"); if (!owner) continue;
        std::atomic<unsigned> calls{0};
        auto injector = InputInjector::create(true, &error, {}, [] { return reinterpret_cast<HKL>(static_cast<uintptr_t>(0x04090409)); },
            [] { return false; }, {}, owner->observer(), [&](const InputSideEffectIntent& i) {
                ++calls; if (fail_result && !i.cleanup) inject = true; return DryRunInputApiResult{1, ERROR_SUCCESS};
            });
        check(!!injector, "fault-aware real input thread starts"); if (!injector) continue;
        if (!fail_result) inject = true;
        check(!injector->submit_and_wait(key(true)), "uncommitted intent/result fails the real injector closed");
        check(calls == (fail_result ? 1u : 0u) && !owner->error().empty(),
            "prepare failure never calls API; result failure retains the API's uncertain effect");
        inject = false;
        check(!injector->submit_and_wait(key(true)) && calls == (fail_result ? 1u : 0u),
            "ordinary input remains closed when storage is available again");
        check(owner->begin_retirement(&error), "original input owner retains an explicit retirement obligation");
        injector->stop(); const auto status = injector->cleanup_status();
        check(status.complete() && calls == (fail_result ? 2u : 0u),
            "original stop thread reconciles exact owner evidence and releases only existing keys");
        const auto state = f.journal->sessions()[0].resources[0];
        check(!state.effect_pending && state.effect_sequence == (fail_result ? 2u : 1u) &&
            state.effect_not_submitted == !fail_result,
            "veto has explicit not-submitted evidence while a returned API keeps its real result");
        check(owner->complete_retirement(status, &error) && f.journal->end(f.context.session_id, &error),
            "reconciled original cleanup reaches durable verified retirement");
        injector.reset(); owner.reset(); f.journal.reset();
        auto reopened = ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error);
        if (!reopened) { check(false, "unknown input journal reopens"); continue; }
        const auto s = reopened->sessions();
        check(s.size() == 1 && s[0].verified() && !s[0].resources[0].effect_pending &&
            s[0].resources[0].effect_not_submitted == !fail_result,
            "reopen preserves the explicit veto or exact returned/released input outcome");
    }
    }
}
void test_missing_and_conflicting_result() {
    for (const bool conflict : {false, true}) {
        std::atomic<bool> fault{false};
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto p) { return !fault || p != ControlCleanupWritePoint::Written; };
        Fixture f(options); if (!f.journal) { check(false, "unknown-result fixture opens"); continue; }
        std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
        if (!owner) { check(false, "unknown-result owner prepares"); continue; }
        auto observer = owner->observer(); const auto intent = keyboard_intent();
        check(observer.prepare(intent), "unknown-result API has an exact original durable intent");
        if (conflict) {
            fault = true;
            check(!observer.complete({1, InputSideEffectApi::SendInput, 1, ERROR_SUCCESS, true}), "valid result is cached before a storage failure");
            fault = false;
            check(f.journal->effect_result(f.context.session_id, 1, 1, {'f', 'o', 'r', 'e', 'i', 'g', 'n'}, &error),
                "isolated conflicting-result seam publishes different bytes");
        }
        check(!observer.recover_cleanup(1), "missing or conflicting API result cannot be invented during recovery");
        InputCleanupStatus false_proof; false_proof.thread_joined = true;
        check(!owner->complete_retirement(false_proof, &error) && f.journal->sessions()[0].outstanding(),
            "an empty held set and joined thread cannot bless unresolved original evidence");
    }
    Fixture f; if (!f.journal) { check(false, "throwing backend fixture opens"); return; }
    std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
    if (!owner) { check(false, "throwing backend owner prepares"); return; }
    auto injector = InputInjector::create(true, &error, {}, {}, {}, {}, owner->observer(), [](const auto&) -> DryRunInputApiResult {
        throw std::runtime_error("original backend outcome lost");
    });
    if (!injector) { check(false, "throwing backend injector starts"); return; }
    check(!injector->submit_and_wait(key(true)), "backend exception closes ordinary admission");
    injector->stop();
    check(!injector->retry_abandoned_release().effects_known && f.journal->sessions()[0].resources[0].effect_pending,
        "joined original owner still refuses cleanup when no valid API return was observed");
}
void test_text_desktop_retry() {
    for (const std::string text : {std::string("\xe4\xb8\xad"), std::string("\t"), std::string("\n")}) {
        std::atomic<bool> fault{false}; std::atomic<unsigned> desktop{0}, downs{0}, ups{0};
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto p) { return !fault || p != ControlCleanupWritePoint::Written; };
        Fixture f(options); if (!f.journal) { check(false, "text recovery fixture opens"); continue; }
        std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
        if (!owner) { check(false, "text recovery owner prepares"); continue; }
        INPUT original{}; std::atomic<bool> exact{true};
        auto injector = InputInjector::create(true, &error, {}, {}, {}, {}, owner->observer(), [&](const auto& i) {
            if (!i.cleanup) { original = i.inputs[0]; ++downs; fault = true; }
            else {
                ++ups;
                const auto& up = i.inputs[0];
                if (desktop != 0 || i.input_desktop_name != "Original" || up.ki.wVk != original.ki.wVk ||
                    up.ki.wScan != original.ki.wScan || up.ki.dwFlags != (original.ki.dwFlags | KEYEVENTF_KEYUP)) exact = false;
            }
            return DryRunInputApiResult{1, ERROR_SUCCESS};
        }, [&] { return desktop == 0 ? "Original" : "Other"; });
        if (!injector) { check(false, "text recovery injector starts"); continue; }
        injector->submit_text(text);
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!injector->stats().failed && std::chrono::steady_clock::now() < limit) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        injector->stop();
        check(downs == 1 && !injector->cleanup_status().effects_known && injector->cleanup_status().held_keys == 1,
            "accepted Unicode/Tab/Return down survives a lost result and joined-thread stop");
        fault = false; desktop = 1;
        auto status = injector->retry_abandoned_release();
        check(status.effects_known && status.abandoned_desktop_states == 1 && ups == 0 && !status.complete(),
            "storage recovery on another desktop retains the original text key without injecting there");
        desktop = 0; status = injector->retry_abandoned_release();
        check(status.complete() && downs == 1 && ups == 1 && exact,
            "original desktop retry lifts the exact retained text key without typing again");
        check(owner->complete_retirement(status, &error) && f.journal->end(f.context.session_id, &error),
            "text residual recovery settles only after the original desktop proof");
    }
}
void test_quota_and_cleanup_only() {
    ControlCleanupJournalOptions options; options.max_records = 13;
    Fixture f(options); if (!f.journal) { check(false, "quota recovery fixture opens"); return; }
    std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error, 4);
    if (!owner) { check(false, "quota input resource reserves release records"); return; }
    auto observer = owner->observer(); auto intent = keyboard_intent();
    check(observer.prepare(intent) && observer.complete({1, InputSideEffectApi::SendInput, 1, 0, true}), "quota fixture accepts the first held key");
    intent.sequence = 2;
    // Reserve the full remaining capacity without crossing another API.
    check(f.journal->reserve_cleanup(f.context.session_id, 1, 5, &error), "cleanup reservation grows durably before new effects");
    check(!observer.prepare(intent), "ordinary journal quota refuses the next API before it can consume cleanup capacity");
    check(observer.recover_cleanup(2), "quota veto settles as explicitly not submitted");
    intent.sequence = 3; intent.cleanup = true; intent.inputs[0].ki.dwFlags |= KEYEVENTF_KEYUP;
    check(observer.prepare(intent) && observer.complete({3, InputSideEffectApi::SendInput, 1, 0, true}),
        "reserved records still allow the original key up after ordinary quota exhaustion");
    InputCleanupStatus status; status.thread_joined = true;
    check(owner->complete_retirement(status, &error) && f.journal->end(f.context.session_id, &error),
        "quota exhaustion leaves final proof and session end capacity intact");
    intent.inputs[0].ki.dwFlags = 0; Bytes bytes;
    check(!encode_control_cleanup_input_intent(intent, bytes, &error), "cleanup metadata cannot authorize a new key down");
}
void test_touch_retry_boundaries() {
    Fixture f; if (!f.journal) { check(false, "touch retry fixture opens"); return; }
    std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
    if (!owner) { check(false, "touch retry owner prepares"); return; }
    unsigned calls = 0; bool exact = true;
    auto injector = InputInjector::create(true, &error, {}, {}, {}, {}, owner->observer(), [&](const auto& i) {
        const auto resource = f.journal->sessions()[0].resources[0];
        Bytes bytes; std::string local;
        if (!resource.effect_pending || resource.effect_sequence != i.sequence ||
            !encode_control_cleanup_input_intent(i, bytes, &local) || bytes != resource.effect_intent) exact = false;
        if (!i.cleanup && ++calls < 3) return DryRunInputApiResult{0, ERROR_NOT_READY};
        return DryRunInputApiResult{1, ERROR_SUCCESS};
    });
    if (!injector) { check(false, "touch retry injector starts"); return; }
    InputEvent touch; touch.kind = InputKind::Touch; touch.touch.action = TouchAction::Down; touch.touch.contact = 0;
    check(injector->submit_and_wait(touch) && calls == 3 && exact &&
        f.journal->sessions()[0].resources[0].effect_sequence == 3,
        "each transient touch retry has its own durable intent/result before final frame success");
    check(f.journal->sessions()[0].resources[0].cleanup_records_remaining > 64,
        "touch preparation grows release capacity before permitting the new contact");
    injector->stop(); const auto status = injector->cleanup_status();
    check(status.complete() && owner->complete_retirement(status, &error) && f.journal->end(f.context.session_id, &error),
        "touch retry journal also settles its original contact on the owner thread");
}
void test_retirement_wins_queued_input() {
    Fixture f; if (!f.journal) { check(false, "retirement race fixture opens"); return; }
    std::string error; auto owner = ControlCleanupInputJournal::create(f.journal, f.context, 1, &error);
    if (!owner) { check(false, "retirement race owner prepares"); return; }
    auto observer = owner->observer(); auto intent = keyboard_intent();
    check(observer.prepare(intent) && observer.complete({1, InputSideEffectApi::SendInput, 1, 0, true}) && owner->begin_retirement(&error),
        "retirement begins with a previously accepted held key");
    intent.sequence = 2;
    check(!observer.prepare(intent) && observer.recover_cleanup(2),
        "retirement winning a queued ordinary intent records a veto without poisoning original cleanup");
    intent.sequence = 3; intent.cleanup = true; intent.inputs[0].ki.dwFlags |= KEYEVENTF_KEYUP;
    check(observer.prepare(intent) && observer.complete({3, InputSideEffectApi::SendInput, 1, 0, true}),
        "retirement race still permits the original held-key release only");
    InputCleanupStatus status; status.thread_joined = true;
    check(owner->complete_retirement(status, &error) && f.journal->end(f.context.session_id, &error),
        "queued input veto and original release reach final durable proof");
}
} // namespace
int main() {
    std::cout << std::unitbuf;
    test_codec(); test_partial_batch_result(); test_actual_injector_boundary(); test_write_veto_and_unknown_result();
    test_missing_and_conflicting_result(); test_text_desktop_retry(); test_quota_and_cleanup_only(); test_touch_retry_boundaries();
    test_retirement_wins_queued_input();
    return failures ? 1 : 0;
}
