#pragma once

#include "chast/clipboard_worker.h"
#include "chast/file_cleanup.h"
#include <filesystem>

namespace chast {

// A tree created for one clipboard list. Its directory and ancestors remain
// pinned until cleanup; the result survives a departing host/viewer worker.
class ClipboardStaging : public std::enable_shared_from_this<ClipboardStaging> {
    struct State;
public:
    static std::shared_ptr<ClipboardStaging> create(const std::filesystem::path& base,
        std::string* error, std::function<bool(const std::filesystem::path&)> after_create = {});
    ~ClipboardStaging();
    const std::string& directory() const;
    void add_receiver(FileCleanupObservation receiver);
    void retire(ClipboardWorker::Cancellation publication = {});
    FileCleanupObservation observe() const;
private:
    explicit ClipboardStaging(std::shared_ptr<State> state) : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

} // namespace chast
