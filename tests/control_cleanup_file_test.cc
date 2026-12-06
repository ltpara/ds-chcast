#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include "chast/control_cleanup_file.h"
#include "chast/control_cleanup_admission.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <thread>

namespace {
using namespace chast;
using Api = FileObjectApi;
int failures = 0;
void check(bool v, const char* s) { std::printf("%s %s\n", v ? "PASS" : "FAIL", s); if (!v) ++failures; }
bool wait(const std::function<bool()>& ready) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10)); return ready();
}
std::span<const uint8_t> bytes(const char* text) { return {reinterpret_cast<const uint8_t*>(text), std::char_traits<char>::length(text)}; }
std::string read_file(const std::filesystem::path& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()}; }
std::string read_shared_file(const std::filesystem::path& p) {
    // An independent reader must share DELETE while the original owner retains
    // its deletion-capable file handle. The CRT reader above cannot do that.
    HANDLE h = CreateFileW(p.c_str(), FILE_READ_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("     shared test reader open error %u\n", GetLastError()); return {}; }
    std::array<char, 256> bytes{}; DWORD count = 0; const bool read = ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) != FALSE;
    if (!read) std::printf("     shared test reader read error %u\n", GetLastError());
    const bool closed = CloseHandle(h) != FALSE;
    if (!closed) std::printf("     shared test reader close error %u\n", GetLastError());
    return read && closed ? std::string(bytes.data(), count) : std::string{};
}
struct Fixture {
    std::filesystem::path base, parent, store;
    FileObjectMode mode;
    ControlCleanupResourceKind kind;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupFileJournal> record;
    std::shared_ptr<IObservedFileObject> original;
    std::vector<FileObjectIntent> calls;
    std::vector<FileObjectResult> results;
    FileObjectPreparation preparation;
    std::atomic<bool> exact{true};
    mutable std::mutex mutex;
    Fixture(FileObjectMode m = FileObjectMode::Temporary, ControlCleanupJournalOptions options = {}, bool with_scope = true, const std::filesystem::path& explicit_base = {})
        : mode(m), kind(m == FileObjectMode::Source ? ControlCleanupResourceKind::FileSource : ControlCleanupResourceKind::FileReceive) {
        base = explicit_base.empty() ? chast_test::scratch_directory("file-owner-" + generate_control_cleanup_id()) : explicit_base;
        if (base.empty()) return; parent = base / "resources"; store = base / "journal"; std::error_code ec;
        std::filesystem::create_directory(parent, ec); std::string error;
        context.store.host_id = "file-fixture"; context.store.host_fingerprint = std::string(64, 'a'); context.runtime_id = std::string(32, '1');
        context.session_id = std::string(32, '2'); context.connection_id = 1; context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options)); if (!journal) return;
        if (with_scope) { const auto scope = 16 + static_cast<uint8_t>(kind);
            if (!journal->begin(context, &error) || !journal->prepare(context.session_id, scope, kind, {'C', 'S', 'P', '1', static_cast<uint8_t>(kind)}, &error) ||
                !journal->effect_intent(context.session_id, scope, 1, {'C', 'S', 'I', '1', static_cast<uint8_t>(kind)}, &error)) { std::printf("     fixture: %s\n", error.c_str()); journal.reset(); return; }
            record = ControlCleanupFileJournal::allocate(journal, context, 64, kind, mode, &error);
        }
    }
    FileObjectObserver observer() {
        auto o = record->observer(); const auto complete = o.complete; const auto prepare_owner = o.prepare_owner;
        o.prepare_owner = [this, prepare_owner](const auto& p) { preparation = p; return prepare_owner(p); };
        o.retain_original = [this](auto value) { if (!record->bind_original()) return false; original = value; return true; };
        o.complete = [this, complete](const auto& r) {
            { std::lock_guard lock(mutex); results.push_back(r); }
            if (r.api == Api::Publish && static_cast<int32_t>(r.values[0]) < 0) std::printf("     publish NTSTATUS 0x%08x, IO status 0x%08x, Windows error %u\n", r.values[0], r.io_status, r.errors[0]);
            return complete(r);
        }; return o;
    }
    FileObjectApiProvider api(FileObjectApiProvider override = {}) {
        return [this, override](const auto& i) -> std::optional<FileObjectResult> {
            std::vector<uint8_t> encoded; std::string error; bool found = false;
            if (encode_control_cleanup_file_intent(i, encoded, &error)) for (const auto& s : journal->sessions())
                for (const auto& r : s.resources) if (r.id == record->resource_id() && r.effect_pending && r.effect_sequence == i.sequence && r.effect_intent == encoded) found = true;
            if (!found) exact = false; { std::lock_guard lock(mutex); calls.push_back(i); }
            return override ? override(i) : std::optional<FileObjectResult>{};
        };
    }
    auto create(FileObjectApiProvider override = {}) {
        if (mode == FileObjectMode::Source) { std::ofstream f(parent / "source.bin", std::ios::binary); f << "original source"; }
        std::string error; return create_observed_file_object(parent, mode, mode == FileObjectMode::Source ? L"source.bin" : L"", observer(), &error, api(std::move(override)));
    }
    bool cleanup() {
        std::string error; const auto done = wait([&] { const auto s = original->cleanup(); return s.complete() && record->complete_retirement(s, &error); });
        if (!done) std::printf("     cleanup: %s; proof: %s\n", original->status().error.c_str(), error.c_str()); return done;
    }
    unsigned count(Api a) const { std::lock_guard lock(mutex); return static_cast<unsigned>(std::count_if(calls.begin(), calls.end(), [&](const auto& i) { return i.api == a; })); }
    ~Fixture() { original.reset(); record.reset(); journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
};
FileObjectResult rename_original(const FileObjectIntent& i, uint64_t parent, const std::wstring& leaf) {
    struct Rename { BOOLEAN replace; HANDLE parent; ULONG length; WCHAR name[1]; };
    using Set = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    using Error = ULONG(NTAPI*)(NTSTATUS);
    const auto module = GetModuleHandleW(L"ntdll.dll");
    const auto set = reinterpret_cast<Set>(GetProcAddress(module, "NtSetInformationFile"));
    const auto error = reinterpret_cast<Error>(GetProcAddress(module, "RtlNtStatusToDosError"));
    if (!set || !error || leaf.size() > 255) throw std::runtime_error("isolated original rename API unavailable");
    alignas(Rename) std::array<uint8_t, sizeof(Rename) + 256 * sizeof(wchar_t)> storage{};
    auto* rename = reinterpret_cast<Rename*>(storage.data()); rename->replace = i.replace;
    rename->parent = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(parent)); rename->length = static_cast<ULONG>(leaf.size() * sizeof(wchar_t));
    std::copy(leaf.begin(), leaf.end(), rename->name); IO_STATUS_BLOCK io{};
    const auto status = set(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), &io, rename,
        static_cast<ULONG>(sizeof(Rename) + rename->length), static_cast<FILE_INFORMATION_CLASS>(10));
    FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1;
    r.values[0] = static_cast<uint32_t>(status); r.errors[0] = status < 0 ? error(status) : 0;
    r.information = io.Information; r.io_status = static_cast<uint32_t>(io.Status); return r;
}
void ordinary_file(bool publish) {
    Fixture f; if (!f.record) { check(false, "file fixture opens"); return; }
    auto file = f.create(); if (!file || !file->ready()) { check(false, "original temporary file creates"); return; }
    const auto temporary = file->path(); const auto final = f.parent / "published.bin"; size_t written = 0, received = 0; std::string error;
    check(file->write(bytes("abc"), written, &error) && written == 3 && file->status().position == 3 && f.exact,
        "immutable original write range and digest are durable before the actual file write");
    check(file->seek(0, &error), "seek is performed on the same retained original handle");
    std::array<uint8_t, 6> output{}; check(file->read(output, received, &error) && received == 3 && std::string(output.begin(), output.begin() + 3) == "abc",
        "read exposes exactly the original bytes only after their count and digest are saved");
    const auto before = f.journal->sequence();
    check(!file->publish(L"../escape", false, &error) && f.journal->sequence() == before, "invalid publication leaf executes no rename and consumes no intent sequence");
    if (publish) {
        check(!file->publish(L"published.bin", false, &error) && f.count(Api::Publish) == 0, "publication requires an original successful flush after the most recent write");
        check(file->flush(&error) && file->publish(L"published.bin", false, &error) && !file->ready(), "original flush and handle-relative publication close ordinary admission");
    }
    file.reset(); check(f.cleanup() && f.record->verified() && f.count(Api::Open) == 1 && f.count(Api::Close) == 1 && f.exact,
        "departing caller retains its original file owner through exact handle and anchor closure");
    check(publish ? read_file(final) == "abc" && f.count(Api::Delete) == 0 : !std::filesystem::exists(temporary) && f.count(Api::Delete) == 1,
        "cleanup preserves a published file and deletes only an unpublished original temporary object");
    const auto sequence = f.journal->sequence();
    check(f.original->cleanup().complete() && f.record->complete_retirement(f.original->status(), &error) && f.journal->sequence() == sequence,
        "duplicate terminal file proof never repeats successful close or rename");
}
void source_file() {
    Fixture f(FileObjectMode::Source); if (!f.record) { check(false, "source fixture opens"); return; }
    auto file = f.create(); if (!file || !file->ready()) { check(false, "original source opens"); return; }
    const auto path = file->path(); std::string error; size_t transferred = 0; std::array<uint8_t, 32> output{};
    check(!file->write(bytes("bad"), transferred, &error) && !file->flush(&error) && !file->publish(L"other.bin", true, &error) &&
        f.count(Api::Write) == 0 && f.count(Api::Flush) == 0 && f.count(Api::Publish) == 0, "source owner has no write, flush, publication or deletion authority");
    check(file->read(output, transferred, &error) && transferred == 15 && std::string(output.begin(), output.begin() + transferred) == "original source",
        "source read saves its original bytes and count without changing file ownership");
    check(f.cleanup() && f.record->verified() && f.count(Api::Delete) == 0 && read_file(path) == "original source" && f.exact,
        "source cleanup closes only its original handle and anchors, retaining the original file");
}
void publication_conflict() {
    Fixture f; if (!f.record) { check(false, "publication conflict fixture opens"); return; }
    { std::ofstream file(f.parent / "target.bin"); file << "foreign data"; }
    auto file = f.create(); if (!file || !file->ready()) { check(false, "publication conflict original creates"); return; }
    size_t count = 0; std::string error;
    check(file->write(bytes("abc"), count, &error) && file->flush(&error) && !file->publish(L"target.bin", false, &error) &&
        read_file(f.parent / "target.bin") == "foreign data" && error.find("183") != std::string::npos && file->ready() && f.count(Api::QueryName) == 1,
        "non-replacing publication retains the actual failure and verifies the original temporary name before permitting an explicit retry");
    check(file->publish(L"target.bin", true, &error) && f.cleanup() && read_file(f.parent / "target.bin") == "abc" && f.count(Api::Publish) == 2 && f.count(Api::Delete) == 0,
        "only a new explicitly replacing intent can replace the destination, and cleanup keeps that publication");
}
void failed_publication_postcondition(unsigned mode) {
    Fixture f; if (!f.record) { check(false, "failed publication fixture opens"); return; }
    bool query_allowed = mode == 0; FileObjectIntent original_publish; std::string error;
    auto file = f.create([&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == Api::Publish) {
            original_publish = i;
            auto r = rename_original(i, f.preparation.anchors.back().handle, mode == 2 ? L"unexpected.bin" : i.leaf);
            if (static_cast<int32_t>(r.values[0]) < 0) throw std::runtime_error("isolated original rename did not take effect");
            // Simulate a failed server acknowledgement after a real rename.
            r.values[0] = r.io_status = 0xc00000b5u; r.errors[0] = ERROR_SEM_TIMEOUT; r.information = 0; return r;
        }
        if (i.api == Api::QueryName && !query_allowed && mode != 2) {
            FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1; r.errors[0] = ERROR_ACCESS_DENIED; return r;
        }
        return {};
    });
    if (!file || !file->ready()) { check(false, "original creates before failed publication"); return; }
    size_t count = 0; check(file->write(bytes("durable data"), count, &error) && file->flush(&error), "failed publication fixture writes and flushes the real original file");
    check(!file->publish(L"final.bin", false, &error) && error.find("121") != std::string::npos && f.count(Api::Publish) == 1 && !file->ready(),
        "failed original NTSTATUS stays failed after its actual rename, without losing the error to the name query");
    if (mode) {
        const auto first = file->cleanup(); const auto sequence = f.journal->sequence(); std::array<uint8_t, 2> output{};
        check(first.publication_uncertain && !first.complete() && !f.record->verified() && f.count(Api::Delete) == 0 && f.count(Api::Close) == 0 && f.count(Api::CloseAnchor) == 0 &&
            !file->write(bytes("x"), count, &error) && !file->read(output, count, &error) && !file->seek(0, &error) && !file->flush(&error) &&
            !file->publish(L"other.bin", true, &error) && f.journal->sequence() == sequence,
            "unverified or unexpected original name blocks IO, deletion and closure without consuming ordinary intents");
        if (mode == 2) {
            // The fixture explicitly moves its own third-name file to the requested
            // final name; the product does not repair an unexpected path silently.
            const auto r = rename_original(original_publish, f.preparation.anchors.back().handle, original_publish.leaf);
            check(static_cast<int32_t>(r.values[0]) >= 0, "the isolated fixture resolves its own unexpected name");
        }
        query_allowed = true;
    }
    file.reset();
    check(f.cleanup() && f.record->verified() && f.original->status().publication_observed && !f.original->status().publication_uncertain &&
        f.count(Api::Publish) == 1 && f.count(Api::Delete) == 0 && f.count(Api::Close) == 1 && read_file(f.parent / "final.bin") == "durable data" && f.exact,
        "independently recorded original-handle name resolves the final disposition while preserving the failed publish result and final bytes");
}
void fault(Api api, ControlCleanupWritePoint point, bool intent) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (!enabled->load()) return true; if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(FileObjectMode::Temporary, options); if (!f.record) { check(false, "file fault fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare; const auto complete = observer.complete; bool armed = false;
    observer.prepare = [&, prepare](const auto& i) { if (intent && !armed && i.api == api) { armed = true; enabled->store(true); } return prepare(i); };
    observer.complete = [&, complete](const auto& r) { if (!intent && !armed && r.api == api) { armed = true; enabled->store(true); } return complete(r); };
    std::string error; auto file = create_observed_file_object(f.parent, FileObjectMode::Temporary, L"", std::move(observer), &error, f.api());
    if (!file) { check(false, "file fault retains its original owner"); return; }
    size_t count = 0; std::array<uint8_t, 8> output{};
    if (api != Api::Open && api != Api::QueryIdentity) {
        file->write(bytes("abc"), count, &error);
        if (api == Api::Seek || api == Api::Read) file->seek(0, &error);
        if (api == Api::Read) { count = 99; output.fill(0x7f); file->read(output, count, &error);
            check(count == 0 && output[0] == 0x7f, "unsaved or unsubmitted read never publishes caller bytes or a misleading byte count"); }
        if (api == Api::Flush || api == Api::Publish || api == Api::QueryName) file->flush(&error);
        if (api == Api::Publish) file->publish(L"published.bin", false, &error);
        if (api == Api::QueryName) { std::ofstream existing(f.parent / "conflict.bin"); existing << "foreign"; existing.close(); file->publish(L"conflict.bin", false, &error); }
        if (api == Api::Delete || api == Api::Close || api == Api::Probe || api == Api::CloseAnchor) file->cleanup();
    }
    check(reached->load() && !file->status().complete() && !f.record->verified(), "Written/Published intent or result failure cannot invent original file completion");
    enabled->store(false); file.reset();
    check(f.cleanup() && f.record->verified() && f.exact && f.count(Api::Open) == (intent && api == Api::Open ? 0u : 1u) &&
        f.count(Api::Publish) <= 1 && f.count(Api::Write) <= 1 && f.count(Api::Close) <= 1,
        "original file reconciles an exact returned result or NotSubmitted intent without replaying successful effects");
    if (api == Api::Publish && !intent) check(read_file(f.parent / "published.bin") == "abc" && f.count(Api::Delete) == 0,
        "lost successful publication result is retained and never converted into temporary-file deletion");
}
void pending_delete() {
    Fixture f; if (!f.record) { check(false, "pending file delete fixture opens"); return; }
    auto file = f.create(); if (!file || !file->ready()) { check(false, "pending delete original creates"); return; }
    const auto path = file->path();
    HANDLE held = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    check(held != INVALID_HANDLE_VALUE, "actual external reader shares deletion of the test-owned original file");
    const auto s = file->cleanup();
    check(!s.complete() && s.delete_accepted && s.file_closed && !s.namespace_resolved && !f.record->verified(),
        "accepted Delete and Close remain pending while an actual external reader holds the object");
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    { std::ofstream replacement(path); replacement << "new owner"; }
    check(f.cleanup() && f.count(Api::Delete) == 1 && read_file(path) == "new owner", "replacement identity settles only the old temporary path and never receives another delete");
}
void short_write() {
    Fixture f; if (!f.record) { check(false, "short write fixture opens"); return; }
    bool first = true; auto file = f.create([&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api != Api::Write || !first) return {}; first = false;
        DWORD written = 0; if (!WriteFile(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), "ab", 2, &written, nullptr)) throw std::runtime_error("isolated short write failed");
        FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1; r.values[0] = 2; r.transferred = written; return r;
    });
    if (!file || !file->ready()) { check(false, "short write original creates"); return; }
    size_t count = 0; std::string error;
    check(file->write(bytes("abc"), count, &error) && count == 2 && file->status().position == 2,
        "short successful write preserves the exact original noncanonical BOOL and byte count");
    check(file->write(bytes("c"), count, &error) && count == 1 && file->flush(&error) && file->publish(L"short.bin", false, &error) && f.cleanup() &&
        read_file(f.parent / "short.bin") == "abc", "later write owns only the unsubmitted suffix instead of replaying the original write");
}
void gate_closure() {
    Fixture f; if (!f.record) { check(false, "file gate fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare;
    observer.prepare = [&, prepare](const auto& i) { const bool saved = prepare(i); if (i.api == Api::Write) f.original->close_admission(); return saved; };
    std::string error; auto file = create_observed_file_object(f.parent, FileObjectMode::Temporary, L"", std::move(observer), &error, f.api()); size_t count = 0;
    check(file && file->ready() && !file->write(bytes("abc"), count, &error) && f.count(Api::Write) == 0 && count == 0,
        "ordinary gate closure after a saved write intent vetoes the actual file write");
    check(file && f.cleanup() && f.record->verified() && f.exact, "that exact unsubmitted write retires while the actual original file is deleted once");
}
void preparation_and_retention() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        auto fault = std::make_shared<std::atomic<bool>>(true), reached = std::make_shared<std::atomic<bool>>(false);
        ControlCleanupJournalOptions options; options.write_checkpoint = [fault, reached, point](auto at) {
            if (fault->load() && at == point) { reached->store(true); return false; } return true;
        };
        // Arm only the file preparation, after the enclosing session/scope.
        fault->store(false); Fixture f(FileObjectMode::Temporary, options); if (!f.record) { check(false, "file preparation fixture opens"); continue; }
        fault->store(true); auto file = f.create();
        check(file && !file->ready() && reached->load() && f.count(Api::Open) == 0 && !f.record->verified(),
            "unacknowledged file preparation executes no native open and cannot invent completion");
        fault->store(false); check(file && f.cleanup() && f.record->verified() && f.count(Api::Delete) == 0 && f.exact,
            "unacknowledged file preparation reconciles only its unused original anchors");
    }
    for (unsigned mode = 0; mode != 3; ++mode) {
        Fixture f; if (!f.record) { check(false, "file retention fixture opens"); continue; }
        auto observer = f.observer(); const auto retain = observer.retain_original;
        observer.retain_original = [&, retain](auto original) {
            if (!retain(original)) return false;
            if (!mode) return false;
            if (mode == 1) throw std::runtime_error("file retention acknowledgement lost");
            original->close_admission(); std::string error; return f.record->begin_retirement(&error);
        };
        std::string error; auto file = create_observed_file_object(f.parent, FileObjectMode::Temporary, L"", std::move(observer), &error, f.api());
        check(file && !file->ready() && !error.empty() && f.calls.empty() && f.cleanup() && f.record->verified() && f.calls.empty(),
            "retention loss or retirement before initialization leaves no file API and still retains the original unused owner");
    }
}
void probe_close_failure(ControlCleanupWritePoint point, bool intent_fault) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (!enabled->load()) return true; if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(FileObjectMode::Temporary, options); if (!f.record) { check(false, "file probe-close fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare; const auto complete = observer.complete; bool armed = false;
    observer.prepare = [&, prepare](const auto& i) { if (intent_fault && !armed && i.api == Api::CloseProbe) { armed = true; enabled->store(true); } return prepare(i); };
    observer.complete = [&, complete](const auto& r) { if (!intent_fault && !armed && r.api == Api::CloseProbe) { armed = true; enabled->store(true); } return complete(r); };
    bool probed = false, close_failed = false; std::filesystem::path replacement; std::string error;
    auto file = create_observed_file_object(f.parent, FileObjectMode::Temporary, L"", std::move(observer), &error, f.api([&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == Api::Probe && !probed) {
            probed = true; replacement = f.original->path(); { std::ofstream file(replacement); file << "replacement"; }
            HANDLE h = CreateFileW(replacement.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open isolated replacement file");
            FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.executed = 31; r.values[0] = 1; r.handle = reinterpret_cast<uintptr_t>(h);
            FILE_ID_INFO id{}; BY_HANDLE_FILE_INFORMATION info{}; LARGE_INTEGER size{};
            r.values[1] = GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id)); r.errors[1] = r.values[1] ? 0 : GetLastError();
            r.values[2] = GetFileInformationByHandle(h, &info); r.errors[2] = r.values[2] ? 0 : GetLastError();
            r.values[3] = GetFileSizeEx(h, &size); r.errors[3] = r.values[3] ? 0 : GetLastError();
            if (r.values[1]) { r.identity.volume = id.VolumeSerialNumber; std::copy(std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier), r.identity.file_id.begin()); }
            if (r.values[2]) { r.identity.created = (static_cast<uint64_t>(info.ftCreationTime.dwHighDateTime) << 32) | info.ftCreationTime.dwLowDateTime;
                r.identity.attributes = info.dwFileAttributes; r.identity.links = info.nNumberOfLinks; }
            if (r.values[3]) r.length = static_cast<uint64_t>(size.QuadPart);
            r.errors[4] = ERROR_ACCESS_DENIED; return r; // Real handle remains open.
        }
        if (i.api == Api::CloseProbe && !close_failed) {
            close_failed = true; FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1; r.errors[0] = ERROR_ACCESS_DENIED; return r;
        }
        return {};
    }));
    if (!file || !file->ready()) { check(false, "file creates before probe closure failure"); return; }
    const auto first = file->cleanup();
    check(first.namespace_resolved && !first.probe_closed && !first.complete() && f.count(Api::CloseAnchor) == 0,
        "a different replacement identity cannot hide the actual unclosed file-probe handle");
    file->cleanup(); check(reached->load() && !f.record->verified(), "file probe close intent/result acknowledgement failure preserves the original pending handle");
    enabled->store(false);
    check(f.cleanup() && f.record->verified() && f.count(Api::Probe) == 1 && f.count(Api::Delete) == 1 && f.count(Api::CloseProbe) == 2 &&
        read_file(replacement) == "replacement" && f.exact, "file probe closure retries only the failed original close and preserves the replacement bytes");
}
void codec_boundaries() {
    std::vector<uint8_t> encoded; std::string error;
    FileObjectIntent i; i.object_id = std::string(32, 'a'); i.sequence = 1; i.handle = 42; i.api = Api::QueryName; i.requested = kFileObjectNameCapacity;
    check(encode_control_cleanup_file_intent(i, encoded, &error), "name-query intent saves its exact original handle and fixed buffer capacity");
    i.requested--; check(!encode_control_cleanup_file_intent(i, encoded, &error), "name-query codec rejects a different capacity"); i.requested++;
    i.replace = true; check(!encode_control_cleanup_file_intent(i, encoded, &error), "name-query codec refuses rename authority"); i.replace = false;
    i.offset = 1; check(!encode_control_cleanup_file_intent(i, encoded, &error), "name-query codec refuses fabricated IO offsets");
    FileObjectResult r; r.sequence = 1; r.handle = 42; r.executed = 1; r.api = Api::QueryName; r.name = L"\\\\?\\D:\\owned\\original.bin"; r.values[0] = static_cast<uint32_t>(r.name.size());
    check(encode_control_cleanup_file_result(r, encoded, &error), "name-query result retains the exact original prefix, UTF-16 bytes and DWORD count");
    r.values[0]++; check(!encode_control_cleanup_file_result(r, encoded, &error), "name-query result rejects an inconsistent original count"); r.values[0]--;
    r.errors[1] = 5; check(!encode_control_cleanup_file_result(r, encoded, &error), "name-query result refuses unexecuted error contamination"); r.errors[1] = 0;
    r.values[0] = 0; r.errors[0] = 5; check(!encode_control_cleanup_file_result(r, encoded, &error), "failed name query cannot fabricate an original pathname"); r.name.clear();
    check(encode_control_cleanup_file_result(r, encoded, &error), "failed name query preserves its original zero return and Windows error");
    r.errors[0] = 0; r.values[0] = kFileObjectNameCapacity; check(encode_control_cleanup_file_result(r, encoded, &error), "insufficient original name buffer retains the required size without inventing pathname bytes");
    r.name = L"x"; check(!encode_control_cleanup_file_result(r, encoded, &error), "insufficient name buffer rejects fabricated output bytes");
    r = {}; r.sequence = 2; r.handle = 42; r.executed = 1; r.api = Api::Publish; r.values[0] = r.io_status = 0xc00000b5; r.errors[0] = ERROR_SEM_TIMEOUT;
    check(encode_control_cleanup_file_result(r, encoded, &error), "publication failure codec preserves both original NT statuses and mapped error");
    r.values[0] = r.io_status = 0; check(!encode_control_cleanup_file_result(r, encoded, &error), "successful native publication cannot carry a fabricated failure error");
    r.errors[0] = 0; r.information = 9; check(encode_control_cleanup_file_result(r, encoded, &error), "publication success preserves the exact IO_STATUS_BLOCK information field");
    r.api = Api::Flush; r.values[0] = 1; check(!encode_control_cleanup_file_result(r, encoded, &error), "ordinary BOOL APIs cannot claim native publication outputs");
    check(!valid_file_object_leaf(L"CON.bin") && !valid_file_object_leaf(L"a:b") && !valid_file_object_leaf(L"..") && !valid_file_object_leaf(L"x.") &&
        !valid_file_object_leaf(std::wstring(1, wchar_t(0xd800))) && valid_file_object_leaf(L"normal.bin"), "file leaves reject DOS devices, alternate streams, traversal and malformed UTF-16");
}
void independent_journal_authority() {
    Fixture f(FileObjectMode::Source); if (!f.record) { check(false, "source authority fixture opens"); return; }
    auto file = f.create(); if (!file || !file->ready()) { check(false, "source opens before journal authority probe"); return; }
    const auto observer = f.record->observer(); const auto sequence = f.journal->sequence();
    for (const auto api : {Api::Write, Api::Flush, Api::Publish, Api::QueryName}) {
        FileObjectIntent i; i.object_id = f.record->object_id(); i.sequence = file->status().sequence + 1; i.handle = f.results.front().handle; i.api = api;
        if (api == Api::Write) i.requested = 1;
        if (api == Api::Publish) i.leaf = L"new.bin";
        if (api == Api::QueryName) i.requested = kFileObjectNameCapacity;
        check(!observer.prepare(i) && f.journal->sequence() == sequence, "typed journal independently rejects source mutation and publication authority");
    }
    std::string error; f.record->begin_retirement(&error); FileObjectIntent i; i.object_id = f.record->object_id(); i.sequence = file->status().sequence + 1;
    i.handle = f.results.front().handle; i.api = Api::Delete; i.cleanup = true;
    check(!observer.prepare(i) && f.cleanup() && f.record->verified() && read_file(f.parent / "source.bin") == "original source", "source retirement has no deletion authority even through the journal observer");
}
void failed_publication_result_loss(ControlCleanupWritePoint point, bool query_result) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (!enabled->load()) return true; if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(FileObjectMode::Temporary, options); if (!f.record) { check(false, "failed publication result-loss fixture opens"); return; }
    auto observer = f.observer(); const auto complete = observer.complete; bool armed = false;
    observer.complete = [&, complete](const auto& r) { if (!armed && r.api == (query_result ? Api::QueryName : Api::Publish)) { armed = true; enabled->store(true); } return complete(r); };
    std::string error; auto file = create_observed_file_object(f.parent, FileObjectMode::Temporary, L"", std::move(observer), &error, f.api([&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api != Api::Publish) return {};
        auto r = rename_original(i, f.preparation.anchors.back().handle, i.leaf);
        if (static_cast<int32_t>(r.values[0]) < 0) throw std::runtime_error("isolated uncertain publication failed before acknowledgement loss");
        r.values[0] = r.io_status = 0xc00000b5; r.errors[0] = ERROR_SEM_TIMEOUT; r.information = 0; return r;
    }));
    if (!file || !file->ready()) { check(false, "original creates before failed publication result loss"); return; }
    size_t count = 0; file->write(bytes("original final"), count, &error); file->flush(&error);
    check(!file->publish(L"final.bin", false, &error) && reached->load() && !file->status().effects_known && !f.record->verified() &&
        read_shared_file(f.parent / "final.bin") == "original final", "lost failed-publish or name-query result keeps the real final file and original unresolved return");
    enabled->store(false); file.reset();
    check(f.cleanup() && f.record->verified() && f.count(Api::Publish) == 1 && f.count(Api::QueryName) == 1 && f.count(Api::Delete) == 0 &&
        read_file(f.parent / "final.bin") == "original final" && f.exact, "cached failed-publication and original name results reconcile without replaying rename or deleting final bytes");
}
void terminal_proof_failure(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) { reached->store(true); return false; } return true;
    };
    Fixture f(FileObjectMode::Temporary, options); if (!f.record) { check(false, "file terminal-proof fixture opens"); return; }
    auto file = f.create(); if (!file || !file->ready()) { check(false, "file creates before terminal proof failure"); return; }
    size_t count = 0; std::string error; file->write(bytes("final proof"), count, &error); file->flush(&error); file->publish(L"final.bin", false, &error);
    const auto status = file->cleanup(); const auto sequence = f.journal->sequence(); auto wrong = status; wrong.publication_observed = true;
    check(status.complete() && !f.record->complete_retirement(wrong, &error) && f.journal->sequence() == sequence,
        "terminal proof cannot replace a successful original publish with an invented failed-publish observation");
    enabled->store(true);
    check(!f.record->complete_retirement(status, &error) && reached->load() && !f.record->verified(), "Written/Published terminal-proof failure cannot claim an acknowledged file completion");
    enabled->store(false); const auto closed = f.count(Api::Close);
    check(f.record->complete_retirement(status, &error) && f.record->verified() && file->cleanup().complete() && f.count(Api::Close) == closed &&
        f.count(Api::Publish) == 1 && f.count(Api::Delete) == 0 && read_file(f.parent / "final.bin") == "final proof", "exact final proof reconciles its original evidence without repeating closed handles or publication");
}
void admission_runners() {
    Fixture f(FileObjectMode::Temporary, {}, false); if (!f.journal) { check(false, "file admission journal opens"); return; }
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false);
    auto admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(prepared.owner); if (!admission || !admission->begin_application().ok()) { check(false, "file original application begins"); return; }
    auto scope_ready = std::make_shared<std::atomic<bool>>(false), entered = std::make_shared<std::atomic<bool>>(false), release = std::make_shared<std::atomic<bool>>(false);
    for (unsigned n = 2; n <= 13; ++n) { const auto kind = static_cast<ControlCleanupResourceKind>(n); if (kind == ControlCleanupResourceKind::Transport) continue;
        admission->attach_resource_proof(kind, [scope_ready, kind] { return ControlCleanupProof{true, kind != ControlCleanupResourceKind::FileReceive || scope_ready->load(), {static_cast<uint8_t>(kind), 7}}; }); }
    FileObjectObserver first_observer, second_observer; std::shared_ptr<ControlCleanupFileJournal> first_record, second_record; std::string error;
    DirectoryObserver directory_observer; std::shared_ptr<ControlCleanupDirectoryJournal> directory_record;
    if (!admission->prepare_file_object(ControlCleanupResourceKind::FileReceive, FileObjectMode::Temporary, first_observer, first_record, &error) ||
        !admission->prepare_file_object(ControlCleanupResourceKind::FileSource, FileObjectMode::Source, second_observer, second_record, &error) ||
        !admission->prepare_directory(ControlCleanupResourceKind::FileReceive, directory_observer, directory_record, &error)) { check(false, "file admission objects allocate"); return; }
    auto directory = create_observed_directory(f.parent, std::move(directory_observer), &error);
    if (!directory || !directory->ready() || !admission->accept_directory(directory_record, directory, &error)) { check(false, "mixed original directory admission creates"); return; }
    { std::ofstream source(f.parent / "source.bin"); source << "independent source"; }
    auto first = create_observed_file_object(f.parent, FileObjectMode::Temporary, L"", std::move(first_observer), &error,
        [entered, release](const auto& i) -> std::optional<FileObjectResult> { if (i.api == Api::Delete) { entered->store(true); while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {}; });
    auto second = create_observed_file_object(f.parent, FileObjectMode::Source, L"source.bin", std::move(second_observer), &error);
    check(first && first->ready() && second && second->ready() && admission->accept_file_object(first_record, first, &error) &&
        admission->accept_file_object(second_record, second, &error) && first_record->resource_id() != second_record->resource_id(), "actual file admission retains distinct original temporary/source objects");
    InputCleanupStatus input; input.thread_joined = true; QuicTransportCleanupStatus transport;
    transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
    admission->observe_cleanup(input, transport);
    check(wait([&] { return entered->load() && second_record->verified() && directory_record->verified(); }) && !first_record->verified() && !admission->verified(),
        "a held original temporary-file API leaves the independent source and coordinator free to finish");
    const auto started = std::chrono::steady_clock::now(); first->close_admission(); const auto status = first->status();
    check(status.calling && !status.complete() && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(250), "in-flight file status and gate closure do not wait for the filesystem");
    first.reset(); second.reset(); directory.reset(); admission.reset(); prepared.owner.reset(); release->store(true);
    check(wait([&] { return first_record->verified(); }) && coordinator.retained() == 1, "original file survives caller departure but cannot replace the original receive-worker barrier");
    scope_ready->store(true); check(wait([&] { return coordinator.retained() == 0; }) && f.journal->sessions()[0].verified(), "original file scope completes only when both actual objects and original aggregate barrier are proved");
    const auto sessions = f.journal->sessions();
    const auto scope = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 16 + static_cast<uint8_t>(ControlCleanupResourceKind::FileReceive); });
    if (scope == sessions[0].resources.end()) { check(false, "mixed file scope persists"); return; }
    const auto& evidence = scope->retirement_evidence;
    const auto number = [&](size_t at) { uint64_t value = 0; if (at + 8 > evidence.size()) return value; for (unsigned n = 0; n != 8; ++n) value |= uint64_t(evidence[at + n]) << (8 * n); return value; };
    check(evidence.size() == 111 && std::equal(evidence.begin(), evidence.begin() + 4, "CFT1") && number(5) == 1 && number(13) == directory_record->resource_id() &&
        std::equal(evidence.begin() + 21, evidence.begin() + 53, directory_record->object_id().begin()) && number(53) == 1 && number(61) == first_record->resource_id() &&
        std::equal(evidence.begin() + 69, evidence.begin() + 101, first_record->object_id().begin()) && number(101) == 2 && evidence[109] == static_cast<uint8_t>(ControlCleanupResourceKind::FileReceive) && evidence[110] == 7,
        "CFT1 binds the actual original directory and file IDs/nonces to the receive scope and original aggregate proof");
}
int unknown_publish_child(const std::filesystem::path& base) {
    Fixture f(FileObjectMode::Temporary, {}, true, base); if (!f.record) return 10;
    std::string error; auto file = f.create([&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == Api::Publish) {
            const auto result = rename_original(i, f.preparation.anchors.back().handle, i.leaf);
            if (static_cast<int32_t>(result.values[0]) < 0) throw std::runtime_error("child original rename failed");
            throw std::runtime_error("original invoked rename return was lost");
        }
        return {};
    });
    if (!file || !file->ready()) return 11; size_t count = 0;
    if (!file->write(bytes("child original"), count, &error) || !file->flush(&error) || file->publish(L"final.bin", false, &error)) return 12;
    const auto status = file->cleanup(); file->cleanup(); const auto sessions = f.journal->sessions();
    const auto r = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 64; });
    if (status.effects_known || f.record->verified() || r == sessions[0].resources.end() || !r->effect_pending || r->effect_not_submitted ||
        !r->effect_result.empty() || f.count(Api::Publish) != 1 || f.count(Api::Delete) || f.count(Api::QueryName)) return 13;
    std::_Exit(0); // Only this isolated producer: skip all owner destructors.
}
void missing_publication_return() {
    const auto base = chast_test::scratch_directory("file-unknown-publish");
    if (base.empty()) { check(false, "unknown publication child root creates"); return; }
    wchar_t exe[32768]{}; const auto length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!length || length >= std::size(exe)) { check(false, "current file test executable resolves"); return; }
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --unknown-publish \"" + base.wstring() + L"\"";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) { check(false, "isolated publication producer starts"); return; }
    const auto waited = WaitForSingleObject(child.hProcess, 12000); DWORD exit = 99;
    if (waited != WAIT_OBJECT_0) { TerminateProcess(child.hProcess, 98); WaitForSingleObject(child.hProcess, 3000); }
    GetExitCodeProcess(child.hProcess, &exit); CloseHandle(child.hThread); CloseHandle(child.hProcess);
    check(waited == WAIT_OBJECT_0 && exit == 0 && read_file(base / "resources" / "final.bin") == "child original", "the real final file survives isolated producer death with no original publication return");
    ControlCleanupContext expected; expected.store.host_id = "file-fixture"; expected.store.host_fingerprint = std::string(64, 'a'); std::string error;
    if (!capture_control_cleanup_process(expected, &error)) { check(false, "new publication reader identity captures"); return; }
    expected.runtime_id = std::string(32, '1'); expected.session_id = std::string(32, '2'); expected.connection_id = 1;
    expected.subject = "alice"; expected.revision.fill(8); expected.policy_serial = 17;
    std::shared_ptr<ControlCleanupJournal> reopened = ControlCleanupJournal::open((base / "journal").wstring(), expected.store, &error);
    check(reopened != nullptr, "the protected original publication journal reopens after process lock release");
    if (reopened) {
        const auto sessions = reopened->sessions();
        if (sessions.empty()) check(false, "original publication session survives reopening");
        else {
            const auto r = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 64; });
            check(sessions[0].context.process_id == child.dwProcessId && sessions[0].context.process_id != GetCurrentProcessId() && r != sessions[0].resources.end() &&
                r->effect_pending && !r->effect_not_submitted && r->effect_result.empty() && r->disposition == ControlCleanupDisposition::Retiring && !sessions[0].verified(),
                "reopening retains the original producer and unknown publication instead of inventing NotSubmitted or a terminal proof");
            ControlCleanupCoordinator coordinator(reopened); const auto admitted = coordinator.prepare(expected, false);
            check(!admitted.error.ok() && !admitted.owner && read_file(base / "resources" / "final.bin") == "child original",
                "a new coordinator refuses old-process adoption and preserves the published file pending trusted recovery");
        }
        reopened.reset();
    }
    std::error_code ignored; std::filesystem::remove_all(base, ignored);
}
}
int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring(argv[1]) == L"--unknown-publish") return unknown_publish_child(argv[2]);
    ordinary_file(false); ordinary_file(true); source_file(); publication_conflict(); pending_delete(); short_write(); gate_closure(); admission_runners();
    failed_publication_postcondition(0); failed_publication_postcondition(1); failed_publication_postcondition(2); missing_publication_return();
    preparation_and_retention(); codec_boundaries(); independent_journal_authority();
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) for (const bool intent : {false, true})
        { probe_close_failure(point, intent);
          for (const auto api : {Api::Open, Api::QueryIdentity, Api::Write, Api::Seek, Api::Read, Api::Flush, Api::Publish, Api::Delete, Api::Close, Api::Probe, Api::CloseAnchor, Api::QueryName}) fault(api, point, intent); }
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        failed_publication_result_loss(point, false); failed_publication_result_loss(point, true); terminal_proof_failure(point);
    }
    return failures ? 1 : 0;
}
