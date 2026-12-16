#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using bitling::Chip;
using bitling::ComponentFault;
using bitling::Desk;
using bitling::LedSnapshot;
using bitling::Pin;
using bitling::PinRef;

constexpr float kLogicThreshold = 1.65F;
constexpr float kHighVoltage = 2.9F;
constexpr std::size_t kUartSamplesPerBit = 10;
constexpr std::size_t kOledWidth = 128;

void require(bool condition, std::string_view message)
{
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::vector<std::uint8_t> readImage(const char* path)
{
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "cannot open firmware ELF");

    const std::vector<char> raw{std::istreambuf_iterator<char>(input),
                                std::istreambuf_iterator<char>()};
    std::vector<std::uint8_t> image;
    image.reserve(raw.size());
    for (const char byte : raw) {
        image.push_back(static_cast<std::uint8_t>(
            static_cast<unsigned char>(byte)));
    }
    require(!image.empty(), "firmware ELF is empty");
    return image;
}

bool isHigh(float voltage)
{
    return voltage >= kLogicThreshold;
}

void connect(Desk& desk, std::string_view a, Pin a_pin,
             std::string_view b, Pin b_pin)
{
    desk.connect(PinRef{std::string(a), a_pin}, PinRef{std::string(b), b_pin});
}

void testBlinkSafe(const char* firmware_path)
{
    const auto firmware = readImage(firmware_path);
    Desk desk;
    desk.addBoard("m0", Chip::M0);
    desk.flash("m0", firmware);
    desk.addResistor("r220", 220.0F);
    desk.addLed("red");
    connect(desk, "m0", Pin::Gpio0, "r220", Pin::A);
    connect(desk, "r220", Pin::B, "red", Pin::A);
    connect(desk, "red", Pin::B, "m0", Pin::Gnd);

    float peak_current_ma = 0.0F;
    std::uint64_t previous_lit_samples = 0;
    std::vector<std::uint8_t> gpio_phase_samples;
    gpio_phase_samples.reserve(59 * bitling::kSamplesPerQuantum);
    const PinRef gpio0{"m0", Pin::Gpio0};

    for (std::size_t quantum = 0; quantum < 60; ++quantum) {
        desk.step();
        const LedSnapshot led = desk.led("red");
        require(!led.fault.has_value(), "safe LED circuit faulted");
        require(led.smoke_events == 0, "safe LED circuit emitted smoke");
        peak_current_ma = std::max(peak_current_ma, led.peak_current_ma);
        const auto gpio_samples = desk.pinSamples(gpio0, bitling::kSamplesPerQuantum);
        require(gpio_samples.size() == bitling::kSamplesPerQuantum,
                "GPIO0 did not retain a complete quantum of samples");

        // The first block contains the direction-register transition from HiZ.
        // Check alignment only once GPIO0 is an established output.
        if (quantum == 0) {
            previous_lit_samples = led.lit_samples;
            continue;
        }

        const auto high_count = static_cast<std::uint64_t>(
            std::count_if(gpio_samples.begin(), gpio_samples.end(),
                          [](float voltage) { return isHigh(voltage); }));
        require(led.lit_samples - previous_lit_samples == high_count,
                "LED conducting samples do not align with GPIO0 high samples");
        previous_lit_samples = led.lit_samples;

        const bool gpio_high = isHigh(gpio_samples.back());
        require(led.lit == gpio_high,
                "LED lit state does not match the GPIO0 level");
        if (gpio_high) {
            require(led.current_ma >= 5.5F && led.current_ma <= 6.5F,
                    "LED current was not about 5.9 mA during the high phase");
        } else {
            require(led.current_ma < 0.05F,
                    "LED carried current during the GPIO0 low phase");
        }

        for (const float voltage : gpio_samples) {
            gpio_phase_samples.push_back(
                static_cast<std::uint8_t>(isHigh(voltage)));
        }
    }

    struct PhaseRun {
        bool high;
        std::uint64_t samples;
    };
    std::vector<PhaseRun> runs;
    for (const std::uint8_t sample : gpio_phase_samples) {
        const bool high = sample != 0;
        if (runs.empty() || runs.back().high != high) {
            runs.push_back({high, 1});
        } else {
            ++runs.back().samples;
        }
    }

    require(runs.size() == 4 &&
                !runs[0].high && runs[1].high &&
                !runs[2].high && runs[3].high,
            "safe blink did not produce both phases for two full cycles");
    require(runs[0].samples >= 800 && runs[0].samples <= 1020,
            "initial GPIO0 low phase was not about 10 ms");
    require(runs[1].samples >= 900 && runs[1].samples <= 1020 &&
                runs[2].samples >= 900 && runs[2].samples <= 1020 &&
                runs[3].samples >= 900 && runs[3].samples <= 1020,
            "GPIO0 blink phases were not about 10 ms each");
    require(peak_current_ma >= 5.5F && peak_current_ma <= 6.5F,
            "safe LED current was not about 5.9 mA");
}

