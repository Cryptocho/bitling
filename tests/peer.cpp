#include "daemon/peer.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using bitling::RfAirFrame;
using bitling::RfEther;
using bitling::RfPosition;
using bitling::RfTrx1;
using bitling::daemon::HostRfPeer;
using bitling::daemon::HostRfPeerConfig;

constexpr std::uint32_t kFrequency433 = 433'000'000;
constexpr std::uint32_t kFrequency434 = 434'000'000;
constexpr std::uint32_t kBandwidth = 100'000;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::uint16_t freeLoopbackPort() {
    const auto fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        throw std::runtime_error("could not open loopback test socket");
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1 ||
        ::bind(fd, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) < 0) {
        ::close(fd);
        throw std::runtime_error("could not reserve loopback test port");
    }
    socklen_t size = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) < 0) {
        ::close(fd);
        throw std::runtime_error("could not inspect loopback test port");
    }
    const auto port = ntohs(address.sin_port);
    ::close(fd);
    return port;
}

HostRfPeerConfig peerConfig(std::uint16_t local_port,
                            std::uint16_t peer_port) {
    HostRfPeerConfig config;
    config.trusted = true;
    config.bind_address = "127.0.0.1";
    config.bind_port = local_port;
    config.peer_address = "127.0.0.1";
    config.peer_port = peer_port;
    config.frequency_hz = kFrequency433;
    config.bandwidth_hz = kBandwidth;
    return config;
}

RfTrx1 trx(std::string_view id, RfPosition position) {
    RfTrx1 radio;
    radio.id = id;
    radio.position = position;
    radio.frequency_hz = kFrequency433;
    radio.bandwidth_hz = kBandwidth;
    return radio;
}

std::vector<std::uint8_t> payload() {
    return {'p', 'e', 'e', 'r', 0, 7};
}

void testDisabledByDefaultAndUntrusted() {
    HostRfPeer peer;
    RfEther ether;
    const auto frame = RfAirFrame{"tx", kFrequency433, kBandwidth,
                                  {}, 1.0, bitling::encodeRfFrame(payload())};
    require(!peer.enabled() && peer.boundPort() == 0,
            "default peer unexpectedly opened a socket");
    require(!peer.sendFrame(frame) && peer.poll(ether) == 0,
            "disabled peer handled RF traffic");

    auto config = peerConfig(0, 1);
    config.trusted = false;
    require(!peer.activate(config), "untrusted peer activation succeeded");
    require(!peer.enabled() && peer.boundPort() == 0,
            "untrusted activation opened a socket");
}

void testLoopbackFramesAndFiltering() {
    auto port_a = freeLoopbackPort();
    auto port_b = freeLoopbackPort();
    while (port_a == port_b) {
        port_b = freeLoopbackPort();
    }
    auto port_outsider = freeLoopbackPort();
    while (port_outsider == port_a || port_outsider == port_b) {
        port_outsider = freeLoopbackPort();
    }

    HostRfPeer a;
    HostRfPeer b;
    HostRfPeer outsider;
    require(a.activate(peerConfig(port_a, port_b)) &&
                b.activate(peerConfig(port_b, port_a)),
            "trusted loopback endpoints failed to activate");

    RfEther tx_ether;
    tx_ether.addTrx1(trx("TX", {0.0, 0.0, 0.0}));
    const auto outbound = tx_ether.transmit("TX", payload());
    require(a.sendFrame(outbound), "valid-band frame was not sent");

    RfEther rx_ether;
    rx_ether.addTrx1(trx("RX", {0.5, 0.0, 0.0}));
    require(b.poll(rx_ether) == 1, "loopback peer frame was not accepted");
    rx_ether.step();
    const auto received = rx_ether.receive("RX");
    require(received && received->crc_ok &&
                received->payload == payload(),
            "peer frame did not enter the RF ether with a valid payload");
    require(a.poll(tx_ether) == 0,
            "received frame was automatically retransmitted to its sender");

    const auto reply = rx_ether.transmit("RX", payload());
    require(b.sendFrame(reply), "reverse-direction frame was not sent");
    require(a.poll(tx_ether) == 1,
            "reverse-direction loopback frame was not accepted");
    tx_ether.step();
    const auto reverse_received = tx_ether.receive("TX");
    require(reverse_received && reverse_received->crc_ok &&
                reverse_received->payload == payload(),
            "reverse-direction peer frame did not reach the RF ether");
    require(b.poll(rx_ether) == 0,
            "received reverse frame was automatically retransmitted");

    auto off_channel = outbound;
    off_channel.frequency_hz = kFrequency434;
    require(!a.sendFrame(off_channel), "off-channel frame was sent");
    auto oversized = outbound;
    oversized.bytes.resize(HostRfPeer::kMaxDatagramBytes);
    require(!a.sendFrame(oversized), "oversized frame was sent");
    require(b.poll(rx_ether) == 0, "off-channel frame reached the ether");

    require(outsider.activate(peerConfig(port_outsider, port_b)),
            "outsider loopback endpoint failed to activate");
    require(outsider.sendFrame(outbound),
            "outsider could not send valid-band test datagram");
    require(b.poll(rx_ether) == 0,
            "datagram from a non-configured peer was accepted");
}

} // namespace

int main() {
    try {
        testDisabledByDefaultAndUntrusted();
        testLoopbackFramesAndFiltering();
    } catch (const std::exception& error) {
        std::cerr << "peer test failed: " << error.what() << '\n';
        return 1;
    }

    std::cout << "peer tests passed\n";
    return 0;
}
