// File receive semantics: name sanitizing, digest checking, abort/resume and
// final rename. Uses the process temp directory only.

#include <windows.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <vector>

#include "chast/file_transfer.h"
#include "chast/security.h"
#include "../src/host/file_send_cleanup.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

std::array<uint8_t, 32> digest_of(const std::string& text) {
    std::array<uint8_t, 32> digest{};
    chast::sha256(reinterpret_cast<const uint8_t*>(text.data()), text.size(), digest);
    return digest;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

size_t partial_count(const std::filesystem::path& root, const std::wstring& extension) {
    std::error_code ignored;
    const std::filesystem::path directory = root / ".chast-partial";
    if (!std::filesystem::is_directory(directory, ignored)) {
        return 0;
    }
    size_t count = 0;
    for (std::filesystem::directory_iterator it(directory, ignored), end;
         it != end && !ignored; it.increment(ignored)) {
        if (it->path().extension() == extension) {
            ++count;
        }
    }
    return count;
}

std::filesystem::path partial_path(const std::filesystem::path& root, const wchar_t* extension) {
    for (const auto& entry : std::filesystem::directory_iterator(root / ".chast-partial"))
        if (entry.path().extension() == extension) return entry.path();
    return {};
}

bool physical_file_id(const std::filesystem::path& path, std::array<uint64_t, 2>& id) {
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool known = GetFileInformationByHandle(file, &info) != FALSE;
    CloseHandle(file);
    if (known) id = {info.dwVolumeSerialNumber, (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
    return known;
}

void test_cleanup_results(const std::filesystem::path& base, bool published) {
    using namespace chast;
    const auto directory = base / (published ? "cleanup-published" : "cleanup-abort");
    FileReceiveOptions options;
    options.directory = directory.string(); options.name = "result.bin";
    options.size = 3; options.sha256 = digest_of("abc"); options.transfer_id = 5101;
    uint64_t offset = 0; std::string error;
    FileCleanupObservation result;
    auto receiver = FileReceiver::create(options, &offset, &error, &result);
    check(receiver && !result.complete() && !FileCleanupObservation{}.complete(),
          "an active or unknown receiver cannot prove cleanup");
    if (!receiver) return;
    const auto part = partial_path(directory, L".part"), sidecar = partial_path(directory, L".chast");
    HANDLE blocked = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(blocked != INVALID_HANDLE_VALUE, "cleanup test holds a real sidecar handle without delete sharing");
    if (blocked == INVALID_HANDLE_VALUE) return;
    check(receiver->write(reinterpret_cast<const uint8_t*>("abc"), published ? 3 : 2, &error),
          "receiver writes actual isolated partial bytes");
    std::string final;
    if (published) check(receiver->finish(final, &error) && read_file(directory / "result.bin") == "abc",
                         "publication succeeds even while independent sidecar cleanup remains pending");
    else check(!receiver->abort(false, &error), "a real sharing failure prevents completed discard cleanup");
    const auto pending = result.status();
    check(pending.cleanup_requested && pending.calls_drained && pending.file_closed && pending.hash_closed &&
              !pending.artifacts_resolved && !pending.complete() && !pending.error.empty(),
          "failed cleanup reports actual closed resources and retains unresolved artifacts");
    const auto attempts = pending.cleanup_attempts;
    receiver.reset();
    check(result.status().cleanup_attempts == attempts && !result.complete(),
          "endpoint destruction preserves the failure without an unobserved retry");
    CloseHandle(blocked);
    check(result.retry() && result.complete() && !std::filesystem::exists(part) && !std::filesystem::exists(sidecar) &&
              result.status().disposition == (published ? FileCleanupDisposition::Published : FileCleanupDisposition::Removed),
          "a retained cleanup owner verifies deletion after the blocker is released");
    if (published) check(read_file(directory / "result.bin") == "abc", "cleanup never removes the published final file");
}

void test_cleanup_replaced_identity(const std::filesystem::path& base) {
    using namespace chast;
    const auto directory = base / "cleanup-replaced-identity";
    FileReceiveOptions options;
    options.directory = directory.string(); options.name = "identity.bin";
    options.size = 3; options.sha256 = digest_of("abc");
    uint64_t offset = 0; std::string error;
    FileCleanupObservation result;
    auto receiver = FileReceiver::create(options, &offset, &error, &result);
    check(receiver != nullptr, "replacement test creates its receiver");
    if (!receiver) return;
    const auto sidecar = partial_path(directory, L".chast"), part = partial_path(directory, L".part");
    const auto original = read_file(sidecar);
    HANDLE blocked = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(blocked != INVALID_HANDLE_VALUE, "replacement test blocks initial deletion");
    if (blocked == INVALID_HANDLE_VALUE) return;
    check(!receiver->abort(false, &error), "replacement test retains a pending original claim");
    receiver.reset(); CloseHandle(blocked);
    auto moved = sidecar; moved += L".original";
    check(MoveFileExW(sidecar.c_str(), moved.c_str(), 0) != FALSE, "the isolated original claim moves out of its path");
    { std::ofstream output(sidecar, std::ios::binary); output.write(original.data(), original.size()); }
    std::array<uint64_t, 2> owned{}, replacement{};
    check(physical_file_id(moved, owned) && physical_file_id(sidecar, replacement) && owned != replacement &&
              !result.retry() && !result.status().retryable && !result.complete() && read_file(sidecar) == original &&
              std::filesystem::exists(part) && std::filesystem::exists(moved),
          "even an identical nonce cannot authorize deleting a replacement filesystem object");
}

void test_cleanup_new_generation(const std::filesystem::path& base) {
    using namespace chast;
    const auto directory = base / "cleanup-generation";
    FileReceiveOptions options;
    options.directory = directory.string(); options.name = "claim.bin";
    options.size = 3; options.sha256 = digest_of("abc"); options.transfer_id = 5201;
    uint64_t offset = 0; std::string error;
    FileCleanupObservation old_result;
    auto old = FileReceiver::create(options, &offset, &error, &old_result);
    check(old != nullptr, "generation test creates its first receiver");
    if (!old) return;
    check(old->write(reinterpret_cast<const uint8_t*>("ab"), 2, &error), "first generation writes an incomplete prefix");
    const auto sidecar = partial_path(directory, L".chast");
    const auto old_claim = read_file(sidecar);
    std::array<uint64_t, 2> old_identity{}, new_identity{};
    check(physical_file_id(sidecar, old_identity), "generation test records the original filesystem identity");
    HANDLE blocked = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(blocked != INVALID_HANDLE_VALUE, "generation test blocks old cleanup");
    if (blocked == INVALID_HANDLE_VALUE) return;
    check(!old->abort(false, &error), "old generation retains a failed discard obligation");
    old.reset(); CloseHandle(blocked);
    options.allow_resume = true; options.transfer_id = 5202;
    FileCleanupObservation next_result;
    auto next = FileReceiver::create(options, &offset, &error, &next_result);
    check(next && offset == 2 && read_file(sidecar) != old_claim,
          "resuming takes a fresh cleanup claim even when the files are reused");
    if (!next) return;
    check(physical_file_id(sidecar, new_identity) && old_identity == new_identity,
          "the regression actually reuses the same filesystem file ID with a different generation");
    check(!old_result.retry() && !old_result.status().retryable && !old_result.complete() &&
              std::filesystem::exists(sidecar),
          "a stale cleanup task cannot delete another transfer generation's metadata or bytes");
    std::string final;
    check(next->write(reinterpret_cast<const uint8_t*>("c"), 1, &error) && next->finish(final, &error) &&
              read_file(directory / "claim.bin") == "abc" && next_result.complete() && old_result.status().transfer_id == 5201,
          "the new receiver completes independently while old unresolved evidence retains its identity");
    const auto attempts = next_result.status().cleanup_attempts;
    check(!next->write(reinterpret_cast<const uint8_t*>("z"), 1, &error) && !next->finish(final, &error) &&
              next_result.complete() && next_result.status().cleanup_attempts == attempts,
          "rejected calls after retirement cannot reopen the completed receiver proof");
}

void test_late_discard(const std::filesystem::path& base) {
    using namespace chast;
    const auto directory = base / "cleanup-late-discard";
    FileReceiveOptions options;
    options.directory = directory.string(); options.name = "late.bin";
    options.size = 3; options.sha256 = digest_of("abc"); options.transfer_id = 5301;
    uint64_t offset = 0; std::string error;
    auto receiver = FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr, "late discard creates a receiver");
    if (!receiver) return;
    auto original = receiver->observe_cleanup();
    check(receiver->write(reinterpret_cast<const uint8_t*>("ab"), 2, &error) && receiver->abort(true, &error) && original.complete(),
          "a stream failure can retire into a verified preserved partial");
    const auto sidecar = partial_path(directory, L".chast"), part = partial_path(directory, L".part");
    HANDLE blocked = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(blocked != INVALID_HANDLE_VALUE, "late-discard test blocks deletion after the original retirement");
    if (blocked == INVALID_HANDLE_VALUE) return;
    auto discard = receiver->discard_preserved();
    check(original.complete() && original.status().disposition == FileCleanupDisposition::ResumePreserved &&
              !discard.complete() && discard.status().resource == "file_receive_discard",
          "late explicit discard owns new evidence without reopening the completed retirement proof");
    receiver.reset(); CloseHandle(blocked);
    check(discard.retry() && discard.complete() && original.complete() && !std::filesystem::exists(part) && !std::filesystem::exists(sidecar),
          "late discard survives the receiver and completes only after its own verified deletion");
}

void test_filesystem_pending_delete(const std::filesystem::path& base) {
    using namespace chast;
    const auto directory = base / "cleanup-delete-pending";
    FileReceiveOptions options;
    options.directory = directory.string(); options.name = "pending.bin";
    options.size = 3; options.sha256 = digest_of("abc");
    uint64_t offset = 0; std::string error;
    auto receiver = FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr, "pending-deletion test creates an isolated receiver");
    if (!receiver) return;
    auto result = receiver->observe_cleanup();
    const auto sidecar = partial_path(directory, L".chast");
    HANDLE reader = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr);
    check(reader != INVALID_HANDLE_VALUE, "an external reader permits delete sharing but keeps the file object open");
    if (reader == INVALID_HANDLE_VALUE) return;
    check(!receiver->abort(false, &error) && result.status().file_closed && !result.complete(),
          "accepted delete disposition and closed own handles do not fabricate physical deletion completion");
    receiver.reset();
    check(!result.retry() && !result.complete(), "filesystem deletion remains pending while the external reader is alive");
    CloseHandle(reader);
    check(result.retry() && result.complete() && GetFileAttributesW(sidecar.c_str()) == INVALID_FILE_ATTRIBUTES &&
              GetLastError() == ERROR_FILE_NOT_FOUND,
          "only confirmed namespace removal completes the retained deletion obligation");
}

