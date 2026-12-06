#define NOMINMAX
#include "chast/control_cleanup_block_input.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "../src/host/block_input_owner.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
using namespace chast;
int failures = 0;
void check(bool value, const char* message) { std::cout << (value ? "PASS " : "FAIL ") << message << '\n'; if (!value) ++failures; }
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupBlockInputJournal> block;
    std::shared_ptr<BlockInputOwner> original;
    Fixture(ControlCleanupJournalOptions options = {}) {
        wchar_t temp[32768]{}; const auto size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!size || size >= std::size(temp)) return;
        base = std::filesystem::path(temp) / ("cleanup-block-" + random_token(16)); root = base / "journal";
        std::error_code ec; std::filesystem::create_directories(base, ec); std::string error;
        context.store.host_id = "block-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(root.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (!journal || !journal->begin(context, &error) || !journal->prepare(context.session_id, 18,
                ControlCleanupResourceKind::BlockInput, {'C', 'S', 'P', '1', 2}, &error) ||
            !journal->effect_intent(context.session_id, 18, 1, {'C', 'S', 'I', '1', 2}, &error)) return;
        block = ControlCleanupBlockInputJournal::allocate(journal, context, 64, &error);
    }
    ~Fixture() { original.reset(); block.reset(); journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
    BlockInputObserver observer() {
        auto value = block->observer(); value.retain_original = [this](std::shared_ptr<BlockInputOwner> owner) {
            if (original || !block->bind_original()) return false; original = std::move(owner); return true;
        }; return value;
    }
    ControlCleanupResource resource() const {
        const auto states = journal->sessions(); if (states.empty()) return {};
        const auto found = std::find_if(states[0].resources.begin(), states[0].resources.end(), [](const auto& r) { return r.id == 64; });
        return found == states[0].resources.end() ? ControlCleanupResource{} : *found;
    }
    bool prepared(const BlockInputIntent& intent) const {
        std::vector<uint8_t> bytes; std::string error; const auto r = resource();
        return original && encode_control_cleanup_block_input_intent(intent, bytes, &error) && r.effect_pending &&
            r.effect_sequence == intent.sequence && r.effect_intent == bytes && intent.thread.thread_id == GetCurrentThreadId();
    }
};
template<class Read> bool wait(Read read, std::chrono::seconds timeout = std::chrono::seconds(5)) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    do { if (read()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(10)); } while (std::chrono::steady_clock::now() < end);
    return read();
}
BlockInputApiReturn success() { return {2, 0, {}}; }
void boundaries_and_identity() {
    Fixture f; if (!f.block) { check(false, "block fixture prepares"); return; }
    std::string error; std::atomic<unsigned> calls{0}; bool exact = true; BlockInputThreadContext first;
    auto owner = BlockInputOwner::create_observed(f.observer(), &error, [&](const auto& intent) {
        exact &= f.prepared(intent); if (!calls++) first = intent.thread; else exact &= first == intent.thread; return success();
    });
    check(owner && error.empty() && owner == f.original, "original object is retained before its real owning thread starts"); if (!owner) return;
    check(owner->change(true, &error) && owner->change(false, &error) && owner->change(true, &error) && calls == 3 && exact,
        "normal block/release toggles have distinct durable API records on the exact same original thread");
    check(first.thread_id != GetCurrentThreadId() && first.thread_created && !first.window_station.empty() && !first.desktop.empty(),
        "preparation records actual thread creation and window-station/desktop identity");
    BlockInputCleanupStatus status;
    check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && calls == 4 && exact,
        "retirement releases on the original thread and joins it before reporting completion");
    auto wrong = status; wrong.object_id[0] = wrong.object_id[0] == 'a' ? 'b' : 'a';
    check(!f.block->complete_retirement(wrong, &error), "different object cannot substitute its successful proof");
    wrong = status; ++wrong.thread.thread_created;
    check(!f.block->complete_retirement(wrong, &error), "reused thread ID with a different creation identity cannot settle the object");
    check(f.block->complete_retirement(status, &error), "exact original release and joined thread verify the independent object");
    std::vector<uint8_t> bytes; encode_control_cleanup_block_input_result({4, 2, 0, true}, bytes, &error);
    check(f.resource().effect_result == bytes, "original nonzero BOOL bits are preserved without normalization");
    owner.reset(); f.original.reset(); f.block.reset(); f.journal.reset();
    auto reopened = ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error);
    check(reopened && reopened->sessions()[0].context == f.context && reopened->sessions()[0].resources.size() == 2 &&
        reopened->sessions()[0].resources[1].disposition == ControlCleanupDisposition::Verified,
        "reopened immutable history preserves original process/thread identity without adopting a thread ID");
}
void result_failures() {
    for (const bool fail_block : {true, false}) for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        std::atomic<bool> fault{false}, fired{false}; std::atomic<unsigned> downs{0}, ups{0}; bool exact = true;
        ControlCleanupJournalOptions options; options.write_checkpoint = [&](auto at) {
            if (!fault) return true; if (!fired && at == point) { fired = true; return false; }
            return !(fired && at == ControlCleanupWritePoint::Written);
        };
        Fixture f(options); if (!f.block) { check(false, "block result-fault fixture prepares"); continue; }
        std::string error;
        auto owner = BlockInputOwner::create_observed(f.observer(), &error, [&](const auto& intent) {
            exact &= f.prepared(intent); if (intent.block) ++downs; else ++ups;
            if (intent.block == fail_block) fault = true; return success();
        });
        if (!owner) { check(false, "block result-fault owner starts"); continue; }
        const bool accepted = owner->change(true, &error);
        if (!fail_block) check(accepted, "block precedes synthetic release-result failure");
        if (!fail_block) owner->durable_cleanup();
        check(wait([&] { return fired.load(); }) && downs == 1 && ups == (fail_block ? 0u : 1u), "original API returns once before its injected result-write failure");
        check(!f.block->complete_retirement(owner->durable_cleanup(), &error) && !f.block->verified(),
            "missing result or terminal write cannot prove the actual object complete");
        check(!owner->change(true, &error) && downs == 1, "ordinary blocking stays closed while the original outcome is reconciled");
        fault = false; BlockInputCleanupStatus status;
        check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && downs == 1 && ups == 1 && exact &&
            f.block->complete_retirement(status, &error), "cached original return recovers and exactly one original-thread release settles the object");
    }
}
void preparation_and_veto() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        std::atomic<bool> fault{false}, fired{false}; std::atomic<unsigned> calls{0};
        ControlCleanupJournalOptions options; options.write_checkpoint = [&](auto at) {
            if (!fault) return true; if (!fired && at == point) { fired = true; return false; }
            return !(fired && at == ControlCleanupWritePoint::Written);
        };
        Fixture f(options); if (!f.block) return; std::string error; fault = true;
        auto owner = BlockInputOwner::create_observed(f.observer(), &error, [&](const auto&) { ++calls; return success(); });
        check(owner && fired && !owner->change(true, &error) && calls == 0 && !f.block->verified(),
            "failed original-thread preparation permits no API and never verifies before join");
        fault = false; BlockInputCleanupStatus status;
        check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && calls == 0 && f.block->complete_retirement(status, &error),
            "unsubmitted thread preparation reconciles either missing or published original record and joins");
    }
    for (const bool already_saved : {false, true}) {
        Fixture f; if (!f.block) return; std::string error; std::atomic<unsigned> calls{0};
        auto observer = f.observer(); const auto prepare = observer.prepare;
        observer.prepare = [prepare, already_saved](const auto& i) { if (already_saved && !prepare(i)) return false;
            throw std::runtime_error("preparation confirmation lost"); };
        auto owner = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto&) { ++calls; return success(); });
        check(owner && !owner->change(true, &error) && calls == 0, "prepare confirmation failure before or after persistence invokes no API");
        BlockInputCleanupStatus status;
        check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && calls == 0 &&
            f.resource().effect_not_submitted && f.block->complete_retirement(status, &error), "original veto has explicit durable NotSubmitted evidence");
    }
}
void unknown_and_desktop() {
    Fixture f; if (!f.block) return; std::string error; std::atomic<unsigned> calls{0};
    auto owner = BlockInputOwner::create_observed(f.observer(), &error, [&](const auto&) -> BlockInputApiReturn { ++calls; throw std::runtime_error("no original return"); });
    check(owner && !owner->change(true, &error) && !owner->released() && !owner->durable_cleanup().effects_known && calls == 1,
        "missing original backend return stays unknown and does not authorize a release or successful proof");
    auto forged = owner->durable_status(); forged.effects_known = forged.ordinary_closed = forged.worker_finished = forged.thread_joined = true;
    forged.active = forged.calling = false; forged.error.clear();
    check(!f.block->complete_retirement(forged, &error), "empty-looking state and invented join cannot settle an unresolved actual API");
    std::atomic<bool> changed{false}; std::atomic<unsigned> ups{0}; Fixture desktop; if (!desktop.block) return;
    auto second = BlockInputOwner::create_observed(desktop.observer(), &error, [&](const auto& i) { if (!i.block) ++ups; return success(); },
        [&](auto& t, auto* err) { const bool ok = capture_block_input_thread(t, err); if (changed) t.desktop += "-different"; return ok; });
    check(second && second->change(true, &error), "desktop fixture owns a synthetic block"); changed = true;
    check(!second->change(false, &error) && ups == 0 && !second->released(), "changed desktop cannot run the release API or bless the original block");
    changed = false; BlockInputCleanupStatus status;
    check(wait([&] { status = second->durable_cleanup(); return status.complete(); }) && ups == 1 && desktop.block->complete_retirement(status, &error),
        "only the original desktop context permits release and durable final proof");
}
void acknowledgment_and_quota() {
    for (const bool fail_block : {true, false}) for (const bool already_saved : {false, true}) {
        std::atomic<bool> fault{true}; std::atomic<unsigned> downs{0}, ups{0}; bool exact = true;
        Fixture f; if (!f.block) return; auto observer = f.observer(); const auto complete = observer.complete;
        observer.complete = [&, complete](const auto& r) {
            if (fault && r.sequence == (fail_block ? 1u : 2u)) {
                if (already_saved && !complete(r)) return false;
                throw std::runtime_error("original completion acknowledgment lost");
            }
            return complete(r);
        };
        std::string error; auto owner = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto& i) {
            exact &= f.prepared(i); if (i.block) ++downs; else ++ups; return success();
        });
        if (!owner) { check(false, "block acknowledgment owner starts"); continue; }
        check(owner->change(true, &error) == !fail_block, "ordinary block is admitted only after its original completion acknowledgment");
        if (!fail_block) owner->durable_cleanup();
        check(wait([&] { return owner->durable_status().ordinary_closed && (fail_block || ups == 1); }) && downs == 1,
            "completion acknowledgment failure retains original outcome and closes normal blocking");
        fault = false; BlockInputCleanupStatus status;
        check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && exact && downs == 1 && ups == 1 &&
            f.block->complete_retirement(status, &error), "same exact result recovers before or after durable completion without repeated block/release");
    }
    for (const bool already_saved : {false, true}) {
        Fixture f; if (!f.block) return; auto observer = f.observer(); const auto prepare = observer.prepare_owner;
        observer.prepare_owner = [prepare, already_saved](const auto& t) { if (already_saved && !prepare(t)) return false;
            throw std::runtime_error("original thread preparation acknowledgment lost"); };
        std::atomic<unsigned> calls{0}; std::string error;
        auto owner = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto&) { ++calls; return success(); });
        check(owner && !owner->change(true, &error) && calls == 0, "original thread preparation acknowledgment loss permits no API");
        if (!owner) continue; BlockInputCleanupStatus status;
        check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && calls == 0 && f.block->complete_retirement(status, &error),
            "original unused thread joins and retires whether preparation callback reached the journal or not");
    }
    {
        Fixture f; if (!f.block) return; auto observer = f.observer(); const auto retain = observer.retain_original;
        observer.retain_original = [retain](auto backend) { retain(backend); throw std::runtime_error("retention acknowledgment lost before thread creation"); return false; };
        std::atomic<unsigned> calls{0}, thread_queries{0}; std::string error;
        auto owner = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto&) { ++calls; return success(); },
            [&](auto& t, auto* err) { ++thread_queries; return capture_block_input_thread(t, err); });
        check(!owner && f.original && calls == 0 && thread_queries == 0, "lost retention acknowledgment preserves original backend without starting a thread/API");
        BlockInputCleanupStatus status;
        check(wait([&] { status = f.original->durable_cleanup(); return status.complete(); }) && calls == 0 && thread_queries == 0 &&
            f.block->complete_retirement(status, &error), "retained never-started original backend can explicitly retire without a fake thread identity");
    }
    {
        Fixture f; if (!f.block) return; auto observer = f.observer(); const auto retain = observer.retain_original;
        observer.retain_original = [retain](auto backend) { const bool accepted = retain(backend);
            if (accepted) backend->durable_cleanup(); return accepted; };
        std::atomic<unsigned> calls{0}, thread_queries{0}; std::string error;
        auto owner = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto&) { ++calls; return success(); },
            [&](auto& t, auto* err) { ++thread_queries; return capture_block_input_thread(t, err); });
        check(owner && !owner->change(true, &error) && calls == 0 && thread_queries == 0,
            "retirement after retention prevents a later thread start rather than reviving an already-joined owner");
        check(owner && f.block->complete_retirement(owner->durable_cleanup(), &error) && calls == 0 && thread_queries == 0,
            "retirement-before-thread-start has an explicit unused proof and never creates a fake thread identity");
    }
    ControlCleanupJournalOptions options; options.max_records = 96;
    Fixture f(options); if (!f.block) return; std::atomic<unsigned> downs{0}, ups{0}; std::string error;
    auto owner = BlockInputOwner::create_observed(f.observer(), &error, [&](const auto& i) { if (i.block) ++downs; else ++ups; return success(); });
    if (!owner || !owner->change(true, &error)) { check(false, "quota fixture holds synthetic block"); return; }
    if (!f.journal->prepare(f.context.session_id, 3, ControlCleanupResourceKind::FileSource, {1}, &error)) { check(false, "quota filler prepares"); return; }
    uint64_t sequence = 1;
    while (f.journal->effect_intent(f.context.session_id, 3, sequence, {1}, &error)) {
        if (!f.journal->effect_result(f.context.session_id, 3, sequence, {2}, &error)) { check(false, "filler result remains reserved"); return; } ++sequence;
    }
    check(sequence > 1 && f.resource().cleanup_records_remaining == 64, "ordinary history cannot consume original block's independent cleanup credits");
    check(!owner->change(false, &error), "normal quota exhaustion closes ordinary release before the actual API");
    BlockInputCleanupStatus status;
    check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && downs == 1 && ups == 1 && f.block->complete_retirement(status, &error),
        "reserved NotSubmitted/release/result/final-proof capacity still permits original-thread cleanup after ordinary quota exhaustion");
}
void retirement_during_prepared_block() {
    Fixture f; if (!f.block) return; auto observer = f.observer(); const auto prepare = observer.prepare;
    std::promise<void> prepared, resume; auto prepared_future = prepared.get_future(); auto resume_future = resume.get_future().share();
    observer.prepare = [&, prepare](const auto& intent) {
        const bool allowed = prepare(intent);
        if (allowed && intent.block) { prepared.set_value(); resume_future.wait(); }
        return allowed;
    };
    std::atomic<unsigned> calls{0}; std::string error;
    auto owner = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto&) { ++calls; return success(); });
    if (!owner) { check(false, "prepared-block retirement owner starts"); return; }
    auto block_reply = std::async(std::launch::async, [owner] { std::string failure; return owner->change(true, &failure); });
    const bool paused = prepared_future.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (paused) owner->durable_cleanup(); resume.set_value();
    check(paused && !block_reply.get() && calls == 0, "retirement closes ordinary gate after durable prepare and before the actual block API");
    BlockInputCleanupStatus status;
    check(wait([&] { status = owner->durable_cleanup(); return status.complete(); }) && f.resource().effect_not_submitted &&
        f.block->complete_retirement(status, &error), "prepared but unsubmitted block retires explicitly and joins its original thread");
}
}
int main() {
    std::cout << std::unitbuf;
    boundaries_and_identity(); result_failures(); preparation_and_veto(); unknown_and_desktop(); acknowledgment_and_quota();
    retirement_during_prepared_block();
    return failures ? 1 : 0;
}
