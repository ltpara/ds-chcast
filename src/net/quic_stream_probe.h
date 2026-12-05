#pragma once

#include <chrono>
#include <cstddef>
#include <memory>

namespace chast {
class QuicSession;
namespace detail {
// Private regression fixture: sends three prefix bytes on a real auxiliary
// stream, so the peer must retain it as unclassified until it is aborted.
class QuicAuxiliaryStreamProbe {
public:
    static std::unique_ptr<QuicAuxiliaryStreamProbe> open(QuicSession& session);
    static size_t pending(QuicSession& session);
    ~QuicAuxiliaryStreamProbe();
    bool abort_and_wait(std::chrono::milliseconds timeout);
private:
    QuicAuxiliaryStreamProbe();
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace detail
} // namespace chast
