#include "daemon/peer.hpp"
#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>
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
using bitling::Desk;
using bitling::Pin;
using bitling::PinRef;
using bitling::daemon::HostRfPeer;
using bitling::daemon::HostRfPeerConfig;
using bitling::daemon::EntangledChannelPeer;
using bitling::daemon::EntangledChannelPeerConfig;
using bitling::daemon::EntangledPeerRole;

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

EntangledChannelPeerConfig entangledPeerConfig(
    EntangledPeerRole role, std::string channel_id,
    std::uint16_t local_port, std::uint16_t peer_port) {
    EntangledChannelPeerConfig config;
    config.trusted = true;
    config.role = role;
    config.channel_id = std::move(channel_id);
    config.bind_address = "127.0.0.1";
    config.bind_port = local_port;
    config.peer_address = "127.0.0.1";
    config.peer_port = peer_port;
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

void testEntangledPeerDisabledAndInvalidConfig() {
    EntangledChannelPeer peer;
    require(!peer.enabled() && peer.boundPort() == 0 && !peer.poll(),
            "entangled peer unexpectedly activated by default");
    std::array<float, bitling::daemon::kEntangledSamplesPerUpdate> samples{};
    require(!peer.sendSamples(samples),
            "disabled entangled source transmitted samples");

    auto untrusted = entangledPeerConfig(EntangledPeerRole::Source, "alpha",
                                         0, 1);
    untrusted.trusted = false;
    require(!peer.activate(untrusted),
            "untrusted entangled peer activation succeeded");
    require(!peer.enabled() && peer.boundPort() == 0,
            "untrusted entangled activation opened a socket");

    auto invalid = entangledPeerConfig(EntangledPeerRole::Source, "alpha",
                                       0, 1);
    invalid.channel_id = std::string("\xc0\xaf", 2);
    bool rejected = false;
    try {
        (void)peer.activate(invalid);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && !peer.enabled(),
            "invalid UTF-8 entangled channel was accepted");

    const std::string long_channel(
        EntangledChannelPeer::kMaxChannelIdBytes + 1, 'x');
    Desk local_desk;
    local_desk.addEntangledPin("long-local", long_channel);
    auto oversized_channel = entangledPeerConfig(
        EntangledPeerRole::Source, long_channel, 0, 1);
    rejected = false;
    try {
        (void)peer.activate(oversized_channel);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && !peer.enabled(),
            "channel exceeding only the UDP frame bound was bridged");
}

void testEntangledLoopbackWaveforms() {
    auto source_port = freeLoopbackPort();
    auto sink_port = freeLoopbackPort();
    while (source_port == sink_port) {
        sink_port = freeLoopbackPort();
    }
    constexpr std::string_view channel = "桌面/α";

    EntangledChannelPeer source;
    EntangledChannelPeer sink;
    require(source.activate(entangledPeerConfig(
                EntangledPeerRole::Source, std::string(channel), source_port,
                sink_port)) &&
                sink.activate(entangledPeerConfig(
                    EntangledPeerRole::Sink, std::string(channel), sink_port,
                    source_port)),
            "trusted entangled loopback pair failed to activate");

    Desk source_desk;
    source_desk.addEntangledPin("source-pin", std::string(channel));
    source_desk.addEntangledPin("source-local", std::string(channel));
    Desk sink_desk;
    sink_desk.addEntangledPin("sink-pin", std::string(channel));
    sink_desk.addEntangledPin("sink-local", std::string(channel));

    std::array<float, bitling::daemon::kEntangledSamplesPerUpdate> first{};
    std::array<float, bitling::daemon::kEntangledSamplesPerUpdate> second{};
    for (std::size_t sample = 0; sample < first.size(); ++sample) {
        first[sample] = sample % 16 < 8 ? 3.3F : 0.0F;
        second[sample] = sample % 8 < 4 ? 1.25F : 0.25F;
    }

    const PinRef source_pin{"source-pin", Pin::A};
    source_desk.queueAnalogSamples(source_pin, first);
    source_desk.step();
    const auto first_source_samples =
        source_desk.pinSamples(source_pin, bitling::daemon::kEntangledSamplesPerUpdate);
    require(first_source_samples.size() ==
                bitling::daemon::kEntangledSamplesPerUpdate &&
                std::equal(first_source_samples.begin(),
                           first_source_samples.end(), first.begin()),
            "source pin did not preserve its completed quantum waveform");
    require(source.sendSamples(first_source_samples),
            "entangled source did not send the first sample quantum");

    source_desk.queueAnalogSamples(source_pin, second);
    source_desk.step();
    const auto second_source_samples =
        source_desk.pinSamples(source_pin, bitling::daemon::kEntangledSamplesPerUpdate);
    require(second_source_samples.size() ==
                bitling::daemon::kEntangledSamplesPerUpdate &&
                std::equal(second_source_samples.begin(),
                           second_source_samples.end(), second.begin()),
            "source pin did not preserve the next quantum waveform");
    require(source.sendSamples(second_source_samples),
            "entangled source did not send the second sample quantum");

    const auto first_update = sink.poll();
    require(first_update.has_value(),
            "entangled sink did not receive the first loopback quantum");
    require(first_update->channel_id == channel &&
                first_update->sequence == 1 &&
                first_update->samples == first,
            "first entangled waveform or sequence changed");
    sink_desk.queueAnalogSamples({"sink-pin", Pin::A}, first_update->samples);
    sink_desk.step();
    const auto first_sink_samples = sink_desk.pinSamples(
        {"sink-pin", Pin::A}, bitling::daemon::kEntangledSamplesPerUpdate);
    const auto first_local_samples = sink_desk.pinSamples(
        {"sink-local", Pin::A}, bitling::daemon::kEntangledSamplesPerUpdate);
    require(std::equal(first_sink_samples.begin(), first_sink_samples.end(),
                       first.begin()) &&
                std::equal(first_local_samples.begin(),
                           first_local_samples.end(), first.begin()),
            "sink input did not reach its local entangled net that quantum");

    const auto second_update = sink.poll();
    require(second_update.has_value(),
            "entangled sink did not receive the second loopback quantum");
    require(second_update->channel_id == channel &&
                second_update->sequence == 2 &&
                second_update->samples == second,
            "second entangled waveform or sequence changed");
    sink_desk.queueAnalogSamples({"sink-pin", Pin::A}, second_update->samples);
    sink_desk.step();
    const auto second_sink_samples = sink_desk.pinSamples(
        {"sink-pin", Pin::A}, bitling::daemon::kEntangledSamplesPerUpdate);
    require(std::equal(second_sink_samples.begin(), second_sink_samples.end(),
                       second.begin()),
            "next sink waveform did not latch on the next quantum");

    require(!sink.poll() && !source.poll(),
            "empty entangled receive queue reported an update");
    require(!sink.sendSamples(first),
            "sink role was able to retransmit received samples");
    sink_desk.step();
    require(sink_desk.inspect({"sink-pin", Pin::A}).floating,
            "disconnected peer left a permanent host voltage drive");

    auto invalid_samples = first;
    invalid_samples[7] = std::numeric_limits<float>::quiet_NaN();
    require(!source.sendSamples(invalid_samples),
            "non-finite entangled sample was transmitted");
}

void testEntangledChannelMismatch() {
    auto source_port = freeLoopbackPort();
    auto sink_port = freeLoopbackPort();
    while (source_port == sink_port) {
        sink_port = freeLoopbackPort();
    }

    EntangledChannelPeer source;
    EntangledChannelPeer sink;
    require(source.activate(entangledPeerConfig(
                EntangledPeerRole::Source, "source-channel", source_port,
                sink_port)) &&
                sink.activate(entangledPeerConfig(
                    EntangledPeerRole::Sink, "different-channel", sink_port,
                    source_port)),
            "mismatched-channel test pair failed to activate");
    std::array<float, bitling::daemon::kEntangledSamplesPerUpdate> samples{};
    samples.fill(1.0F);
    require(source.sendSamples(samples),
            "mismatched-channel source could not send test packet");
    require(!sink.poll(),
            "sink accepted data from a different configured channel");
}

} // namespace

int main() {
    try {
        testDisabledByDefaultAndUntrusted();
        testLoopbackFramesAndFiltering();
        testEntangledPeerDisabledAndInvalidConfig();
        testEntangledLoopbackWaveforms();
        testEntangledChannelMismatch();
    } catch (const std::exception& error) {
        std::cerr << "peer test failed: " << error.what() << '\n';
        return 1;
    }

    std::cout << "peer tests passed\n";
    return 0;
}
