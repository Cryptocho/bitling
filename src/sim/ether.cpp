#include "ether.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace bitling {
namespace {

constexpr std::uint32_t kLowestFrequencyHz = 400'000'000;
constexpr std::uint32_t kHighestFrequencyHz = 500'000'000;
constexpr std::size_t kFrameOverheadBytes = 4;
constexpr double kPathLossFactor = 2.0;

void validateBand(std::uint32_t frequency_hz, std::uint32_t bandwidth_hz) {
    if (frequency_hz < kLowestFrequencyHz ||
        frequency_hz > kHighestFrequencyHz || bandwidth_hz == 0) {
        throw std::invalid_argument("invalid RF frequency or bandwidth");
    }
}

void validatePosition(RfPosition position) {
    if (!std::isfinite(position.x) || !std::isfinite(position.y) ||
        !std::isfinite(position.z)) {
        throw std::invalid_argument("RF position must be finite");
    }
}

void validateAirFrame(const RfAirFrame& frame) {
    if (frame.transmitter.empty()) {
        throw std::invalid_argument("RF transmitter id must not be empty");
    }
    validateBand(frame.frequency_hz, frame.bandwidth_hz);
    validatePosition(frame.position);
    if (!std::isfinite(frame.tx_power_mw) || frame.tx_power_mw <= 0.0) {
        throw std::invalid_argument("RF transmit power must be positive");
    }
    if (frame.bytes.size() < kFrameOverheadBytes) {
        throw std::invalid_argument("RF air frame is shorter than its header");
    }
}

bool bandsOverlap(std::uint32_t a_frequency, std::uint32_t a_bandwidth,
                  std::uint32_t b_frequency, std::uint32_t b_bandwidth) {
    const auto center_delta = std::abs(static_cast<double>(a_frequency) -
                                       static_cast<double>(b_frequency));
    return center_delta < (static_cast<double>(a_bandwidth) +
                           static_cast<double>(b_bandwidth)) / 2.0;
}

double distanceSquared(RfPosition a, RfPosition b) {
    const auto dx = a.x - b.x;
    const auto dy = a.y - b.y;
    const auto dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

double receivedPower(const RfAirFrame& frame, RfPosition receiver) {
    return frame.tx_power_mw /
           (1.0 + kPathLossFactor * distanceSquared(frame.position, receiver));
}

double toDbm(double power_mw) {
    if (power_mw <= 0.0) {
        return -std::numeric_limits<double>::infinity();
    }
    return 10.0 * std::log10(power_mw);
}

struct DecodedFrame {
    std::vector<std::uint8_t> payload;
    bool crc_ok = false;
};

DecodedFrame decodeFrame(std::span<const std::uint8_t> bytes) {
    DecodedFrame decoded;
    if (bytes.size() < kFrameOverheadBytes) {
        return decoded;
    }

    const auto length = static_cast<std::size_t>(bytes[0]) |
                        (static_cast<std::size_t>(bytes[1]) << 8U);
    if (length > bytes.size() - kFrameOverheadBytes ||
        length + kFrameOverheadBytes != bytes.size()) {
        return decoded;
    }

    decoded.payload.assign(bytes.begin() + 2,
                           bytes.begin() + 2 +
                               static_cast<std::ptrdiff_t>(length));
    const auto crc_offset = length + 2;
    const auto frame_crc = static_cast<std::uint16_t>(bytes[crc_offset]) |
                           static_cast<std::uint16_t>(
                               static_cast<std::uint16_t>(bytes[crc_offset + 1])
                               << 8U);
    decoded.crc_ok =
        rfCrc16(bytes.first(crc_offset)) == frame_crc;
    return decoded;
}

std::uint64_t frameSeed(const RfAirFrame& frame, std::string_view receiver,
                        std::uint64_t quantum) {
    std::uint64_t hash = 14695981039346656037ULL;
    const auto mix = [&hash](std::uint8_t byte) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    };
    for (const auto ch : frame.transmitter) {
        mix(static_cast<std::uint8_t>(ch));
    }
    for (const auto ch : receiver) {
        mix(static_cast<std::uint8_t>(ch));
    }
    for (const auto byte : frame.bytes) {
        mix(byte);
    }
    for (unsigned shift = 0; shift < 64; shift += 8) {
        mix(static_cast<std::uint8_t>(quantum >> shift));
    }
    return hash == 0 ? 1 : hash;
}

std::uint64_t nextRandom(std::uint64_t& state) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
}