void test_legacy_and_cancelled_resume(const std::filesystem::path& base) {
    using namespace chast;
    const auto directory = base / "cleanup-resume";
    const std::string prefix(2 * 1024 * 1024, 'x'), payload = prefix + "tail";
    FileReceiveOptions options;
    options.directory = directory.string(); options.name = "resume.bin";
    options.size = payload.size(); options.sha256 = digest_of(payload);
    uint64_t offset = 0; std::string error;
    auto receiver = FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr, "cancelled-resume test creates a receiver");
    if (!receiver) return;
    check(receiver->write(reinterpret_cast<const uint8_t*>(prefix.data()), prefix.size(), &error) && receiver->abort(true, &error),
          "a validated partial and sidecar are preserved with closed file and hash handles");
    receiver.reset();
    const auto sidecar = partial_path(directory, L".chast");
    auto legacy = read_file(sidecar);
    check(legacy.size() == 66, "the preserved sidecar has the current bounded encoding");
    if (legacy.size() != 66) return;
    legacy[9] = 1; legacy.resize(50);
    { std::ofstream output(sidecar, std::ios::binary | std::ios::trunc); output.write(legacy.data(), legacy.size()); }
    options.allow_resume = true;
    unsigned checks = 0;
    options.cancelled = [&] { return ++checks >= 3; };
    FileCleanupObservation cancelled;
    receiver = FileReceiver::create(options, &offset, &error, &cancelled);
    check(!receiver && offset == 0 && checks >= 3 && cancelled.complete() &&
              cancelled.status().disposition == FileCleanupDisposition::ResumePreserved &&
              !std::filesystem::exists(directory / "resume.bin"),
          "cancelled resume hashing closes all resources and publishes neither receiver nor partial digest");
    options.cancelled = {};
    FileCleanupObservation completed;
    receiver = FileReceiver::create(options, &offset, &error, &completed);
    check(receiver && offset == prefix.size() && read_file(sidecar)[9] == 2,
          "legacy resume metadata upgrades and remains usable after cancellation");
    if (!receiver) return;
    std::string final;
    check(receiver->write(reinterpret_cast<const uint8_t*>("tail"), 4, &error) && receiver->finish(final, &error) &&
              completed.complete() && read_file(directory / "resume.bin") == payload,
          "the resumed file is digest-verified and has completed publication cleanup");
}

