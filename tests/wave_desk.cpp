#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <bitling_mmio.h>
#include <bitling_wave.h>

namespace {

using bitling::Chip;
using bitling::Desk;
using bitling::Pin;

constexpr float kSupply = 3.3F;
constexpr float kTolerance = 0.002F;

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::uint32_t lui(unsigned rd, std::uint32_t upper20) {
    return (upper20 << 12) | (rd << 7) | 0x37u;
}

std::uint32_t addi(unsigned rd, unsigned rs1, int immediate) {
    return ((static_cast<std::uint32_t>(immediate) & 0xfffu) << 20) |
           (rs1 << 15) | (rd << 7) | 0x13u;
}

std::uint32_t load(unsigned rd, unsigned rs1, int immediate) {
    return ((static_cast<std::uint32_t>(immediate) & 0xfffu) << 20) |
           (rs1 << 15) | (2u << 12) | (rd << 7) | 0x03u;
}

std::uint32_t store(unsigned rs2, unsigned rs1, int immediate) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0xfffu;
    return ((value >> 5) << 25) | (rs2 << 20) | (rs1 << 15) |
           (2u << 12) | ((value & 0x1fu) << 7) | 0x23u;
}

std::uint32_t branchNotEqual(unsigned rs1, unsigned rs2, int immediate) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0x1fffu;
    return (((value >> 12) & 1u) << 31) |
           (((value >> 5) & 0x3fu) << 25) | (rs2 << 20) | (rs1 << 15) |
           (1u << 12) | (((value >> 1) & 0xfu) << 8) |
           (((value >> 11) & 1u) << 7) | 0x63u;
}

void appendDelay(std::vector<std::uint32_t>& code, int iterations) {
    code.push_back(addi(5, 0, iterations));
    constexpr unsigned kNopsPerIteration = 5;
    const int branchBack = -static_cast<int>((kNopsPerIteration + 1) * 4);
    for (unsigned i = 0; i < kNopsPerIteration; ++i) {
        code.push_back(addi(0, 0, 0));
    }
    code.push_back(addi(5, 5, -1));
    code.push_back(branchNotEqual(5, 0, branchBack));
}

std::vector<std::uint8_t> image(const std::vector<std::uint32_t>& code) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(code.size() * sizeof(std::uint32_t));
    for (const std::uint32_t instruction : code) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<std::uint8_t>(instruction >> shift));
        }
    }
    return bytes;
}

std::vector<std::uint8_t> readImage(const char* path) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "could not open firmware ELF");
    const std::vector<char> raw{std::istreambuf_iterator<char>(input),
                                std::istreambuf_iterator<char>()};
    std::vector<std::uint8_t> bytes;
    bytes.reserve(raw.size());
    for (const char byte : raw) {
        bytes.push_back(static_cast<std::uint8_t>(
            static_cast<unsigned char>(byte)));
    }
    return bytes;
}

std::vector<std::uint32_t> m0PwmGuest() {
    std::vector<std::uint32_t> code{
        lui(1, 0x40001), // GPIO block
        lui(2, 0x0c),    // GPIO14/15 direction and output bits
        store(2, 1, 0),
        store(2, 1, 4),
        lui(3, 0x40007), // PWM block
        addi(4, 0, 8),
        store(4, 3, 0),
        addi(4, 0, 3),
        store(4, 3, 4),
        addi(4, 0, 1),
        store(4, 3, 8),
        addi(4, 0, 10),
        store(4, 3, 12),
        addi(4, 0, 4),
        store(4, 3, 16),
        addi(4, 0, 1),
        store(4, 3, 20),
        0x0000006fu, // jal x0,0
    };
    return code;
}

std::vector<std::uint32_t> gpioFallbackGuest() {
    return {
        lui(1, 0x40001),
        lui(2, 0x0c),
        store(2, 1, 0),
        store(2, 1, 4),
        0x0000006fu,
    };
}

