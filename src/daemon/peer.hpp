#pragma once

#include "sim/ether.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace bitling::daemon {

// UDP is opened only by activate() with trusted=true and a fully configured
// numeric IPv4 peer. The peer port/address are never guest-controlled.
struct HostRfPeerConfig {
    bool trusted = false;
    std::string bind_address = "127.0.0.1";
    std::uint16_t bind_port = 0; // 0 asks the OS for an ephemeral local port.
    std::string peer_address;
    std::uint16_t peer_port = 0;
    std::uint32_t frequency_hz = 433'000'000;
    std::uint32_t bandwidth_hz = 100'000;
};

// Synchronous, non-blocking host_rf_peer UDP endpoint. It handles only
// explicitly permitted RF frames; it owns no thread and sim owns no socket.
class HostRfPeer {
public:
    static constexpr std::size_t kMaxDatagramBytes = 60'000;

    HostRfPeer() = default;
    ~HostRfPeer();
    HostRfPeer(const HostRfPeer&) = delete;
    HostRfPeer& operator=(const HostRfPeer&) = delete;

    // Returns false without opening a socket unless config.trusted is true.
    // Invalid trusted configuration and socket errors are reported as
    // exceptions.
    bool activate(HostRfPeerConfig config);
    void deactivate() noexcept;
    bool enabled() const noexcept;
    std::uint16_t boundPort() const noexcept;

    // One bounded datagram per frame. Frames outside the configured band are
    // rejected. Returns false if disabled, off-band, too large, or backpressured.
    bool sendFrame(const RfAirFrame& frame);

    // Non-blockingly receives frames from the configured UDP peer and injects
    // accepted frames into the next RfEther quantum. Injection does not create
    // a local transmission, so receiving a peer frame cannot echo it back.
    std::size_t poll(RfEther& ether);

private:
    int socket_fd_ = -1;
    std::uint16_t bound_port_ = 0;
    HostRfPeerConfig config_;
};

} // namespace bitling::daemon