void test_sanitize() {
    check(chast::sanitize_received_name("report.pdf") == "report.pdf",
          "a plain name is kept");
    check(chast::sanitize_received_name("../../evil.txt") == "evil.txt",
          "path components are stripped");
    check(chast::sanitize_received_name("C:\\Windows\\system.ini") == "system.ini",
          "drive and directory components are stripped");
    check(chast::sanitize_received_name("con.txt") == "_con.txt",
          "a reserved device name is escaped even with an extension");
    check(chast::sanitize_received_name("COM7") == "_COM7",
          "a numbered reserved device name is escaped");
    check(chast::sanitize_received_name("a:b?.txt") == "a_b_.txt",
          "invalid characters are replaced");
    check(chast::sanitize_received_name("trailing. . .") == "trailing",
          "trailing dots and spaces are removed");
    check(chast::sanitize_received_name("   ") == "file",
          "a blank name falls back to file");
    check(chast::sanitize_received_name("") == "file", "an empty name falls back to file");
    const std::string long_name =
        chast::sanitize_received_name(std::string(400, 'a') + ".bin");
    check(long_name.size() <= chast::kMaxReceiveNameChars * 4 + 4 &&
              long_name.rfind(".bin") == long_name.size() - 4,
          "an over-long name keeps its extension inside the limit");
}

void test_sha256_file(const std::filesystem::path& directory) {
    const std::filesystem::path path = directory / "digest.txt";
    {
        std::ofstream output(path, std::ios::binary);
        output << "abc";
    }
    uint64_t size = 0;
    std::array<uint8_t, 32> digest{};
    std::string error;
    check(chast::sha256_file(path.string(), size, digest, &error) && size == 3,
          "sha256_file reports the size");
    // The first bytes of SHA-256("abc").
    check(digest[0] == 0xba && digest[1] == 0x78 && digest[2] == 0x16 &&
              digest[3] == 0xbf,
          "sha256_file matches the published SHA-256 of abc");
    check(!chast::sha256_file(path.string(), size, digest, &error, [] { return true; }) &&
              size == 0 && digest == std::array<uint8_t, 32>{},
          "a cancelled hash never opens or publishes an authorization-ready digest");
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        const std::string chunk(1024 * 1024, 'x');
        output.write(chunk.data(), chunk.size());
        output.write(chunk.data(), chunk.size());
    }
    unsigned boundaries = 0;
    check(!chast::sha256_file(path.string(), size, digest, &error, [&] { return ++boundaries == 5; }) &&
              size == 0 && digest == std::array<uint8_t, 32>{} && boundaries == 5,
          "cancellation at a read boundary stops a partially consumed file without publishing its digest");
    check(chast::sha256_file(path.string(), size, digest, &error) && size == 2 * 1024 * 1024,
          "the cancelled file handle is released and a later independent hash still succeeds");
}

bool source_exclusively_available(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
}

void test_source_reader(const std::filesystem::path& directory) {
    using namespace chast;
    const auto path = directory / "source-reader.bin";
    { std::ofstream file(path, std::ios::binary); file << "abcdef"; }
    std::string error;
    FileCleanupObservation observation;
    auto reader = FileReader::open(path.string(), &error, &observation, 7201);
    check(reader && !observation.complete() && !source_exclusively_available(path),
          "an actual source handle keeps cleanup pending and prevents exclusive reopening");
    if (!reader) return;
    std::array<uint8_t, 8> bytes{};
    size_t got = 0;
    check(reader->read(bytes.data(), 3, got, &error) && got == 3 && bytes[0] == 'a' &&
              reader->seek(1, &error) && reader->read(bytes.data(), 2, got, &error) && got == 2 && bytes[0] == 'b',
          "the source reader reads real bytes and seeks for retry or resume");
    unsigned boundaries = 0;
    check(!reader->read(bytes.data(), bytes.size(), got, &error, [&] { return ++boundaries == 2; }) && got == 0,
          "a cancellation after ReadFile never returns authorized bytes");
    uint64_t size = 0;
    std::array<uint8_t, 32> digest{};
    check(reader->hash(size, digest, &error) && size == 6 && digest == digest_of("abcdef") &&
              reader->hash(size, digest, &error) && digest == digest_of("abcdef"),
          "hashing rewinds the source and closes the previous provider before hashing again");
    check(reader->close(&error) && observation.complete() && source_exclusively_available(path),
          "source cleanup confirms both the actual file and hash provider have closed");
    reader.reset();
    check(observation.complete() && observation.retry() && read_file(path) == "abcdef",
          "completed source evidence survives its endpoint and never deletes the original file");
    FileCleanupObservation cancelled;
    check(!sha256_file(path.string(), size, digest, &error, [] { return true; }, &cancelled, 7202) &&
              size == 0 && digest == std::array<uint8_t, 32>{} && cancelled.complete(),
          "cancelled source hashing publishes no digest and confirms cleanup even before open");
}

void test_source_worker_cleanup(const std::filesystem::path& directory) {
    using namespace chast;
    const auto path = directory / "source-worker.bin";
    { std::ofstream file(path, std::ios::binary); file << std::string(1024 * 1024, 'w'); }
    auto context = std::make_shared<FileSendCleanup>(7301, "source-worker.bin");
    auto observation = context->observe();
    std::atomic<unsigned> released{0};
    auto token = std::shared_ptr<void>(new int(1), [&released](void* value) { delete static_cast<int*>(value); ++released; });
    std::weak_ptr<void> token_lifetime = token;
    auto lease = context->access(std::move(token));
    auto retained_snapshot = lease;
    std::promise<void> entered, release, finished;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future().share();
    auto finished_future = finished.get_future();
    check(context->worker_started(), "a new source task records a real worker obligation");
    std::atomic<bool> hash_cancelled{false};
    std::thread worker([&, worker_access = lease] () mutable {
        std::string error;
        FileCleanupObservation file_cleanup;
        auto reader = FileReader::open(path.string(), &error, &file_cleanup, 7301, true);
        context->add(file_cleanup);
        if (reader) {
            unsigned boundaries = 0;
            uint64_t size = 1;
            std::array<uint8_t, 32> digest{};
            const bool ok = reader->hash(size, digest, &error, [&] {
                if (++boundaries == 3) { entered.set_value(); release_future.wait(); }
                return context->cancelled();
            });
            hash_cancelled = !ok && size == 0 && digest == std::array<uint8_t, 32>{};
            reader->close(&error);
        } else entered.set_value();
        worker_access.reset();
        context->worker_finished();
        finished.set_value();
    });
    check(entered_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
          "the controlled worker reaches an actual source hash read boundary");
    context->retire(); lease.reset();
    const auto pending = observation.status();
    check(!pending.complete() && !pending.calls_drained && !pending.worker_joined && !pending.access_released &&
              !source_exclusively_available(path) && !observation.retry(),
          "a cancelled source remains pending while real IO, its worker and access snapshots are held");
    release.set_value();
    check(finished_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready && hash_cancelled,
          "cooperative cancellation closes the real hash without publishing its digest");
    check(!observation.complete() && !observation.status().worker_joined,
          "worker completion alone cannot claim the thread was actually joined");
    worker.join(); context->worker_joined();
    check(!observation.complete() && !observation.status().access_released && !token_lifetime.expired(),
          "a joined worker cannot erase a still-held access snapshot");
    retained_snapshot.reset();
    check(observation.complete() && token_lifetime.expired() && released == 1 && source_exclusively_available(path),
          "cleanup evidence retains no token and completes only after actual IO, join and final access release");
    auto next = std::make_shared<FileSendCleanup>(7302, "source-worker.bin");
    auto next_observation = next->observe();
    { auto preflight = next->call(); next->retire();
      check(!next_observation.complete(), "a preflight call remains pending after cancellation until it returns"); }
    check(next_observation.complete() && observation.complete() && !next->worker_started(),
          "a retired preflight cannot restart work or reopen a previous generation's completed evidence");
    next->deadline(FileSendCleanup::deadline_value(std::chrono::steady_clock::now()));
    check(next->cancelled(), "source cancellation observes a monotonic ticket deadline");
}

