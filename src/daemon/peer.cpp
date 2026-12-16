#include "peer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace bitling::daemon {
namespace {

constexpr std::array<std::uint8_t, 4> kMagic{'B', 'L', 'R', 'F'};
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kHeaderBytes = 51;
constexpr std::size_t kMaxTransmitterBytes = 255;
constexpr std::uint32_t kLowestFrequencyHz = 400'000'000;
constexpr std::uint32_t kHighestFrequencyHz = 500'000'000;
static_assert(sizeof(double) == sizeof(std::uint64_t) &&
              std::numeric_limits<double>::is_iec559);

void throwSystemError(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

void validateBand(std::uint32_t frequency_hz, std::uint32_t bandwidth_hz) {
    if (frequency_hz < kLowestFrequencyHz ||
        frequency_hz > kHighestFrequencyHz || bandwidth_hz == 0) {
        throw std::invalid_argument("invalid RF peer band");
    }
}

bool frameWithinBand(const RfAirFrame& frame,
                     const HostRfPeerConfig& config) {
    const auto configured_low =
        static_cast<double>(config.frequency_hz) - config.bandwidth_hz / 2.0;
    const auto configured_high =
        static_cast<double>(config.frequency_hz) + config.bandwidth_hz / 2.0;
    const auto frame_low =
        static_cast<double>(frame.frequency_hz) - frame.bandwidth_hz / 2.0;
    const auto frame_high =
        static_cast<double>(frame.frequency_hz) + frame.bandwidth_hz / 2.0;
    return frame_low >= configured_low && frame_high <= configured_high;
}

bool frameValidForWire(const RfAirFrame& frame) {
    return !frame.transmitter.empty() &&
           frame.transmitter.size() <= kMaxTransmitterBytes &&
           frame.bytes.size() >= 4 &&
           frame.bytes.size() <= HostRfPeer::kMaxDatagramBytes -
                                     kHeaderBytes -
                                     frame.transmitter.size() &&
           frame.frequency_hz >= kLowestFrequencyHz &&
           frame.frequency_hz <= kHighestFrequencyHz &&
           frame.bandwidth_hz != 0 && std::isfinite(frame.position.x) &&
           std::isfinite(frame.position.y) && std::isfinite(frame.position.z) &&
           std::isfinite(frame.tx_power_mw) && frame.tx_power_mw > 0.0;
}

void appendU16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
    bytes.push_back(static_cast<std::uint8_t>(value));
}

void appendU32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

void appendU64(std::vector<std::uint8_t>& bytes, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

void appendDouble(std::vector<std::uint8_t>& bytes, double value) {
    appendU64(bytes, std::bit_cast<std::uint64_t>(value));
}

std::uint16_t readU16(std::span<const std::uint8_t> bytes,
                      std::size_t offset) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(bytes[offset]) << 8U) |
        static_cast<std::uint16_t>(bytes[offset + 1]));
}

std::uint32_t readU32(std::span<const std::uint8_t> bytes,
                      std::size_t offset) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value = (value << 8U) | bytes[offset + i];
    }
    return value;
}

std::uint64_t readU64(std::span<const std::uint8_t> bytes,
                      std::size_t offset) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value = (value << 8U) | bytes[offset + i];
    }
    return value;
}

double readDouble(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return std::bit_cast<double>(readU64(bytes, offset));
}

std::vector<std::uint8_t> encodeDatagram(const RfAirFrame& frame) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(kHeaderBytes + frame.transmitter.size() +
                  frame.bytes.size());
    bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
    bytes.push_back(kVersion);
    appendU16(bytes, static_cast<std::uint16_t>(frame.transmitter.size()));
    appendU32(bytes, frame.frequency_hz);
    appendU32(bytes, frame.bandwidth_hz);
    appendDouble(bytes, frame.tx_power_mw);
    appendDouble(bytes, frame.position.x);
    appendDouble(bytes, frame.position.y);
    appendDouble(bytes, frame.position.z);
    appendU32(bytes, static_cast<std::uint32_t>(frame.bytes.size()));
    bytes.insert(bytes.end(), frame.transmitter.begin(),
                 frame.transmitter.end());
    bytes.insert(bytes.end(), frame.bytes.begin(), frame.bytes.end());
    return bytes;
}