void applyDeterministicNoise(std::vector<std::uint8_t>& bytes, double sinr,
                             std::uint64_t seed, bool collision) {
    // A simple coherent BPSK bit-error approximation. The collision floor
    // guarantees that overlapping transmitters cannot yield a valid frame,
    // even when one transmitter is much stronger than the others.
    const auto bit_error_probability = 0.5 * std::exp(-std::max(0.0, sinr));
    bool flipped = false;
    auto random = seed;
    for (auto& byte : bytes) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            const auto sample = static_cast<double>(nextRandom(random) >> 11U) /
                                9007199254740992.0;
            if (sample < bit_error_probability) {
                byte ^= static_cast<std::uint8_t>(1U << bit);
                flipped = true;
            }
        }
    }

    if (collision && !flipped && !bytes.empty()) {
        // Flip a protected payload bit (or a CRC bit for an empty payload).
        const auto length = static_cast<std::size_t>(bytes[0]) |
                            (static_cast<std::size_t>(bytes[1]) << 8U);
        const auto byte_index = length > 0 && bytes.size() > 4 ? 2U
                                                               : bytes.size() - 1;
        bytes[byte_index] ^= 1U;
    }
}

} // namespace

std::uint16_t rfCrc16(std::span<const std::uint8_t> bytes) {
    std::uint16_t crc = 0xffff;
    for (const auto byte : bytes) {
        crc ^= static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(byte) << 8U);
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000U) != 0
                      ? static_cast<std::uint16_t>((crc << 1U) ^ 0x1021U)
                      : static_cast<std::uint16_t>(crc << 1U);
        }
    }
    return crc;
}

std::vector<std::uint8_t> encodeRfFrame(
    std::span<const std::uint8_t> payload) {
    if (payload.size() > std::numeric_limits<std::uint16_t>::max()) {
        throw std::length_error("RF payload exceeds 65535 bytes");
    }

    std::vector<std::uint8_t> frame;
    frame.reserve(payload.size() + kFrameOverheadBytes);
    const auto length = static_cast<std::uint16_t>(payload.size());
    frame.push_back(static_cast<std::uint8_t>(length));
    frame.push_back(static_cast<std::uint8_t>(length >> 8U));
    frame.insert(frame.end(), payload.begin(), payload.end());
    const auto crc = rfCrc16(frame);
    frame.push_back(static_cast<std::uint8_t>(crc));
    frame.push_back(static_cast<std::uint8_t>(crc >> 8U));
    return frame;
}

void RfEther::addTrx1(RfTrx1 radio) {
    if (radio.id.empty()) {
        throw std::invalid_argument("RF-TRX1 id must not be empty");
    }
    validateBand(radio.frequency_hz, radio.bandwidth_hz);
    validatePosition(radio.position);
    if (!std::isfinite(radio.tx_power_mw) || radio.tx_power_mw <= 0.0 ||
        !std::isfinite(radio.noise_floor_mw) ||
        radio.noise_floor_mw <= 0.0 ||
        !std::isfinite(radio.sensitivity_mw) ||
        radio.sensitivity_mw < 0.0) {
        throw std::invalid_argument("invalid RF-TRX1 power settings");
    }
    if (std::any_of(radios_.begin(), radios_.end(), [&radio](const auto& item) {
            return item.config.id == radio.id;
        })) {
        throw std::invalid_argument("duplicate RF-TRX1 id");
    }
    radios_.push_back({std::move(radio), {}, {}});
}

void RfEther::removeTrx1(std::string_view id) {
    const auto it = std::find_if(radios_.begin(), radios_.end(),
                                 [id](const auto& radio) {
                                     return radio.config.id == id;
                                 });
    if (it == radios_.end()) {
        throw std::out_of_range("unknown RF-TRX1");
    }
    radios_.erase(it);
}

void RfEther::setPosition(std::string_view id, RfPosition position) {
    validatePosition(position);
    find(id).config.position = position;
}

void RfEther::tune(std::string_view id, std::uint32_t frequency_hz,
                   std::uint32_t bandwidth_hz) {
    validateBand(frequency_hz, bandwidth_hz);
    auto& config = find(id).config;
    config.frequency_hz = frequency_hz;
    config.bandwidth_hz = bandwidth_hz;
}

RfAirFrame RfEther::transmit(std::string_view id,
                             std::span<const std::uint8_t> payload) {
    const auto& radio = find(id).config;
    RfAirFrame frame{radio.id, radio.frequency_hz, radio.bandwidth_hz,
                     radio.position, radio.tx_power_mw,
                     encodeRfFrame(payload)};
    pending_.push_back({frame, true});
    return frame;
}

