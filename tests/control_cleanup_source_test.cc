#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include "chast/control_cleanup_admission.h"
#include "chast/control_cleanup_file_history.h"
#include "chast/file_transfer.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include "../src/win/file_access_query.h"
#include <openssl/sha.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace {
using namespace chast;
int failures = 0;
void check(bool v, const char* s) { std::printf("%s %s\n", v ? "PASS" : "FAIL", s); if (!v) ++failures; }
bool wait(const std::function<bool()>& f) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!f() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return f();
}
bool tag(const std::vector<uint8_t>& b, const char* s) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, s); }
struct Fault {
    ControlCleanupWritePoint point = ControlCleanupWritePoint::Written;
    std::atomic<bool> enabled{false}, reached{false};
    std::atomic<unsigned> skip{0};
    ControlCleanupJournalOptions options() {
        ControlCleanupJournalOptions o;
        o.write_checkpoint = [this](auto p) { if (enabled && p == point) { if (skip) --skip; else reached = true; } return !reached; };
        return o;
    }
    void release() { enabled = false; reached = false; }
};
struct Fixture {
    std::filesystem::path base, path;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::unique_ptr<ControlCleanupCoordinator> coordinator;
    std::shared_ptr<ControlCleanupAdmission> admission;
    std::shared_ptr<ControlCleanupFileAccessJournal> access_record;
    std::shared_ptr<IObservedFileAccess> access;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    std::shared_ptr<IOriginalFileAccessBorrow> borrow;
    std::shared_ptr<ControlCleanupFileAccessScopeJournal> scope_record;
    std::shared_ptr<IObservedFileAccessScope> scope;
    std::shared_ptr<ControlCleanupFileJournal> file_record;
    std::shared_ptr<ControlCleanupSourceJournal> source_record;
    std::shared_ptr<IObservedFileObject> file;
    std::unique_ptr<FileReader> reader;
    FileCleanupObservation cleanup;
    FileSourceCallObservation source;
    FileSourceObserver logical_observer;
    std::atomic<bool> caller_exited{false}, exact{true};
    bool duplicate_identity_rejected = false;
    std::map<FileObjectApi, unsigned> calls;
    std::mutex mutex;
    bool impersonation;
    std::string error;
    Fixture(bool fake = false, ControlCleanupJournalOptions options = {}, size_t length = 2 * kFileObjectChunk + 37) : impersonation(fake) {
        base = chast_test::scratch_directory("source-reader-" + generate_control_cleanup_id()); if (base.empty()) return;
        path = base / L"源文件.bin";
        std::ofstream out(path, std::ios::binary);
        for (size_t n = 0; n < length; ++n) out.put(static_cast<char>((n * 19 + 7) % 251)); out.close();
        context.store.host_id = "source-reader-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = generate_control_cleanup_id(); context.session_id = generate_control_cleanup_id();
        context.connection_id = 1; context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (!capture_control_cleanup_process(context, &error) || !harden_machine_state_directory((base / "journal").wstring(), &error)) return;
        journal = ControlCleanupJournal::open((base / "journal").wstring(), context.store, &error, std::move(options)); if (!journal) return;
        coordinator = std::make_unique<ControlCleanupCoordinator>(journal);
        admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator->prepare(context, false).owner);
        if (!admission || !admission->begin_application().ok()) return;
        for (unsigned n = 2; n <= 13; ++n) {
            const auto kind = static_cast<ControlCleanupResourceKind>(n); if (kind == ControlCleanupResourceKind::Transport) continue;
            admission->attach_resource_proof(kind, [kind] { return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 19}}; });
        }
        FileAccessObserver o;
        if (!admission->prepare_file_access(o, access_record, &error)) return;
        std::shared_ptr<void> token;
        if (fake) { HANDLE raw = nullptr; if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return; token = {raw, [](void* h) { CloseHandle(h); }}; }
        access = create_observed_file_access(token, o, &error, [this](const auto& i) -> std::optional<FileAccessResult> {
            if (!impersonation || (i.api != FileAccessApi::Statistics && i.api != FileAccessApi::Revalidate)) return {};
            auto r = detail::query_original_access(i); r.identity.type = TokenImpersonation; r.identity.impersonation = SecurityImpersonation; return r;
        });
        if (!access || !access->ready() || !admission->accept_file_access(access_record, access, &error) ||
            !admission->prepare_cleanup_barrier(ControlCleanupResourceKind::FileSource, 1, [this] { return CleanupBarrierProof{true, caller_exited.load(), {1, 44}}; }, barrier, &error)) return;
        borrow = admission->borrow_file_access(access_record, access, barrier, &error);
    }
    bool open(const std::function<void(FileObjectObserver&, FileSourceObserver&)>& adjust = {},
        FileObjectApiProvider extra = {}, const std::function<void()>& before = {}, bool duplicate_identity = false) {
        if (!borrow || !borrow->ready()) return false;
        FileAccessScopeObserver observer;
        if (!admission->prepare_file_access_scope(borrow, observer, scope_record, &error)) return false;
        scope = create_observed_file_access_scope(borrow, observer, &error, [this](const auto& i) -> std::optional<FileAccessScopeResult> {
            using A = FileAccessScopeApi;
            FileAccessScopeResult r; r.api = i.api; r.sequence = i.sequence; r.handle = i.handle; r.executed = 1;
            if (i.api == A::OpenPrevious) { r.errors[0] = ERROR_NO_TOKEN; return r; }
            if (i.api == A::TargetStatistics && impersonation) {
                r.executed = 0; r.query = detail::query_original_access({scope_record->object_id(), i.sequence, i.handle, FileAccessApi::Statistics, false});
                r.query.identity = borrow->binding().identity; return r;
            }
            if (i.api == A::SetTarget) { if (impersonation) r.values[0] = 1; else { r.executed = 0; r.no_change = true; } return r; }
            if (i.api == A::Restore) { r.values[0] = 1; r.executed = 3; r.errors[1] = ERROR_NO_TOKEN; return r; }
            return {};
        });
        if (!scope || !scope->ready() || !admission->accept_file_access_scope(scope_record, scope, &error)) return false;
        return scope->run([&](const auto& use, auto* e) {
            if (before) before();
            FileObjectObserver native; FileSourceObserver logical;
            FileSourceRequest request{77, generate_control_cleanup_id(), path.filename().wstring()};
            if (!admission->prepare_file_source(request, use, native, file_record, logical, source_record, e)) return false;
            if (duplicate_identity) {
                const auto sequence = journal->sequence();
                FileObjectObserver duplicate_native; FileSourceObserver duplicate_logical;
                std::shared_ptr<ControlCleanupFileJournal> duplicate_file;
                std::shared_ptr<ControlCleanupSourceJournal> duplicate_source;
                std::string duplicate_error;
                const bool accepted = admission->prepare_file_source(request, use, duplicate_native, duplicate_file,
                    duplicate_logical, duplicate_source, &duplicate_error);
                duplicate_identity_rejected = !accepted && !duplicate_error.empty() && !duplicate_file && !duplicate_source &&
                    !duplicate_native.prepare && !duplicate_logical.prepare && journal->sequence() == sequence;
                if (!duplicate_identity_rejected) {
                    if (e) *e = "duplicate transfer/generation was not rejected without journal writes";
                    return false;
                }
            }
            if (adjust) adjust(native, logical);
            logical_observer = logical;
            file = create_observed_file_object(base, FileObjectMode::Source, path.filename().wstring(), native, e,
                [this, extra](const auto& i) -> std::optional<FileObjectResult> {
                    std::vector<uint8_t> encoded; encode_control_cleanup_file_intent(i, encoded, nullptr); bool found = false;
                    for (const auto& s : journal->sessions()) for (const auto& r : s.resources)
                        if (r.id == file_record->resource_id() && r.effect_pending && r.effect_sequence == i.sequence && r.effect_intent == encoded) found = true;
                    if (!found) exact = false; { std::lock_guard lock(mutex); ++calls[i.api]; }
                    return extra ? extra(i) : std::optional<FileObjectResult>{};
                });
            if (!file || !file->ready()) return false;
            reader = FileReader::open_observed(file, logical, e, &cleanup);
            if (reader) source = reader->observe_source();
            return reader != nullptr;
        }, &error);
    }
    unsigned count(FileObjectApi a) { std::lock_guard lock(mutex); return calls[a]; }
    bool finish() {
        if (!admission) return false;
        if (reader) reader->close(&error);
        caller_exited = true; if (barrier) barrier->seal();
        InputCleanupStatus input; input.thread_joined = true; QuicTransportCleanupStatus transport;
        transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
        admission->observe_cleanup(input, transport);
        const bool finished = wait([&] { coordinator->retry(); return admission->verified(); });
        if (!finished) {
            std::printf("     pending: %s\n", error.c_str());
            if (source.read) { const auto s = source.status(); std::printf("     reader seq=%llu hashed=%llu position=%llu effects=%d released=%d error=%s\n", s.sequence, s.hashed, s.position, s.effects_known, s.source_released, s.error.c_str()); }
            for (const auto& s : journal->sessions()) for (const auto& r : s.resources) if (r.disposition != ControlCleanupDisposition::Verified)
                std::printf("     resource id=%llu kind=%u disposition=%u seq=%llu pending=%d notsubmitted=%d\n", r.id, unsigned(r.kind), unsigned(r.disposition), r.effect_sequence, r.effect_pending, r.effect_not_submitted);
        }
        return finished;
    }
    ~Fixture() {
        if (admission) finish(); reader.reset(); file.reset(); scope.reset(); borrow.reset(); access.reset();
        source_record.reset(); file_record.reset(); scope_record.reset(); access_record.reset(); barrier.reset(); admission.reset(); coordinator.reset(); journal.reset();
        if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); }
    }
};
void duplicate_transfer_generation() {
    Fixture f;
    const bool opened = f.open({}, {}, {}, true);
    check(opened && f.duplicate_identity_rejected,
        "one admission rejects a duplicate FileSource transfer/generation before writing or allocating another resource");
    if (opened) {
        uint64_t size = 0; std::array<uint8_t, 32> digest{};
        check(f.reader->hash(size, digest, &f.error) && size > 0 && f.finish(),
            "duplicate binding rejection leaves the original source usable and finitely cleanable");
    }
}
void basic(bool fake, size_t length) {
    Fixture f(fake, {}, length); if (!f.open()) { std::printf("     open: %s\n", f.error.c_str()); check(false, "original source opens inside its access scope"); return; }
    auto replacement = FileReader::open_observed(f.file, f.logical_observer, &f.error);
    check(!replacement && !f.source.status().ordinary_closed && f.file->ready(), "an unretained replacement reader cannot retire or close the original reader's journal");
    uint64_t size = 0; std::array<uint8_t, 32> digest{}, expected{}; std::vector<uint8_t> bytes(length);
    for (size_t n = 0; n < length; ++n) bytes[n] = static_cast<uint8_t>((n * 19 + 7) % 251); SHA256(bytes.data(), bytes.size(), expected.data());
    check(f.reader->hash(size, digest, &f.error) && size == length && digest == expected && f.count(FileObjectApi::Open) == 1 && f.exact,
        fake ? "synthetic supplied-token source hashes exact Unicode/multi-chunk bytes on its original handle" : "process source hashes exact empty/multi-chunk bytes on its original handle");
    const auto offset = length / 2; std::vector<uint8_t> read(length - offset + 1); size_t got = 0;
    check(f.reader->seek(offset, &f.error) && f.reader->read(read.data(), read.size(), got, &f.error) && got == std::min<size_t>(length - offset, kFileObjectChunk) &&
        std::equal(read.begin(), read.begin() + got, bytes.begin() + offset) && f.count(FileObjectApi::Open) == 1,
        "resume reads use the exact hashed source handle and publish only confirmed original bytes");
    const auto snapshot = f.journal->store_history(&f.error);
    const auto lineage = ControlCleanupRecoveryLineage::read(snapshot, f.context.session_id, &f.error);
    const auto reconstructed = ControlCleanupFileHistory::read(lineage, f.context.session_id, f.file_record->resource_id(), &f.error);
    if (!reconstructed) std::printf("     source history: %s\n", f.error.c_str());
    check(reconstructed && reconstructed->preparation().source_binding == f.source_record->binding() &&
        reconstructed->source_resources().size() == 5 && reconstructed->identity_known() && !reconstructed->unknown_effects(),
        "CFO6 reconstructs its exact reader, native source, token, thread restoration and lifetime histories without adopting handles");
    HANDLE writer = CreateFileW(f.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    check(writer == INVALID_HANDLE_VALUE, "the original source refuses concurrent writes while its hash/read handle is held"); if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
    const auto renamed = f.path.wstring() + L".renamed";
    const bool moved = MoveFileExW(f.path.c_str(), renamed.c_str(), 0) != FALSE;
    check(!moved, "the held original source cannot be replaced or renamed between hashing and sending"); if (moved) MoveFileExW(renamed.c_str(), f.path.c_str(), 0);
    check(f.reader->close(&f.error) && f.source.status().source_released && f.source.status().hash_released && !f.cleanup.status().file_closed,
        "reader reference/hash release does not claim physical native Close or outer original-worker quiescence");
    const bool finished = f.finish() && wait([&] { return f.cleanup.complete(); });
    if (!finished || !f.cleanup.complete() || f.count(FileObjectApi::Close) != 1 || !f.exact) std::printf("     finish=%d cleanup=%d Close=%u exact=%d\n", finished, f.cleanup.complete(), f.count(FileObjectApi::Close), f.exact.load());
    check(finished && f.cleanup.complete() && f.count(FileObjectApi::Close) == 1 && f.exact, "source reader, native file, original access scope and token finitely retire in their dependency order");
    bool logical = false, native = false, aggregate = false;
    for (const auto& s : f.journal->sessions()) for (const auto& r : s.resources) {
        logical |= r.id == f.source_record->binding().resource && tag(r.retirement_evidence, "CSE1");
        native |= r.id == f.file_record->resource_id() && tag(r.prepared, "CFO6") && tag(r.retirement_evidence, "CFE6");
        if (r.id == 16 + static_cast<uint8_t>(ControlCleanupResourceKind::FileSource)) {
            std::vector<uint8_t> link; const auto& b = f.source_record->binding();
            for (unsigned n = 0; n < 8; ++n) link.push_back(static_cast<uint8_t>(b.resource >> (8 * n))); link.insert(link.end(), b.object.begin(), b.object.end());
            aggregate = tag(r.retirement_evidence, "CST3") && std::search(r.retirement_evidence.begin(), r.retirement_evidence.end(), link.begin(), link.end()) != r.retirement_evidence.end();
        }
    }
    check(logical && native && aggregate, "CSE1/CFO6/CFE6/CST3 retain the exact original source, native file and access generation association");
    std::ifstream preserved(f.path, std::ios::binary); std::vector<uint8_t> after((std::istreambuf_iterator<char>(preserved)), {});
    check(after == bytes, "source cleanup preserves the original file contents and name");
}
void unauthorized() {
    for (bool seek : {false, true}) {
        Fixture f; if (!f.open()) { check(false, "native veto source opens"); continue; }
        size_t got = 0; std::array<uint8_t, 4> bytes{};
        check(!(seek ? f.file->seek(1, &f.error) : f.file->read(bytes, got, &f.error)) && !f.count(seek ? FileObjectApi::Seek : FileObjectApi::Read),
            "a direct native read/seek without the original reader's durable intent is never submitted");
        uint64_t size = 42; std::array<uint8_t, 32> digest{};
        check(!f.reader->hash(size, digest, &f.error) && size == 0 && digest == std::array<uint8_t, 32>{} && f.finish(),
            "a vetoed native sequence cannot publish a hash and its next logical veto still permits finite reference/native cleanup");
    }
}
void oversize() {
    Fixture f(false, {}, 0);
    HANDLE file = CreateFileW(f.path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD returned = 0; LARGE_INTEGER length{}; length.QuadPart = static_cast<LONGLONG>(kMaxFileTransferBytes + 1);
    const bool sized = file != INVALID_HANDLE_VALUE && DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) &&
        SetFilePointerEx(file, length, nullptr, FILE_BEGIN) && SetEndOfFile(file);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    check(sized, "an own sparse source models a size above 16 GiB without allocating its data");
    if (!sized) return;
    check(!f.open() && !f.error.empty() && f.finish() && f.count(FileObjectApi::Read) == 0 && f.count(FileObjectApi::Close) == 1 && std::filesystem::exists(f.path),
        "an oversized native size observation refuses transfer and finitely retires without discarding evidence or reading/deleting the source");
}
enum class Stage { SourcePreparation, FilePreparation, NativeIntent, NativeResult, BindIntent, BindResult, StartIntent, StartResult, ChunkIntent, ChunkResult,
    FinishIntent, FinishResult, ReadIntent, ReadResult, SeekIntent, SeekResult, ReleaseIntent, ReleaseResult };
void fault(ControlCleanupWritePoint point, Stage stage) {
    std::printf("     fault point=%u stage=%u\n", unsigned(point), unsigned(stage));
    Fault fault; fault.point = point; Fixture f(false, fault.options(), 4099);
    const auto selected = stage == Stage::BindIntent || stage == Stage::BindResult ? FileSourceApi::Bind :
        stage == Stage::StartIntent || stage == Stage::StartResult ? FileSourceApi::HashStart :
        stage == Stage::FinishIntent || stage == Stage::FinishResult ? FileSourceApi::HashFinish :
        stage == Stage::ReadIntent || stage == Stage::ReadResult ? FileSourceApi::Read :
        stage == Stage::SeekIntent || stage == Stage::SeekResult ? FileSourceApi::Seek :
        stage == Stage::ReleaseIntent || stage == Stage::ReleaseResult ? FileSourceApi::Release : FileSourceApi::HashChunk;
    const bool result = stage == Stage::BindResult || stage == Stage::StartResult || stage == Stage::ChunkResult || stage == Stage::FinishResult ||
        stage == Stage::ReadResult || stage == Stage::SeekResult || stage == Stage::ReleaseResult;
    bool armed = true;
    const auto adjust = [&](auto& native, auto& logical) {
        const auto prepare_owner = native.prepare_owner;
        const auto prepare = native.prepare;
        const auto complete = native.complete;
        native.prepare_owner = [&, prepare_owner](const auto& p) { if (stage == Stage::FilePreparation) fault.enabled = true; return prepare_owner(p); };
        native.prepare = [&, prepare](const auto& i) { if (stage == Stage::NativeIntent && i.api == FileObjectApi::Read && armed) { armed = false; fault.enabled = true; } return prepare(i); };
        native.complete = [&, complete](const auto& r) { if (stage == Stage::NativeResult && r.api == FileObjectApi::Read && armed) { armed = false; fault.enabled = true; } return complete(r); };
        const auto logical_prepare = logical.prepare;
        const auto logical_complete = logical.complete;
        logical.prepare = [&, logical_prepare](const auto& i) { if (i.api == selected && !result && stage >= Stage::BindIntent && armed) { armed = false; fault.enabled = true; } return logical_prepare(i); };
        logical.complete = [&, logical_complete](const auto& r) { if (r.api == selected && result && armed) { armed = false; fault.enabled = true; } return logical_complete(r); };
    };
    const bool opened = f.open(adjust, {}, [&] { if (stage == Stage::SourcePreparation) { fault.skip = 4; fault.enabled = true; } });
    bool output = false; uint64_t size = 99; std::array<uint8_t, 32> digest{};
    if (opened) {
        output = f.reader->hash(size, digest, &f.error);
        if (stage == Stage::ReadIntent || stage == Stage::ReadResult) {
            f.reader->seek(0, &f.error); std::array<uint8_t, 8> bytes; bytes.fill(0xaa); size_t got = 99;
            output = f.reader->read(bytes.data(), bytes.size(), got, &f.error);
            check(!output && got == 0 && std::all_of(bytes.begin(), bytes.end(), [](auto b) { return b == 0xaa; }), "lost read acknowledgement publishes no original bytes or byte count");
        } else if (stage == Stage::SeekIntent || stage == Stage::SeekResult) output = f.reader->seek(0, &f.error);
        else if (stage == Stage::ReleaseIntent || stage == Stage::ReleaseResult) output = f.reader->close(&f.error);
        else check(!output && size == 0 && digest == std::array<uint8_t, 32>{}, "lost hash acknowledgement publishes no partial or final digest");
    }
    check(fault.reached && !output && !f.admission->verified(), "the selected original preparation/intent/result confirmation loss remains pending");
    const auto reads = f.count(FileObjectApi::Read), seeks = f.count(FileObjectApi::Seek);
    fault.release();
    check(f.finish() && f.count(FileObjectApi::Read) == reads && f.count(FileObjectApi::Seek) == seeks && f.exact,
        "reconciliation retires the exact cached source outcome without rereading bytes, reseeking or updating the original hash again");
}
void held_read() {
    Fixture f(true); std::atomic<bool> entered{false}, release{false};
    if (!f.open({}, [&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Read && !entered.exchange(true)) while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1)); return {};
    })) { check(false, "held read source opens"); return; }
    bool hashed = true; std::thread original([&] { uint64_t size; std::array<uint8_t, 32> digest; std::string error; hashed = f.reader->hash(size, digest, &error); });
    check(wait([&] { return entered.load(); }), "the original reader enters its real isolated native ReadFile boundary");
    f.caller_exited = true; f.barrier->seal(); f.admission->begin_cleanup();
    auto context = f.context; context.connection_id = 2; context.session_id = generate_control_cleanup_id(); context.subject = "bob";
    auto sibling = std::dynamic_pointer_cast<ControlCleanupAdmission>(f.coordinator->prepare(context, false).owner);
    if (sibling && sibling->begin_application().ok()) {
        for (unsigned n = 2; n <= 13; ++n) { const auto kind = static_cast<ControlCleanupResourceKind>(n); if (kind == ControlCleanupResourceKind::Transport) continue;
            sibling->attach_resource_proof(kind, [kind] { return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 19}}; }); }
        InputCleanupStatus input; input.thread_joined = true; QuicTransportCleanupStatus transport;
        transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
        sibling->observe_cleanup(input, transport);
    }
    const auto before = std::chrono::steady_clock::now(); f.coordinator->retry(); const auto elapsed = std::chrono::steady_clock::now() - before;
    check(elapsed < std::chrono::seconds(1) && !f.source_record->verified() && !f.file_record->native_verified() && f.source.status().calling,
        "parent revocation and premature outer exit cannot close a held original read or block coordinator polling");
    check(sibling && wait([&] { f.coordinator->retry(); return sibling->verified(); }) && !f.admission->verified(), "another subject completes its independent durable cleanup while the original source read remains held");
    release = true; original.join();
    check(!hashed && f.finish() && f.count(FileObjectApi::Read) == 1, "the revoked original read returns no hash and retires after its actual call exits without replay");
}
void cancelled_history_bindings() {
    FileSourceResult failed, released; unsigned reads = 0;
    Fixture f(false, {}, 2 * kFileObjectChunk + 37);
    if (!f.open([&](auto&, auto& logical) {
        const auto complete = logical.complete;
        logical.complete = [&, complete](const auto& r) {
            if (r.api == FileSourceApi::HashChunk && !r.success) failed = r;
            if (r.api == FileSourceApi::Release) released = r;
            return complete(r);
        };
    }, [&](const auto& i) -> std::optional<FileObjectResult> { if (i.api == FileObjectApi::Read) ++reads; return {}; })) {
        check(false, "cancelled history binding source opens"); return;
    }
    uint64_t size = 99; std::array<uint8_t, 32> hash{};
    const bool hashed = f.reader->hash(size, hash, &f.error, [&] { return reads == 2; });
    const bool closed = f.reader->close(&f.error);
    check(!hashed && !size && hash == std::array<uint8_t, 32>{} && closed && reads == 2 &&
        failed.sequence && !failed.success && failed.native.acknowledged && failed.native.succeeded &&
        failed.hashed == kFileObjectChunk && failed.position == 2 * kFileObjectChunk && released.success,
        "cancellation after a prior hashed chunk retains partial hash state and actual position without publishing a digest");
    if (!closed || !failed.sequence || !released.sequence) return;
    const auto saved = f.journal->store_history(&f.error); if (!saved) { check(false, "cancelled history snapshot opens"); return; }
    const auto original_result = [&](auto r, unsigned variant) {
        if (variant == 1) { ++r.position; if (r.native.sequence) ++r.native.position; }
        if (variant == 2) ++r.hashed;
        if (variant == 3) r.digest[0] ^= 1;
        if (variant == 4 && r.api == FileSourceApi::HashChunk) r.native = {};
        if (variant == 5 && r.api == FileSourceApi::HashChunk) --r.native.transferred;
        std::vector<uint8_t> encoded; encode_file_source_result(r, encoded, &f.error); return encoded;
    };
    for (unsigned variant = 0; variant != 6; ++variant) {
        // Republish only an isolated copy with a valid outer journal chain.
        // Change Release consistently too, so rejection cannot rely solely
        // on a mismatch between the failed call and its subsequent cleanup.
        const auto root = f.base / ("history-copy-" + std::to_string(variant));
        auto copy = harden_machine_state_directory(root.wstring(), &f.error) ? ControlCleanupJournal::open(root.wstring(), f.context.store, &f.error) : nullptr;
        using K = ControlCleanupRecordKind;
        const auto append = [&](ControlCleanupRecord r) {
            const auto& session = f.context.session_id;
            if (r.kind == K::Result && r.resource == f.source_record->binding().resource) {
                if (r.effect_sequence == failed.sequence) r.data = original_result(failed, variant);
                if (r.effect_sequence == released.sequence) r.data = original_result(released, variant);
            }
            switch (r.kind) {
            case K::Begin: return copy->begin(f.context, &f.error);
            case K::Prepare: return copy->prepare(session, r.resource, r.resource_kind, r.data, &f.error);
            case K::PrepareCleanup: return copy->prepare_with_cleanup(session, r.resource, r.resource_kind, r.data, r.cleanup_records, &f.error);
            case K::ReserveCleanup: return copy->reserve_cleanup(session, r.resource, r.cleanup_records, &f.error);
            case K::Intent: return copy->effect_intent(session, r.resource, r.effect_sequence, r.data, &f.error);
            case K::CleanupIntent: return copy->cleanup_intent(session, r.resource, r.effect_sequence, r.data, &f.error);
            case K::Result: return copy->effect_result(session, r.resource, r.effect_sequence, r.data, &f.error);
            case K::NotSubmitted: return copy->effect_not_submitted(session, r.resource, r.effect_sequence, r.data, &f.error);
            case K::Retire: return copy->retire(session, r.resource, &f.error);
            case K::Verify: return copy->verify(session, r.resource, r.data, &f.error);
            default: return false;
            }
        };
        bool copied = bool(copy);
        for (const auto& entry : saved->records()) if (copied) copied = append(entry.operation);
        const auto snapshot = copied ? copy->store_history(&f.error) : nullptr;
        const auto lineage = snapshot ? ControlCleanupRecoveryLineage::read(snapshot, f.context.session_id, &f.error) : nullptr;
        const auto history = lineage ? ControlCleanupFileHistory::read(lineage, f.context.session_id, f.file_record->resource_id(), &f.error) : nullptr;
        std::printf("     cancelled history variant=%u error=%s\n", variant, f.error.c_str());
        check(lineage && (variant ? !history && !f.error.empty() : history && !history->unknown_effects()),
            variant ? "failed-call replay rejects invented position/hash/prefix, missing native evidence or altered transferred count" :
                "unchanged cancelled history reconstructs after partial hashing and a successful Release");
    }
    check(f.finish() && reads == 2 && f.count(FileObjectApi::Read) == 2, "history validation never rereads the original source and its real owner still retires");
}
} // namespace
int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2 && std::string(argv[1]) == "--cancelled-history") { cancelled_history_bindings(); return failures ? 1 : 0; }
    if (argc == 2) { fault(ControlCleanupWritePoint::Written, static_cast<Stage>(std::stoi(argv[1]))); return failures ? 1 : 0; }
    basic(false, 0); basic(false, 2 * kFileObjectChunk + 37); basic(true, 2 * kFileObjectChunk + 37);
    duplicate_transfer_generation(); unauthorized(); oversize(); held_read(); cancelled_history_bindings();
    for (auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published})
        for (unsigned n = 0; n <= static_cast<unsigned>(Stage::ReleaseResult); ++n) fault(point, static_cast<Stage>(n));
    return failures ? 1 : 0;
}