void testBlinkOvercurrentReset(const char* firmware_path)
{
    const auto firmware = readImage(firmware_path);
    Desk desk;
    desk.addBoard("m0", Chip::M0);
    desk.flash("m0", firmware);
    desk.addLed("red");
    connect(desk, "m0", Pin::Gpio0, "red", Pin::A);
    connect(desk, "red", Pin::B, "m0", Pin::Gnd);

    const PinRef gpio0{"m0", Pin::Gpio0};
    std::optional<std::size_t> first_high_quantum;
    std::optional<std::size_t> fault_quantum;
    bool previous_high = false;
    for (std::size_t quantum = 0; quantum < 20; ++quantum) {
        desk.step();
        const auto gpio_samples = desk.pinSamples(gpio0, bitling::kSamplesPerQuantum);
        require(gpio_samples.size() == bitling::kSamplesPerQuantum,
                "GPIO0 did not retain a complete quantum of samples");
        const LedSnapshot led = desk.led("red");

        if (quantum == 0) {
            require(!led.fault.has_value() && led.smoke_events == 0,
                    "LED faulted before the GPIO0 output was established");
            previous_high = isHigh(gpio_samples.back());
            continue;
        }
        for (const float voltage : gpio_samples) {
            const bool high = isHigh(voltage);
            if (!previous_high && high && !first_high_quantum.has_value()) {
                first_high_quantum = quantum;
            }
            previous_high = high;
        }

        if (!first_high_quantum.has_value()) {
            require(!led.fault.has_value() && led.smoke_events == 0,
                    "unresisted LED faulted before GPIO0's first high edge");
        } else if (led.fault.has_value()) {
            fault_quantum = quantum;
            break;
        } else {
            require(quantum == *first_high_quantum,
                    "overcurrent fault was delayed beyond the first high quantum");
        }
    }

    const LedSnapshot faulted = desk.led("red");
    require(first_high_quantum.has_value(),
            "blink firmware produced no GPIO0 rising edge");
    require(fault_quantum == first_high_quantum,
            "unresisted LED fault did not occur on GPIO0's first high quantum");
    require(faulted.fault == ComponentFault::Overcurrent,
            "unresisted LED did not latch an overcurrent fault");
    require(faulted.smoke_events == 1, "overcurrent should emit one smoke event");
    require(faulted.peak_current_ma > 20.0F,
            "unresisted LED fault did not follow an overcurrent sample");
    require(!faulted.lit && faulted.current_ma == 0.0F,
            "faulted LED should be open-circuit");
    require(desk.board("m0").cycles > 0, "blink firmware did not execute");

    desk.reset("m0");
    require(desk.board("m0").cycles == 0, "board reset did not reset CPU cycles");
    const LedSnapshot after_reset = desk.led("red");
    require(after_reset.fault == ComponentFault::Overcurrent &&
                after_reset.smoke_events == 1,
            "board reset must not repair a permanently damaged LED");

    desk.step(60);
    const LedSnapshot after_restart = desk.led("red");
    require(after_restart.fault == ComponentFault::Overcurrent,
            "overcurrent fault cleared after firmware restart");
    require(after_restart.smoke_events == 1,
            "reset caused a duplicate overcurrent smoke event");
    require(!after_restart.lit && after_restart.current_ma == 0.0F,
            "faulted LED conducted after firmware restart");
    require(desk.board("m0").cycles > 0, "firmware did not run after reset");
}

