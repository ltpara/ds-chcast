#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/file_receive_observer.h"
#include "chast/file_cleanup.h"
#include <filesystem>
#include <span>

namespace chast {
namespace detail {
struct ReceiveResumeRevocation {
    std::atomic<bool> closed{false};
    // Installed once, before the first native owner is created.
    std::function<bool()> cancelled;
    bool admitted() const {
        if (closed.load()) return false;
        try { return !cancelled || !cancelled(); } catch (...) { return false; }
    }
};
}
class ControlCleanupReceiveResume;
struct FileReceiveResumeCheckpoint {
    FileReceiveOfferBinding offer;
    std::string session, file_object;
    uint64_t resource = 0, file_resource = 0, ordinal = 0, offset = 0, flush_sequence = 0;
    std::array<uint8_t, 32> prefix_digest{};
    std::vector<uint8_t> evidence;
};
// The transport library consumes this sealed owner through virtual calls;
// it does not link to the host's journal/security implementation. Only the
// real separately authorized resume owner can construct this interface.
class IResumedFileReceive {
    friend class ControlCleanupReceiveResume;
    IResumedFileReceive() = default;
public:
    virtual ~IResumedFileReceive() = default;
    IResumedFileReceive(const IResumedFileReceive&) = delete;
    IResumedFileReceive& operator=(const IResumedFileReceive&) = delete;
    virtual const ControlCleanupContext& context() const = 0;
    virtual const FileReceiveOfferBinding& offer() const = 0;
    virtual bool bind_receiver(const FileReceiveOfferBinding&, const std::filesystem::path& parent, std::function<bool()> cancelled, std::string*) = 0;
    virtual bool start(std::string*) = 0;
    virtual bool write(uint64_t, std::span<const uint8_t>, std::string*) = 0;
    virtual bool checkpoint(FileReceiveResumeCheckpoint&, std::string*) = 0;
    virtual bool finish(std::string*) = 0;
    virtual bool publish(std::string& final_path, std::string*) = 0;
    virtual bool cleanup(std::string*) = 0;
    virtual void close_admission() = 0;
    virtual FileCleanupStatus cleanup_status() const = 0;
    virtual uint64_t offset() const = 0;
};
} // namespace chast
