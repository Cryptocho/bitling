#include "wave_units.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace bitling {
namespace {

constexpr std::uint32_t kDmaControlMask =
    BITLING_DMA_START | BITLING_DMA_SOURCE_FIXED |
    BITLING_DMA_DESTINATION_FIXED;
constexpr std::uint32_t kMaximumDmaLength = 16u * 1024u * 1024u;
constexpr std::size_t kDmaChunkBytes = 256;

bool isPeripheralAddress(std::uint32_t address) noexcept {
    return (address & 0xf0000000u) == 0x40000000u;
}

std::uint32_t loadLittleEndian(const std::array<std::uint8_t, 4>& bytes) {
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

void storeLittleEndian(std::uint32_t value,
                       std::array<std::uint8_t, 4>& bytes) {
    bytes[0] = static_cast<std::uint8_t>(value);
    bytes[1] = static_cast<std::uint8_t>(value >> 8);
    bytes[2] = static_cast<std::uint8_t>(value >> 16);
    bytes[3] = static_cast<std::uint8_t>(value >> 24);
}

} // namespace

WaveUnits::WaveUnits(Chip chip, WaveDmaAccess dmaAccess)
    : chip_(chip), dmaAccess_(std::move(dmaAccess)) {}

void WaveUnits::reset() noexcept {
    pwmState_.fill({});
    pwmQuantumStart_.fill({});
    pwmQuantumFirstSample_ = 0;
    pwmEvents_.clear();
    dmaSource_ = 0;
    dmaDestination_ = 0;
    dmaLength_ = 0;
    dmaStatus_ = 0;
}

bool WaveUnits::read(std::uint32_t addr, std::uint32_t& value) {
    if ((addr & 3u) != 0u) {
        return false;
    }

    if (chip_ == Chip::M0) {
        if (addr < BITLING_PWM_BASE ||
            addr >= BITLING_PWM_BASE + 2 * BITLING_PWM_CHANNEL_STRIDE) {
            return false;
        }
        const unsigned channel =
            static_cast<unsigned>((addr - BITLING_PWM_BASE) /
                                  BITLING_PWM_CHANNEL_STRIDE);
        const std::uint32_t offset =
            (addr - BITLING_PWM_BASE) % BITLING_PWM_CHANNEL_STRIDE;
        switch (offset) {
        case 0x00:
            value = pwmState_[channel].period;
            return true;
        case 0x04:
            value = pwmState_[channel].duty;
            return true;
        case 0x08:
            value = pwmState_[channel].control;
            return true;
        default:
            return false;
        }
    }

    if (chip_ != Chip::M0 && addr >= BITLING_DMA_BASE &&
        addr < BITLING_DMA_BASE + 0x10u) {
        switch (addr - BITLING_DMA_BASE) {
        case 0x00:
            value = dmaSource_;
            return true;
        case 0x04:
            value = dmaDestination_;
            return true;
        case 0x08:
            value = dmaLength_;
            return true;
        case 0x0c:
            value = dmaStatus_;
            return true;
        default:
            return false;
        }
    }
    return false;
}

bool WaveUnits::write(std::uint32_t addr, std::uint32_t value) {
    if ((addr & 3u) != 0u) {
        return false;
    }

    if (chip_ == Chip::M0) {
        if (addr < BITLING_PWM_BASE ||
            addr >= BITLING_PWM_BASE + 2 * BITLING_PWM_CHANNEL_STRIDE) {
            return false;
        }
        unsigned channel = 0;
        if (!writePwm(addr, value, channel)) {
            return false;
        }
        pwmQuantumStart_ = pwmState_;
        pwmQuantumFirstSample_ = 0;
        pwmEvents_.clear();
        return true;
    }

    if (chip_ == Chip::M0 || addr < BITLING_DMA_BASE ||
        addr >= BITLING_DMA_BASE + 0x10u) {
        return false;
    }
    switch (addr - BITLING_DMA_BASE) {
    case 0x00:
        dmaSource_ = value;
        return true;
    case 0x04:
        dmaDestination_ = value;
        return true;
    case 0x08:
        dmaLength_ = value;
        return true;
    case 0x0c:
        if (value == 0) {
            dmaStatus_ = 0;
            return true;
        }
        if ((value & BITLING_DMA_START) == 0 ||
            (value & ~kDmaControlMask) != 0) {
            return false;
        }
        dmaStatus_ = BITLING_DMA_STATUS_BUSY;
        dmaStatus_ = runDma(value) ? BITLING_DMA_STATUS_DONE
                                   : BITLING_DMA_STATUS_ERROR;
        return true;
    default:
        return false;
    }
}

void WaveUnits::beginQuantum(std::uint64_t firstSample) {
    pwmQuantumStart_ = pwmState_;
    pwmQuantumFirstSample_ = firstSample;
    pwmEvents_.clear();
}

bool WaveUnits::writeAt(std::uint32_t addr, std::uint32_t value,
                        std::uint64_t sampleIndex) {
    if ((addr & 3u) != 0u) {
        return false;
    }
    if (chip_ == Chip::M0 && addr >= BITLING_PWM_BASE &&
        addr < BITLING_PWM_BASE + 2 * BITLING_PWM_CHANNEL_STRIDE) {
        unsigned channel = 0;
        if (!writePwm(addr, value, channel)) {
            return false;
        }
        const PwmState& state = pwmState_[channel];
        pwmEvents_.push_back(
            {sampleIndex, channel, state.period, state.duty, state.control});
        return true;
    }
    return write(addr, value);
}

bool WaveUnits::writePwm(std::uint32_t addr, std::uint32_t value,
                         unsigned& channel) {
    if (chip_ != Chip::M0 || addr < BITLING_PWM_BASE ||
        addr >= BITLING_PWM_BASE + 2 * BITLING_PWM_CHANNEL_STRIDE) {
        return false;
    }
    channel = static_cast<unsigned>((addr - BITLING_PWM_BASE) /
                                    BITLING_PWM_CHANNEL_STRIDE);
    const std::uint32_t offset =
        (addr - BITLING_PWM_BASE) % BITLING_PWM_CHANNEL_STRIDE;
    switch (offset) {
    case 0x00:
        pwmState_[channel].period = value;
        return true;
    case 0x04:
        pwmState_[channel].duty = value;
        return true;
    case 0x08:
        if ((value & ~BITLING_PWM_ENABLE) != 0) {
            return false;
        }
        pwmState_[channel].control = value;
        return true;
    default:
        return false;
    }
}

WaveUnits::PwmState WaveUnits::pwmStateAt(
    unsigned channel, std::uint64_t sampleIndex) const noexcept {
    if (channel >= pwmState_.size()) {
        return {};
    }
    PwmState state = pwmQuantumStart_[channel];
    if (sampleIndex < pwmQuantumFirstSample_) {
        return state;
    }
    for (const PwmEvent& event : pwmEvents_) {
        if (event.sample > sampleIndex) {
            break;
        }
        if (event.channel == channel) {
            state = {event.period, event.duty, event.control};
        }
    }
    return state;
}

bool WaveUnits::pwmOutput(unsigned channel,
                          std::uint64_t sampleIndex) const noexcept {
    if (!pwmOutputEnabled(channel, sampleIndex)) {
        return false;
    }
    const PwmState state = pwmStateAt(channel, sampleIndex);
    if (state.period == 0 || state.duty == 0) {
        return false;
    }
    return sampleIndex % state.period < state.duty;
}

bool WaveUnits::pwmOutputEnabled(
    unsigned channel, std::uint64_t sampleIndex) const noexcept {
    return chip_ == Chip::M0 && channel < pwmState_.size() &&
           (pwmStateAt(channel, sampleIndex).control & BITLING_PWM_ENABLE) != 0;
}

bool WaveUnits::runDma(std::uint32_t control) {
    if (dmaLength_ == 0 || dmaLength_ > kMaximumDmaLength) {
        return false;
    }
    const bool sourceFixed = (control & BITLING_DMA_SOURCE_FIXED) != 0;
    const bool destinationFixed =
        (control & BITLING_DMA_DESTINATION_FIXED) != 0;
    const bool sourcePeripheral = isPeripheralAddress(dmaSource_);
    const bool destinationPeripheral = isPeripheralAddress(dmaDestination_);
    if ((sourceFixed && !sourcePeripheral) ||
        (destinationFixed && !destinationPeripheral)) {
        return false;
    }

    if (!sourcePeripheral && !destinationPeripheral) {
        if (!dmaAccess_.readMemory || !dmaAccess_.writeMemory) {
            return false;
        }
        std::array<std::uint8_t, kDmaChunkBytes> chunk{};
        std::uint32_t offset = 0;
        while (offset < dmaLength_) {
            const std::size_t count =
                (dmaLength_ - offset < chunk.size())
                    ? static_cast<std::size_t>(dmaLength_ - offset)
                    : chunk.size();
            const std::uint64_t source =
                static_cast<std::uint64_t>(dmaSource_) + offset;
            const std::uint64_t destination =
                static_cast<std::uint64_t>(dmaDestination_) + offset;
            if (source > UINT32_MAX || destination > UINT32_MAX ||
                !dmaAccess_.readMemory(
                    static_cast<std::uint32_t>(source),
                    std::span<std::uint8_t>(chunk).first(count)) ||
                !dmaAccess_.writeMemory(
                    static_cast<std::uint32_t>(destination),
                    std::span<const std::uint8_t>(chunk).first(count))) {
                return false;
            }
            offset += static_cast<std::uint32_t>(count);
        }
        return true;
    }

    if ((dmaLength_ & 3u) != 0u ||
        (sourcePeripheral && (dmaSource_ & 3u) != 0u) ||
        (destinationPeripheral && (dmaDestination_ & 3u) != 0u) ||
        !dmaAccess_.readMemory || !dmaAccess_.writeMemory ||
        (sourcePeripheral && !dmaAccess_.readPeripheral) ||
        (destinationPeripheral && !dmaAccess_.writePeripheral)) {
        return false;
    }

    for (std::uint32_t offset = 0; offset < dmaLength_; offset += 4) {
        const std::uint64_t source =
            static_cast<std::uint64_t>(dmaSource_) +
            (sourceFixed ? 0u : offset);
        const std::uint64_t destination =
            static_cast<std::uint64_t>(dmaDestination_) +
            (destinationFixed ? 0u : offset);
        if (source > UINT32_MAX || destination > UINT32_MAX) {
            return false;
        }

        std::array<std::uint8_t, 4> bytes{};
        std::uint32_t word = 0;
        if (sourcePeripheral) {
            if (!dmaAccess_.readPeripheral(
                    static_cast<std::uint32_t>(source), word)) {
                return false;
            }
            storeLittleEndian(word, bytes);
        } else if (!dmaAccess_.readMemory(
                       static_cast<std::uint32_t>(source), bytes)) {
            return false;
        }

        if (destinationPeripheral) {
            if (!sourcePeripheral) {
                word = loadLittleEndian(bytes);
            }
            if (!dmaAccess_.writePeripheral(
                    static_cast<std::uint32_t>(destination), word)) {
                return false;
            }
        } else if (!dmaAccess_.writeMemory(
                       static_cast<std::uint32_t>(destination), bytes)) {
            return false;
        }
    }
    return true;
}

} // namespace bitling
