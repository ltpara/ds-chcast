#define NOMINMAX
#include "chast/control_cleanup_journal.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include "control_cleanup_receive_fixture.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>
#include <type_traits>

namespace {
using namespace chast;
using Bytes = std::vector<uint8_t>;
using Op = ControlCleanupRecordKind;
using namespace std::chrono_literals;
int failures = 0;
void check(bool value, const char* message) { std::printf("%s %s\n", value ? "PASS" : "FAIL", message); if (!value) ++failures; }
static_assert(!std::is_default_constructible_v<ControlCleanupResourceHistory>);
static_assert(!std::is_copy_constructible_v<ControlCleanupResourceHistory>);
ControlCleanupContext context() {
    ControlCleanupContext value; value.store.host_id = "history-fixture"; value.store.host_fingerprint = std::string(64, 'a');
    value.runtime_id = std::string(32, '1'); value.session_id = std::string(32, '2'); value.connection_id = 1;
    value.subject = "alice"; value.revision.fill(8); value.policy_serial = 17;
    std::string error; capture_control_cleanup_process(value, &error); return value;
}
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext original = context();
    bool ready = false;
    Fixture() {
        base = chast_test::scratch_directory("resource-history-" + generate_control_cleanup_id()); if (base.empty()) return;
        root = base / "journal"; std::string error;
        ready = original.process_created && harden_machine_state_directory(root.wstring(), &error);
        if (!ready) std::printf("fixture: %s\n", error.c_str());
    }
    ~Fixture() { if (!base.empty()) { std::error_code error; std::filesystem::remove_all(base, error); } }
    auto open(ControlCleanupJournalOptions options = {}) {
        std::string error; auto value = ControlCleanupJournal::open(root.wstring(), original.store, &error, std::move(options));
        if (!value) std::printf("open: %s\n", error.c_str()); return value;
    }
    std::filesystem::path file(uint64_t sequence) const {
        const auto value = std::to_wstring(sequence); return root / (L"cleanup-" + std::wstring(20 - value.size(), L'0') + value + L".ccj");
    }
};
Bytes read(const std::filesystem::path& path) { std::ifstream input(path, std::ios::binary); return {std::istreambuf_iterator<char>(input), {}}; }
void write(const std::filesystem::path& path, const Bytes& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc); output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}
void chronological_records() {
    Fixture fixture; auto journal = fixture.ready ? fixture.open() : nullptr;
    if (!journal) { check(false, "history journal opens"); return; }
    std::string error; const auto& id = fixture.original.session_id;
    const bool recorded = journal->begin(fixture.original, &error) &&
        journal->prepare_with_cleanup(id, 64, ControlCleanupResourceKind::FileReceive, {4, 7}, 8, &error) &&
        journal->effect_intent(id, 64, 1, {1, 9}, &error) &&
        journal->prepare(id, 65, ControlCleanupResourceKind::FileSource, {2, 5}, &error) &&
        journal->effect_result(id, 64, 1, {6, 8}, &error) && journal->reserve_cleanup(id, 64, 10, &error) &&
        journal->end(id, &error) && journal->retire(id, 64, &error) && journal->cleanup_intent(id, 64, 2, {3, 2}, &error) &&
        journal->effect_not_submitted(id, 64, 2, {3, 2}, &error) && journal->verify(id, 64, {8, 1}, &error);
    check(recorded && journal->sequence() == 11, "interleaved original effects and cleanup outcomes commit");
    auto history = journal->resource_history(id, 64, &error);
    if (!history) { check(false, "complete original history reads"); return; }
    const std::vector<uint64_t> positions{1, 2, 3, 5, 6, 7, 8, 9, 10, 11};
    const std::vector<Op> actions{Op::Begin, Op::PrepareCleanup, Op::Intent, Op::Result, Op::ReserveCleanup,
        Op::End, Op::Retire, Op::CleanupIntent, Op::NotSubmitted, Op::Verify};
    bool exact = history->records().size() == positions.size();
    if (exact) for (size_t n = 0; n < positions.size(); ++n) {
        const auto& record = history->records()[n]; const auto bytes = read(fixture.file(positions[n]));
        exact &= record.sequence == positions[n] && record.kind == actions[n] && bytes.size() >= 84 &&
            std::equal(record.previous.begin(), record.previous.end(), bytes.begin() + 12) &&
            std::equal(record.digest.begin(), record.digest.end(), bytes.end() - 32);
    }
    check(exact && history->context() == fixture.original && history->resource_id() == 64 && history->sequence() == 11 &&
        history->head() == journal->head() && history->session_ended() && journal->history_current(*history),
        "full chain validation returns exact resource records in global order with original context and frame links");
    check(history->resource().disposition == ControlCleanupDisposition::Verified && history->resource().effect_not_submitted &&
        !history->resource().effect_pending && history->records()[2].data == Bytes({1, 9}) && history->records()[3].data == Bytes({6, 8}) &&
        journal->sessions()[0].outstanding(), "history retains earlier intent/result and no-submit evidence without claiming the whole session is clean");
    const auto digest = history->head(); journal.reset(); journal = fixture.open();
    auto reopened = journal ? journal->resource_history(id, 64, &error) : nullptr;
    check(reopened && reopened->head() == digest && reopened->records().size() == history->records().size() &&
        !journal->history_current(*history) && journal->history_current(*reopened),
        "reopen reconstructs the same durable history but cannot adopt another writer instance's cached evidence");
}
void stale_or_foreign_instance() {
    Fixture fixture, copy; if (!fixture.ready || !copy.ready) { check(false, "identity fixtures provision"); return; }
    auto journal = fixture.open(), other = copy.open(); if (!journal || !other) { check(false, "identity stores open"); return; }
    std::string error; const auto& id = fixture.original.session_id;
    check(journal->begin(fixture.original, &error) && journal->prepare(id, 64, ControlCleanupResourceKind::Media, {1}, &error) &&
        other->begin(fixture.original, &error) && other->prepare(id, 64, ControlCleanupResourceKind::Media, {1}, &error), "two isolated roots hold byte-identical original chains");
    auto history = journal->resource_history(id, 64, &error);
    check(history && journal->head() == other->head() && !other->history_current(*history), "even an equal owner/context/head on another root cannot adopt a sealed history instance");
    const auto old = history ? history->sequence() : 0;
    check(journal->prepare(id, 65, ControlCleanupResourceKind::Media, {2}, &error) && history && history->sequence() == old &&
        !journal->history_current(*history) && history->records().size() == 2, "later append makes the old chain point stale without extending its immutable resource history");
    check(!journal->resource_history(std::string(32, '3'), 64, &error) && !journal->resource_history(id, 999, &error) &&
        !journal->resource_history("bad", 64, &error) && !journal->resource_history(id, 0, &error) && !journal->requires_reopen(),
        "missing and malformed resource identities return no history and do not poison a healthy store");
}
void byte_budget_and_whole_chain_corruption() {
    Fixture fixture; auto journal = fixture.ready ? fixture.open() : nullptr;
    if (!journal) { check(false, "budget journal opens"); return; }
    std::string error; const auto& id = fixture.original.session_id;
    check(journal->begin(fixture.original, &error) && journal->prepare(id, 64, ControlCleanupResourceKind::Media, Bytes(128, 7), &error) &&
        journal->prepare(id, 65, ControlCleanupResourceKind::Media, {2}, &error), "budget journal has original and unrelated resources");
    const auto before = journal->head();
    check(!journal->resource_history(id, 64, &error, 127) && !error.empty() && !journal->requires_reopen() &&
        journal->resource_history(id, 64, &error, 128) && !journal->resource_history(id, 64, &error, 0) && journal->head() == before,
        "a history budget refuses the complete result without returning a truncated prefix or changing the chain");
    auto original = journal->resource_history(id, 64, &error); const auto bytes = read(fixture.file(3));
    auto corrupt = bytes; if (corrupt.size() < 84) { check(false, "corruption record reads"); return; } corrupt[50] ^= 1;
    write(fixture.file(3), corrupt);
    check(!journal->resource_history(id, 64, &error, 1) && !error.empty() && journal->requires_reopen() &&
        journal->sequence() == 3 && journal->head() == before && read(fixture.file(3)) == corrupt && original && !journal->history_current(*original),
        "unselected corruption is detected even after budget refusal and poisons currentness without deleting evidence or adopting partial state");
    // Only this isolated fixture restores its own original bytes; product
    // history/reconciliation never repairs or rewrites corrupt records.
    write(fixture.file(3), bytes);
    check(journal->reconcile(&error) && journal->resource_history(id, 64, &error) && journal->head() == before,
        "explicit original reconciliation can read the independently restored isolated chain");
}
void uncertain_publication() {
    Fixture fixture; bool lose = false; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { return !(lose && point == ControlCleanupWritePoint::Published); };
    auto journal = fixture.ready ? fixture.open(options) : nullptr; if (!journal) { check(false, "lost-ack history opens"); return; }
    std::string error; const auto& id = fixture.original.session_id;
    check(journal->begin(fixture.original, &error) && journal->prepare(id, 64, ControlCleanupResourceKind::Media, {1}, &error), "lost-ack baseline commits");
    lose = true; check(!journal->effect_intent(id, 64, 1, {9}, &error), "published original intent loses its acknowledgment");
    lose = false;
    check(!journal->resource_history(id, 64, &error) && !error.empty() && journal->requires_reopen() && journal->sequence() == 2,
        "history cannot silently reconcile a poisoned writer or publish its uncertain chain");
    check(journal->reconcile(&error), "original writer explicitly reconciles its published intent");
    auto history = journal->resource_history(id, 64, &error);
    check(history && history->sequence() == 3 && history->resource().effect_pending && history->records().back().kind == Op::Intent &&
        history->records().back().data == Bytes({9}), "reconstructed pending intent remains unknown and never invents an original API result");
    check(!ControlCleanupJournal::open(fixture.root.wstring(), fixture.original.store, &error), "history and reconciliation keep the original actual byte lock");
}
struct Gate {
    std::mutex mutex; std::condition_variable wake; bool entered = false, released = false, timeout = false;
    void hold() { std::unique_lock lock(mutex); entered = true; wake.notify_all(); if (!wake.wait_for(lock, 8s, [&] { return released; })) timeout = true; }
    bool reached() { std::unique_lock lock(mutex); return wake.wait_for(lock, 4s, [&] { return entered; }); }
    void release() { std::lock_guard lock(mutex); released = true; wake.notify_all(); }
};
void original_reader_and_nonblocking_snapshots() {
    Fixture fixture, sibling; Gate gate; std::atomic<bool> armed{false}, identity{true}, returned{false}; std::atomic<DWORD> writer{0};
    ControlCleanupJournal* original = nullptr; bool reentry = false;
    ControlCleanupJournalOptions options; options.store_observer = [&](auto point) {
        const auto id = GetCurrentThreadId(); const auto previous = writer.exchange(id); if (previous && previous != id) identity = false;
        HANDLE token = nullptr; const bool found = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
        const auto error = GetLastError(); if (token) CloseHandle(token); if (found || error != ERROR_NO_TOKEN) identity = false;
        if (point != ControlCleanupStorePoint::History || !armed) return;
        std::string nested; reentry = !original->resource_history(fixture.original.session_id, 64, &nested) && !nested.empty();
        gate.hold();
    };
    auto journal = fixture.ready ? fixture.open(options) : nullptr; if (!journal) { check(false, "held history opens"); return; }
    original = journal.get(); std::string error; const auto& id = fixture.original.session_id;
    check(journal->begin(fixture.original, &error) && journal->prepare(id, 64, ControlCleanupResourceKind::Media, {1}, &error), "held history baseline commits");
    const auto before = journal->head(); std::shared_ptr<const ControlCleanupResourceHistory> history; armed = true;
    std::thread caller([&] { std::string local; history = journal->resource_history(id, 64, &local); returned = true; });
    const bool reached = gate.reached(); bool appended = false; std::thread mutation;
    if (reached) {
        const auto start = std::chrono::steady_clock::now();
        check(!returned && journal->sequence() == 2 && journal->head() == before && journal->sessions().size() == 1 &&
            !journal->requires_reopen() && std::chrono::steady_clock::now() - start < 500ms,
            "held original history returns no result while acknowledged memory snapshots stay available");
        auto independent = sibling.ready ? sibling.open() : nullptr;
        check(independent && independent->begin(sibling.original, &error), "an independent protected root progresses during this original read");
        mutation = std::thread([&] { std::string local; appended = journal->prepare(id, 65, ControlCleanupResourceKind::Media, {2}, &local); });
    } else check(false, "actual history reader reaches its held boundary");
    gate.release(); caller.join(); if (mutation.joinable()) mutation.join(); armed = false;
    check(reached && !gate.timeout && history && reentry && identity && writer != GetCurrentThreadId() && appended && history->sequence() == 2 &&
        history->head() == before && !journal->history_current(*history) && !journal->requires_reopen(),
        "original writer rejects synchronous history reentry and serializes a later append after the exact read chain point");
}
bool produce(const std::wstring& root) {
    auto original = context(); std::string error; auto journal = ControlCleanupJournal::open(root, original.store, &error);
    if (!journal || !journal->begin(original, &error) || !journal->prepare(original.session_id, 64, ControlCleanupResourceKind::Media, {1}, &error) ||
        !journal->effect_intent(original.session_id, 64, 1, {3, 4}, &error)) return false;
    ExitProcess(0);
}
void departed_producer() {
    Fixture fixture; if (!fixture.ready) { check(false, "departed history root provisions"); return; }
    wchar_t executable[32768]{}; const auto length = GetModuleFileNameW(nullptr, executable, std::size(executable));
    if (!length || length >= std::size(executable)) { check(false, "own history executable path resolves"); return; }
    std::wstring command = L"\"" + std::wstring(executable) + L"\" --produce \"" + fixture.root.wstring() + L"\"";
    STARTUPINFOW start{}; start.cb = sizeof(start); PROCESS_INFORMATION child{};
    const bool launched = CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &child);
    if (!launched) { check(false, "isolated history producer launches"); return; }
    FILETIME created{}, exited{}, kernel{}, user{}; const bool times = GetProcessTimes(child.hProcess, &created, &exited, &kernel, &user);
    const auto creation = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
    const auto wait = WaitForSingleObject(child.hProcess, 15000); DWORD exit = 99; GetExitCodeProcess(child.hProcess, &exit);
    if (wait != WAIT_OBJECT_0) { TerminateProcess(child.hProcess, 98); WaitForSingleObject(child.hProcess, 3000); }
    const auto pid = child.dwProcessId; CloseHandle(child.hThread); CloseHandle(child.hProcess);
    auto journal = fixture.open(); std::string error; auto history = journal ? journal->resource_history(fixture.original.session_id, 64, &error) : nullptr;
    check(wait == WAIT_OBJECT_0 && !exit && times && history && history->context().process_id == pid &&
        history->context().process_created == creation && history->context().process_id != GetCurrentProcessId() &&
        history->resource().effect_pending && history->records().back().kind == Op::Intent,
        "real producer death releases the lock while history preserves its exact departed process creation and unknown original intent");
}
void actual_receiver_history_after_final_digest() {
    chast_test_receive::Fixture fixture;
    const std::string payload = "original durable checkpoint history";
    auto receive = fixture.receive(payload, 77, {}, {}, {}, true, true);
    if (!receive->receiver) { check(false, "actual original history receiver creates"); return; }
    std::string error, final; FileReceiveCheckpoint first, later; Bytes proof;
    check(receive->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), 8, &error) &&
        receive->receiver->checkpoint(first, &error) && receive->journal->checkpoint_evidence(first, proof),
        "actual body prefix obtains its native Flush and durable original checkpoint proof");
    check(receive->receiver->write(reinterpret_cast<const uint8_t*>(payload.data() + 8), payload.size() - 8, &error) &&
        receive->receiver->checkpoint(later, &error) && receive->receiver->finish(final, &error),
        "later original prefix and final digest supersede the latest logical snapshot");
    const auto writes = receive->writes.load(), flushes = receive->flushes.load(), publishes = receive->publishes.load();
    auto history = fixture.journal->resource_history(fixture.context.session_id, receive->journal->binding().resource, &error);
    auto native = fixture.journal->resource_history(fixture.context.session_id, receive->file->resource_id(), &error);
    bool original_proof = false, native_identity = false;
    if (history && proof.size() >= 6) {
        const size_t size = static_cast<size_t>(proof[4]) | (static_cast<size_t>(proof[5]) << 8);
        if (proof.size() >= 6 + size) for (size_t n = 1; n < history->records().size(); ++n) {
            const auto& intent = history->records()[n - 1]; const auto& result = history->records()[n];
            if (intent.kind == Op::Intent && result.kind == Op::Result && intent.effect_sequence == result.effect_sequence &&
                intent.data.size() == size && result.data.size() == proof.size() - 6 - size &&
                std::equal(intent.data.begin(), intent.data.end(), proof.begin() + 6) &&
                std::equal(result.data.begin(), result.data.end(), proof.begin() + 6 + size)) original_proof = true;
        }
    }
    if (native) for (const auto& record : native->records())
        native_identity |= record.kind == Op::Result && record.effect_sequence == 2 && record.data.size() > 12 &&
            record.data[12] == static_cast<uint8_t>(FileObjectApi::QueryIdentity);
    check(history && native && original_proof && native_identity && history->resource().effect_intent.size() >= 4 &&
        history->resource().effect_intent[2] == 'I' && history->resource().effect_intent[3] == '1' &&
        receive->writes == writes && receive->flushes == flushes && receive->publishes == publishes,
        "verified disk history retains earlier exact CCP1 and original native identity after final digest without replaying file operations");
    check(fixture.finish() && receive->cleanup.complete(), "the original actual body and sidecar still retire after read-only reconstruction");
}
#include "control_cleanup_store_history_cases.h"
} // namespace
int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring(argv[1]) == L"--produce") return produce(argv[2]) ? 0 : 2;
    if (argc == 2 && std::wstring(argv[1]) == L"--store-history-tests") {
        complete_store_history(); store_history_uncertainty_and_corruption(); store_history_writer_boundary(); return failures ? 1 : 0;
    }
    chronological_records(); stale_or_foreign_instance(); byte_budget_and_whole_chain_corruption();
    uncertain_publication(); original_reader_and_nonblocking_snapshots(); departed_producer(); actual_receiver_history_after_final_digest();
    return failures ? 1 : 0;
}
