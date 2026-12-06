#define NOMINMAX
#include "chast/control_cleanup_power.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
using namespace chast;
using Bytes = std::vector<uint8_t>;
int failures = 0;
void check(bool value, const char* text) { std::cout << (value ? "PASS " : "FAIL ") << text << '\n'; if (!value) ++failures; }
constexpr uint64_t kScope = 29, kObject = 64, kHandle = 0xfeed;
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ISessionPowerRequest> original;
    std::shared_ptr<ControlCleanupPowerJournal> power;
    Fixture(ControlCleanupJournalOptions options = {}) {
        wchar_t temp[32768]{}; const auto size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!size || size >= std::size(temp)) return;
        base = std::filesystem::path(temp) / ("cleanup-power-" + random_token(16)); root = base / "journal";
        std::error_code ec; std::filesystem::create_directories(base, ec); std::string error;
        context.store.host_id = "power-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(root.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (!journal || !journal->begin(context, &error) || !journal->prepare(context.session_id, kScope,
                ControlCleanupResourceKind::Power, {'C', 'S', 'P', '1', 13}, &error) ||
            !journal->effect_intent(context.session_id, kScope, 1, {'C', 'S', 'I', '1', 13}, &error)) {
            std::cout << "fixture: " << error << '\n'; journal.reset();
        }
    }
    ~Fixture() {
        original.reset(); power.reset(); journal.reset();
        if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); }
    }
    bool allocate(bool display = true) {
        std::string error; power = ControlCleanupPowerJournal::allocate(journal, context, kObject, display, &error);
        return power && power->publish_preparation(&error);
    }
    PowerRequestObserver observer() {
        auto observer = power->observer();
        observer.retain_original = [this](std::shared_ptr<ISessionPowerRequest> backend) {
            if (original || !power->bind_original()) return false;
            original = std::move(backend); return true;
        };
        return observer;
    }
    ControlCleanupResource resource() const {
        const auto sessions = journal->sessions();
        if (sessions.empty()) return {};
        const auto found = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == kObject; });
        return found == sessions[0].resources.end() ? ControlCleanupResource{} : *found;
    }
    bool prepared(const PowerRequestIntent& intent) const {
        Bytes data; std::string error; const auto r = resource();
        return original && encode_control_cleanup_power_intent(intent, data, &error) && r.effect_pending &&
            r.effect_sequence == intent.sequence && r.effect_intent == data && intent.object_id == power->object_id();
    }
};
PowerRequestApiReturn success(const PowerRequestIntent& i) { return {i.api == PowerRequestApi::Create ? kHandle : 2u, ERROR_SUCCESS}; }