void test_source_close_in_flight(const std::filesystem::path& directory) {
    using namespace chast;
    using namespace std::chrono_literals;
    for (const bool hashing : {false, true}) {
        const auto path = directory / (hashing ? "close-hashing.bin" : "close-reading.bin");
        const std::string content(1024 * 1024, 'c');
        { std::ofstream file(path, std::ios::binary); file << content; }
        std::string error;
        FileCleanupObservation observation;
        auto reader = FileReader::open(path.string(), &error, &observation, 7401);
        check(reader != nullptr, "in-flight close opens an original source with retained cleanup");
        if (!reader) continue;
        std::promise<void> entered, release;
        auto entered_future = entered.get_future();
        auto release_future = release.get_future().share();
        uint64_t size = 1;
        std::array<uint8_t, 32> digest{};
        size_t received = 1;
        auto call = std::async(std::launch::async, [&] {
            unsigned boundaries = 0;
            const auto held = [&] {
                if (++boundaries == (hashing ? 3u : 2u)) {
                    entered.set_value(); release_future.wait();
                }
                // Close alone must cancel the operation, even if the caller's
                // cancellation predicate does not request cancellation.
                return false;
            };
            std::string failure;
            std::array<uint8_t, 8> bytes{};
            return hashing ? reader->hash(size, digest, &failure, held)
                           : reader->read(bytes.data(), bytes.size(), received, &failure, held);
        });
        const bool entered_call = entered_future.wait_for(5s) == std::future_status::ready;
        check(entered_call, "the original source call is held at a real read boundary");
        if (!entered_call) { release.set_value(); call.get(); continue; }
        // Run Close separately so a regression reports a failure and releases
        // the held call instead of hanging the test process.
        auto close = std::async(std::launch::async, [&] { return reader->close(); });
        const bool returned = close.wait_for(500ms) == std::future_status::ready;
        check(returned && !close.get(), "Close returns pending without waiting for the held source call");
        if (returned) {
            const auto pending = observation.status();
            check(pending.cleanup_requested && pending.in_progress && !pending.calls_drained &&
                      !pending.file_closed && !pending.complete() && !source_exclusively_available(path) &&
                      !observation.retry(),
                  "pending close retains the original file and cannot report completion or block a retry");
        }
        release.set_value();
        const bool succeeded = call.get();
        if (!returned) close.get();
        check(!succeeded && (hashing ? size == 0 && digest == std::array<uint8_t, 32>{} : received == 0),
              "a source call retired in flight returns no bytes, size or digest");
        reader.reset();
        check(observation.retry() && observation.complete() && source_exclusively_available(path) && read_file(path) == content,
              "cleanup retries after the call drains, survives its reader and preserves the source contents");
    }
}

void test_receiver(const std::filesystem::path& directory) {
    const std::string content = "abcdef";
    chast::FileReceiveOptions options;
    options.directory = directory.string();
    options.name = "resume.bin";
    options.size = content.size();
    options.sha256 = digest_of(content);
    options.allow_resume = false;

    uint64_t offset = 99;
    std::string error;
    std::unique_ptr<chast::FileReceiver> receiver =
        chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr && offset == 0, "a fresh receiver starts at zero");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()), 3, &error),
              "the first half is written");
        receiver->abort(true);
        check(!std::filesystem::exists(directory / "resume.bin.part") &&
                  partial_count(directory, L".part") == 1 &&
                  partial_count(directory, L".chast") == 1,
              "abort(true) keeps the part file and its sidecar in the reserved directory");
    }

    options.allow_resume = true;
    offset = 0;
    receiver = chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr && offset == 3, "a matching sidecar resumes at the part size");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()) + 3, 3, &error),
              "the remainder is written");
        std::string final_path;
        check(receiver->finish(final_path, &error),
              "the completed file passes its digest and is renamed");
        check(read_file(final_path) == content, "the final file holds every byte");
        check(!std::filesystem::exists(directory / "resume.bin.part") &&
                  partial_count(directory, L".part") == 0 &&
                  partial_count(directory, L".chast") == 0,
              "the part file and sidecar are gone after the rename");
        uint64_t size = 0;
        std::array<uint8_t, 32> digest{};
        check(chast::sha256_file(final_path, size, digest, &error) &&
                  size == content.size() && digest == options.sha256,
              "the final file hashes to the offered digest");
    }

    options.name = "wrong.bin";
    options.sha256.fill(0x5A);
    options.allow_resume = false;
    offset = 0;
    receiver = chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr, "a receiver with the wrong digest still starts");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()), content.size(),
                              &error),
              "the bytes are accepted");
        std::string final_path;
        check(!receiver->finish(final_path, &error),
              "a digest mismatch fails the transfer");
        check(!std::filesystem::exists(directory / "wrong.bin.part") &&
                  partial_count(directory, L".part") == 0 &&
                  partial_count(directory, L".chast") == 0,
              "a digest mismatch removes the part file and sidecar");
    }
}

