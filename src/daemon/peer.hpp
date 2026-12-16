#pragma once

#include "sim/ether.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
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

enum class EntangledPeerRole : std::uint8_t { Source, Sink };

struct EntangledChannelPeerConfig {
    bool trusted = false;
    EntangledPeerRole role = EntangledPeerRole::Sink;
    std::string channel_id;
    std::string bind_address = "127.0.0.1";
    std::uint16_t bind_port = 0;
    std::string peer_address;
    std::uint16_t peer_port = 0;
};

inline constexpr std::size_t kEntangledSamplesPerUpdate = 64;

struct EntangledChannelUpdate {
    std::string channel_id;
    std::uint64_t sequence = 0;
    std::array<float, kEntangledSamplesPerUpdate> samples{};
};

// Opt-in, one-channel, one-way voltage sample link for entangled_pin. It is
// separate from RF and never forwards received samples.
class EntangledChannelPeer {
public:
    static constexpr std::size_t kMaxQueuedUpdates = 64;
    static constexpr std::size_t kMaxDatagramBytes = 512;
    // Transport-only byte bound: leaves room for the header and one 64-sample
    // float32 quantum within kMaxDatagramBytes. Local channel IDs are unbounded
    // by this bridge-specific limit.
    static constexpr std::size_t kMaxChannelIdBytes =
        kMaxDatagramBytes - 15 -
        kEntangledSamplesPerUpdate * sizeof(float);

    EntangledChannelPeer() = default;
    ~EntangledChannelPeer();
    EntangledChannelPeer(const EntangledChannelPeer&) = delete;
    EntangledChannelPeer& operator=(const EntangledChannelPeer&) = delete;

    // Imported configuration is inert until this is called with trusted=true.
    bool activate(EntangledChannelPeerConfig config);
    void deactivate() noexcept;
    bool enabled() const noexcept;
    std::uint16_t boundPort() const noexcept;

    // Source-only: sends one 64-sample quantum, bounded to the normal 0-3.3V
    // range. It is not retried or retained by the bridge.
    bool sendSamples(std::span<const float> samples);

    // Sink-only, nonblocking: returns the oldest accepted update, or nullopt.
    // Updates are held in a bounded FIFO; network latency remains asynchronous.
    std::optional<EntangledChannelUpdate> poll();

private:
    int socket_fd_ = -1;
    std::uint16_t bound_port_ = 0;
    EntangledChannelPeerConfig config_;
    std::uint64_t sent_sequence_ = 0;
    std::uint64_t received_sequence_ = 0;
    std::deque<EntangledChannelUpdate> updates_;
};

} // namespace bitling::daemon
