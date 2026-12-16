#pragma once

#include "rsp.hpp"

#include <cstdint>
#include <atomic>
#include <thread>

namespace bitling::daemon {

// Opt-in RSP TCP endpoint restricted to the local host.
class RspListener {
public:
    RspListener(bitling::RspCallbacks callbacks, std::uint16_t port);
    ~RspListener();

    RspListener(const RspListener&) = delete;
    RspListener& operator=(const RspListener&) = delete;

    void start();
    void stop();
    std::uint16_t port() const noexcept;

private:
    void acceptLoop();

    bitling::RspCallbacks callbacks_;
    std::uint16_t requestedPort_;
    std::uint16_t boundPort_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<int> activeClient_{-1};
    int listener_ = -1;
    std::thread thread_;
};

} // namespace bitling::daemon