void test_sanitize_directory() {
    std::string path;
    check(chast::sanitize_received_directory("", path) && path.empty(),
          "an empty relative directory means the receive root");
    check(chast::sanitize_received_directory("Trip/2024", path) && path == "Trip/2024",
          "a plain relative directory is kept");
    check(chast::sanitize_received_directory("CON/a?b", path) && path == "_CON/a_b",
          "each directory component is sanitized like a file name");
    check(!chast::sanitize_received_directory("/absolute", path),
          "an absolute directory is rejected");
    check(!chast::sanitize_received_directory("C:/Windows", path),
          "a drive-letter directory is rejected");
    check(!chast::sanitize_received_directory("a/../b", path),
          "a .. component is rejected");
    check(!chast::sanitize_received_directory("a/./b", path),
          "a . component is rejected");
    check(!chast::sanitize_received_directory("a//b", path),
          "an empty component is rejected");
    check(!chast::sanitize_received_directory("a\\b", path),
          "a backslash is rejected");
    check(!chast::sanitize_received_directory(".chast-partial", path) &&
              !chast::sanitize_received_directory("Trip/.chast-partial", path),
          "the reserved partial directory is rejected at any depth");
    std::string deep;
    for (size_t i = 0; i <= chast::kMaxReceivePathDepth; ++i) {
        if (!deep.empty()) {
            deep.push_back('/');
        }
        deep.push_back('a');
    }
    check(!chast::sanitize_received_directory(deep, path),
          "a directory chain past the depth limit is rejected");
}

void test_nested_receiver(const std::filesystem::path& directory) {
    const std::string content = "nested-content";
    chast::FileReceiveOptions options;
    options.directory = directory.string();
    options.name = "report.txt";
    options.relative_path = "Trip/2024";
    options.size = content.size();
    options.sha256 = digest_of(content);

    uint64_t offset = 99;
    std::string error;
    std::unique_ptr<chast::FileReceiver> receiver =
        chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr && offset == 0,
          "a nested receiver starts at zero and creates its directory chain");
    check(std::filesystem::is_directory(directory / "Trip" / "2024"),
          "the relative directory exists below the receive root");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()),
                              content.size(), &error),
              "the nested file is written");
        std::string final_path;
        check(receiver->finish(final_path, &error),
              "the nested file passes its digest and is renamed");
        check(std::filesystem::path(final_path) ==
                      directory / "Trip" / "2024" / "report.txt" &&
                  read_file(final_path) == content,
              "the final file lands in the nested directory");
    }

    offset = 0;
    receiver = chast::FileReceiver::create(options, &offset, &error);
    check(receiver == nullptr && error == "the destination already exists",
          "a duplicate name is refused instead of being renamed silently");

    chast::FileReceiveOptions replace = options;
    replace.overwrite = true;
    offset = 0;
    receiver = chast::FileReceiver::create(replace, &offset, &error);
    check(receiver != nullptr, "an overwrite receiver accepts the same nested offer");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()),
                              content.size(), &error),
              "the replacement is written");
        std::string final_path;
        check(receiver->finish(final_path, &error) &&
                  std::filesystem::path(final_path) ==
                      directory / "Trip" / "2024" / "report.txt" &&
                  read_file(final_path) == content,
              "the overwrite replaces the existing file in place");
    }

    options.name = "resume.txt";
    options.allow_resume = true;
    offset = 0;
    receiver = chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr, "a nested resumable offer starts");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()), 7, &error),
              "the first part of the nested resumable file is written");
        receiver->abort(true);
    }
    offset = 0;
    receiver = chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr && offset == 7,
          "the nested resume continues from the .part length");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()) + 7,
                              content.size() - 7, &error),
              "the remainder of the nested resumable file is written");
        std::string final_path;
        check(receiver->finish(final_path, &error) &&
                  std::filesystem::path(final_path) ==
                      directory / "Trip" / "2024" / "resume.txt",
              "the resumed nested file is finalized in place");
    }

    chast::FileReceiveOptions escaped = options;
    escaped.relative_path = "../escape";
    escaped.allow_resume = false;
    offset = 0;
    receiver = chast::FileReceiver::create(escaped, &offset, &error);
    check(receiver == nullptr &&
              !std::filesystem::exists(directory.parent_path() / "escape"),
          "a traversal in the relative directory is refused without creating anything");

    {
        std::ofstream blocker(directory / "blocker", std::ios::binary);
        blocker << "x";
    }
    chast::FileReceiveOptions crossing = options;
    crossing.relative_path = "blocker";
    crossing.name = "inside.txt";
    crossing.allow_resume = false;
    offset = 0;
    receiver = chast::FileReceiver::create(crossing, &offset, &error);
    check(receiver == nullptr, "a directory component that is a file is refused");
}

void test_receive_target(const std::filesystem::path& directory) {
    chast::FileReceiveOptions options;
    options.directory = directory.string();
    options.name = "probe.txt";
    options.relative_path = "target-check";
    options.size = 3;
    chast::FileReceiveTarget target;
    std::string error;
    check(chast::inspect_receive_target(options, target, &error) && !target.exists,
          "a missing destination is reported as free without creating anything");
    check(!std::filesystem::exists(directory / "target-check"),
          "inspecting a missing destination leaves the tree untouched");

    std::error_code ignored;
    std::filesystem::create_directories(directory / "target-check", ignored);
    {
        std::ofstream output(directory / "target-check" / "probe.txt", std::ios::binary);
        output << "old";
    }
    check(chast::inspect_receive_target(options, target, &error) && target.exists &&
              !target.directory && target.size == 3 && target.modified_time > 0,
          "an existing destination reports its size and modification time for the prompt");
    chast::FileReceiveOptions directory_options = options;
    directory_options.relative_path.clear();
    directory_options.name = "target-check";
    target = chast::FileReceiveTarget{};
    check(chast::inspect_receive_target(directory_options, target, &error) &&
              target.exists && target.directory,
          "an existing directory destination is reported as a directory");
}

void test_part_isolation(const std::filesystem::path& directory) {
    const std::filesystem::path root = directory / "part-isolation";
    std::error_code ignored;
    std::filesystem::create_directories(root, ignored);
    const std::filesystem::path user_part = root / "backup.zip.part";
    {
        std::ofstream output(user_part, std::ios::binary);
        output << "user data";
    }

    const std::string content = "payload";
    chast::FileReceiveOptions options;
    options.directory = root.string();
    options.name = "backup.zip";
    options.size = content.size();
    options.sha256 = digest_of(content);
    options.allow_resume = false;
    uint64_t offset = 0;
    std::string error;
    std::unique_ptr<chast::FileReceiver> receiver =
        chast::FileReceiver::create(options, &offset, &error);
    check(receiver != nullptr, "a transfer starts beside a user file named <target>.part");
    if (receiver) {
        check(receiver->write(reinterpret_cast<const uint8_t*>(content.data()),
                              content.size(), &error),
              "the isolated transfer accepts its bytes");
        std::string final_path;
        check(receiver->finish(final_path, &error) &&
                  std::filesystem::path(final_path) == root / "backup.zip",
              "the transfer lands under its own name");
    }
    check(read_file(user_part) == "user data",
          "the user's <target>.part file survives untouched");
}