std::vector<std::uint32_t> dmaGuest() {
    std::vector<std::uint32_t> code;
    appendDelay(code, 1400);

    code.insert(code.end(), {
        lui(10, 0x40009), // DMA base
        lui(11, 0x20000), // source RAM
        store(11, 10, 0),
        lui(12, 0x20000),
        addi(12, 12, 0x100), // destination RAM
        store(12, 10, 4),
        addi(13, 0, 8),
        store(13, 10, 8),
        addi(14, 0, 1),
        store(14, 10, 12), // RAM-to-RAM start
        load(15, 10, 12),
        lui(16, 0x20000),
        addi(16, 16, 0x200),
        store(15, 16, 0), // record first DMA status in guest RAM

        lui(11, 0x20000),
        addi(11, 11, 0x120), // source containing two DAC samples
        store(11, 10, 0),
        lui(12, 0x40008),
        addi(12, 12, 8), // DAC FIFO PUSH
        store(12, 10, 4),
        addi(13, 0, 8),
        store(13, 10, 8),
        addi(14, 0, 5), // START | DESTINATION_FIXED
        store(14, 10, 12),
        load(15, 10, 12),
        lui(17, 0x40000),
        addi(17, 17, 0x10),
        store(15, 17, 0), // last DMA status in persistent word
        0x0000006fu,
    });
    return code;
}

std::vector<std::uint32_t> streamingDacGuest() {
    std::vector<std::uint32_t> code{
        lui(1, 0x40008), // DAC block
        lui(2, 1),
        addi(2, 2, -1),  // 4095
        store(2, 1, 8),  // first sample is available immediately
    };
    appendDelay(code, 1400);
    code.push_back(addi(2, 0, 0));
    code.push_back(store(2, 1, 8)); // later stream sample
    code.push_back(0x0000006fu);
    return code;
}

void testM0PwmMuxAndAdcSampling() {
    Desk desk;
    const std::string pwmBoard = desk.addBoard("pwm", Chip::M0);
    const std::string gpioBoard = desk.addBoard("gpio", Chip::M0);
    desk.flash(pwmBoard, image(m0PwmGuest()));
    desk.flash(gpioBoard, image(gpioFallbackGuest()));
    desk.connect({pwmBoard, Pin::Gpio14}, {pwmBoard, Pin::Adc0});
    desk.connect({pwmBoard, Pin::Gpio15}, {pwmBoard, Pin::Adc1});
    desk.step();

    const auto pwm0 = desk.pinSamples({pwmBoard, Pin::Gpio14}, 64);
    const auto pwm1 = desk.pinSamples({pwmBoard, Pin::Gpio15}, 64);
    const auto adc0 = desk.adcSamples(pwmBoard, 0, 64);
    const auto adc1 = desk.adcSamples(pwmBoard, 1, 64);
    require(pwm0.size() == 64 && pwm1.size() == 64 &&
                adc0.size() == 64 && adc1.size() == 64,
            "PWM/ADC sample histories did not contain a full quantum");
    for (std::size_t sample = 0; sample < 64; ++sample) {
        const float expected0 = sample % 8 < 3 ? kSupply : 0.0F;
        const float expected1 = sample % 10 < 4 ? kSupply : 0.0F;
        require(std::abs(pwm0[sample] - expected0) < kTolerance &&
                    std::abs(adc0[sample] - expected0) < kTolerance,
                "PWM0/GPIO14 waveform did not match its 8/3 sample duty");
        require(std::abs(pwm1[sample] - expected1) < kTolerance &&
                    std::abs(adc1[sample] - expected1) < kTolerance,
                "PWM1/GPIO15 waveform did not match its 10/4 sample duty");
    }

    for (Pin pin : {Pin::Gpio14, Pin::Gpio15}) {
        const auto samples = desk.pinSamples({gpioBoard, pin}, 64);
        require(samples.size() == 64,
                "GPIO fallback pin missed its sample history");
        for (const float voltage : samples) {
            require(std::abs(voltage - kSupply) < kTolerance,
                    "disabled PWM did not preserve the GPIO output level");
        }
    }
}

