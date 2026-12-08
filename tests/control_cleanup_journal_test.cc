#define NOMINMAX
#include "chast/control_cleanup_journal.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

namespace {
using namespace chast;
using Bytes = std::vector<uint8_t>;
int failures = 0;
void check(bool condition, const char* message) {
    std::cout << (condition ? "PASS " : "FAIL ") << message << '\n';
    if (!condition) ++failures;
}
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    bool ready = false;
    Fixture() {
        wchar_t temporary[32768]{};
        auto count = GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary);
        if (!count || count >= std::size(temporary)) return;
        auto random = random_token(16);
        if (random.empty()) return;
        base = std::filesystem::path(temporary) / (L"chast-cleanup-" + std::wstring(random.begin(), random.end()));
        root = base / L"journal";
        std::string error;
        context.store.host_id = "isolated-host";
        context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2');
        context.connection_id = 1; context.subject = "alice"; context.revision.fill(7); context.policy_serial = 19;
        std::error_code ec; std::filesystem::create_directories(base, ec);
        ready = !ec && capture_control_cleanup_process(context, &error) &&
            harden_machine_state_directory(root.wstring(), &error);
        if (!ready) std::cout << "fixture: " << error << '\n';
    }
    ~Fixture() { if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
    auto open(ControlCleanupJournalOptions options = {}) const {
        std::string error;
        auto j = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (!j) std::cout << "open: " << error << '\n';
        return j;
    }
    auto file(uint64_t seq) const {
        auto number = std::to_wstring(seq);
        return root / (L"cleanup-" + std::wstring(20 - number.size(), L'0') + number + L".ccj");
    }
};
Bytes read(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}};
}
void write(const std::filesystem::path& p, const Bytes& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}
void test_reopen_and_ownership() {
    Fixture f; check(f.ready, "isolated protected journal is provisioned"); if (!f.ready) return;
    auto j = f.open(); check(!!j, "empty journal opens"); if (!j) return;
    std::string error; const auto id = f.context.session_id;
    const bool begun = j->begin(f.context, &error);
    check(begun, "original context is durable before any resource effect");
    if (!begun) { std::cout << error << '\n'; return; }
    check(j->prepare(id, 1, ControlCleanupResourceKind::Input, {1}, &error), "resource preparation is durable");
    check(j->effect_intent(id, 1, 1, {2, 3}, &error), "concrete input intent is durable");
    check(j->effect_result(id, 1, 1, {1, 0}, &error), "matching API result is durable");
    auto states = j->sessions();
    check(states.size() == 1 && states[0].outstanding() && !states[0].verified(),
        "successful API result never implies cleanup completion");
    const auto head = j->head(); j.reset(); j = f.open(); if (!j) { check(false, "reopen succeeds"); return; }
    states = j->sessions();
    check(j->sequence() == 4 && j->head() == head && states.size() == 1 &&
        states[0].context == f.context && states[0].resources[0].effect_result == Bytes({1, 0}),
        "reopen reconstructs exact owner, runtime, process, policy and effect history");
    check(!j->begin(f.context, &error), "session id cannot be reused");
    auto next = f.context; next.session_id = std::string(32, '3');
    check(!j->begin(next, &error), "connection id cannot be reused within one runtime");
    next.runtime_id = std::string(32, '4'); next.process_created += 1;
    check(j->begin(next, &error) && j->end(next.session_id, &error), "new runtime can record an effect-free aborted handshake");
    states = j->sessions();
    check(states.size() == 2 && states[0].outstanding() && states[1].verified(),
        "a new runtime's completion preserves the old runtime's obligation");
    check(!j->verify(id, 1, {9}, &error), "cleanup cannot be verified before retirement");
    check(j->retire(id, 1, &error), "resource retirement intent is durable");
    check(!j->verify(id, 1, {}, &error), "empty proof cannot settle cleanup");
    check(j->verify(id, 1, {9}, &error) && j->end(id, &error), "actual owner proof and session end settle original obligation");
    const auto count = j->sequence(); j.reset(); j = f.open();
    check(j && j->sequence() == count && j->sessions()[0].verified() && std::filesystem::exists(f.file(1)),
        "verified history survives reopen and remains on disk for future signed acknowledgment");
    j.reset(); auto wrong = f.context.store; wrong.host_fingerprint[0] = 'b';
    check(!ControlCleanupJournal::open(f.root.wstring(), wrong, &error) && std::filesystem::exists(f.file(1)),
        "another host certificate cannot adopt or delete old cleanup state");
    wrong = f.context.store; wrong.owner_sid = wrong.owner_sid == "S-1-5-18" ? "S-1-5-19" : "S-1-5-18";
    check(!ControlCleanupJournal::open(f.root.wstring(), wrong, &error), "another OS owner cannot adopt the journal");
}
void test_state_machine_and_bounds() {
    Fixture f; if (!f.ready) { check(false, "state fixture provisioned"); return; }
    auto j = f.open(); if (!j) { check(false, "state journal opened"); return; }
    std::string error; const auto id = f.context.session_id;
    auto malformed = f.context; malformed.subject.clear();
    check(!j->begin(malformed, &error), "unmanaged subject cannot carry a verified policy serial/revision");
    malformed = f.context; malformed.policy_serial = 0;
    check(!j->begin(malformed, &error), "managed subject requires a verified nonzero serial");
    check(j->begin(f.context, &error), "valid managed context accepted");
    check(!j->prepare(id, 0, ControlCleanupResourceKind::Input, {}, &error), "zero resource id rejected");
    check(!j->prepare(id, 1, static_cast<ControlCleanupResourceKind>(255), {}, &error), "unknown resource kind rejected");
    check(!j->prepare(id, 1, ControlCleanupResourceKind::Input, Bytes(32769, 0), &error), "oversized payload refused before publication");
    check(j->prepare(id, 1, ControlCleanupResourceKind::Input, {}, &error), "bounded empty preparation accepted");
    check(!j->effect_result(id, 1, 1, {1}, &error), "result without intent rejected");
    check(!j->effect_intent(id, 1, 2, {1}, &error), "effect sequence gap rejected");
    check(j->effect_intent(id, 1, 1, {1}, &error), "first effect allowed");
    check(!j->effect_intent(id, 1, 2, {2}, &error), "unresolved effect cannot be silently retried");
    check(!j->effect_result(id, 1, 2, {2}, &error), "mismatched effect result rejected");
    check(j->end(id, &error), "disconnect can leave a durable unresolved effect");
    check(!j->prepare(id, 2, ControlCleanupResourceKind::Clipboard, {1}, &error), "new resources forbidden after session end");
    check(j->retire(id, 1, &error) && j->abandon(id, 1, {7, 8}, &error), "unresolved effect has an explicit preserved audit outcome");
    const auto snapshots = j->sessions();
    if (snapshots.empty() || snapshots[0].resources.empty()) { check(false, "state baseline contains its resource"); return; }
    auto s = snapshots[0];
    check(!s.outstanding() && !s.verified() && s.resources[0].effect_pending &&
        s.resources[0].retirement_evidence == Bytes({7, 8}), "abandonment retains uncertainty and is never reported as clean");
    check(!j->effect_result(id, 1, 1, {1}, &error), "terminal abandonment cannot be rewritten by late result");
    j.reset(); j = f.open();
    check(j && !j->sessions()[0].verified() && j->sessions()[0].resources[0].effect_pending,
        "audited unknown outcome survives reopen");
    Fixture bounded; if (!bounded.ready) { check(false, "bounded fixture provisioned"); return; }
    ControlCleanupJournalOptions options; options.max_records = 5; options.max_sessions = 1; options.max_resources = 1;
    auto b = bounded.open(options); if (!b) { check(false, "bounded journal opened"); return; }
    check(b->begin(bounded.context, &error) && b->prepare(bounded.context.session_id, 1, ControlCleanupResourceKind::Input, {}, &error),
        "bounded journal preserves three slots to settle the admitted session/resource");
    check(!b->prepare(bounded.context.session_id, 2, ControlCleanupResourceKind::ClipboardStaging, {1}, &error) &&
        b->sequence() == 2 && b->sessions()[0].resources.size() == 1,
        "the configured resource bound refuses another staging generation without growing retained state");
    check(!b->effect_intent(bounded.context.session_id, 1, 1, {1}, &error) && b->sequence() == 2,
        "journal refuses OS effect before it consumes reserved retirement capacity");
    check(b->retire(bounded.context.session_id, 1, &error) && b->verify(bounded.context.session_id, 1, {1}, &error) &&
        b->end(bounded.context.session_id, &error) && b->sequence() == 5 && b->sessions()[0].verified(),
        "reserved capacity still permits verified retirement and end at the hard record limit");
}
void test_publication_failures() {
    for (const auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written,
                            ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        Fixture f; if (!f.ready) { check(false, "fault fixture provisioned"); return; }
        bool inject = false;
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { return !inject || at != point; };
        auto j = f.open(options); if (!j) { check(false, "fault journal opened"); return; }
        std::string error; check(j->begin(f.context, &error), "fault fixture first commits session"); inject = true;
        bool effect_called = false;
        if (j->prepare(f.context.session_id, 1, ControlCleanupResourceKind::Input, {3}, &error)) effect_called = true;
        check(!effect_called && !error.empty(), "failed durable preparation vetoes the synthetic effect");
        const bool published = point == ControlCleanupWritePoint::Published;
        check(std::filesystem::exists(f.file(2)) == published && j->requires_reopen() == published,
            "only a fully published final name remains, and uncertain publication requires reopen");
        if (published) check(!j->end(f.context.session_id, &error), "poisoned handle refuses memory-only retry");
        else { inject = false; check(j->prepare(f.context.session_id, 1, ControlCleanupResourceKind::Input, {3}, &error),
            "pre-publication failure can retry without permanent pending file"); }
        j.reset(); j = f.open();
        check(j && j->sequence() == 2 && j->sessions()[0].resources.size() == 1 && j->sessions()[0].outstanding(),
            "reopen reconciles published intent and preserves its original owner");
    }
}
void test_corruption_is_preserved() {
    for (int mutation = 0; mutation != 5; ++mutation) {
        Fixture f; if (!f.ready) { check(false, "corruption fixture provisioned"); return; }
        auto j = f.open(); if (!j) { check(false, "corruption journal opened"); return; }
        std::string error; check(j->begin(f.context, &error) && j->end(f.context.session_id, &error), "valid corruption baseline committed");
        j.reset(); const auto path = f.file(mutation == 3 ? 1 : 2);
        auto bytes = read(path);
        if (mutation == 0) bytes.clear();
        if (mutation == 1) bytes.resize(bytes.size() / 2);
        if (mutation == 2) bytes[50] ^= 1;
        if (mutation == 3) { std::error_code ec; std::filesystem::remove(path, ec); }
        else {
            if (mutation == 4) {
                // A valid checksum cannot bless an invalid opcode. This
                // exercises semantic/canonical parsing, not only hashing.
                bytes[48] = 255; std::array<uint8_t, 32> hash{};
                check(sha256(bytes.data(), bytes.size() - 32, hash), "mutation checksum recomputed");
                std::copy(hash.begin(), hash.end(), bytes.end() - 32);
            }
            write(path, bytes);
        }
        const auto before = read(f.file(2));
        check(!ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error) && !error.empty(),
            "empty, partial, corrupt, missing-chain and invalid-semantic final records refuse recovery");
        check(read(f.file(2)) == before, "failed reopen does not truncate, repair or delete evidence");
    }
    Fixture f; if (!f.ready) { check(false, "collision fixture provisioned"); return; }
    auto j = f.open(); if (!j) return;
    std::string error; check(j->begin(f.context, &error), "collision baseline committed");
    write(f.file(2), {4, 5});
    check(!j->end(f.context.session_id, &error) && read(f.file(2)) == Bytes({4, 5}) && j->requires_reopen(),
        "no-replace publication preserves a conflicting final file and requires reconciliation");
}
bool child(const std::wstring& root, int point) {
    ControlCleanupContext c; std::string error;
    c.store.host_id = "isolated-host"; c.store.host_fingerprint = std::string(64, 'a');
    c.runtime_id = std::string(32, '1'); c.session_id = std::string(32, '2'); c.connection_id = 1;
    c.subject = "alice"; c.revision.fill(7); c.policy_serial = 19;
    if (!capture_control_cleanup_process(c, &error)) return false;
    bool crash = point >= 4; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto at) {
        if (crash && static_cast<int>(at) == point) ExitProcess(0);
        return true;
    };
    auto j = ControlCleanupJournal::open(root, c.store, &error, options);
    if (!j || !j->begin(c, &error)) return false;
    crash = true;
    return j->prepare(c.session_id, 1, ControlCleanupResourceKind::Input, {1}, &error);
}
void test_process_crash_and_lock() {
    Fixture f; if (!f.ready) { check(false, "lock fixture provisioned"); return; }
    auto j = f.open(); if (!j) return;
    std::string error;
    check(!ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error) && !error.empty(), "second live writer is denied by the actual file byte lock");
    j.reset(); check(!!f.open(), "closing the real handle releases writer ownership");
    for (int point = 0; point != 6; ++point) {
        Fixture crash; if (!crash.ready) { check(false, "crash fixture provisioned"); return; }
        wchar_t executable[32768]{};
        const auto count = GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
        if (!count || count >= std::size(executable)) { check(false, "child path available"); return; }
        std::wstring command = L"\"" + std::wstring(executable) + L"\" --crash \"" + crash.root.wstring() + L"\" " + std::to_wstring(point);
        STARTUPINFOW start{}; start.cb = sizeof(start); PROCESS_INFORMATION process{};
        const bool launched = CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &process);
        check(launched, "isolated crash writer launched without inheriting journal handles"); if (!launched) return;
        const DWORD wait = WaitForSingleObject(process.hProcess, 10000); DWORD exit = 99; GetExitCodeProcess(process.hProcess, &exit);
        CloseHandle(process.hThread); CloseHandle(process.hProcess);
        check(wait == WAIT_OBJECT_0 && exit == 0, "writer exits abruptly at the requested publication boundary");
        auto recovered = crash.open();
        check(recovered && recovered->sequence() == (point >= 4 ? 0 : point == 3 ? 2 : 1),
            "real process crash releases lock and reopens only fully published records");
        if (!recovered) continue;
        if (point >= 4) {
            check(recovered->sessions().empty() && recovered->begin(crash.context, &error),
                "crash during lock staging/publication leaves no invented session and allows fresh admission");
            continue;
        }
        check(recovered->sessions().size() == 1 && recovered->sessions()[0].context.process_id != GetCurrentProcessId(),
            "recovery preserves the departed process identity instead of substituting the reader");
        if (point != 3) check(recovered->prepare(crash.context.session_id, 1, ControlCleanupResourceKind::Input, {1}, &error),
            "orphan stage does not make future resource preparation permanently pending");
    }
}
void test_concurrency() {
    Fixture f; if (!f.ready) { check(false, "concurrency fixture provisioned"); return; }
    auto j = f.open(); if (!j) return;
    std::string error; check(j->begin(f.context, &error), "concurrency context committed");
    std::atomic<int> successful{0}; std::vector<std::thread> writers;
    for (uint64_t i = 1; i <= 8; ++i) writers.emplace_back([&, i] {
        std::string local;
        if (j->prepare(f.context.session_id, i, ControlCleanupResourceKind::Media, {static_cast<uint8_t>(i)}, &local)) ++successful;
    });
    for (auto& t : writers) t.join(); j.reset(); j = f.open();
    check(successful == 8 && j && j->sequence() == 9 && j->sessions()[0].resources.size() == 8,
        "concurrent resource writers serialize complete immutable records and replay without gaps");
}
void test_live_reconciliation() {
    const auto id = generate_control_cleanup_id();
    check(id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) && generate_control_cleanup_id() != id,
        "real durable ID generation returns fresh 128-bit lowercase hexadecimal identifiers");
    Fixture f; if (!f.ready) { check(false, "live reconciliation fixture provisioned"); return; }
    bool injected = false;
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { return !(injected && point == ControlCleanupWritePoint::Published); };
    auto j = f.open(options); if (!j) return;
    std::string error;
    check(j->begin(f.context, &error), "live reconciliation session committed");
    injected = true;
    check(!j->prepare(f.context.session_id, 1, ControlCleanupResourceKind::Media, {1}, &error) && j->requires_reopen(),
        "uncertain publication poisons the original writer");
    injected = false;
    check(j->reconcile(&error) && !j->requires_reopen() && j->sequence() == 2 && j->sessions()[0].resources.size() == 1,
        "live reconciliation reads the fully published original resource");
    check(!ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error),
        "reconciliation never relinquishes the actual exclusive writer lock");
    write(f.file(3), {0}); const auto evidence = read(f.file(3));
    check(!j->reconcile(&error) && j->requires_reopen() && j->sequence() == 2 && read(f.file(3)) == evidence,
        "bad final evidence poisons reconciliation without adopting partial state or deleting bytes");
    check(!ControlCleanupJournal::open(f.root.wstring(), f.context.store, &error),
        "failed reconciliation also retains writer exclusion");
}
void test_cleanup_credit_replay() {
    Fixture f; if (!f.ready) { check(false, "cleanup-credit fixture provisions"); return; }
    auto j = f.open(); if (!j) { check(false, "cleanup-credit journal opens"); return; }
    const auto id = f.context.session_id; std::string error;
    check(j->begin(f.context, &error) && j->prepare_with_cleanup(id, 1, ControlCleanupResourceKind::Input, {1}, 4, &error),
        "input cleanup capacity is part of durable resource preparation");
    check(!j->cleanup_intent(id, 1, 1, {1}, &error), "cleanup credits are unavailable before durable retirement");
    check(j->retire(id, 1, &error) && j->cleanup_intent(id, 1, 1, {1}, &error) && j->effect_result(id, 1, 1, {2}, &error),
        "retiring owner consumes one intent/result credit pair");
    j.reset(); j = f.open();
    if (!j) { check(false, "credit history reopens"); return; }
    check(j->sessions()[0].resources[0].cleanup_records_remaining == 2 && !j->cleanup_intent(id, 1, 1, {1}, &error),
        "replay retains consumed credits and rejects sequence reuse");
    check(j->cleanup_intent(id, 1, 2, {3}, &error) && j->effect_result(id, 1, 2, {4}, &error) &&
        !j->cleanup_intent(id, 1, 3, {5}, &error), "spent cleanup credits cannot be reused after another result");
    check(j->verify(id, 1, {6}, &error) && j->end(id, &error) && j->sessions()[0].verified(),
        "final retirement and end use independent reservations after release credits run out");
}
} // namespace
int wmain(int argc, wchar_t** argv) {
    std::cout << std::unitbuf;
    if (argc == 4 && std::wstring(argv[1]) == L"--crash") return child(argv[2], _wtoi(argv[3])) ? 0 : 2;
    test_reopen_and_ownership(); test_state_machine_and_bounds(); test_publication_failures();
    test_corruption_is_preserved(); test_process_crash_and_lock(); test_concurrency(); test_live_reconciliation(); test_cleanup_credit_replay();
    return failures ? 1 : 0;
}
