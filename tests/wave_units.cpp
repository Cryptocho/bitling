#include "sim/cpu.hpp"
#include "sim/wave_units.hpp"

#include <bitling_mmio.h>
#include <bitling_wave.h>

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

using bitling::Chip;
using bitling::Cpu;
using bitling::WaveDmaAccess;
using bitling::WaveUnits;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void write(WaveUnits& units, std::uint32_t address, std::uint32_t value) {
    require(units.write(address, value), "wave unit rejected a mapped write");
}

std::uint32_t read(WaveUnits& units, std::uint32_t address) {
    std::uint32_t value = 0;
    require(units.read(address, value), "wave unit rejected a mapped read");
    return value;
}

void testSampleIndexedPwm() {
    WaveUnits units(Chip::M0);
    write(units, BITLING_PWM_PERIOD(0), 4);
    write(units, BITLING_PWM_DUTY(0), 2);
    write(units, BITLING_PWM_CONTROL(0), BITLING_PWM_ENABLE);
    write(units, BITLING_PWM_PERIOD(1), 7);
    write(units, BITLING_PWM_DUTY(1), 3);
    write(units, BITLING_PWM_CONTROL(1), BITLING_PWM_ENABLE);

    constexpr std::array<bool, 12> channel0{
        true, true, false, false, true, true,
        false, false, true, true, false, false};
    constexpr std::array<bool, 12> channel1{
        true, true, true, false, false, false,
        false, true, true, true, false, false};
    for (std::uint64_t sample = 0; sample < channel0.size(); ++sample) {
        require(units.pwmOutput(0, sample) == channel0[sample],
                "PWM0 edge did not follow its absolute sample phase");
        require(units.pwmOutput(1, sample) == channel1[sample],
                "PWM1 edge did not follow its absolute sample phase");
    }

    write(units, BITLING_PWM_CONTROL(0), 0);
    write(units, BITLING_PWM_DUTY(1), 0);
    require(!units.pwmOutput(0, 0) && !units.pwmOutput(0, 1'000'000),
            "disabled PWM output was not off");
    require(!units.pwmOutput(1, 0),
            "zero-duty PWM output was not off");
    require(!units.pwmOutput(2, 0),
            "an invalid PWM channel was reported on");

    std::uint32_t value = 0;
    require(!units.read(BITLING_PWM_BASE + 1, value),
            "misaligned PWM MMIO read was accepted");
    require(!units.write(BITLING_PWM_BASE + 0x18, 1),
            "out-of-range PWM MMIO write was accepted");
    require(!units.read(BITLING_DMA_BASE, value),
            "M0 unexpectedly exposed DMA registers");
}

void testSampleTimestampedPwmWrites() {
    WaveUnits units(Chip::M0);
    units.beginQuantum(64);
    write(units, BITLING_PWM_PERIOD(0), 8);
    write(units, BITLING_PWM_DUTY(0), 3);
    write(units, BITLING_PWM_CONTROL(0), 0);
    units.beginQuantum(128);
    require(units.writeAt(BITLING_PWM_PERIOD(0), 8, 152) &&
                units.writeAt(BITLING_PWM_DUTY(0), 3, 152) &&
                units.writeAt(BITLING_PWM_CONTROL(0), BITLING_PWM_ENABLE, 152),
            "timestamped PWM register write failed");
    require(!units.pwmOutputEnabled(0, 151) &&
                !units.pwmOutput(0, 151),
            "PWM write affected a sample before its MMIO event");
    require(units.pwmOutputEnabled(0, 152) &&
                units.pwmOutput(0, 152) &&
                units.pwmOutput(0, 154) &&
                !units.pwmOutput(0, 155),
            "PWM write did not take effect at its exact event sample");
    require(units.writeAt(BITLING_PWM_CONTROL(0), 0, 156) &&
                !units.pwmOutputEnabled(0, 156),
            "PWM disable was not timestamped");
    require(units.writeAt(BITLING_PWM_CONTROL(0), BITLING_PWM_ENABLE, 160),
            "PWM re-enable was not timestamped");
    units.beginQuantum(192);
    require(units.pwmOutput(0, 192) &&
                units.pwmOutput(0, 194) &&
                !units.pwmOutput(0, 195),
            "PWM state did not carry into the next quantum");
}

