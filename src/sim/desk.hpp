#pragma once

#include "cpu.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bitling {

inline constexpr std::uint32_t kSampleRateHz = 96'000;
inline constexpr std::size_t kSamplesPerQuantum = 64;
inline constexpr std::size_t kOledFramebufferBytes = 128 * 64 / 8;

// Board pins and the generic endpoints exposed by passive/display components.
enum class Pin : std::uint8_t {
    Gpio0,
    Gpio1,
    Gpio2,
    Gpio3,
    Gpio4,
    Gpio5,
    Gpio6,
    Gpio7,
    Gpio8,
    Gpio9,
    Gpio10,
    Gpio11,
    Gpio12,
    Gpio13,
    Gpio14,
    Gpio15,
    Gpio16,
    Gpio17,
    Gpio18,
    Gpio19,
    Gpio20,
    Gpio21,
    Gpio22,
    Gpio23,
    Gpio24,
    Gpio25,
    Gpio26,
    Gpio27,
    Gpio28,
    Gpio29,
    Gpio30,
    Gpio31,
    Uart0Tx,
    Uart0Rx,
    Spi0Sck,
    Spi0Mosi,
    Spi0Cs,
    Adc0,
    Adc1,
    Adc2,
    Adc3,
    Dac0,
    Dac1,
    Dac2,
    Dac3,
    Gnd,
    Vcc,
    A,
    B,
    Sck,
    Mosi,
    Cs,
};

struct PinRef {
    std::string device;
    Pin pin = Pin::Gpio0;

    friend bool operator==(const PinRef&, const PinRef&) = default;
};

enum class Pull : std::uint8_t { None, Up, Down };
enum class NetFault : std::uint8_t { ShortCircuit };
enum class ComponentFault : std::uint8_t { Overcurrent };
enum class ConnectionKind : std::uint8_t { Wire, Solder };

struct BoardSnapshot {
    std::string id;
    Chip chip = Chip::M0;
    bool powered = true;
    std::uint64_t cycles = 0;
    std::uint32_t pc = 0;
    std::optional<std::uint32_t> cpu_fault;
    std::optional<NetFault> electrical_fault;
};

struct PinSnapshot {
    float voltage = 0.0F;
    bool floating = true;
    std::optional<NetFault> fault;
};

struct NetSnapshot {
    std::vector<PinRef> pins;
    float voltage = 0.0F;
    std::optional<NetFault> fault;
};

struct ConnectionSnapshot {
    PinRef a;
    PinRef b;
    ConnectionKind kind = ConnectionKind::Wire;
};

struct DiagnosticEvent {
    std::uint64_t sample = 0;
    std::string board;
    PinRef pin;
    NetFault fault = NetFault::ShortCircuit;
};

struct LedSnapshot {
    std::string id;
    float current_ma = 0.0F;
    bool lit = false;
    float brightness = 0.0F;
    float peak_current_ma = 0.0F;
    std::uint64_t lit_samples = 0;
    std::uint64_t smoke_events = 0;
    std::optional<ComponentFault> fault;
};

struct OledSnapshot {
    std::string id;
    std::array<std::uint8_t, kOledFramebufferBytes> framebuffer{};
    std::uint64_t frame_count = 0;
};

struct ButtonSnapshot {
    std::string id;
    bool pressed = false;
};

// Deterministic, headless simulation commands and value-only inspection.
class Desk {
public:
    Desk();
    ~Desk();
    Desk(Desk&&) noexcept;
    Desk& operator=(Desk&&) noexcept;
    Desk(const Desk&) = delete;
    Desk& operator=(const Desk&) = delete;

    std::string addBoard(std::string id, Chip chip);
    void flash(std::string_view board, std::span<const std::uint8_t> image);
    void reset(std::string_view board);
    void setPowered(std::string_view board, bool powered);

    std::string addResistor(std::string id, float ohms);
    std::string addLed(std::string id, float forward_voltage = 2.0F,
                       float max_current_ma = 20.0F);
    std::string addOled(std::string id);
    std::string addButton(std::string id);
    std::string addPad(std::string id, std::string board = {});
    void removeComponent(std::string_view id);

    // Wires and solder joints are different editable connections; both are
    // ideal electrical links in this milestone.
    void connect(PinRef a, PinRef b);
    void disconnect(const PinRef& a, const PinRef& b);
    void solder(PinRef a, PinRef b);
    void desolder(const PinRef& a, const PinRef& b);

    void pressButton(std::string_view id);
    void releaseButton(std::string_view id);
    void setPull(const PinRef& pin, Pull pull);

    // Advances exactly `quanta` blocks, each containing 64 samples at 96 kHz.
    void step(std::uint32_t quanta = 1);

    BoardSnapshot board(std::string_view id) const;
    LedSnapshot led(std::string_view id) const;
    OledSnapshot oled(std::string_view id) const;
    ButtonSnapshot button(std::string_view id) const;
    PinSnapshot inspect(const PinRef& pin) const;
    NetSnapshot inspectNet(const PinRef& pin) const;
    std::vector<ConnectionSnapshot> connections() const;
    std::vector<DiagnosticEvent> diagnostics() const;

    // Histories contain the latest 65536 sample voltages per pin/channel.
    // max_samples == 0 returns all retained samples.
    std::vector<float> pinSamples(const PinRef& pin,
                                  std::size_t max_samples = 0) const;
    std::vector<float> adcSamples(std::string_view board,
                                  unsigned channel = 0,
                                  std::size_t max_samples = 0) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling
