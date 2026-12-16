#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace bitling::daemon {

// Explicit host-only byte-stream bridge. Construct only when an external
// configuration opts in; accepted bytes are passed to a wireable UART bridge.
class HostSocket {
public:
    static constexpr std::size_t kQueueCapacity = 4 * 1024;
    static constexpr std::size_t kPumpByteLimit = 512;

    // Supported endpoints are unix:/absolute/path and
    // tcp:127.0.0.1:<port>. TCP port 0 requests an ephemeral loopback port.
    explicit HostSocket(std::string_view endpoint);
    ~HostSocket();

    HostSocket(const HostSocket&) = delete;
    HostSocket& operator=(const HostSocket&) = delete;
    HostSocket(HostSocket&&) = delete;
    HostSocket& operator=(HostSocket&&) = delete;

    // Call from the serialized Workspace/simulation thread. Performs a bounded
    // nonblocking accept/read/write pass; never waits for a peer.
    void pump() noexcept;

    // Guest UART output callback -> host peer. False means no peer or full queue.
    bool enqueueTx(std::uint8_t byte) noexcept;

    // Host peer -> caller feeds the byte to Desk::enqueueUartBridgeTx().
    bool dequeueRx(std::uint8_t& byte) noexcept;

    // Actual bound IPv4 loopback port; useful when endpoint used port 0.
    std::uint16_t localPort() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling::daemon
