#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bitling {

struct RfPosition {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

// State for one RF-TRX1. Frequency and bandwidth are in hertz; power values
// are in milliwatts. The default noise floor is -90 dBm.
struct RfTrx1 {
    std::string id;
    RfPosition position{};
    std::uint32_t frequency_hz = 433'000'000;
    std::uint32_t bandwidth_hz = 100'000;
    double tx_power_mw = 1.0;
    double noise_floor_mw = 1e-9;
    double sensitivity_mw = 1e-8;
};

// A complete explicit over-the-air frame. Local radios create these through
// transmit(); a host peer adapter may inject one without networking in sim.
struct RfAirFrame {
    std::string transmitter;
    std::uint32_t frequency_hz = 433'000'000;
    std::uint32_t bandwidth_hz = 100'000;
    RfPosition position{};
    double tx_power_mw = 1.0;
    std::vector<std::uint8_t> bytes;
};

struct RfReception {
    std::string transmitter;
    std::vector<std::uint8_t> payload;
    bool crc_ok = false;
    double rssi_dbm = 0.0;
    double sinr = 0.0;
};

struct RfSignal {
    double power_mw = 0.0; // Received channel energy, including noise.
    double rssi_dbm = 0.0;
};

// CRC-16/CCITT-FALSE (poly 0x1021, init 0xffff). RF frames encode a
// little-endian 16-bit payload length, payload bytes, then little-endian CRC.
std::uint16_t rfCrc16(std::span<const std::uint8_t> bytes);
std::vector<std::uint8_t> encodeRfFrame(
    std::span<const std::uint8_t> payload);

// Deterministic, shared, one-quantum RF medium. Call transmit() for every
// guest radio during a simulation quantum, then step() once after all guests
// have run; receive() and signal() inspect the resolved quantum. Unread packet
// receptions remain in each radio's FIFO.
class RfEther {
public:
    RfEther() = default;
    RfEther(const RfEther&) = delete;
    RfEther& operator=(const RfEther&) = delete;
    RfEther(RfEther&&) noexcept = default;
    RfEther& operator=(RfEther&&) noexcept = default;

    void addTrx1(RfTrx1 radio);
    void removeTrx1(std::string_view id);
    void setPosition(std::string_view id, RfPosition position);
    void tune(std::string_view id, std::uint32_t frequency_hz,
              std::uint32_t bandwidth_hz);

    // Returns the explicit frame for an optional host-peer bridge while also
    // queuing it for local receivers in the next step.
    RfAirFrame transmit(std::string_view id,
                        std::span<const std::uint8_t> payload);
    // Injects a peer-provided, already framed air signal into the next step.
    void injectFrame(RfAirFrame frame);
    void step();

    std::optional<RfReception> receive(std::string_view id);
    RfSignal signal(std::string_view id) const;
    RfTrx1 trx1(std::string_view id) const;

private:
    struct RadioState {
        RfTrx1 config;
        RfSignal signal;
        std::deque<RfReception> received;
    };

    struct PendingFrame {
        RfAirFrame frame;
        bool local_transmission = false;
    };

    std::vector<RadioState> radios_;
    std::vector<PendingFrame> pending_;
    std::uint64_t quantum_ = 0;

    RadioState& find(std::string_view id);
    const RadioState& find(std::string_view id) const;
};

} // namespace bitling