std::optional<std::size_t> firstFallingEdge(const std::vector<float>& samples)
{
    for (std::size_t i = 1; i < samples.size(); ++i) {
        if (isHigh(samples[i - 1]) && !isHigh(samples[i])) {
            return i;
        }
    }
    return std::nullopt;
}

bool uartFrameMatchesAt(const std::vector<float>& samples,
                        std::size_t start,
                        std::uint8_t byte)
{
    constexpr std::size_t frame_samples = kUartSamplesPerBit * 10;
    if (start + frame_samples > samples.size()) {
        return false;
    }
    for (std::size_t i = 0; i < kUartSamplesPerBit; ++i) {
        if (isHigh(samples[start + i])) {
            return false;
        }
    }
    for (unsigned bit = 0; bit < 8; ++bit) {
        const bool expected_high = ((byte >> bit) & 1U) != 0;
        const std::size_t bit_start =
            start + kUartSamplesPerBit * (static_cast<std::size_t>(bit) + 1);
        for (std::size_t i = 0; i < kUartSamplesPerBit; ++i) {
            if (isHigh(samples[bit_start + i]) != expected_high) {
                return false;
            }
        }
    }
    const std::size_t stop_start = start + kUartSamplesPerBit * 9;
    for (std::size_t i = 0; i < kUartSamplesPerBit; ++i) {
        if (!isHigh(samples[stop_start + i])) {
            return false;
        }
    }
    return true;
}

std::uint8_t sampleToTraceRow(float voltage)
{
    const double normalized = std::clamp(static_cast<double>(voltage) / 3.3, 0.0, 1.0);
    const auto adc = static_cast<std::uint32_t>(std::lround(normalized * 4095.0));
    const std::uint32_t raw = adc >> 6;
    const std::uint32_t scaled = ((raw << 5) + (raw << 3) + (raw << 1)) >> 6;
    return static_cast<std::uint8_t>(52U - scaled);
}

using Framebuffer = std::array<std::uint8_t, bitling::kOledFramebufferBytes>;

Framebuffer traceForSamples(const std::vector<float>& samples,
                            std::size_t start,
                            bool& varying)
{
    std::array<std::uint8_t, kOledWidth> rows{};
    for (std::size_t x = 0; x < kOledWidth; ++x) {
        rows[x] = sampleToTraceRow(samples[start + x]);
    }
    varying = std::any_of(rows.begin() + 1, rows.end(),
                          [&rows](std::uint8_t row) { return row != rows.front(); });

    Framebuffer expected{};
    const auto set_pixel = [&expected](std::size_t x, std::uint8_t y) {
        const std::size_t index = (static_cast<std::size_t>(y) / 8) * kOledWidth + x;
        expected[index] |= static_cast<std::uint8_t>(1U << (y % 8));
    };
    for (std::size_t x = 0; x < kOledWidth; ++x) {
        const std::uint8_t y = rows[x];
        if (x == 0) {
            set_pixel(x, y);
            continue;
        }
        const std::uint8_t previous = rows[x - 1];
        const std::uint8_t low = std::min(y, previous);
        const std::uint8_t high = std::max(y, previous);
        for (unsigned row = low; row <= high; ++row) {
            set_pixel(x, static_cast<std::uint8_t>(row));
        }
    }
    return expected;
}

bool visibleTraceMatchesSamples(const Framebuffer& framebuffer,
                                const std::vector<float>& adc_samples,
                                std::size_t start,
                                bool require_varying)
{
    if (start + kOledWidth > adc_samples.size()) {
        return false;
    }
    bool varying = false;
    const Framebuffer expected = traceForSamples(adc_samples, start, varying);
    return (!require_varying || varying) && expected == framebuffer;
}

