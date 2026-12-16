#pragma once

#include "cpu.hpp"

#include <bitling_wave.h>

#include <cstdint>
#include <functional>
#include <span>

namespace bitling {

// DMA accesses physical guest memory only through the bounded CPU debug APIs.
// Optional peripheral callbacks provide word-wide access to Desk-owned FIFOs.
struct WaveDmaAccess {
    std::function<bool(std::uint32_t, std::span<std::uint8_t>)> readMemory;
    std::function<bool(std::uint32_t, std::span<const std::uint8_t>)>
        writeMemory;
    std::function<bool(std::uint32_t, std::uint32_t&)> readPeripheral;
    std::function<bool(std::uint32_t, std::uint32_t)> writePeripheral;
};

// M0 dual PWM and DSP1/SOC1 DMA register block.
class WaveUnits final : public Mmio {
public:
    explicit WaveUnits(Chip chip, WaveDmaAccess dmaAccess = {});

    bool read(std::uint32_t addr, std::uint32_t& value) override;
    bool write(std::uint32_t addr, std::uint32_t value) override;

    // PWM phase is derived from the absolute 96 kHz sample index, so output
    // edges are stable at any simulation block boundary.
    bool pwmOutput(unsigned channel, std::uint64_t sampleIndex) const noexcept;

private:
    bool runDma(std::uint32_t control);

    Chip chip_;
    WaveDmaAccess dmaAccess_;
    std::uint32_t pwmPeriod_[2]{};
    std::uint32_t pwmDuty_[2]{};
    std::uint32_t pwmControl_[2]{};
    std::uint32_t dmaSource_ = 0;
    std::uint32_t dmaDestination_ = 0;
    std::uint32_t dmaLength_ = 0;
    std::uint32_t dmaStatus_ = 0;
};

} // namespace bitling
