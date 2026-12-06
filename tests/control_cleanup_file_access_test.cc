#define NOMINMAX
#include <windows.h>
#include "chast/control_cleanup_admission.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <set>
#include <thread>
#include <openssl/sha.h>

namespace {
using namespace chast;
using Api = FileAccessApi;
using Kind = ControlCleanupResourceKind;
int failures = 0;
void check(bool v, const char* text) { std::printf("%s %s\n", v ? "PASS" : "FAIL", text); if (!v) ++failures; }
bool wait(const std::function<bool()>& read) { const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    while (!read() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5)); return read(); }
bool tag(const std::vector<uint8_t>& b, const char* value) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, value); }
std::shared_ptr<void> process_token() { HANDLE h = nullptr; if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &h)) return {};
    return {h, [](void* value) { CloseHandle(value); }}; }
struct Fixture {
    std::filesystem::path base;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupFileAccessJournal> record;
    std::shared_ptr<IObservedFileAccess> original;
    FileAccessPreparation preparation;
    std::vector<FileAccessIntent> calls;
    std::vector<FileAccessResult> results;
    std::atomic<bool> exact{true};
    std::mutex mutex;
    Fixture(ControlCleanupJournalOptions options = {}, bool with_scope = true) {
        base = chast_test::scratch_directory("source-access-" + generate_control_cleanup_id()); if (base.empty()) return;
        context.store.host_id = "source-access-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17; std::string error;
        const auto store = base / "journal";
        if (!capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options)); if (!journal) return;
        if (!with_scope) return;
        const auto scope = 16 + static_cast<uint8_t>(Kind::FileSource);
        if (!journal->begin(context, &error) || !journal->prepare(context.session_id, scope, Kind::FileSource, {'C','S','P','1',static_cast<uint8_t>(Kind::FileSource)}, &error) ||
            !journal->effect_intent(context.session_id, scope, 1, {'C','S','I','1',static_cast<uint8_t>(Kind::FileSource)}, &error)) return;
        record = ControlCleanupFileAccessJournal::allocate(journal, context, 64, &error);
    }
    std::shared_ptr<IObservedFileAccess> create(std::shared_ptr<void> source = {}, FileAccessApiProvider provider = {}, const std::function<void(FileAccessObserver&)>& adjust = {}) {
        if (!record) return {}; auto o = record->observer();
        const auto prepare = o.prepare_owner; const auto complete = o.complete;
        o.prepare_owner = [this, prepare](const auto& p) { preparation = p; return prepare(p); };
        o.retain_original = [this](auto backend) { if (!record->bind_original()) return false; original = backend; return true; };
        o.complete = [this, complete](const auto& r) { { std::lock_guard lock(mutex); results.push_back(r); } return complete(r); };
        if (adjust) adjust(o); std::string error;
        auto backend = create_observed_file_access(std::move(source), std::move(o), &error, [this, provider](const auto& i) -> std::optional<FileAccessResult> {
            std::vector<uint8_t> encoded; bool found = false;
            if (encode_file_access_intent(i, encoded, nullptr)) for (const auto& s : journal->sessions()) for (const auto& r : s.resources)
                if (r.id == record->resource_id() && r.effect_pending && r.effect_sequence == i.sequence && r.effect_intent == encoded) found = true;
            if (!found) exact = false; { std::lock_guard lock(mutex); calls.push_back(i); }
            return provider ? provider(i) : std::optional<FileAccessResult>{};
        }); if (!backend || !backend->ready()) std::printf("     access create: %s\n", error.c_str()); return backend;
    }
    unsigned count(Api api) { std::lock_guard lock(mutex); return static_cast<unsigned>(std::count_if(calls.begin(), calls.end(), [api](const auto& i) { return i.api == api; })); }
    bool finish() { if (!record || !original) return false; original->close_admission(); std::string error;
        return wait([&] { return record->begin_retirement(&error) && record->complete_retirement(original->cleanup(), &error); }); }
    ~Fixture() { if (original) finish(); original.reset(); record.reset(); journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
};
void actual(bool supplied) {
    Fixture f; auto source = supplied ? process_token() : std::shared_ptr<void>{}; auto original = f.create(source);
    if (!original || !original->ready()) { check(false, "original token acquisition is ready"); return; }
    const auto acquired = original->status(); TOKEN_STATISTICS stats{}; DWORD returned = 0;
    const bool source_alive = !supplied || GetTokenInformation(source.get(), TokenStatistics, &stats, sizeof(stats), &returned) != FALSE;
    const uint64_t token_id = (static_cast<uint64_t>(static_cast<uint32_t>(stats.TokenId.HighPart)) << 32) | stats.TokenId.LowPart;
    check(acquired.initialized && valid_file_access_identity(acquired.identity) && acquired.identity.sid == f.context.store.owner_sid &&
        acquired.identity.session == f.context.os_session_id && f.exact && source_alive &&
        (supplied ? acquired.handle != reinterpret_cast<uintptr_t>(source.get()) && acquired.identity.token == token_id && source.use_count() == 2 : f.count(Api::OpenProcess) == 1),
        supplied ? "SAME_ACCESS duplicates the original retained token object and preserves its actual TokenId/SID/session without additional rights" :
            "the default original process token opens read-only and persists its actual TokenId/SID/session under the original source context");
    check(f.finish() && original->status().complete() && f.record->verified() && f.count(Api::Close) == 1 &&
        f.count(Api::Statistics) == 1 && f.count(Api::User) == 1 && f.count(Api::Session) == 1 && (!supplied || source.use_count() == 1),
        "original token Close and original source-reference release retire independently of caller-held references and never replay identity queries");
    bool persisted = false; const auto sessions = f.journal->sessions();
    for (const auto& r : sessions[0].resources) if (r.id == f.record->resource_id()) persisted = tag(r.prepared, "CAO1") && tag(r.retirement_evidence, "CAT1");
    check(persisted, "CAO1/CAT1 retain the original acquisition, exact token identity and separate native/reference cleanup evidence");
}
void known_failure(Api at) {
    Fixture f; auto source = process_token(); auto once = std::make_shared<std::atomic<bool>>(true);
    auto original = f.create(source, [at, once](const auto& i) -> std::optional<FileAccessResult> {
        if (i.api != at || !once->exchange(false)) return {};
        FileAccessResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.api == Api::Duplicate ? 0 : i.handle; r.executed = 1; r.errors[0] = ERROR_ACCESS_DENIED; return r;
    });
    check(original && (at == Api::Close ? original->ready() : !original->ready()) && !f.record->verified(),
        "a known failed original acquisition/query/Close return is retained instead of inventing token authority or successful cleanup");
    check(f.finish() && original->status().complete() && source.use_count() == 1 && f.count(Api::Duplicate) == 1 &&
        f.count(Api::Close) == (at == Api::Duplicate ? 0u : at == Api::Close ? 2u : 1u),
        "known failed Close may make a new cleanup attempt; failed token initialization still closes exactly its actual acquired handle and releases the original reference");
}
enum class Fault { Preparation, AcquisitionIntent, AcquisitionResult, StatisticsIntent, StatisticsResult, UserIntent, UserResult, SessionIntent, SessionResult, CloseIntent, CloseResult, ReleaseIntent, ReleaseResult };
void acknowledgement_loss(ControlCleanupWritePoint point, Fault fault) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    auto armed = std::make_shared<std::atomic<bool>>(true);
    std::printf("     access fault %u at %u\n", static_cast<unsigned>(fault), static_cast<unsigned>(point));
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (!enabled->load()) return true; if (at == point) reached->store(true); return !reached->load();
    };
    Fixture f(options); auto source = process_token();
    const auto result_api = fault == Fault::AcquisitionResult ? Api::Duplicate : fault == Fault::StatisticsResult ? Api::Statistics :
        fault == Fault::UserResult ? Api::User : fault == Fault::SessionResult ? Api::Session : Api::Close;
    auto original = f.create(source, [enabled, result_api, fault](const auto& i) -> std::optional<FileAccessResult> {
        if ((fault == Fault::AcquisitionResult || fault == Fault::StatisticsResult || fault == Fault::UserResult || fault == Fault::SessionResult || fault == Fault::CloseResult) && i.api == result_api) enabled->store(true);
        return {};
    }, [enabled, armed, fault](auto& o) {
        const auto prepare = o.prepare_owner; const auto complete = o.complete;
        o.prepare_owner = [enabled, fault, prepare](const auto& p) { if (fault == Fault::Preparation) enabled->store(true);
            const bool saved = prepare(p); if (saved && fault == Fault::AcquisitionIntent) enabled->store(true); return saved; };
        o.complete = [enabled, armed, fault, complete](const auto& r) {
            if (fault == Fault::ReleaseResult && r.api == Api::ReleaseSource && armed->exchange(false)) enabled->store(true);
            const bool saved = complete(r);
            if (saved && ((fault == Fault::StatisticsIntent && r.api == Api::Duplicate) || (fault == Fault::UserIntent && r.api == Api::Statistics) ||
                (fault == Fault::SessionIntent && r.api == Api::User) || (fault == Fault::ReleaseIntent && r.api == Api::Close))) enabled->store(true);
            return saved;
        };
    });
    if (!original) { check(false, "original access acknowledgement fixture retains its owner"); return; }
    const bool cleanup_fault = fault == Fault::CloseIntent || fault == Fault::CloseResult || fault == Fault::ReleaseIntent || fault == Fault::ReleaseResult;
    if (cleanup_fault) { std::string error; original->close_admission(); f.record->begin_retirement(&error);
        if (fault == Fault::CloseIntent) enabled->store(true); original->cleanup(); }
    const auto copies = f.count(Api::Duplicate), statistics = f.count(Api::Statistics), users = f.count(Api::User), sessions = f.count(Api::Session), closes = f.count(Api::Close);
    check(reached->load() && !original->ready() && !f.record->verified() && !original->status().complete(),
        "lost access preparation, API intent/result or reference-release acknowledgement closes ordinary admission and preserves the original obligation");
    enabled->store(false);
    check(f.finish() && original->status().complete() && source.use_count() == 1 &&
        f.count(Api::Duplicate) == copies && f.count(Api::Statistics) == statistics && f.count(Api::User) == users && f.count(Api::Session) == sessions &&
        f.count(Api::Close) == ((fault == Fault::Preparation || fault == Fault::AcquisitionIntent) ? 0u : 1u) && closes <= f.count(Api::Close),
        "repair reconciles the cached original observations without replaying acquisition, token queries, an unknown Close or source-reference release");
}
void close_reuse(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (!enabled->load()) return true; if (at == point) reached->store(true); return !reached->load();
    };
    Fixture f(options); std::vector<HANDLE> events; uint64_t reused = 0;
    auto original = f.create(process_token(), [enabled, &events, &reused](const auto& i) -> std::optional<FileAccessResult> {
        if (i.api != Api::Close) return {};
        FileAccessResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1;
        r.values[0] = CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle))); r.errors[0] = r.values[0] ? 0 : GetLastError();
        if (r.values[0]) for (unsigned n = 0; n != 64; ++n) { auto h = CreateEventW(nullptr, TRUE, FALSE, nullptr); if (!h) break; events.push_back(h);
            if (reinterpret_cast<uintptr_t>(h) == i.handle) { reused = i.handle; break; } }
        enabled->store(true); return r;
    });
    if (!original || !original->ready()) { check(false, "reused original token handle fixture creates"); return; }
    std::string error; original->close_admission(); f.record->begin_retirement(&error); original->cleanup();
    check(reached->load() && reused && original->status().token_closed && f.count(Api::Close) == 1 && !f.record->verified(),
        "actual Close succeeds and its numeric token handle is reused while the original durable result remains unconfirmed");
    enabled->store(false); const bool completed = f.finish(); bool alive = reused != 0;
    for (auto h : events) alive &= SetEvent(h) != FALSE;
    check(completed && alive && f.count(Api::Close) == 1, "reconciling the original successful Close cannot close an unrelated newly reused event handle");
    for (auto h : events) CloseHandle(h);
}
void admission_independence() {
    Fixture f({}, false); if (!f.journal) { check(false, "access admission fixture opens its isolated journal"); return; }
    auto alice = f.context; alice.session_id = generate_control_cleanup_id(); alice.connection_id = 11;
    auto bob = alice; bob.session_id = generate_control_cleanup_id(); bob.connection_id = 12; bob.subject = "bob";
    ControlCleanupCoordinator coordinator(f.journal);
    auto first = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator.prepare(alice, false).owner);
    auto second = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator.prepare(bob, false).owner);
    if (!first || !second || !first->begin_application().ok() || !second->begin_application().ok()) { check(false, "two source admissions prepare"); return; }
    for (auto admission : {first, second}) for (unsigned n = 2; n <= 13; ++n) {
        const auto kind = static_cast<Kind>(n); if (kind == Kind::Transport) continue;
        admission->attach_resource_proof(kind, [kind] { return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 9}}; });
    }
    FileAccessObserver a, b; std::shared_ptr<ControlCleanupFileAccessJournal> ar, br; std::string error;
    if (!first->prepare_file_access(a, ar, &error) || !second->prepare_file_access(b, br, &error)) { check(false, "two original access plans allocate"); return; }
    auto entered = std::make_shared<std::atomic<bool>>(false), release = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<IObservedFileAccess> av;
    std::thread held([&] { std::string failure; av = create_observed_file_access({}, a, &failure, [entered, release](const auto& i) -> std::optional<FileAccessResult> {
        if (i.api == Api::Session) { entered->store(true); while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
    }); });
    const bool started = wait([&] { return entered->load(); }); auto bv = create_observed_file_access({}, b, &error); second->accept_file_access(br, bv, &error);
    InputCleanupStatus input; input.thread_joined = true; QuicTransportCleanupStatus transport;
    transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
    first->observe_cleanup(input, transport); second->observe_cleanup(input, transport);
    check(started && wait([&] { return br->verified() && second->verified(); }) && !ar->verified() && !first->verified(),
        "an in-flight original token query does not block another subject's cleanup and aggregate source proof cannot replace its unknown access outcome");
    release->store(true); held.join(); first->accept_file_access(ar, av, &error);
    check(av && !av->ready() && wait([&] { return ar->verified() && first->verified(); }) && ar->object_id() != br->object_id(),
        "a late original token return after retirement cannot grant access and only its own native/reference proof retires the pending source");
    bool aggregate = false; for (const auto& s : f.journal->sessions()) if (s.context == alice || s.context == bob)
        for (const auto& r : s.resources) aggregate |= tag(r.retirement_evidence, "CST1");
    check(aggregate, "CST1 source aggregate links its original access resource ID/nonce rather than accepting an empty memory list as closure");
}
void source_and_access() {
    Fixture f({}, false); if (!f.journal) { check(false, "mixed source/token fixture opens"); return; }
    auto context = f.context; context.session_id = generate_control_cleanup_id(); ControlCleanupCoordinator coordinator(f.journal);
    auto admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator.prepare(context, false).owner);
    if (!admission || !admission->begin_application().ok()) { check(false, "mixed source/token admission starts"); return; }
    for (unsigned n = 2; n <= 13; ++n) { const auto kind = static_cast<Kind>(n); if (kind == Kind::Transport) continue;
        admission->attach_resource_proof(kind, [kind] { return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 11}}; }); }
    FileAccessObserver access; FileObjectObserver file; std::shared_ptr<ControlCleanupFileAccessJournal> access_record;
    std::shared_ptr<ControlCleanupFileJournal> file_record; std::string error;
    if (!admission->prepare_file_access(access, access_record, &error) || !admission->prepare_file_object(Kind::FileSource, FileObjectMode::Source, file, file_record, &error)) {
        check(false, "mixed source/token original resources allocate"); return;
    }
    const auto resources = f.base / "resources"; std::filesystem::create_directory(resources);
    { std::ofstream source(resources / "source.bin", std::ios::binary); source << "original source"; }
    auto token = create_observed_file_access({}, access, &error); admission->accept_file_access(access_record, token, &error);
    auto entered = std::make_shared<std::atomic<bool>>(false), release = std::make_shared<std::atomic<bool>>(false);
    auto source = create_observed_file_object(resources, FileObjectMode::Source, L"source.bin", file, &error,
        [entered, release](const auto& i) -> std::optional<FileObjectResult> {
            if (i.api == FileObjectApi::Read) { entered->store(true); while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
        }); admission->accept_file_object(file_record, source, &error);
    if (!token || !token->ready() || !source || !source->ready()) { check(false, "mixed source/token actual resources initialize"); return; }
    std::array<uint8_t, 64> bytes{}; size_t count = 0; std::thread read([&] { std::string failure; source->read(bytes, count, &failure); });
    const bool started = wait([&] { return entered->load(); }); InputCleanupStatus input; input.thread_joined = true;
    QuicTransportCleanupStatus transport; transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
    admission->observe_cleanup(input, transport);
    check(started && wait([&] { return access_record->verified(); }) && !file_record->verified() && !admission->verified() && std::filesystem::exists(resources / "source.bin"),
        "completed token cleanup cannot settle CST1 while its independently owned source Read and file closure remain in flight");
    release->store(true); read.join();
    check(count == 15 && wait([&] { return file_record->verified() && admission->verified(); }) && access_record->resource_id() != file_record->resource_id() &&
        token->status().complete() && source->status().complete() && std::filesystem::exists(resources / "source.bin"),
        "CST1 waits for both exact original resources, preserves read-only source contents and closes their independent native obligations");
}
struct BorrowCall {
    std::shared_ptr<std::atomic<bool>> exited = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    FileAccessBorrowObserver observer;
    BorrowCall(Fixture& f, uint64_t id, size_t evidence_size = 2) {
        std::string error; const auto original = exited;
        barrier = ControlCleanupBarrierJournal::allocate(f.journal, f.context, id, Kind::FileSource, id,
            [original, evidence_size] { return CleanupBarrierProof{true, original->load(), std::vector<uint8_t>(evidence_size, 37)}; }, &error);
        if (!barrier || !barrier->prepare(&error) ||
            !barrier->register_original({f.record->resource_id(), f.record->object_id(), CleanupBarrierMemberKind::Access}, &error) ||
            !f.record->register_call(barrier, &error)) { std::printf("     borrow call: %s\n", error.c_str()); barrier.reset(); return; }
        observer.call = barrier->reference(); observer.exit_evidence = [scope = barrier] { return scope->evidence(); };
    }
    bool finish() { if (!barrier) return false; exited->store(true); barrier->seal(); std::string error; return barrier->poll(&error); }
};
void original_borrows() {
    Fixture f; auto source = process_token(); auto original = f.create(source); if (!original || !original->ready()) { check(false, "borrow token initializes"); return; }
    BorrowCall a(f, 100), b(f, 101); std::string error;
    auto first = original->borrow_call(a.observer, &error), second = original->borrow_call(b.observer, &error);
    check(first && second && first->ready() && second->ready() && original->status().borrows == 2 && f.count(Api::Revalidate) == 2 &&
        first->binding().identity == original->status().identity && first->binding().object != second->binding().object && f.exact,
        "each original call durably revalidates its token and obtains a distinct borrow bound to that exact call barrier");
    if (!first || !second) return;
    check(!first->finish(&error) && !second->finish(&error), "logical return cannot replace either original call's durable exit");
    original->close_admission(); f.record->begin_retirement(&error); original->cleanup();
    check(!original->status().token_closed && original->status().borrows == 2 && f.count(Api::Close) == 0 && !first->ready() && !second->ready(),
        "retirement closes token-use admission immediately but retains the actual token while original calls remain outstanding");
    check(a.finish() && first->finish(&error) && first->released() && !second->released() && original->status().borrows == 1 && f.count(Api::Close) == 0,
        "one original barrier settles only its own borrow and cannot release another call's token obligation");
    check(b.finish() && f.finish() && second->released() && f.count(Api::Close) == 1 && source.use_count() == 1,
        "the last acknowledged original call exit permits exactly one token Close and original shared-reference release");
    bool proof = false; const auto sessions = f.journal->sessions();
    for (const auto& r : sessions[0].resources) if (r.id == f.record->resource_id()) {
        proof = tag(r.retirement_evidence, "CAT2");
        for (const auto& lease : {first, second}) {
            std::vector<uint8_t> encoded; std::array<uint8_t, 32> digest{};
            proof &= encode_file_access_borrow(lease->binding(), encoded, nullptr); SHA256(encoded.data(), encoded.size(), digest.data());
            proof &= std::search(r.retirement_evidence.begin(), r.retirement_evidence.end(), digest.begin(), digest.end()) != r.retirement_evidence.end();
        }
    }
    check(proof, "CAT2 binds each original borrow/call nonce and its exact durable exit proof to the token terminal evidence");
}
void ordinary_borrow_return() {
    Fixture f; auto original = f.create(); if (!original || !original->ready()) { check(false, "ordinary token borrow initializes"); return; }
    BorrowCall a(f, 100); std::string error; auto lease = original->borrow_call(a.observer, &error);
    check(lease && lease->ready() && a.finish() && lease->finish(&error) && lease->released() && original->ready() && f.count(Api::Close) == 0,
        "a successful ordinary call return preserves the original token for a distinct later call without retiring the owner");
    BorrowCall b(f, 101); auto next = original->borrow_call(b.observer, &error);
    check(next && next->ready() && f.count(Api::Revalidate) == 2 && !original->borrow_call(b.observer, &error),
        "a later call rechecks the same original token and cannot reuse an already bound call barrier");
    b.finish(); check(f.finish(), "ordinary sequential borrow obligations cleanly retire");
}
void maximum_borrow_exit() {
    Fixture f; auto original = f.create(); if (!original || !original->ready()) { check(false, "maximum exit token initializes"); return; }
    BorrowCall call(f, 100, 8192); std::string error; auto lease = original->borrow_call(call.observer, &error);
    check(lease && lease->ready() && call.finish() && call.barrier->evidence().size() > 8192 && lease->finish(&error) && f.finish(),
        "a maximum original call observation retains its barrier envelope and can return without an artificial truncated-proof limit");
}
void changed_borrow_identity(bool failure, bool token = false) {
    Fixture f; auto original = f.create({}, [failure, token](const auto& i) -> std::optional<FileAccessResult> {
        if (i.api != Api::Revalidate) return {}; FileAccessResult r; r.sequence = i.sequence; r.handle = i.handle; r.api = i.api; r.executed = 1; r.borrow = i.borrow;
        if (failure) r.errors[0] = ERROR_ACCESS_DENIED;
        else { r.values[0] = 1; r.returned = sizeof(TOKEN_STATISTICS); r.identity = i.borrow->identity; if (token) ++r.identity.token; else ++r.identity.modified; }
        return r;
    });
    if (!original || !original->ready()) { check(false, "identity revalidation fixture initializes"); return; }
    BorrowCall call(f, 100); std::string error; auto lease = original->borrow_call(call.observer, &error);
    check(lease && !lease->ready() && !original->ready() && original->status().borrows == 0 && !error.empty(),
        failure ? "a failed original revalidation cannot grant a call borrow" : token ? "a changed original TokenId cannot grant a call borrow or replace the acquisition identity" :
            "a changed original ModifiedId cannot grant a call borrow or replace the acquisition identity");
    call.finish(); check(f.finish() && f.count(Api::Revalidate) == 1 && f.count(Api::Close) == 1,
        "failed identity revalidation retires finitely without repeating the query or inventing a successful borrow");
}
void borrow_acknowledgement_loss(ControlCleanupWritePoint point, Api api, bool result) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false), armed = std::make_shared<std::atomic<bool>>(true);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) reached->store(true); return !reached->load();
    };
    Fixture f(options); auto original = f.create({}, {}, [enabled, armed, api, result](auto& o) {
        const auto prepare = o.prepare;
        const auto complete = o.complete;
        o.prepare = [enabled, armed, api, result, prepare](const auto& i) {
            if (!result && i.api == api && armed->exchange(false)) enabled->store(true); return prepare(i);
        };
        o.complete = [enabled, armed, api, result, complete](const auto& r) {
            if (result && r.api == api && armed->exchange(false)) enabled->store(true); return complete(r);
        };
    });
    if (!original || !original->ready()) { check(false, "borrow fault fixture initializes"); return; }
    BorrowCall call(f, 100); std::string error; auto lease = original->borrow_call(call.observer, &error);
    if (api == Api::ReturnBorrow) { call.finish(); if (lease) lease->finish(&error); }
    check(lease && reached->load() && !lease->ready() && !f.record->verified(), "uncertain revalidation/borrow/return publication never grants fresh token-use authority");
    const auto queries = f.count(Api::Revalidate); enabled->store(false); reached->store(false); call.finish();
    const bool finished = f.finish(); std::set<uint64_t> borrowed, returned;
    { std::lock_guard lock(f.mutex); for (const auto& r : f.results) {
        if (r.api == Api::Borrow && r.values[0]) borrowed.insert(r.sequence);
        if (r.api == Api::ReturnBorrow && r.values[0]) returned.insert(r.sequence);
    } }
    check(finished && lease && lease->released() && f.count(Api::Revalidate) == queries && f.count(Api::Close) == 1 && borrowed.size() <= 1 && returned.size() == borrowed.size(),
        "original cached borrow observations reconcile without replaying a token query, a successful return or Close");
}
void held_revalidation() {
    Fixture f; auto entered = std::make_shared<std::atomic<bool>>(false), release = std::make_shared<std::atomic<bool>>(false);
    auto hold = std::make_shared<std::atomic<bool>>(false);
    auto original = f.create({}, [entered, release, hold](const auto& i) -> std::optional<FileAccessResult> {
        if (i.api == Api::Revalidate && hold->load()) { entered->store(true); while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
    });
    if (!original || !original->ready()) { check(false, "held revalidation token initializes"); return; }
    BorrowCall prior(f, 99); std::string error; auto active = original->borrow_call(prior.observer, &error);
    if (!active || !active->ready()) { check(false, "original prior borrow initializes before the held query"); return; }
    BorrowCall call(f, 100); std::shared_ptr<IOriginalFileAccessBorrow> lease;
    hold->store(true);
    std::thread query([&] { std::string error; lease = original->borrow_call(call.observer, &error); }); const bool started = wait([&] { return entered->load(); });
    const auto start = std::chrono::steady_clock::now(); original->close_admission(); const auto status = original->cleanup();
    check(started && status.calling && !active->ready() && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(200) && f.count(Api::Close) == 0,
        "an in-flight original token revalidation leaves prior borrow readiness and cleanup polling nonblocking and cannot close its handle");
    release->store(true); query.join(); call.finish(); prior.finish();
    check(lease && !lease->ready() && f.finish() && original->status().complete(),
        "late revalidation after retirement cannot start a logical borrow and reconciles its exact original query before closure");
}
void admission_borrow() {
    Fixture f({}, false); if (!f.journal) { check(false, "borrow admission fixture opens"); return; }
    auto context = f.context; context.session_id = generate_control_cleanup_id(); ControlCleanupCoordinator coordinator(f.journal);
    auto admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator.prepare(context, false).owner);
    if (!admission || !admission->begin_application().ok()) { check(false, "borrow admission starts"); return; }
    for (unsigned n = 2; n <= 13; ++n) { const auto kind = static_cast<Kind>(n); if (kind != Kind::Transport)
        admission->attach_resource_proof(kind, [kind] { return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 41}}; }); }
    FileAccessObserver o; std::shared_ptr<ControlCleanupFileAccessJournal> record; std::string error;
    if (!admission->prepare_file_access(o, record, &error)) { check(false, "borrow admission allocates token"); return; }
    auto token = create_observed_file_access({}, o, &error); admission->accept_file_access(record, token, &error);
    auto exited = std::make_shared<std::atomic<bool>>(false); std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    admission->prepare_cleanup_barrier(Kind::FileSource, 99, [exited] { return CleanupBarrierProof{true, exited->load(), {99, 42}}; }, barrier, &error);
    auto lease = admission->borrow_file_access(record, token, barrier, &error);
    check(lease && lease->ready(), "actual admission binds the original token borrow to its own independently registered source call barrier");
    if (!lease) return;
    InputCleanupStatus input; input.thread_joined = true; QuicTransportCleanupStatus transport;
    transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
    admission->observe_cleanup(input, transport);
    check(!record->verified() && !admission->verified() && !token->status().token_closed && !admission->borrow_file_access(record, token, barrier, &error),
        "aggregate source evidence and closing admission cannot bypass an outstanding original token call");
    exited->store(true);
    check(wait([&] { coordinator.retry(); return record->verified() && admission->verified(); }) && lease->released() && token->status().complete(),
        "original barrier proof, exact borrow return and token Close settle through the retained admission runner");
}
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    actual(false); actual(true); admission_independence(); source_and_access();
    original_borrows(); ordinary_borrow_return(); maximum_borrow_exit(); changed_borrow_identity(false); changed_borrow_identity(false, true); changed_borrow_identity(true); held_revalidation(); admission_borrow();
    for (const auto api : {Api::Duplicate, Api::Statistics, Api::User, Api::Session, Api::Close}) known_failure(api);
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        for (const auto api : {Api::Revalidate, Api::Borrow, Api::ReturnBorrow}) for (bool result : {false, true}) borrow_acknowledgement_loss(point, api, result);
        for (unsigned n = 0; n != 13; ++n) acknowledgement_loss(point, static_cast<Fault>(n));
        close_reuse(point);
    }
    return failures ? 1 : 0;
}
