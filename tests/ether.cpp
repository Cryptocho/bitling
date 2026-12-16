#include "sim/ether.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using bitling::RfEther;
using bitling::RfPosition;
using bitling::RfReception;
using bitling::RfTrx1;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

constexpr std::uint32_t kChannel433 = 433'000'000;
constexpr std::uint32_t kChannel434 = 434'000'000;
constexpr std::uint32_t kBandwidth = 100'000;

RfTrx1 radio(std::string_view id, RfPosition position) {
    RfTrx1 trx;
    trx.id = id;
    trx.position = position;
    trx.frequency_hz = kChannel433;
    trx.bandwidth_hz = kBandwidth;
    return trx;
}

void addTestDesk(RfEther& ether) {
    ether.addTrx1(radio("TX1", {0.0, 0.0, 0.0}));
    ether.addTrx1(radio("TX2", {0.2, 0.0, 0.0}));
    ether.addTrx1(radio("RX", {0.5, 0.0, 0.0}));
}

std::vector<std::uint8_t> packet() {
    return {'b', 'i', 't', 'l', 'i', 'n', 'g', 0, 42};
}

void testCrcProtectedFrame() {
    constexpr std::array<std::uint8_t, 9> crc_check{
        '1', '2', '3', '4', '5', '6', '7', '8', '9'};
    require(bitling::rfCrc16(crc_check) == 0x29b1,
            "CRC-16/CCITT-FALSE check vector mismatch");

    RfEther ether;
    addTestDesk(ether);
    const auto payload = packet();
    ether.transmit("TX1", payload);
    ether.step();

    const auto received = ether.receive("RX");
    require(received.has_value(), "single transmitter packet did not arrive");
    require(received->crc_ok, "single transmitter CRC did not validate");
    require(received->payload == payload, "single transmitter payload changed");
    require(ether.signal("RX").power_mw > 0.0,
            "receiver did not report channel energy");
}

void testExplicitPeerFrame() {
    RfEther ether;
    ether.addTrx1(radio("RX", {0.5, 0.0, 0.0}));
    const auto payload = packet();
    // A peer may reuse a local radio's ID; injection is not a local self-TX.
    ether.injectFrame({"RX", kChannel433, kBandwidth,
                       {0.0, 0.0, 0.0}, 1.0,
                       bitling::encodeRfFrame(payload)});
    ether.step();
    const auto received = ether.receive("RX");
    require(received && received->crc_ok && received->payload == payload,
            "explicit peer frame was not decoded");
}

void testCollisionAndRetune() {
    RfEther ether;
    addTestDesk(ether);
    const auto payload = packet();

    ether.transmit("TX1", payload);
    ether.step();
    const auto single_signal = ether.signal("RX").power_mw;
    const auto single = ether.receive("RX");
    require(single && single->crc_ok, "baseline packet was not clean");

    ether.transmit("TX1", payload);
    ether.transmit("TX2", payload);
    ether.step();
    require(ether.signal("RX").power_mw > single_signal,
            "overlapping transmissions did not raise RSSI");
    const auto collision_one = ether.receive("RX");
    const auto collision_two = ether.receive("RX");
    require(collision_one && collision_two,
            "colliding transmitters did not reach the receiver");
    require(!collision_one->crc_ok && !collision_two->crc_ok,
            "collision did not corrupt both frames");

    ether.tune("TX2", kChannel434, kBandwidth);
    ether.transmit("TX1", payload);
    ether.step();
    const auto after_retune = ether.receive("RX");
    require(after_retune && after_retune->crc_ok &&
                after_retune->payload == payload,
            "off-channel transmitter interfered with 433 MHz reception");
}

void testDistanceAttenuation() {
    RfEther ether;
    addTestDesk(ether);
    const auto payload = packet();

    ether.transmit("TX1", payload);
    ether.step();
    const auto near_rssi = ether.signal("RX").rssi_dbm;
    require(ether.receive("RX").has_value(), "near packet did not arrive");

    ether.setPosition("TX1", {2.0, 0.0, 0.0});
    ether.transmit("TX1", payload);
    ether.step();
    const auto far_rssi = ether.signal("RX").rssi_dbm;
    require(far_rssi < near_rssi, "moving TX1 farther did not lower RSSI");
}

RfReception runCollision() {
    RfEther ether;
    addTestDesk(ether);
    const auto payload = packet();
    ether.transmit("TX1", payload);
    ether.transmit("TX2", payload);
    ether.step();
    const auto result = ether.receive("RX");
    require(result.has_value(), "repeat collision produced no packet");
    return *result;
}

void testDeterministicRepeat() {
    const auto first = runCollision();
    const auto second = runCollision();
    require(first.transmitter == second.transmitter &&
                first.payload == second.payload &&
                first.crc_ok == second.crc_ok &&
                first.rssi_dbm == second.rssi_dbm &&
                first.sinr == second.sinr,
            "same collision did not repeat deterministically");
}

void testNoArrival() {
    RfEther ether;
    ether.addTrx1(radio("RX", {0.0, 0.0, 0.0}));
    ether.step();
    require(!ether.receive("RX"), "receiver reported a packet with no sender");
    require(ether.signal("RX").power_mw > 0.0,
            "thermal noise floor was not represented in RSSI");
}

} // namespace

int main() {
    try {
        testCrcProtectedFrame();
        testExplicitPeerFrame();
        testCollisionAndRetune();
        testDistanceAttenuation();
        testDeterministicRepeat();
        testNoArrival();
    } catch (const std::exception& error) {
        std::cerr << "ether test failed: " << error.what() << '\n';
        return 1;
    }

    std::cout << "ether tests passed\n";
    return 0;
}
