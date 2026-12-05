#pragma once

#include "chast/clipboard_virtual.h"
#include <memory>
#include <functional>

namespace chast {
class QuicSession;

// Session-thread pump with a separate disk reader. COM readers keep only the
// remote offer's shared state, never a raw QuicSession or host/viewer pointer.
class ClipboardFileChannel {
public:
    class Cancellation {
    public:
        bool complete() const { return !pending_ || !pending_(); }
    private:
        friend class ClipboardFileChannel;
        std::function<bool()> pending_;
    };
    ClipboardFileChannel();
    ~ClipboardFileChannel();
    void SetLocal(uint64_t generation, std::shared_ptr<ClipboardVirtualFiles> files);
    void ClearLocal();
    std::shared_ptr<ClipboardVirtualFiles> Receive(uint64_t generation,
                                                 std::vector<ClipboardFileEntry> entries);
    void CancelRemote();
    // Cancels both directions and observes reads already inside a backend.
    // The token outlives this channel without owning it; later generations
    // cannot make a completed cancellation pending again.
    Cancellation CancelAndObserve();
    void Poll(QuicSession& session, bool sending, bool receiving);
private:
    struct State;
    class Remote;
    std::shared_ptr<State> state_;
    std::shared_ptr<ClipboardVirtualFiles> local_;
    std::shared_ptr<Remote> remote_;
    std::vector<std::weak_ptr<Remote>> cancelled_remotes_;
    uint64_t local_generation_ = 0;
    uint64_t forget_generation_ = 0;
    uint32_t next_request_ = 1;
};
}