void testDmaGuestMemoryCopyAndErrors() {
    Cpu cpu(Chip::DSP1);
    WaveDmaAccess access{
        [&cpu](std::uint32_t address, std::span<std::uint8_t> bytes) {
            return cpu.readDebugMemory(address, bytes);
        },
        [&cpu](std::uint32_t address,
               std::span<const std::uint8_t> bytes) {
            return cpu.writeDebugMemory(address, bytes);
        },
        {},
        {},
    };
    WaveUnits units(Chip::DSP1, std::move(access));

    constexpr std::uint32_t source = 0x20000040;
    constexpr std::uint32_t destination = 0x20000120;
    std::array<std::uint8_t, 19> input{};
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<std::uint8_t>(i * 17u + 3u);
    }
    require(cpu.writeDebugMemory(source, input),
            "test could not initialize guest RAM");

    write(units, BITLING_DMA_SOURCE, source);
    write(units, BITLING_DMA_DESTINATION, destination);
    write(units, BITLING_DMA_LENGTH, input.size());
    write(units, BITLING_DMA_CONTROL, BITLING_DMA_START);
    require(read(units, BITLING_DMA_CONTROL) == BITLING_DMA_STATUS_DONE,
            "valid DMA did not complete");
    std::array<std::uint8_t, input.size()> copied{};
    require(cpu.readDebugMemory(destination, copied) && copied == input,
            "DMA did not copy the guest RAM bytes exactly");

    write(units, BITLING_DMA_CONTROL, 0);
    write(units, BITLING_DMA_SOURCE, 0x10000000);
    write(units, BITLING_DMA_DESTINATION, destination);
    write(units, BITLING_DMA_LENGTH, 4);
    write(units, BITLING_DMA_CONTROL, BITLING_DMA_START);
    require(read(units, BITLING_DMA_CONTROL) == BITLING_DMA_STATUS_ERROR,
            "unmapped DMA source did not report an error");

    write(units, BITLING_DMA_CONTROL, 0);
    write(units, BITLING_DMA_SOURCE, source);
    write(units, BITLING_DMA_DESTINATION, 0);
    write(units, BITLING_DMA_LENGTH, 4);
    write(units, BITLING_DMA_CONTROL, BITLING_DMA_START);
    require(read(units, BITLING_DMA_CONTROL) == BITLING_DMA_STATUS_ERROR,
            "write to read-only flash did not report a DMA error");
    std::uint32_t value = 0;
    require(!units.read(BITLING_DMA_BASE + 0x10, value),
            "out-of-range DMA MMIO read was accepted");
}

void testDmaFifoTransfers() {
    Cpu cpu(Chip::DSP1);
    constexpr std::uint32_t fifo = BITLING_DAC_FIFO_PUSH;
    std::vector<std::uint32_t> fifoWords;
    WaveDmaAccess access{
        [&cpu](std::uint32_t address, std::span<std::uint8_t> bytes) {
            return cpu.readDebugMemory(address, bytes);
        },
        [&cpu](std::uint32_t address,
               std::span<const std::uint8_t> bytes) {
            return cpu.writeDebugMemory(address, bytes);
        },
        {},
        [&fifoWords](std::uint32_t address, std::uint32_t value) {
            if (address != fifo) {
                return false;
            }
            fifoWords.push_back(value);
            return true;
        },
    };
    WaveUnits units(Chip::DSP1, std::move(access));

    constexpr std::uint32_t source = 0x20000080;
    constexpr std::array<std::uint8_t, 8> input{
        0x78, 0x56, 0x34, 0x12, 0xef, 0xcd, 0xab, 0x90};
    require(cpu.writeDebugMemory(source, input),
            "test could not initialize FIFO source RAM");
    write(units, BITLING_DMA_SOURCE, source);
    write(units, BITLING_DMA_DESTINATION, fifo);
    write(units, BITLING_DMA_LENGTH, input.size());
    write(units, BITLING_DMA_CONTROL,
          BITLING_DMA_START | BITLING_DMA_DESTINATION_FIXED);
    require(read(units, BITLING_DMA_CONTROL) == BITLING_DMA_STATUS_DONE,
            "RAM-to-FIFO DMA did not complete");
    require(fifoWords == std::vector<std::uint32_t>{0x12345678, 0x90abcdef},
            "DMA did not send little-endian words to the fixed FIFO address");

    std::size_t fifoRead = 0;
    WaveDmaAccess readAccess{
        [&cpu](std::uint32_t address, std::span<std::uint8_t> bytes) {
            return cpu.readDebugMemory(address, bytes);
        },
        [&cpu](std::uint32_t address,
               std::span<const std::uint8_t> bytes) {
            return cpu.writeDebugMemory(address, bytes);
        },
        [&fifoWords, &fifoRead](std::uint32_t address, std::uint32_t& value) {
            if (address != fifo || fifoRead == fifoWords.size()) {
                return false;
            }
            value = fifoWords[fifoRead++];
            return true;
        },
        {},
    };
    WaveUnits fifoToRam(Chip::DSP1, std::move(readAccess));
    constexpr std::uint32_t output = 0x20000100;
    write(fifoToRam, BITLING_DMA_SOURCE, fifo);
    write(fifoToRam, BITLING_DMA_DESTINATION, output);
    write(fifoToRam, BITLING_DMA_LENGTH, input.size());
    write(fifoToRam, BITLING_DMA_CONTROL,
          BITLING_DMA_START | BITLING_DMA_SOURCE_FIXED);
    require(read(fifoToRam, BITLING_DMA_CONTROL) == BITLING_DMA_STATUS_DONE,
            "FIFO-to-RAM DMA did not complete");
    std::array<std::uint8_t, input.size()> copied{};
    require(cpu.readDebugMemory(output, copied) && copied == input,
            "FIFO-to-RAM DMA did not preserve little-endian bytes");
}

void testSoc1ExposesDma() {
    WaveUnits units(Chip::SOC1);
    write(units, BITLING_DMA_SOURCE, 0x20000000);
    require(read(units, BITLING_DMA_SOURCE) == 0x20000000,
            "SOC1 did not expose DMA registers");
    std::uint32_t value = 0;
    require(!units.read(BITLING_PWM_BASE, value),
            "SOC1 unexpectedly exposed M0 PWM registers");
}

} // namespace

int main() {
    try {
        testSampleIndexedPwm();
        testSampleTimestampedPwmWrites();
        testDmaGuestMemoryCopyAndErrors();
        testDmaFifoTransfers();
        testSoc1ExposesDma();
    } catch (const std::exception& error) {
        std::cerr << "wave units test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
