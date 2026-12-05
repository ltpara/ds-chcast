#pragma once

#include <functional>
#include <memory>
#include "chast/clipboard.h"
#include "chast/clipboard_virtual.h"

namespace chast {

struct ClipboardBackend {
    // Callbacks run on a worker and must own the state they capture. They may
    // finish after the endpoint is destroyed. Empty callbacks use Win32.
    std::function<ClipboardReadState(ClipboardContent&)> read;
    std::function<ClipboardReadState(std::vector<std::string>&)> read_files;
    std::function<bool(const ClipboardContent&)> write;
    std::function<bool(const std::vector<std::string>&)> write_files;
    std::function<bool(std::shared_ptr<ClipboardVirtualFiles>)> write_virtual_files;
};

struct ClipboardSnapshot {
    ClipboardReadState state = ClipboardReadState::Failed;
    bool has_files = false;
    ClipboardContent content;
    std::vector<ClipboardFileEntry> entries;
    std::vector<std::string> paths;
    std::shared_ptr<ClipboardVirtualFiles> local_files;
    std::string error;
};

// One persistent executor serializes all clipboard I/O for an endpoint. It
// owns its callbacks independently of that endpoint; cancellation discards
// queued work/results without joining an uninterruptible Windows read.
class ClipboardWorker {
    struct State;
public:
    enum class Operation { Read, Write, WriteFiles, WriteVirtualFiles };
    struct Result {
        Operation operation = Operation::Read;
        uint64_t epoch = 0;
        ClipboardSnapshot snapshot;
        bool written = false;
    };
    // Observes the backend call cancelled by one generation. It survives the
    // endpoint and never joins an uninterruptible clipboard callback. A new
    // generation's work cannot make an old cancellation pending again.
    class Cancellation {
    public:
        bool complete() const;
    private:
        friend class ClipboardWorker;
        std::weak_ptr<State> state_;
        uint64_t generation_ = 0;
    };
    explicit ClipboardWorker(ClipboardBackend backend);
    ~ClipboardWorker();
    ClipboardWorker(const ClipboardWorker&) = delete;
    ClipboardWorker& operator=(const ClipboardWorker&) = delete;
    bool Read(uint64_t epoch);
    bool Write(uint64_t epoch, const ClipboardContent& content);
    bool WriteFiles(uint64_t epoch, const std::vector<std::string>& paths);
    bool WriteVirtualFiles(uint64_t epoch, std::shared_ptr<ClipboardVirtualFiles> files);
    bool Take(Result& result);
    void Cancel();
    Cancellation CancelAndObserve();
    void SetBackend(ClipboardBackend backend);

private:
    std::shared_ptr<State> state_;
    bool Submit(Operation operation, uint64_t epoch, const ClipboardContent& content,
                const std::vector<std::string>& paths, std::shared_ptr<ClipboardVirtualFiles> files = {});
};

} // namespace chast