void RfEther::injectFrame(RfAirFrame frame) {
    validateAirFrame(frame);
    pending_.push_back({std::move(frame), false});
}

void RfEther::step() {
    ++quantum_;

    for (auto& receiver : radios_) {
        double channel_energy = receiver.config.noise_floor_mw;
        for (const auto& pending : pending_) {
            const auto& frame = pending.frame;
            if ((pending.local_transmission &&
                 frame.transmitter == receiver.config.id) ||
                !bandsOverlap(frame.frequency_hz, frame.bandwidth_hz,
                              receiver.config.frequency_hz,
                              receiver.config.bandwidth_hz)) {
                continue;
            }
            channel_energy += receivedPower(frame, receiver.config.position);
        }
        receiver.signal = {channel_energy, toDbm(channel_energy)};

        for (std::size_t frame_index = 0; frame_index < pending_.size();
             ++frame_index) {
            const auto& pending = pending_[frame_index];
            const auto& frame = pending.frame;
            if ((pending.local_transmission &&
                 frame.transmitter == receiver.config.id) ||
                !bandsOverlap(frame.frequency_hz, frame.bandwidth_hz,
                              receiver.config.frequency_hz,
                              receiver.config.bandwidth_hz)) {
                continue;
            }

            const auto desired_power =
                receivedPower(frame, receiver.config.position);
            if (desired_power < receiver.config.sensitivity_mw) {
                continue;
            }

            double interference = 0.0;
            for (std::size_t other_index = 0; other_index < pending_.size();
                 ++other_index) {
                if (other_index == frame_index) {
                    continue;
                }
                const auto& other_pending = pending_[other_index];
                const auto& other = other_pending.frame;
                if (!(other_pending.local_transmission &&
                      other.transmitter == receiver.config.id) &&
                    bandsOverlap(frame.frequency_hz, frame.bandwidth_hz,
                                 other.frequency_hz, other.bandwidth_hz) &&
                    bandsOverlap(other.frequency_hz, other.bandwidth_hz,
                                 receiver.config.frequency_hz,
                                 receiver.config.bandwidth_hz)) {
                    interference +=
                        receivedPower(other, receiver.config.position);
                }
            }

            const auto sinr = desired_power /
                              (receiver.config.noise_floor_mw + interference);
            auto received_bytes = frame.bytes;
            applyDeterministicNoise(received_bytes, sinr, frameSeed(frame,
                                      receiver.config.id, quantum_),
                                    interference > 0.0);
            auto decoded = decodeFrame(received_bytes);
            if (interference > 0.0 && decoded.crc_ok) {
                const auto payload_size =
                    static_cast<std::size_t>(received_bytes[0]) |
                    (static_cast<std::size_t>(received_bytes[1]) << 8U);
                received_bytes[payload_size > 0 ? 2U
                                                : received_bytes.size() - 1] ^=
                    1U;
                decoded = decodeFrame(received_bytes);
            }
            receiver.received.push_back(
                {frame.transmitter, std::move(decoded.payload), decoded.crc_ok,
                 receiver.signal.rssi_dbm, sinr});
        }
    }
    pending_.clear();
}

std::optional<RfReception> RfEther::receive(std::string_view id) {
    auto& queue = find(id).received;
    if (queue.empty()) {
        return std::nullopt;
    }
    auto reception = std::move(queue.front());
    queue.pop_front();
    return reception;
}

RfSignal RfEther::signal(std::string_view id) const {
    return find(id).signal;
}

RfTrx1 RfEther::trx1(std::string_view id) const {
    return find(id).config;
}

RfEther::RadioState& RfEther::find(std::string_view id) {
    const auto it = std::find_if(radios_.begin(), radios_.end(),
                                 [id](const auto& radio) {
                                     return radio.config.id == id;
                                 });
    if (it == radios_.end()) {
        throw std::out_of_range("unknown RF-TRX1");
    }
    return *it;
}

const RfEther::RadioState& RfEther::find(std::string_view id) const {
    const auto it = std::find_if(radios_.begin(), radios_.end(),
                                 [id](const auto& radio) {
                                     return radio.config.id == id;
                                 });
    if (it == radios_.end()) {
        throw std::out_of_range("unknown RF-TRX1");
    }
    return *it;
}

} // namespace bitling
