// Synthetic desktop APIs and isolated backup files; never changes wallpaper.
#include "../src/host/shared_wallpaper.h"
#include "test_workdir.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <stdexcept>

using namespace chast;

namespace {
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) throw std::runtime_error(message);
}
struct Desktop {
    std::mutex mutex;
    std::wstring current = L"original.jpg";
    bool query_failed = false, restore_failed = false, partial_remove = false;
    unsigned creations = 0, changes = 0;
    WallpaperPlatform platform() {
        return {
            [this](std::wstring& out, std::string* error) {
                std::lock_guard lock(mutex);
                if (query_failed) { if (error) *error = "synthetic wallpaper query failure"; return false; }
                out = current; return true;
            },
            [this](const std::wstring& value, std::string* error) {
                std::lock_guard lock(mutex);
                if (!value.empty() && restore_failed) { if (error) *error = "synthetic wallpaper restore failure"; return false; }
                current = value; ++changes;
                if (value.empty() && partial_remove) { if (error) *error = "synthetic partial removal"; return false; }
                return true;
            }, {}};
    }
};
void run(const std::filesystem::path& root) {
    const auto backup = root / "wallpaper.state";
    Desktop desktop;
    SharedWallpaper pool;
    auto factory = [&](std::string* error) {
        ++desktop.creations;
        return create_wallpaper_removal(backup.string(), error, desktop.platform());
    };
    std::string error;
    auto first = pool.acquire(factory, &error), second = pool.acquire(factory, &error);
    check(first && second && desktop.creations == 1 && desktop.current.empty(),
          "concurrent wallpaper leases preserve one original baseline");
    check(!pool.acquire_observed([](std::string*) { return std::shared_ptr<IObservedWallpaperRemoval>{}; }, &error),
          "a durable lease cannot silently adopt an active legacy wallpaper baseline");
    auto first_result = first->observe(), second_result = second->observe();
    check(!first_result.complete() && !first_result.retry(), "an active lease cannot trigger a restore");
    first.reset();
    check(first_result.complete() && !first_result.status().restoration_required && desktop.current.empty(),
          "the first viewer leaves without restoring under another viewer");
    desktop.restore_failed = true;
    check(!second->restore(&error) && !second_result.complete() && std::filesystem::exists(backup),
          "the last lease retains failed restoration and its backup");
    const auto attempts = second_result.status().restore_attempts;
    second.reset();
    check(second_result.status().restore_attempts == attempts, "lease destruction cannot hide a second unobserved restore attempt");
    check(!pool.acquire(factory, &error), "a new baseline cannot replace an unresolved old restore");
    desktop.restore_failed = false;
    check(second_result.retry() && second_result.complete() && desktop.current == L"original.jpg" &&
              !std::filesystem::exists(backup), "a retained result retries and verifies successful restoration");
    check(first_result.complete() && !first_result.status().restoration_required,
          "later restoration does not reopen another viewer's completed lease result");

    auto changed = pool.acquire(factory, &error);
    auto changed_result = changed->observe();
    desktop.current = L"operator-new.jpg";
    const auto changes = desktop.changes;
    check(changed->restore(&error) && changed_result.complete() && changed_result.status().external_change &&
              !changed_result.status().restored && desktop.current == L"operator-new.jpg" && desktop.changes == changes,
          "external wallpaper changes are preserved and reported skipped, never restored");

    auto unknown = pool.acquire(factory, &error);
    auto unknown_result = unknown->observe();
    desktop.query_failed = true;
    check(!unknown->restore(&error) && !unknown_result.complete() && std::filesystem::exists(backup),
          "an unreadable live desktop cannot authorize restoration or backup deletion");
    desktop.query_failed = false;
    check(unknown_result.retry() && unknown_result.complete(), "a verified later query permits pending restoration");

    desktop.partial_remove = desktop.restore_failed = true;
    auto partial = pool.acquire(factory, &error);
    check(partial && !error.empty() && std::filesystem::exists(backup),
          "a partial failed removal retains an actual restore owner and mapping");
    const auto partial_result = partial->observe();
    check(!partial->restore(&error) && !partial_result.complete(), "partial-removal effects remain pending until recovery");
    desktop.partial_remove = desktop.restore_failed = false;
    check(partial_result.retry() && partial_result.complete(), "partial-removal recovery restores the owned original state");
}
} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const auto root = chast_test::scratch_directory("chast-wallpaper-lease");
    if (root.empty()) return 1;
    int result = 0;
    try { run(root); } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); result = 1; }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    return result;
}
