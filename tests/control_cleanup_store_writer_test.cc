#define NOMINMAX
#include "chast/control_cleanup_journal.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace chast;
using namespace std::chrono_literals;
int failures = 0;
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "PASS" : "FAIL", message);
    if (!value) ++failures;
}
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    bool ready = false;
    Fixture() {
        base = chast_test::scratch_directory("store-writer-" + generate_control_cleanup_id());
        if (base.empty()) return;
        root = base / "journal";
        context.store.host_id = "original-writer-fixture";
        context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = generate_control_cleanup_id(); context.session_id = generate_control_cleanup_id();
        context.connection_id = 1;
        std::string error;
        ready = capture_control_cleanup_process(context, &error) && harden_machine_state_directory(root.wstring(), &error);
        if (!ready) std::printf("fixture: %s\n", error.c_str());
    }
    ~Fixture() {
        if (!base.empty()) { std::error_code error; std::filesystem::remove_all(base, error); }
    }
    auto open(ControlCleanupJournalOptions options = {}) {
        std::string error;
        auto journal = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (!journal) std::printf("open: %s\n", error.c_str());
        return journal;
    }
};
struct Gate {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered = false, released = false, timed_out = false;
    void hold() {
        std::unique_lock lock(mutex); entered = true; wake.notify_all();
        if (!wake.wait_for(lock, 8s, [&] { return released; })) timed_out = true;
    }
    bool reached() {
        std::unique_lock lock(mutex); return wake.wait_for(lock, 4s, [&] { return entered; });
    }
    void release() { std::lock_guard lock(mutex); released = true; wake.notify_all(); }
};
struct Trace {
    struct Entry {
        ControlCleanupStorePoint point;
        DWORD thread = 0;
        uint64_t created = 0;
        ControlCleanupContext process;
        bool original = false;
    };
    std::mutex mutex;
    std::vector<Entry> entries;
    void observe(ControlCleanupStorePoint point) {
        Entry entry{point}; entry.thread = GetCurrentThreadId();
        HANDLE token = nullptr; std::string error;
        const bool impersonating = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
        const auto token_error = GetLastError(); if (token) CloseHandle(token);
        FILETIME created{}, exited{}, kernel{}, user{};
        entry.original = !impersonating && token_error == ERROR_NO_TOKEN &&
            capture_control_cleanup_process(entry.process, &error) &&
            GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
        entry.created = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
        std::lock_guard lock(mutex); entries.push_back(std::move(entry));
    }
    auto snapshot() { std::lock_guard lock(mutex); return entries; }
    bool exact(const ControlCleanupContext& expected, DWORD caller) {
        const auto all = snapshot(); if (all.empty()) return false;
        for (const auto& entry : all) {
            if (!entry.original || !entry.created || entry.thread == caller || entry.thread != all[0].thread ||
                entry.created != all[0].created || entry.process.store.owner_sid != expected.store.owner_sid ||
                entry.process.process_id != expected.process_id || entry.process.process_created != expected.process_created ||
                entry.process.os_session_id != expected.os_session_id) return false;
        }
        return true;
    }
};
void identity_and_concurrent_payloads() {
    Fixture fixture; Trace trace;
    if (!fixture.ready) { check(false, "writer fixture provisions"); return; }
    ControlCleanupJournalOptions options;
    options.store_observer = [&](auto point) { trace.observe(point); };
    auto journal = fixture.open(options); if (!journal) { check(false, "writer opens"); return; }
    std::string error; check(journal->begin(fixture.context, &error), "original session commits before concurrent callers");
    std::atomic<unsigned> accepted{0}; std::atomic<bool> distinct{true}; std::vector<std::thread> callers;
    const auto writer = trace.snapshot().front().thread;
    for (uint64_t id = 1; id <= 8; ++id) callers.emplace_back([&, id] {
        if (GetCurrentThreadId() == writer) distinct = false;
        std::string local;
        if (journal->prepare(fixture.context.session_id, id, ControlCleanupResourceKind::Media,
            {static_cast<uint8_t>(id), static_cast<uint8_t>(id + 10)}, &local)) ++accepted;
    });
    for (auto& caller : callers) caller.join();
    const auto hash = journal->head();
    check(accepted == 8 && distinct && journal->sequence() == 9 && journal->reconcile(&error) && journal->head() == hash,
        "independent callers serialize eight exact immutable records and replay the same chain");
    bool payloads = true;
    const auto sessions = journal->sessions();
    if (sessions.size() != 1 || sessions[0].resources.size() != 8) payloads = false;
    else for (const auto& resource : sessions[0].resources)
        payloads &= resource.prepared == std::vector<uint8_t>({static_cast<uint8_t>(resource.id), static_cast<uint8_t>(resource.id + 10)});
    check(payloads, "queued requests keep the original resource id and payload after replay");
    journal.reset();
    const auto entries = trace.snapshot();
    check(trace.exact(fixture.context, GetCurrentThreadId()) && entries.front().point == ControlCleanupStorePoint::Open &&
        entries.back().point == ControlCleanupStorePoint::Close,
        "Open Commit Reconcile Close use one real non-impersonating original process/thread creation identity");
}
void held_write_keeps_snapshots_and_immutable_input() {
    Fixture fixture, sibling; Gate gate;
    if (!fixture.ready || !sibling.ready) { check(false, "held-write fixtures provision"); return; }
    std::atomic<bool> armed{false}, returned{false};
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Written) gate.hold(); return true; };
    auto journal = fixture.open(options); if (!journal) { check(false, "held writer opens"); return; }
    std::string error;
    check(journal->begin(fixture.context, &error), "held writer has one acknowledged record");
    const auto hash = journal->head(); std::vector<uint8_t> payload{4, 7, 9}; bool accepted = false;
    armed = true;
    std::thread caller([&] { std::string local; accepted = journal->prepare(fixture.context.session_id, 1,
        ControlCleanupResourceKind::FileSource, payload, &local); returned = true; });
    const bool reached = gate.reached();
    if (reached) {
        // The reached checkpoint synchronizes after the caller's payload copy.
        payload.assign({8, 8});
        const auto start = std::chrono::steady_clock::now();
        const auto states = journal->sessions();
        check(!returned && journal->sequence() == 1 && journal->head() == hash && !journal->requires_reopen() &&
            states.size() == 1 && states[0].resources.empty() && std::chrono::steady_clock::now() - start < 500ms,
            "held disk write publishes no acknowledgment while last acknowledged snapshots remain available");
        auto independent = sibling.open();
        check(independent && independent->begin(sibling.context, &error) && independent->sequence() == 1,
            "another protected root progresses independently while this writer remains held");
    } else check(false, "actual writer reaches the held checkpoint");
    gate.release(); caller.join(); armed = false;
    const auto states = journal->sessions();
    check(reached && !gate.timed_out && returned && accepted && journal->sequence() == 2 &&
        states.size() == 1 && states[0].resources.size() == 1 && states[0].resources[0].prepared == std::vector<uint8_t>({4, 7, 9}),
        "released writer acknowledges only its frozen original payload");
}
void reentrant_requests_and_trace_exception() {
    Fixture fixture; if (!fixture.ready) { check(false, "reentrant fixture provisions"); return; }
    ControlCleanupJournal* original = nullptr;
    bool armed = false, inspected = false, rejected = false, throw_trace = false;
    ControlCleanupJournalOptions options;
    options.store_observer = [&](auto point) { if (throw_trace && point == ControlCleanupStorePoint::Commit) throw std::runtime_error("isolated trace"); };
    options.write_checkpoint = [&](auto point) {
        if (!armed || point != ControlCleanupWritePoint::Written) return true;
        std::string mutation_error, replay_error;
        inspected = original->sequence() == 1 && original->sessions().size() == 1 && !original->requires_reopen();
        rejected = !original->prepare(fixture.context.session_id, 2, ControlCleanupResourceKind::Media, {2}, &mutation_error) &&
            !original->reconcile(&replay_error) && !mutation_error.empty() && !replay_error.empty();
        return true;
    };
    auto journal = fixture.open(options); if (!journal) { check(false, "reentrant writer opens"); return; }
    original = journal.get(); std::string error;
    check(journal->begin(fixture.context, &error), "reentrant writer commits baseline");
    armed = true;
    const bool committed = journal->prepare(fixture.context.session_id, 1, ControlCleanupResourceKind::Media, {1}, &error);
    armed = false;
    check(committed && inspected && rejected && journal->sequence() == 2 && !journal->requires_reopen(),
        "writer callbacks can inspect snapshots and finitely reject synchronous mutation/replay reentry");
    throw_trace = true;
    check(!journal->end(fixture.context.session_id, &error) && !error.empty() && journal->sequence() == 2 && journal->requires_reopen(),
        "unexpected writer trace failure completes its accepted request and conservatively closes admission");
    throw_trace = false;
    check(journal->reconcile(&error) && !journal->requires_reopen() && journal->end(fixture.context.session_id, &error) && journal->sequence() == 3,
        "same original writer can reconcile and continue without replaying a failed callback's mutation");
}
void acknowledgment_loss_retains_lock() {
    Fixture fixture; Trace trace; bool lose = false;
    if (!fixture.ready) { check(false, "lost-ack fixture provisions"); return; }
    ControlCleanupJournalOptions options;
    options.store_observer = [&](auto point) { trace.observe(point); };
    options.write_checkpoint = [&](auto point) { return !(lose && point == ControlCleanupWritePoint::Published); };
    auto journal = fixture.open(options); if (!journal) { check(false, "lost-ack writer opens"); return; }
    std::string error; check(journal->begin(fixture.context, &error), "lost-ack writer commits baseline");
    lose = true;
    check(!journal->prepare(fixture.context.session_id, 1, ControlCleanupResourceKind::Media, {6}, &error) &&
        journal->requires_reopen() && journal->sequence() == 1, "lost published acknowledgment preserves last acknowledged memory state");
    lose = false;
    check(journal->reconcile(&error) && journal->sequence() == 2 && journal->sessions()[0].resources.size() == 1 &&
        !ControlCleanupJournal::open(fixture.root.wstring(), fixture.context.store, &error),
        "original writer replays the published record under its retained actual exclusive byte lock");
    check(!journal->prepare(fixture.context.session_id, 1, ControlCleanupResourceKind::Media, {6}, &error) &&
        journal->sequence() == 2 && !journal->requires_reopen(), "reconcile cannot duplicate an already published resource or consume another sequence");
    journal.reset(); check(trace.exact(fixture.context, GetCurrentThreadId()), "acknowledgment recovery and close preserve original writer identity");
}
void destruction_joins_and_closes_original_lock() {
    Fixture fixture; Trace trace; Gate close;
    if (!fixture.ready) { check(false, "close fixture provisions"); return; }
    ControlCleanupJournalOptions options;
    options.store_observer = [&](auto point) { trace.observe(point); if (point == ControlCleanupStorePoint::Close) close.hold(); };
    auto journal = fixture.open(options); if (!journal) { check(false, "close writer opens"); return; }
    const auto id = trace.snapshot().front().thread;
    HANDLE thread = OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
    std::atomic<bool> destroyed{false};
    std::thread caller([owned = std::move(journal), &destroyed]() mutable { owned.reset(); destroyed = true; });
    const bool reached = close.reached(); std::string error;
    if (reached) check(!destroyed && thread && WaitForSingleObject(thread, 0) == WAIT_TIMEOUT &&
        !ControlCleanupJournal::open(fixture.root.wstring(), fixture.context.store, &error),
        "destruction waits the actual held original writer and retains exclusion until its Close");
    else check(false, "original writer reaches Close");
    close.release(); caller.join();
    check(reached && !close.timed_out && destroyed && thread && WaitForSingleObject(thread, 0) == WAIT_OBJECT_0 && fixture.open(),
        "destruction returns only after actual writer exit and original lock closure allow a new writer");
    if (thread) CloseHandle(thread);
}
} // namespace
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    identity_and_concurrent_payloads(); held_write_keeps_snapshots_and_immutable_input();
    reentrant_requests_and_trace_exception(); acknowledgment_loss_retains_lock(); destruction_joins_and_closes_original_lock();
    return failures ? 1 : 0;
}