void test_partial_reparse(const std::filesystem::path& directory) {
    const std::filesystem::path root = directory / "reparse-root";
    const std::filesystem::path target = directory / "reparse-target";
    std::error_code ignored;
    std::filesystem::create_directories(root, ignored);
    std::filesystem::create_directories(target, ignored);
    const std::filesystem::path link = root / ".chast-partial";
    constexpr DWORD kAllowUnprivilegedCreate = 0x2;
    if (!CreateSymbolicLinkW(link.c_str(), target.c_str(),
                             SYMBOLIC_LINK_FLAG_DIRECTORY | kAllowUnprivilegedCreate)) {
        std::printf("skip partial reparse checks: cannot create a link here\n");
        return;
    }

    chast::FileReceiveOptions options;
    options.directory = root.string();
    options.name = "x.bin";
    options.size = 1;
    options.sha256 = digest_of("a");
    options.allow_resume = false;
    uint64_t offset = 0;
    std::string error;
    std::unique_ptr<chast::FileReceiver> receiver =
        chast::FileReceiver::create(options, &offset, &error);
    check(receiver == nullptr,
          "a reserved partial path that is a reparse point is refused");
    std::filesystem::remove(link, ignored);
    const auto alias = root / "alias";
    if (CreateSymbolicLinkW(alias.c_str(), target.c_str(),
                           SYMBOLIC_LINK_FLAG_DIRECTORY | kAllowUnprivilegedCreate)) {
        check(!chast::create_receive_directory(root.string(), "alias/clipboard-empty", &error) &&
                  !std::filesystem::exists(target / "clipboard-empty"),
              "empty clipboard directories do not follow a reparse point");
        std::filesystem::remove(alias, ignored);
    }
}

void test_browser(const std::filesystem::path& directory) {
    const std::filesystem::path root = directory / "browse";
    std::error_code ignored;
    std::filesystem::create_directories(root / "sub", ignored);
    {
        std::ofstream(root / "beta.bin", std::ios::binary) << "beta";
    }
    {
        std::ofstream(root / "alpha.txt", std::ios::binary) << "abc";
    }
    {
        std::ofstream(root / "sub" / "inner.txt", std::ios::binary) << "inner";
    }

    std::string full;
    bool is_directory = false;
    std::string error;
    check(chast::resolve_receive_path(root.string(), "", full, is_directory, error) ==
                  chast::FileCode::Ok &&
              is_directory && std::filesystem::equivalent(full, root),
          "the receive root resolves to itself and is a directory");
    check(chast::resolve_receive_path(root.string(), "sub", full, is_directory, error) ==
                  chast::FileCode::Ok &&
              is_directory && std::filesystem::equivalent(full, root / "sub"),
          "a subdirectory resolves and is reported as a directory");
    check(chast::resolve_receive_path(root.string(), "sub/inner.txt", full, is_directory,
                                      error) == chast::FileCode::Ok &&
              !is_directory &&
              std::filesystem::equivalent(full, root / "sub" / "inner.txt"),
          "a nested file resolves and is reported as a file");
    check(chast::resolve_receive_path(root.string(), "../outside", full, is_directory,
                                      error) == chast::FileCode::Refused,
          "a traversal is refused before touching the file system");
    check(chast::resolve_receive_path(root.string(), "/etc/passwd", full, is_directory,
                                      error) == chast::FileCode::Refused,
          "an absolute path is refused");
    check(chast::resolve_receive_path(root.string(), "missing.txt", full, is_directory,
                                      error) == chast::FileCode::NotFound,
          "a missing file reports NotFound");
    check(chast::resolve_receive_path(root.string(), "alpha.txt/inner", full, is_directory,
                                      error) == chast::FileCode::NotFound,
          "a file used as a directory reports NotFound");

    chast::FileListResult list;
    list.request_id = 3;
    chast::list_receive_directory(root.string(), "", list);
    check(list.code == chast::FileCode::Ok && !list.truncated && list.entries.size() == 3,
          "the root lists every entry without truncation");
    check(list.entries.size() == 3 && list.entries[0].name == "sub" &&
              list.entries[0].directory && list.entries[1].name == "alpha.txt" &&
              !list.entries[1].directory && list.entries[1].size == 3 &&
              list.entries[1].modified_ms != 0 && list.entries[2].name == "beta.bin" &&
              list.entries[2].size == 4,
          "directories come first, then files sorted by name with sizes and mtimes");

    {
        std::ofstream(root / "hidden.txt", std::ios::binary) << "hide";
        std::filesystem::create_directories(root / "hidden-dir", ignored);
        check(SetFileAttributesW((root / "hidden.txt").c_str(), FILE_ATTRIBUTE_HIDDEN) != 0 &&
                  SetFileAttributesW((root / "hidden-dir").c_str(), FILE_ATTRIBUTE_HIDDEN) != 0,
              "the test can mark entries hidden");
    }
    chast::list_receive_directory(root.string(), "", list);
    check(list.code == chast::FileCode::Ok && list.entries.size() == 3 &&
              list.entries[0].name == "sub" && list.entries[1].name == "alpha.txt" &&
              list.entries[2].name == "beta.bin",
          "hidden entries are not listed by default");
    chast::list_receive_directory(root.string(), "", list, {}, true);
    check(list.code == chast::FileCode::Ok && list.entries.size() == 5 &&
              list.entries[0].name == "hidden-dir" && list.entries[0].directory &&
              list.entries[1].name == "sub" && list.entries[4].name == "hidden.txt" &&
              list.entries[4].size == 4,
          "the hidden-entry view lists them in the same order");

    chast::list_receive_directory(root.string(), "sub", list);
    check(list.code == chast::FileCode::Ok && list.entries.size() == 1 &&
              list.entries[0].name == "inner.txt" && list.entries[0].size == 5,
          "a subdirectory lists its own files only");

    chast::list_receive_directory(root.string(), "missing", list);
    check(list.code == chast::FileCode::NotFound && !list.reason.empty(),
          "listing a missing directory reports NotFound with a reason");

    chast::list_receive_directory(root.string(), "alpha.txt", list);
    check(list.code == chast::FileCode::NotFound,
          "listing a file reports NotFound instead of entries");

    const std::filesystem::path link = root / "escape";
    constexpr DWORD kAllowUnprivilegedCreate = 0x2;
    if (CreateSymbolicLinkW(link.c_str(), directory.c_str(),
                            SYMBOLIC_LINK_FLAG_DIRECTORY | kAllowUnprivilegedCreate)) {
        chast::list_receive_directory(root.string(), "", list);
        bool listed = false;
        for (const chast::FileListEntry& entry : list.entries) {
            listed = listed || entry.name == "escape";
        }
        check(!listed, "a reparse point is not listed");
        check(chast::resolve_receive_path(root.string(), "escape", full, is_directory,
                                          error) == chast::FileCode::Refused,
              "a reparse point is refused while resolving");
        std::filesystem::remove(link, ignored);
    } else {
        std::printf("skip reparse-point checks: cannot create a link here\n");
    }

    check(chast::apply_file_operation(root.string(), chast::FileOperation::MakeDirectory,
                                      "fresh", "", error) == chast::FileCode::Ok &&
              std::filesystem::is_directory(root / "fresh"),
          "creating a folder lands below the root");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::MakeDirectory,
                                      "fresh", "", error) == chast::FileCode::Refused,
          "creating an existing folder is refused");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Rename, "fresh",
                                      "renamed", error) == chast::FileCode::Ok &&
              std::filesystem::is_directory(root / "renamed") &&
              !std::filesystem::exists(root / "fresh"),
          "a rename moves the entry inside its own folder");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Rename, "renamed",
                                      "alpha.txt", error) == chast::FileCode::Refused,
          "a rename onto an occupied name is refused");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Rename,
                                      "sub/inner.txt", "sub/inner2.txt", error) ==
              chast::FileCode::Refused,
          "a rename new name cannot carry a separator");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Remove,
                                      "renamed", "", error) == chast::FileCode::Ok &&
              !std::filesystem::exists(root / "renamed"),
          "an empty folder is removed");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Remove, "sub", "",
                                      error) == chast::FileCode::Refused,
          "a non-empty folder is refused");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Remove,
                                      "alpha.txt", "", error) == chast::FileCode::Ok &&
              !std::filesystem::exists(root / "alpha.txt"),
          "a file is removed");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Remove,
                                      "../outside", "", error) == chast::FileCode::Refused &&
              chast::apply_file_operation(root.string(), chast::FileOperation::Remove,
                                          "missing.txt", "", error) ==
                  chast::FileCode::NotFound,
          "operations cannot leave the root and report missing paths");

    std::filesystem::create_directories(root / "tree" / "nested" / "deeper");
    {
        std::ofstream(root / "tree" / "one.txt") << "one";
        std::ofstream(root / "tree" / "nested" / "two.txt") << "two";
        std::ofstream(root / "tree" / "nested" / "deeper" / "three.txt") << "three";
    }
    check(chast::apply_file_operation(root.string(), chast::FileOperation::Remove, "tree", "",
                                      error) == chast::FileCode::Refused,
          "a non-empty folder still refuses the single-entry removal");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::RemoveTree, "tree", "",
                                      error) == chast::FileCode::Ok &&
              !std::filesystem::exists(root / "tree"),
          "a recursive removal deletes files and empty folders bottom-up");
    check(chast::apply_file_operation(root.string(), chast::FileOperation::RemoveTree,
                                      "missing-tree", "", error) == chast::FileCode::NotFound,
          "a recursive removal of a missing path reports NotFound");

    std::filesystem::create_directories(root / "locked");
    {
        std::ofstream(root / "locked" / "held.txt") << "held";
    }
    const std::filesystem::path held = root / "locked" / "held.txt";
    SetFileAttributesW(held.c_str(), FILE_ATTRIBUTE_READONLY);
    check(chast::apply_file_operation(root.string(), chast::FileOperation::RemoveTree, "locked",
                                      "", error) == chast::FileCode::Refused &&
              std::filesystem::exists(root / "locked") && std::filesystem::exists(held),
          "a read-only entry refuses the tree before anything is deleted");
    SetFileAttributesW(held.c_str(), FILE_ATTRIBUTE_NORMAL);
    check(chast::apply_file_operation(root.string(), chast::FileOperation::RemoveTree, "locked",
                                      "", error) == chast::FileCode::Ok &&
              !std::filesystem::exists(root / "locked"),
          "the same tree is removed once the read-only attribute is cleared");

    {
        std::ofstream(root / "single.txt") << "single";
    }
    check(chast::apply_file_operation(root.string(), chast::FileOperation::RemoveTree,
                                      "single.txt", "", error) == chast::FileCode::Refused &&
              std::filesystem::exists(root / "single.txt"),
          "a recursive removal refuses a plain file");

    const std::filesystem::path link_target = directory / "link-target";
    const std::filesystem::path tree_link = root / "linked" / "escape";
    std::filesystem::create_directories(link_target);
    {
        std::ofstream(link_target / "keep.txt") << "keep";
    }
    std::filesystem::create_directories(root / "linked");
    if (CreateSymbolicLinkW(tree_link.c_str(), link_target.c_str(),
                            SYMBOLIC_LINK_FLAG_DIRECTORY | kAllowUnprivilegedCreate)) {
        check(chast::apply_file_operation(root.string(), chast::FileOperation::RemoveTree,
                                          "linked", "", error) == chast::FileCode::Refused &&
                  std::filesystem::exists(link_target / "keep.txt") &&
                  std::filesystem::exists(tree_link),
              "a reparse point inside the tree refuses the removal and keeps its target");
        std::filesystem::remove(tree_link, ignored);
        std::filesystem::remove(root / "linked", ignored);
    } else {
        std::filesystem::remove(root / "linked", ignored);
        std::printf("skip recursive reparse checks: cannot create a link here\n");
    }
    std::filesystem::remove_all(link_target, ignored);
}

