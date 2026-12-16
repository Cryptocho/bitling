#pragma once

#include "cpu.hpp"

#include <bitling_wave.h>

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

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
    void reset() noexcept;
    // Desk supplies the absolute first sample of each quantum before executing
    // guest instructions, then uses writeAt() to timestamp PWM MMIO changes.
    void beginQuantum(std::uint64_t firstSample);
    bool writeAt(std::uint32_t addr, std::uint32_t value,
                 std::uint64_t sampleIndex);

    // PWM phase is derived from the absolute 96 kHz sample index, so output
    // edges are stable at any simulation block boundary.
    bool pwmOutput(unsigned channel, std::uint64_t sampleIndex) const noexcept;
    bool pwmOutputEnabled(unsigned channel,
                          std::uint64_t sampleIndex) const noexcept;

private:
    struct PwmEvent {
        std::uint64_t sample = 0;
        unsigned channel = 0;
        std::uint32_t period = 0;
        std::uint32_t duty = 0;
        std::uint32_t control = 0;
    };

    struct PwmState {
        std::uint32_t period = 0;
        std::uint32_t duty = 0;
        std::uint32_t control = 0;
    };

    PwmState pwmStateAt(unsigned channel,
                        std::uint64_t sampleIndex) const noexcept;
    bool writePwm(std::uint32_t addr, std::uint32_t value,
                  unsigned& channel);
    bool runDma(std::uint32_t control);

    Chip chip_;
    WaveDmaAccess dmaAccess_;
    std::array<PwmState, 2> pwmState_{};
    std::array<PwmState, 2> pwmQuantumStart_{};
    std::uint64_t pwmQuantumFirstSample_ = 0;
    std::vector<PwmEvent> pwmEvents_;
    std::uint32_t dmaSource_ = 0;
    std::uint32_t dmaDestination_ = 0;
    std::uint32_t dmaLength_ = 0;
    std::uint32_t dmaStatus_ = 0;
};

} // namespace bitling