void testUartScope(const char* uart_path, const char* scope_path)
{
    const auto uart_firmware = readImage(uart_path);
    const auto scope_firmware = readImage(scope_path);

    Desk desk;
    desk.addBoard("sender", Chip::M0);
    desk.addBoard("scope", Chip::DSP1);
    desk.flash("sender", uart_firmware);
    desk.flash("scope", scope_firmware);
    desk.setPull(PinRef{"sender", Pin::Gpio1}, bitling::Pull::Up);
    desk.setPull(PinRef{"scope", Pin::Gpio1}, bitling::Pull::Up);
    desk.addOled("display");
    connect(desk, "sender", Pin::Uart0Tx, "scope", Pin::Adc0);
    connect(desk, "scope", Pin::Spi0Sck, "display", Pin::Sck);
    connect(desk, "scope", Pin::Spi0Mosi, "display", Pin::Mosi);
    connect(desk, "scope", Pin::Spi0Cs, "display", Pin::Cs);

    for (std::size_t quantum = 0; quantum < 10; ++quantum) {
        desk.step();
    }

    const auto tx_samples = desk.pinSamples(PinRef{"sender", Pin::Uart0Tx});
    auto adc_samples = desk.adcSamples("scope", 0);
    require(tx_samples.size() >= 10 * bitling::kSamplesPerQuantum,
            "UART source did not retain ten quanta of samples");
    require(adc_samples.size() == tx_samples.size(),
            "source and ADC histories have different lengths");

    for (std::size_t i = 0; i < bitling::kSamplesPerQuantum; ++i) {
        require(adc_samples[i] >= kHighVoltage,
                "ADC did not begin with the initial idle-high transport quantum");
    }
    bool observed_unshifted_difference = false;
    for (std::size_t i = bitling::kSamplesPerQuantum; i < tx_samples.size(); ++i) {
        require(std::abs(adc_samples[i] -
                         tx_samples[i - bitling::kSamplesPerQuantum]) < 0.001F,
                "ADC samples do not match UART output delayed by one quantum");
        observed_unshifted_difference =
            observed_unshifted_difference ||
            (isHigh(adc_samples[i]) != isHigh(tx_samples[i]));
    }
    require(observed_unshifted_difference,
            "inter-board transport did not expose a one-quantum waveform delay");

    const auto first = firstFallingEdge(adc_samples);
    require(first.has_value(),
            "ADC waveform did not contain its first UART start edge");
    require(*first >= kUartSamplesPerBit,
            "UART start edge has no preceding idle-high bit");
    for (std::size_t i = *first - kUartSamplesPerBit; i < *first; ++i) {
        require(isHigh(adc_samples[i]),
                "first ADC UART frame lacks ten idle-high samples");
    }
    require(uartFrameMatchesAt(adc_samples, *first, 0x48),
            "first ADC 9600-baud frame was not 'H' (8N1)");
    require(uartFrameMatchesAt(adc_samples, *first + 100, 0x49),
            "second ADC 9600-baud frame was not contiguous 'I' (8N1)");
    require(uartFrameMatchesAt(adc_samples, *first + 200, 0x0a),
            "third ADC 9600-baud frame was not contiguous newline (8N1)");

    const auto first_frame = desk.oled("display");
    require(first_frame.frame_count == 1,
            "scope did not commit exactly one initial OLED trace in ten quanta");
    require(visibleTraceMatchesSamples(first_frame.framebuffer, adc_samples, 0, false),
            "initial OLED trace does not match its first 128 real ADC samples");

    desk.step(50);
    adc_samples = desk.adcSamples("scope", 0);
    const auto refreshed_frame = desk.oled("display");
    require(refreshed_frame.frame_count >= 2,
            "scope did not refresh after its initial trace");
    require(adc_samples.size() >= 3200,
            "scope did not retain samples consumed for live refresh");
    require(visibleTraceMatchesSamples(refreshed_frame.framebuffer,
                                       adc_samples, 3202, true),
            "refreshed OLED trace does not match ADC samples 3202..3329");
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc == 3 && std::string_view(argv[1]) == "blink-safe") {
            testBlinkSafe(argv[2]);
        } else if (argc == 3 &&
                   std::string_view(argv[1]) == "blink-overcurrent-reset") {
            testBlinkOvercurrentReset(argv[2]);
        } else if (argc == 4 && std::string_view(argv[1]) == "uart-scope") {
            testUartScope(argv[2], argv[3]);
        } else {
            throw std::invalid_argument(
                "expected blink-safe <elf>, blink-overcurrent-reset <elf>, "
                "or uart-scope <uart.elf> <scope.elf>");
        }
    } catch (const std::exception& error) {
        std::cerr << "M0 end-to-end test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