void test_directory_pages(const std::filesystem::path& directory) {
    const auto root = directory / "pages";
    std::filesystem::create_directories(root);
    std::vector<chast::FileListEntry> expected;
    for (int i = 0; i < 2061; ++i) {
        char name[24]{};
        const bool folder = i < 1030;
        std::snprintf(name, sizeof(name), "%c%04d", folder ? 'd' : 'f', i);
        if (folder) std::filesystem::create_directory(root / name);
        else std::ofstream(root / name, std::ios::binary).put('x');
        expected.push_back({name, folder ? 0ull : 1ull, 0, folder});
    }
    chast::FileListResult page;
    page.request_id = 17;
    std::vector<chast::FileListEntry> received;
    int pages = 0;
    do {
        chast::list_receive_directory(root.string(), "", page, page.next_cursor);
        check(page.code == chast::FileCode::Ok && page.request_id == 17 &&
                  page.entries.size() <= chast::kMaxFileListEntries,
              "directory pagination returns bounded successful pages");
        received.insert(received.end(), page.entries.begin(), page.entries.end());
        if (++pages == 1 && !page.entries.empty()) {
            // Removing the continuation entry and inserting before it must
            // not shift the next page, as an offset would.
            std::filesystem::remove(root / page.entries.back().name);
            std::filesystem::create_directory(root / "before-the-cursor");
        }
        if (!page.truncated) break;
        check(!page.next_cursor.empty() && page.next_cursor == chast::file_list_cursor(page.entries.back()),
              "continued directory pages expose the final entry key");
    } while (pages < 5);
    bool same = received.size() == expected.size();
    for (size_t i = 0; same && i < expected.size(); ++i)
        same = received[i].name == expected[i].name && received[i].directory == expected[i].directory && received[i].size == expected[i].size;
    check(same && pages == 3 && !page.truncated && page.next_cursor.empty(),
          "three pages cross the directory/file boundary without omissions or duplicates after earlier entries change");
    chast::list_receive_directory(root.string(), "", page, "f:../outside");
    check(page.code == chast::FileCode::Refused && page.entries.empty() && page.next_cursor.empty(),
          "invalid continuation keys cannot escape the share or expose an old page");
}

