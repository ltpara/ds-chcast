#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include "chast/clipboard_staging.h"
#include "test_workdir.h"
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace {
using namespace std::chrono_literals;
int failures = 0;
void check(bool ok, const char* label) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", label);
    if (!ok) ++failures;
}
bool until(const std::function<bool()>& predicate) {
    const auto end = std::chrono::steady_clock::now() + 8s;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < end);
    return predicate();
}
std::filesystem::path path_of(const std::string& utf8) {
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}
// Mount points need no symbolic-link privilege. Keep this fixture inside the
// test's private tree, as in machine_state_security_test.cc.
bool junction(const std::filesystem::path& link, const std::filesystem::path& target) {
    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    const HANDLE directory = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE) return false;
    const auto print = target.wstring(), substitute = L"\\??\\" + print;
    const size_t sub_bytes = substitute.size() * sizeof(wchar_t), print_bytes = print.size() * sizeof(wchar_t);
    std::vector<uint8_t> buffer(16 + sub_bytes + print_bytes + 2 * sizeof(wchar_t), 0);
    *reinterpret_cast<ULONG*>(buffer.data()) = IO_REPARSE_TAG_MOUNT_POINT;
    *reinterpret_cast<USHORT*>(buffer.data() + 4) = static_cast<USHORT>(buffer.size() - 8);
    *reinterpret_cast<USHORT*>(buffer.data() + 10) = static_cast<USHORT>(sub_bytes);
    *reinterpret_cast<USHORT*>(buffer.data() + 12) = static_cast<USHORT>(sub_bytes + sizeof(wchar_t));
    *reinterpret_cast<USHORT*>(buffer.data() + 14) = static_cast<USHORT>(print_bytes);
    std::memcpy(buffer.data() + 16, substitute.c_str(), sub_bytes + sizeof(wchar_t));
    std::memcpy(buffer.data() + 16 + sub_bytes + sizeof(wchar_t), print.c_str(), print_bytes + sizeof(wchar_t));
    DWORD returned = 0;
    const bool linked = DeviceIoControl(directory, FSCTL_SET_REPARSE_POINT, buffer.data(),
        static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(directory);
    return linked;
}
struct Publication {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered = false, released = false, had_file = false;
};
void blocked_cleanup(const std::filesystem::path& base) {
    std::string error;
    auto stage = chast::ClipboardStaging::create(base, &error);
    check(stage != nullptr, "create a pinned staging directory");
    if (!stage) { std::printf("%s\n", error.c_str()); return; }
    const auto root = path_of(stage->directory());
    const auto file = root / "copied.bin";
    { std::ofstream output(file); output << "clipboard payload"; }
    check(!MoveFileExW(root.c_str(), (base / "replacement").c_str(), 0),
        "the active staging root cannot be renamed beneath its owner");

    auto receiver = std::make_shared<chast::detail::FileCleanupResult>();
    receiver->status.observed = true;
    stage->add_receiver(chast::FileCleanupObservation(receiver));
    auto publication = std::make_shared<Publication>();
    chast::ClipboardBackend backend;
    backend.write_files = [publication, file](const auto&) {
        std::unique_lock lock(publication->mutex);
        publication->entered = true; publication->wake.notify_all();
        publication->wake.wait(lock, [&] { return publication->released; });
        publication->had_file = std::filesystem::exists(file);
        return true;
    };
    auto worker = std::make_unique<chast::ClipboardWorker>(std::move(backend));
    check(worker->WriteFiles(1, {stage->directory()}) && until([&] {
        std::lock_guard lock(publication->mutex); return publication->entered;
    }), "a real background publication callback is held");
    const auto observation = stage->observe();
    stage->retire(worker->CancelAndObserve());
    stage.reset(); worker.reset();
    std::this_thread::sleep_for(100ms);
    check(!observation.complete() && observation.status().cleanup_attempts == 0 && std::filesystem::exists(file),
        "endpoint departure cannot delete files while publication is in flight");
    { std::lock_guard lock(publication->mutex); publication->released = true; publication->wake.notify_all(); }
    check(until([&] { std::lock_guard lock(publication->mutex); return publication->had_file; }),
        "cancelled publication can finish with its staged file still present");
    std::this_thread::sleep_for(100ms);
    check(observation.status().cleanup_attempts == 0 && std::filesystem::exists(file),
        "publication completion alone cannot erase a live receiver's tree");
    const HANDLE held = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(held != INVALID_HANDLE_VALUE, "hold a real file handle that refuses deletion");
    {
        std::lock_guard lock(receiver->mutex);
        auto& status = receiver->status;
        status.cleanup_requested = status.calls_drained = status.file_closed = status.hash_closed = true;
    }
    check(until([&] { return observation.status().cleanup_attempts > 0 && !observation.status().error.empty(); }) &&
        !observation.complete() && std::filesystem::exists(root),
        "a filesystem deletion failure remains observable after the endpoint died");
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    check(until([&] { return observation.complete(); }) && !std::filesystem::exists(root) &&
        observation.status().disposition == chast::FileCleanupDisposition::Removed,
        "the independent owner retries and confirms actual directory removal");
    auto next = chast::ClipboardStaging::create(base, &error);
    check(next && next->directory() != root.string() && observation.complete(),
        "a new list cannot reopen an old cleanup result");
    if (next) {
        const auto next_result = next->observe(); next->retire(); next.reset();
        check(until([&] { return next_result.complete(); }), "the next list removes its own directory");
    }
}
void reparse_cleanup(const std::filesystem::path& base) {
    std::string error;
    auto stage = chast::ClipboardStaging::create(base, &error);
    check(stage != nullptr, "create staging for a reparse boundary check");
    if (!stage) return;
    const auto root = path_of(stage->directory());
    const auto target = base / "external";
    std::filesystem::create_directory(target);
    { std::ofstream output(target / "keep.bin"); output << "external"; }
    const auto link = root / "alias";
    const bool linked = junction(link, target);
    check(linked, "create an actual isolated directory junction without symbolic-link privilege");
    if (!linked) {
        const auto result = stage->observe(); stage->retire();
        check(until([&] { return result.complete(); }), "failed fixture retains plain staging cleanup"); return;
    }
    const auto result = stage->observe(); stage->retire(); stage.reset();
    check(until([&] { return result.status().error.find("reparse point") != std::string::npos; }) &&
        !result.complete() && std::filesystem::exists(target / "keep.bin"),
        "cleanup refuses a substituted directory and preserves its external target");
    check(RemoveDirectoryW(link.c_str()), "remove only the test's reparse entry");
    check(until([&] { return result.complete(); }) && std::filesystem::exists(target / "keep.bin"),
        "retry resolves the owned tree without traversing the removed link");
}
void created_but_unverified(const std::filesystem::path& base) {
    for (const bool fail_open : {false, true}) {
        std::string error; std::filesystem::path created; HANDLE held = INVALID_HANDLE_VALUE;
        {
            auto stage = chast::ClipboardStaging::create(base, &error, [&](const auto& path) {
                created = path;
                if (!fail_open) return false;
                held = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                return true;
            });
            check(stage && !error.empty() && std::filesystem::is_directory(created),
                "successful directory creation followed by preparation/open failure returns its original pending owner");
            if (fail_open) check(held != INVALID_HANDLE_VALUE, "a real exclusive directory handle makes the original open fail");
            if (stage) {
                auto result = stage->observe(); stage->retire(); stage.reset();
                check(!result.complete() && !result.status().retryable && result.status().cleanup_requested &&
                    !result.status().error.empty() && !result.retry() && std::filesystem::is_directory(created),
                    "an unverified legacy directory remains observable and is never deleted through a guessed path");
            }
            if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        }
        // The fixture owns this isolated path. This is test cleanup, not an
        // operator recovery proof and not a retry by the unknown original owner.
        if (!created.empty()) check(RemoveDirectoryW(created.c_str()) != FALSE, "remove only the fixture's unverified isolated directory");
    }
}
} // namespace
int main() {
    const auto base = chast_test::scratch_directory("chast-clipboard-staging");
    if (base.empty()) return 1;
    blocked_cleanup(base);
    reparse_cleanup(base);
    created_but_unverified(base);
    std::error_code ignored; std::filesystem::remove_all(base, ignored);
    return failures ? 1 : 0;
}