void test_exact_boundaries_and_identity() {
    Fixture f; if (!f.journal || !f.allocate()) { check(false, "power boundary fixture prepares"); return; }
    std::string error; bool exact = true; std::vector<PowerRequestIntent> calls;
    auto request = create_observed_session_power_request(true, &error, f.observer(), [&](const auto& i) {
        exact = exact && f.prepared(i); calls.push_back(i); return success(i);
    });
    check(request && error.empty() && request == f.original && calls.size() == 3 && exact,
        "actual backend is retained and every Create/Set intent is durable before the synthetic API");
    if (!request) return;
    const auto initial = f.resource();
    check(initial.kind == ControlCleanupResourceKind::Power && initial.id == kObject && initial.prepared.size() == 46 &&
        std::equal(f.power->object_id().begin(), f.power->object_id().end(), initial.prepared.begin() + 12),
        "object preparation contains the original scope, nonce, display requirement and pointer width");
    auto wrong = f.context; wrong.runtime_id[0] = '3';
    check(!ControlCleanupPowerJournal::allocate(f.journal, wrong, 65, true, &error) &&
        !ControlCleanupPowerJournal::allocate(f.journal, f.context, kObject, true, &error),
        "another runtime and a reused object resource cannot replace the original locator");
    const auto status = request->cleanup();
    check(status.complete() && exact && calls.size() == 6 && calls[3].api == PowerRequestApi::Clear &&
        calls[3].requirement == PowerRequestRequirement::Display && calls[4].requirement == PowerRequestRequirement::System &&
        calls[5].api == PowerRequestApi::Close && calls[5].handle_value == kHandle,
        "original cleanup durably clears both requirements and closes the exact original handle");
    auto bad = status; bad.object_id[0] = bad.object_id[0] == 'a' ? 'b' : 'a';
    check(!f.power->complete_retirement(bad, &error), "another object's successful proof cannot settle this power resource");
    bad = status; ++bad.api_sequence;
    check(!f.power->complete_retirement(bad, &error), "a mismatched final API sequence cannot settle this power resource");
    check(f.power->complete_retirement(status, &error), "original object proof verifies its individual power resource");
    Bytes expected; encode_control_cleanup_power_result({6, PowerRequestApi::Close, 2, 0, true}, expected, &error);
    check(f.resource().effect_result == expected && f.resource().disposition == ControlCleanupDisposition::Verified,
        "raw nonzero BOOL bits remain exact instead of becoming a fabricated normalized result");
    request.reset(); f.original.reset(); f.power.reset(); f.journal.reset();
    auto reopened = ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error);
    check(reopened && reopened->sessions()[0].context == f.context && reopened->sessions()[0].resources.size() == 2 &&
        reopened->sessions()[0].resources[1].disposition == ControlCleanupDisposition::Verified,
        "reopen preserves original process context and independent object completion without reusing its HANDLE");
}
void test_result_save_failures() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published})
    for (unsigned fail_call = 1; fail_call <= 6; ++fail_call) {
        std::atomic<bool> fault{false}; unsigned calls = 0; bool exact = true;
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.journal || !f.allocate()) { check(false, "power result fault fixture prepares"); continue; }
        std::string error;
        auto request = create_observed_session_power_request(true, &error, f.observer(), [&](const auto& i) {
            exact = exact && f.prepared(i); if (++calls == fail_call) fault = true; return success(i);
        });
        check(!!request, "partial power startup returns its retained original owner"); if (!request) continue;
        const auto pending = request->cleanup();
        check(!pending.complete() && !pending.effects_known && exact && calls == fail_call,
            "each lost Create/Set/Clear/Close result closes further APIs and prevents a premature power proof");
        if (fail_call == 6) check(pending.handle_closed, "a closed local handle still remains pending when its result is not durable");
        const auto before = calls;
        request->cleanup(); check(calls == before, "continued storage failure never replays the last power API");
        fault = false; const auto status = request->cleanup();
        check(status.complete() && exact && f.power->complete_retirement(status, &error),
            "original cached return reconciles and permits only the remaining cleanup APIs");
        if (fail_call == 1) check(calls == 2, "lost Create result closes the returned handle without ever setting new requirements");
        if (fail_call == 6) check(calls == before, "lost Close result is saved without closing the handle a second time");
    }
}
void test_intent_and_preparation_veto() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        std::atomic<bool> fault{false}; unsigned calls = 0;
        ControlCleanupJournalOptions options; options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.journal || !f.allocate()) { check(false, "power intent veto fixture prepares"); continue; }
        std::string error; fault = true;
        auto request = create_observed_session_power_request(true, &error, f.observer(), [&](const auto& i) { ++calls; return success(i); });
        check(request && calls == 0 && !request->cleanup().effects_known, "failed power Create intent invokes no API or destructor fallback");
        if (!request) continue;
        fault = false; const auto status = request->cleanup();
        check(status.complete() && calls == 0 && f.resource().effect_not_submitted && f.power->complete_retirement(status, &error),
            "original power preflight veto is explicitly not submitted, even after intent publication");
    }
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        std::atomic<bool> fault{false}; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !fault || at != point; };
        Fixture f(options); if (!f.journal) continue;
        std::string error; f.power = ControlCleanupPowerJournal::allocate(f.journal, f.context, kObject, true, &error);
        if (!f.power) { check(false, "partial power preparation owner allocates"); continue; }
        fault = true; check(!f.power->publish_preparation(&error), "failed object preparation authorizes no backend binding");
        fault = false; check(f.power->retire_unused(&error) && f.power->verified(),
            "unbound original object preparation retires whether its final frame published or not");
    }
    bool fault = false; unsigned published = 0; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto at) { return !(fault && at == ControlCleanupWritePoint::Published && ++published == 2); };
    Fixture f(options); if (!f.journal || !f.allocate()) return;
    std::string error; fault = true;
    check(!f.power->retire_unused(&error), "unused object's published terminal proof can report an uncertain write");
    fault = false;
    check(f.power->retire_unused(&error) && f.power->verified(), "unused terminal proof reconciles without issuing a duplicate verify");
}
void test_result_acknowledgment_loss() {
    for (const auto api : {PowerRequestApi::Create, PowerRequestApi::Close})
    for (const bool already_saved : {false, true}) {
        Fixture f; if (!f.journal || !f.allocate()) { check(false, "power acknowledgment fixture prepares"); continue; }
        auto observer = f.observer(); const auto complete = observer.complete;
        bool fault = true, lost = false, exact = true; unsigned creates = 0, sets = 0, closes = 0;
        observer.complete = [&, complete](const auto& result) {
            if (fault && result.api == api) {
                lost = true;
                if (already_saved && !complete(result)) return false;
                throw std::runtime_error("original completion acknowledgment lost");
            }
            return complete(result);
        };
        std::string error;
        auto request = create_observed_session_power_request(true, &error, std::move(observer), [&](const auto& i) {
            exact = exact && f.prepared(i);
            if (i.api == PowerRequestApi::Create) ++creates;
            if (i.api == PowerRequestApi::Set) ++sets;
            if (i.api == PowerRequestApi::Close) ++closes;
            return success(i);
        });
        if (!request) { check(false, "power acknowledgment loss retains original owner"); continue; }
        auto status = request->cleanup();
        check(lost && status.complete() == (already_saved && api == PowerRequestApi::Create) && exact && creates == 1 &&
            (api == PowerRequestApi::Create ? sets == 0 && closes == (already_saved ? 1u : 0u) : closes == 1),
            "lost acknowledgment closes ordinary APIs and completion requires the exact original durable result");
        const auto before = creates + sets + closes;
        status = request->cleanup();
        check(creates + sets + closes == before && status.complete() == already_saved,
            "continued acknowledgment failure reconciles a saved result without repeating any actual API");
        fault = false; status = request->cleanup();
        check(status.complete() && exact && creates == 1 && closes == 1 &&
            (api != PowerRequestApi::Create || sets == 0) && f.power->complete_retirement(status, &error),
            "original return is resubmitted before or after durable completion without duplicate Create/Close");
    }
}
void test_prepare_acknowledgment_loss() {
    for (const auto api : {PowerRequestApi::Create, PowerRequestApi::Close})
    for (const bool intent_saved : {false, true}) {
        Fixture f; if (!f.journal || !f.allocate()) { check(false, "power prepare acknowledgment fixture prepares"); continue; }
        auto observer = f.observer(); const auto prepare = observer.prepare;
        bool fault = true, vetoed = false, exact = true; unsigned creates = 0, sets = 0, closes = 0;
        observer.prepare = [&, prepare](const auto& intent) {
            if (fault && intent.api == api) {
                if (intent_saved && !prepare(intent)) return false;
                vetoed = true; throw std::runtime_error("original preparation acknowledgment lost");
            }
            return prepare(intent);
        };
        std::string error;
        auto request = create_observed_session_power_request(true, &error, std::move(observer), [&](const auto& intent) {
            exact = exact && f.prepared(intent);
            if (intent.api == PowerRequestApi::Create) ++creates;
            if (intent.api == PowerRequestApi::Set) ++sets;
            if (intent.api == PowerRequestApi::Close) ++closes;
            return success(intent);
        });
        if (!request) { check(false, "prepare acknowledgment failure retains original backend"); continue; }
        request->cleanup();
        check(vetoed && exact && closes == 0 && (api != PowerRequestApi::Create || (creates == 0 && sets == 0)),
            "lost prepare acknowledgment invokes no API at the vetoed boundary");
        fault = false; const auto status = request->cleanup();
        check(status.complete() && exact && f.power->complete_retirement(status, &error) &&
            (api == PowerRequestApi::Create ? creates == 0 && closes == 0 && f.resource().effect_not_submitted : creates == 1 && closes == 1),
            "original backend proves the vetoed API was not submitted before or after intent persistence");
    }
    for (const auto api : {PowerRequestApi::Create, PowerRequestApi::Set, PowerRequestApi::Close})
    for (const bool intent_saved : {false, true}) for (const bool veto_saved : {false, true}) {
        Fixture f; if (!f.journal || !f.allocate()) return;
        auto observer = f.observer(); const auto prepare = observer.prepare, not_submitted = observer.not_submitted;
        bool fault = true; unsigned calls = 0;
        observer.prepare = [&, prepare, intent_saved, api](const auto& intent) {
            if (!fault || intent.api != api) return prepare(intent);
            if (intent_saved && !prepare(intent)) return false;
            throw std::runtime_error("original preparation acknowledgment lost");
        };
        observer.not_submitted = [&, not_submitted](const auto& intent) {
            if (fault) { if (veto_saved) not_submitted(intent); throw std::runtime_error("original veto acknowledgment unavailable"); }
            return not_submitted(intent);
        };
        std::string error;
        auto request = create_observed_session_power_request(true, &error, std::move(observer), [&](const auto& i) { ++calls; return success(i); });
        const auto initial = request ? request->cleanup() : PowerCleanupStatus{};
        check(request && initial.effects_known == (veto_saved && api != PowerRequestApi::Close) &&
            calls == (api == PowerRequestApi::Create ? 0u : api == PowerRequestApi::Set ? (veto_saved ? 2u : 1u) : 5u),
            "lost veto acknowledgment retains the original exact unsent intent without running an API");
        if (!request) continue;
        fault = false; const auto status = request->cleanup();
        check(status.complete() && calls == (api == PowerRequestApi::Create ? 0u : api == PowerRequestApi::Set ? 2u : 6u) &&
            (api != PowerRequestApi::Create || f.resource().effect_not_submitted) && f.power->complete_retirement(status, &error),
            "veto evidence can be resubmitted only by its original backend after callback recovery");
    }
}
void test_unknown_and_conflicting_outcomes() {
    Fixture f; if (!f.journal || !f.allocate()) return;
    unsigned calls = 0; std::string error;
    auto request = create_observed_session_power_request(true, &error, f.observer(), [&](const auto&) -> PowerRequestApiReturn {
        ++calls; throw std::runtime_error("original backend outcome unavailable");
    });
    check(request && !request->cleanup().effects_known && !request->cleanup().complete() && calls == 1 && f.resource().effect_pending,
        "missing backend return stays unknown and cannot trigger another API");
    PowerCleanupStatus forged{true, true, true, true, {}}; forged.object_id = f.power->object_id(); forged.api_sequence = 1;
    check(!f.power->complete_retirement(forged, &error), "joined/empty-looking fake backend flags cannot bless an unresolved API");
    std::atomic<bool> fault{false}; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto at) { return !fault || at != ControlCleanupWritePoint::Written; };
    Fixture conflict(options); if (!conflict.journal || !conflict.allocate()) return;
    auto second = create_observed_session_power_request(true, &error, conflict.observer(), [&](const auto& i) {
        fault = true; return success(i);
    });
    fault = false;
    check(second && conflict.journal->effect_result(conflict.context.session_id, kObject, 1, {'f', 'o', 'r', 'e', 'i', 'g', 'n'}, &error) &&
        !second->cleanup().effects_known, "conflicting durable result never replaces the original cached Create return");
    Fixture duplicate; if (!duplicate.journal || !duplicate.allocate()) return;
    auto observer = duplicate.observer(); const auto complete = observer.complete;
    unsigned duplicate_calls = 0;
    auto third = create_observed_session_power_request(true, &error, std::move(observer), [&](const auto& i) {
        ++duplicate_calls; return success(i);
    });
    if (!third) { check(false, "duplicate result fixture retains original owner"); return; }
    const auto sequence = duplicate.journal->sequence();
    check(complete({3, PowerRequestApi::Set, 2, 0, true}) && duplicate.journal->sequence() == sequence,
        "identical saved API result acknowledges idempotently without another journal transition");
    check(!complete({3, PowerRequestApi::Set, 1, 0, true}) &&
        !third->cleanup().effects_known && duplicate_calls == 3,
        "a conflicting duplicate result cannot replace the saved original API return");
    Fixture relabel; if (!relabel.journal || !relabel.allocate()) return;
    auto relabel_observer = relabel.observer(); const auto not_submitted = relabel_observer.not_submitted;
    PowerRequestIntent last_intent; unsigned relabel_calls = 0;
    auto fourth = create_observed_session_power_request(true, &error, std::move(relabel_observer), [&](const auto& i) {
        ++relabel_calls; last_intent = i; return success(i);
    });
    check(fourth && !not_submitted(last_intent) && !fourth->cleanup().effects_known && relabel_calls == 3,
        "independent original API with a returned outcome cannot be relabeled NotSubmitted");
}
void test_api_failure_and_quota() {
    for (unsigned fail_call = 1; fail_call <= 3; ++fail_call) {
        Fixture f; if (!f.journal || !f.allocate()) return;
        unsigned calls = 0; std::string error;
        auto request = create_observed_session_power_request(true, &error, f.observer(), [&](const auto& i) {
            if (++calls == fail_call) return PowerRequestApiReturn{i.api == PowerRequestApi::Create ? UINT64_MAX : 0, ERROR_ACCESS_DENIED};
            return success(i);
        });
        check(request && !error.empty(), "definite API failure retains a known original partial owner"); if (!request) continue;
        const auto status = request->cleanup();
        check(status.complete() && f.power->complete_retirement(status, &error), "definite Create/Set failure releases only the actually acquired power state");
    }
    ControlCleanupJournalOptions options; options.max_records = 96;
    Fixture f(options); if (!f.journal || !f.allocate()) return;
    unsigned calls = 0; std::string error;
    auto request = create_observed_session_power_request(true, &error, f.observer(), [&](const auto& i) { ++calls; return success(i); });
    if (!request) return;
    check(f.journal->prepare(f.context.session_id, 3, ControlCleanupResourceKind::FileSource, {1}, &error), "quota filler resource admits synthetic ordinary history");
    uint64_t sequence = 1;
    while (f.journal->effect_intent(f.context.session_id, 3, sequence, {1}, &error)) {
        if (!f.journal->effect_result(f.context.session_id, 3, sequence, {2}, &error)) { check(false, "filler result remains reserved"); return; }
        ++sequence;
    }
    check(sequence > 1 && f.resource().cleanup_records_remaining == 64, "ordinary journal quota cannot consume the original power object's release reservation");
    const auto status = request->cleanup();
    check(status.complete() && calls == 6 && f.power->complete_retirement(status, &error),
        "power clear/close and individual terminal proof still succeed after ordinary quota exhaustion");
}
}
int main() {
    std::cout << std::unitbuf;
    test_exact_boundaries_and_identity(); test_result_save_failures(); test_intent_and_preparation_veto();
    test_result_acknowledgment_loss(); test_prepare_acknowledgment_loss();
    test_unknown_and_conflicting_outcomes(); test_api_failure_and_quota();
    return failures ? 1 : 0;
}