void testGuestDmaAndDacEventTiming() {
    Desk desk;
    const std::string board = desk.addBoard("dsp", Chip::DSP1);
    desk.flash(board, image(dmaGuest()));
    desk.connect({board, Pin::Dac0}, {board, Pin::Adc0});

    constexpr std::uint32_t source = 0x20000000;
    constexpr std::uint32_t dacSource = 0x20000120;
    constexpr std::uint32_t destination = 0x20000100;
    constexpr std::array<std::uint8_t, 8> ramBytes{
        0x12, 0x34, 0x56, 0x78, 0xa5, 0x5a, 0xff, 0x00};
    constexpr std::array<std::uint8_t, 8> dacBytes{
        0xff, 0x0f, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00};
    require(desk.writePhysical(board, source, ramBytes) &&
                desk.writePhysical(board, dacSource, dacBytes),
            "could not initialize guest RAM for DMA firmware");

    desk.step();
    std::array<std::uint8_t, ramBytes.size()> copied{};
    require(desk.readPhysical(board, destination, copied) &&
                copied == ramBytes,
            "guest DMA did not copy RAM-to-RAM bytes");
    std::array<std::uint8_t, 4> firstStatus{};
    require(desk.readPhysical(board, 0x20000200, firstStatus) &&
                firstStatus[0] == BITLING_DMA_STATUS_DONE,
            "guest did not observe RAM-copy DMA completion");
    require(desk.flashDataWord(board) == BITLING_DMA_STATUS_DONE,
            "guest DMA-to-DAC FIFO did not report completion");

    const auto dac = desk.pinSamples({board, Pin::Dac0}, 64);
    const auto adc = desk.adcSamples(board, 0, 64);
    require(dac.size() == 64 && adc.size() == 64,
            "DMA DAC/ADC paths did not produce a full quantum");
    std::size_t firstHigh = 0;
    while (firstHigh < dac.size() && dac[firstHigh] < 3.0F) {
        ++firstHigh;
    }
    require(firstHigh >= 20 && firstHigh <= 40 &&
                firstHigh + 1 < dac.size(),
            "DMA-written DAC word was not delayed to a mid-quantum event");
    for (std::size_t sample = 0; sample < firstHigh; ++sample) {
        require(std::abs(dac[sample]) < kTolerance,
                "new DMA FIFO data played before its guest store event");
    }
    require(std::abs(dac[firstHigh] - kSupply) < kTolerance &&
                std::abs(dac[firstHigh + 1] -
                         (2048.0F * kSupply / 4095.0F)) < kTolerance,
            "DMA FIFO words did not reach DAC at consecutive sample indices");
    for (std::size_t sample = 0; sample < dac.size(); ++sample) {
        require(std::abs(adc[sample] - dac[sample]) < kTolerance,
                "ADC sampling did not observe the wired DMA DAC output");
    }
}

void testStreamingDacKeepsEarlierFifoWords() {
    Desk desk;
    const std::string board = desk.addBoard("stream", Chip::DSP1);
    desk.flash(board, image(streamingDacGuest()));
    desk.step();

    const auto samples = desk.pinSamples({board, Pin::Dac0}, 64);
    require(samples.size() == 64,
            "streaming DAC did not produce a full sample block");
    std::size_t firstLow = 0;
    while (firstLow < samples.size() && samples[firstLow] > 3.0F) {
        ++firstLow;
    }
    require(firstLow >= 20 && firstLow < samples.size(),
            "later FIFO word played before its write sample or never played");
    for (std::size_t sample = 0; sample < firstLow; ++sample) {
        require(std::abs(samples[sample] - kSupply) < kTolerance,
                "mid-block FIFO fill displaced an earlier valid sample");
    }
    for (std::size_t sample = firstLow; sample < samples.size(); ++sample) {
        require(std::abs(samples[sample]) < kTolerance,
                "later FIFO word did not begin at its available sample");
    }
}

void testSynthStream(const char* firmwarePath) {
    Desk desk;
    const std::string board = desk.addBoard("synth", Chip::DSP1);
    desk.flash(board, readImage(firmwarePath));
    const std::string echo = desk.addEchoCrystal("echo");
    desk.connect({board, Pin::Dac0}, {echo, Pin::In});
    desk.connect({board, Pin::Dac1}, {echo, Pin::DelayCv});
    desk.connect({board, Pin::Dac2}, {echo, Pin::FeedbackCv});
    desk.connect({echo, Pin::Out}, {board, Pin::Adc3});

    desk.step(4);
    const auto output = desk.pinSamples({board, Pin::Dac0}, 256);
    require(!desk.board(board).cpu_fault && output.size() == 256,
            "synth guest failed to run through timestamped DAC FIFO");
    float minimum = kSupply;
    float maximum = 0.0F;
    for (const float sample : output) {
        require(sample >= 0.0F && sample <= kSupply,
                "synth DAC sample exceeded the analog range");
        minimum = std::min(minimum, sample);
        maximum = std::max(maximum, sample);
    }
    require(maximum - minimum > 0.1F,
            "synth DAC stream stopped varying after FIFO timestamping");
}

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected synth.elf path");
        testM0PwmMuxAndAdcSampling();
        testGuestDmaAndDacEventTiming();
        testStreamingDacKeepsEarlierFifoWords();
        testSynthStream(argv[1]);
    } catch (const std::exception& error) {
        std::cerr << "wave Desk test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