void test_share_roots(const std::filesystem::path& directory) {
    std::error_code ignored;
    const std::filesystem::path a = directory / "shares-a";
    const std::filesystem::path b = directory / "shares-b";
    std::filesystem::create_directories(a / "docs", ignored);
    std::filesystem::create_directories(b / "docs", ignored);
    const std::string docs_a = (a / "docs").string();
    const std::string docs_b = (b / "docs").string();

    std::vector<chast::FileShareRoot> shares =
        chast::make_file_share_roots({"C:\\", "relative-folder", " " + docs_a + " ",
                                      docs_a, docs_b});
    check(shares.size() == 3 && shares[0].name == "C" && shares[1].name == "docs" &&
              shares[2].name == "docs (2)",
          "share aliases name drives, dedupe paths and suffix name collisions");
    check(shares.size() == 3 &&
              _wcsicmp(std::filesystem::path(shares[1].path).c_str(),
                       (a / "docs").c_str()) == 0 &&
              _wcsicmp(std::filesystem::path(shares[2].path).c_str(),
                       (b / "docs").c_str()) == 0,
          "each alias maps back to its absolute folder");
    check(chast::make_file_share_roots({}).empty(), "no configured shares means no aliases");
    check(chast::make_file_share_roots({(directory / ".chast-partial").string()}).empty(),
          "the reserved partial directory never becomes a share alias");

    std::vector<std::string> many;
    for (int i = 0; i < static_cast<int>(chast::kMaxFileShares) + 2; ++i) {
        many.push_back("C:\\chast-share-" + std::to_string(i));
    }
    check(chast::make_file_share_roots(many).size() == chast::kMaxFileShares,
          "share aliases stop at the configured maximum");

    chast::FileListResult list;
    list.request_id = 9;
    chast::list_file_share_roots(shares, list);
    check(list.code == chast::FileCode::Ok && list.request_id == 9 && !list.truncated &&
              list.next_cursor.empty() && list.entries.size() == 3 &&
              list.entries[0].name == "C" && list.entries[0].directory &&
              list.entries[1].name == "docs" && list.entries[1].directory &&
              list.entries[2].name == "docs (2)",
          "the top-level share list is sorted, directory-only and never paged");
    chast::list_file_share_roots(shares, list, "d:docs");
    check(list.code == chast::FileCode::Refused && list.entries.empty() &&
              list.next_cursor.empty() && !list.reason.empty(),
          "the share list refuses a continuation cursor");

    const std::string fallback = (directory / "receive").string();
    std::string root;
    std::string relative;
    std::string error;
    check(chast::split_file_share_path(shares, fallback, "docs", root, relative, error) ==
                  chast::FileCode::Ok &&
              relative.empty() &&
              _wcsicmp(std::filesystem::path(root).c_str(), (a / "docs").c_str()) == 0,
          "a bare alias maps to its share root");
    check(chast::split_file_share_path(shares, fallback, "DOCS/report 2026.txt", root,
                                       relative, error) == chast::FileCode::Ok &&
              relative == "report 2026.txt",
          "aliases match case-insensitively and keep the remainder relative");
    check(chast::split_file_share_path(shares, fallback, "", root, relative, error) ==
              chast::FileCode::Refused,
          "an empty path is refused while shares exist");
    check(chast::split_file_share_path(shares, fallback, "/docs", root, relative, error) ==
              chast::FileCode::Refused &&
              chast::split_file_share_path(shares, fallback, "C:/docs", root, relative, error) ==
                  chast::FileCode::Refused &&
              chast::split_file_share_path(shares, fallback, "docs/..", root, relative, error) ==
                  chast::FileCode::Refused,
          "absolute, drive-letter and dot-dot paths are refused");
    check(chast::split_file_share_path(shares, fallback, "unknown/x", root, relative, error) ==
                  chast::FileCode::NotFound &&
              !error.empty(),
          "an unknown alias reports NotFound with a reason");
    check(chast::split_file_share_path({}, fallback, "anything/here", root, relative, error) ==
                  chast::FileCode::Ok &&
              root == fallback && relative == "anything/here",
          "without configured shares the path passes straight to the receive folder");
}

}  // namespace

int main() {
    wchar_t temp[MAX_PATH];
    const DWORD length = GetTempPathW(MAX_PATH, temp);
    std::filesystem::path directory;
    if (length > 0) {
        directory = std::filesystem::path(temp) /
                    ("chast-file-transfer-test-" + std::to_string(GetCurrentProcessId()));
    }
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory, ignored);

    test_sanitize();
    test_sanitize_directory();
    if (!directory.empty()) {
        test_sha256_file(directory);
        test_source_reader(directory);
        test_source_worker_cleanup(directory);
        test_source_close_in_flight(directory);
        test_cleanup_results(directory, false);
        test_cleanup_results(directory, true);
        test_cleanup_new_generation(directory);
        test_late_discard(directory);
        test_filesystem_pending_delete(directory);
        test_cleanup_replaced_identity(directory);
        test_legacy_and_cancelled_resume(directory);
        test_receiver(directory);
        test_nested_receiver(directory);
        test_receive_target(directory);
        std::string directory_error;
        check(chast::create_receive_directory(directory.string(), "empty-tree/leaf", &directory_error) &&
                  std::filesystem::is_empty(directory / "empty-tree" / "leaf"),
              "metadata-only clipboard directory is created without a data file");
        check(!chast::create_receive_directory(directory.string(), "../escape", &directory_error) &&
                  !chast::create_receive_directory(directory.string(), "CON", &directory_error) &&
                  !chast::create_receive_directory(directory.string(), "trailing.", &directory_error),
              "clipboard directory rejects escaping and silently renamed paths");
        test_part_isolation(directory);
        test_partial_reparse(directory);
        test_browser(directory);
        test_share_roots(directory);
        test_directory_pages(directory);
    } else {
        std::printf("FAIL could not create a temp directory\n");
        ++failures;
    }
    std::filesystem::remove_all(directory, ignored);

    if (failures != 0) {
        std::printf("file transfer checks FAILED (%d)\n", failures);
        return 1;
    }
    std::printf("file transfer checks passed\n");
    return 0;
}