std::optional<RfAirFrame> decodeDatagram(
    std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kHeaderBytes ||
        !std::equal(kMagic.begin(), kMagic.end(), bytes.begin()) ||
        bytes[4] != kVersion) {
        return std::nullopt;
    }

    const auto source_size = static_cast<std::size_t>(readU16(bytes, 5));
    const auto frame_size = static_cast<std::size_t>(readU32(bytes, 47));
    if (source_size == 0 || source_size > kMaxTransmitterBytes ||
        frame_size < 4 || frame_size > HostRfPeer::kMaxDatagramBytes ||
        source_size + frame_size != bytes.size() - kHeaderBytes) {
        return std::nullopt;
    }

    const auto source_begin = bytes.begin() +
                              static_cast<std::ptrdiff_t>(kHeaderBytes);
    const auto source_end =
        source_begin + static_cast<std::ptrdiff_t>(source_size);
    RfAirFrame frame;
    frame.transmitter.assign(source_begin, source_end);
    frame.frequency_hz = readU32(bytes, 7);
    frame.bandwidth_hz = readU32(bytes, 11);
    frame.tx_power_mw = readDouble(bytes, 15);
    frame.position = {readDouble(bytes, 23), readDouble(bytes, 31),
                      readDouble(bytes, 39)};
    frame.bytes.assign(source_end, bytes.end());
    if (!frameValidForWire(frame)) {
        return std::nullopt;
    }
    return frame;
}

sockaddr_in ipv4Address(const std::string& address, std::uint16_t port) {
    sockaddr_in result{};
    result.sin_family = AF_INET;
    result.sin_port = htons(port);
    if (::inet_pton(AF_INET, address.c_str(), &result.sin_addr) != 1) {
        throw std::invalid_argument(
            "RF peer addresses must be numeric IPv4 addresses");
    }
    return result;
}

} // namespace

HostRfPeer::~HostRfPeer() {
    deactivate();
}

bool HostRfPeer::activate(HostRfPeerConfig config) {
    deactivate();
    if (!config.trusted) {
        return false;
    }
    if (config.peer_port == 0 || config.peer_address.empty() ||
        config.bind_address.empty()) {
        throw std::invalid_argument("RF peer address and peer port are required");
    }
    validateBand(config.frequency_hz, config.bandwidth_hz);
    const auto local = ipv4Address(config.bind_address, config.bind_port);
    const auto remote = ipv4Address(config.peer_address, config.peer_port);

    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        throwSystemError("RF peer socket");
    }
    try {
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&local),
                   sizeof(local)) < 0) {
            throwSystemError("RF peer bind");
        }
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&remote),
                      sizeof(remote)) < 0) {
            throwSystemError("RF peer connect");
        }

        const auto current_flags = ::fcntl(fd, F_GETFL, 0);
        if (current_flags < 0 ||
            ::fcntl(fd, F_SETFL, current_flags | O_NONBLOCK) < 0) {
            throwSystemError("RF peer nonblocking mode");
        }

        sockaddr_in bound{};
        socklen_t bound_size = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound),
                          &bound_size) < 0) {
            throwSystemError("RF peer getsockname");
        }

        socket_fd_ = fd;
        bound_port_ = ntohs(bound.sin_port);
        config_ = std::move(config);
    } catch (...) {
        ::close(fd);
        throw;
    }
    return true;
}

void HostRfPeer::deactivate() noexcept {
    if (socket_fd_ >= 0) {
        ::close(socket_fd_);
        socket_fd_ = -1;
    }
    bound_port_ = 0;
    config_ = {};
}

bool HostRfPeer::enabled() const noexcept {
    return socket_fd_ >= 0;
}

std::uint16_t HostRfPeer::boundPort() const noexcept {
    return bound_port_;
}

bool HostRfPeer::sendFrame(const RfAirFrame& frame) {
    if (!enabled() || !frameValidForWire(frame) ||
        !frameWithinBand(frame, config_)) {
        return false;
    }
    const auto bytes = encodeDatagram(frame);
    const auto sent = ::send(socket_fd_, bytes.data(), bytes.size(), 0);
    if (sent < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return false;
        }
        throwSystemError("RF peer send");
    }
    if (static_cast<std::size_t>(sent) != bytes.size()) {
        throw std::runtime_error("RF peer sent a partial UDP datagram");
    }
    return true;
}

std::size_t HostRfPeer::poll(RfEther& ether) {
    if (!enabled()) {
        return 0;
    }

    std::array<std::uint8_t, kMaxDatagramBytes + 1> buffer{};
    std::size_t accepted = 0;
    while (true) {
        const auto received =
            ::recv(socket_fd_, buffer.data(), buffer.size(), 0);
        if (received < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            throwSystemError("RF peer receive");
        }
        const auto size = static_cast<std::size_t>(received);
        if (size > kMaxDatagramBytes) {
            continue;
        }
        auto frame = decodeDatagram(
            std::span<const std::uint8_t>(buffer.data(), size));
        if (!frame || !frameWithinBand(*frame, config_)) {
            continue;
        }
        try {
            ether.injectFrame(std::move(*frame));
            ++accepted;
        } catch (const std::invalid_argument&) {
            // Malformed or unsupported data from a configured peer is dropped.
        }
    }
    return accepted;
}

} // namespace bitling::daemon
