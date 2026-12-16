#pragma once

#include "cpu.hpp"
#include "ether.hpp"
#include "parts.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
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
    Wiper,
    Sck,
    Mosi,
    Cs,
    In,
    Out,
    DelayCv,
    FeedbackCv,
    Tx,
    Rx,
    Gpio32,
    Gpio33,
    Gpio34,
    Gpio35,
    Gpio36,
    Gpio37,
    Gpio38,
    Gpio39,
    Gpio40,
    Gpio41,
    Gpio42,
    Gpio43,
    Gpio44,
    Gpio45,
    Gpio46,
    Gpio47,
    Uart1Tx,
    Uart1Rx,
    Column0,
    Column1,
    Column2,
    Column3,
    Column4,
    Column5,
    Column6,
    Column7,
    Column8,
    Column9,
    Row0,
    Row1,
    Row2,
    Row3,
    BlockPresent,
    Present,
    Contact2,
    Contact3,
    Contact4,
    Contact5,
    I2c0Scl,
    I2c0Sda,
    Scl,
    Sda,
    Spi1Sck,
    Spi1Mosi,
    Spi1Cs,
    D1,
    D2,
    D3,
    Dc,
    // Device-local indexed contacts. Contact2..5 already predate this block;
    // do not infer the index from the enum's numeric value.
    Contact0,
    Contact1,
    Contact6,
    Contact7,
    Contact8,
    Contact9,
    Contact10,
    Contact11,
    Contact12,
    Contact13,
    Contact14,
    Contact15,
    Plus,
    Minus,
    K,
    Common,
    V5,
    Y,
    R,
    G,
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
    bool halted = false;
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

struct RgbLedSnapshot {
    std::string id;
    std::array<float, 3> current_ma{};
    std::array<float, 3> brightness{};
    std::array<bool, 3> faulted{};
    float common_cathode_voltage = 0.0F;
};

struct OledSnapshot {
    std::string id;
    std::array<std::uint8_t, kOledFramebufferBytes> framebuffer{};
    std::uint64_t frame_count = 0;
};

struct PanelSnapshot {
    std::string id;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Raw row-major RGB565 bytes, most significant byte first.
    std::vector<std::uint8_t> framebuffer;
    std::uint64_t frame_count = 0;
};

struct KeyboardMatrixSnapshot {
    std::string id;
    std::array<bool, 40> keys{};
};

struct EtherSenseSnapshot {
    std::string id;
    RfPosition position{};
    double power_mw = 0.0;
    double rssi_dbm = -90.0;
    float voltage = 0.0F;
};

struct CardSlotSnapshot {
    std::string id;
    bool inserted = true;
    bool available = false;
};

// These are resolved net samples, so `floating` reports a HiZ output when no
// external circuit drives the corresponding regulator rail.
struct RegulatorSnapshot {
    std::string id;
    PinSnapshot five_volt;
    PinSnapshot three_volt3;
};

struct ButtonSnapshot {
    std::string id;
    bool pressed = false;
};

struct ChronoSnapshot {
    std::string id;
    std::uint64_t elapsed_seconds = 0;
    std::uint64_t unix_epoch_seconds = 0;
};

struct PotentiometerSnapshot {
    std::string id;
    float position = 0.5F;
    float voltage = 0.0F;
};

struct EchoCrystalSnapshot {
    std::string id;
    std::uint32_t delay_samples = 0;
    float feedback = 0.0F;
    float output_voltage = 0.0F;
};

struct EntangledPinSnapshot {
    std::string id;
    std::string channel_id;
    float voltage = 0.0F;
};

enum class BreakpointKind : std::uint8_t { Software, Hardware };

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
    // SOC1 RAM may be configured from 4 to 16 MiB; zero selects the default.
    std::string addBoard(std::string id, Chip chip,
                         std::size_t soc_ram_bytes);
    void flash(std::string_view board, std::span<const std::uint8_t> image);
    void reset(std::string_view board);
    void setPowered(std::string_view board, bool powered);
    std::uint32_t flashDataWord(std::string_view board) const;
    void setFlashDataWord(std::string_view board, std::uint32_t value);

    std::vector<std::uint8_t> blockImage(std::string_view board) const;
    bool restoreBlockImage(std::string_view board,
                           std::span<const std::uint8_t> image);
    bool blockDirty(std::string_view board) const;
    void clearBlockDirty(std::string_view board);

    std::string addRfTrx1(std::string id, RfPosition position = {});
    void attachRfTrx1(std::string_view board, std::string_view id);
    void setRfPosition(std::string_view id, RfPosition position);
    std::string addEtherSense(std::string id, RfPosition position = {});
    void setEtherSensePosition(std::string_view id, RfPosition position);
    RfEther& rfEther() noexcept;
    // Called synchronously on the simulation thread; enqueue without blocking.
    void setRfTxCallback(std::function<void(RfAirFrame)> callback);

    // A wireable host UART: Pin::Tx drives the net; Pin::Rx decodes the net.
    // TX bytes are serialized; RX callback runs during step() after a complete
    // byte. Keep it nonblocking and do not mutate Desk from the callback.
    std::string addUartBridge(std::string id, std::uint32_t baud_hz = 9'600);
    bool enqueueUartBridgeTx(std::string_view id, std::uint8_t byte);
    void setUartBridgeRxCallback(
        std::string_view id, std::function<void(std::uint8_t)> callback);

    std::string addChronoCell(std::string id,
                              std::uint64_t initial_elapsed_seconds = 0,
                              std::uint64_t initial_unix_epoch_seconds = 0);
    void attachChronoCell(std::string_view board, std::string_view id);
    void setChronoTime(std::string_view id, std::uint64_t elapsed_seconds,
                       std::uint64_t unix_epoch_seconds);
    std::uint64_t chronoSeconds(std::string_view id) const;
    std::uint64_t chronoUnixSeconds(std::string_view id) const;

    std::size_t debugRegisterCount(std::string_view board) const;
    bool readDebugRegisters(std::string_view board,
                            std::span<std::uint32_t> registers) const;
    bool writeDebugRegisters(std::string_view board,
                             std::span<const std::uint32_t> registers);
    std::optional<DebugBreakpoint> debugBreakpointHit(
        std::string_view board) const;
    bool readPhysical(std::string_view board, std::uint32_t address,
                      std::span<std::uint8_t> bytes) const;
    bool writePhysical(std::string_view board, std::uint32_t address,
                       std::span<const std::uint8_t> bytes);
    void debugStep(std::string_view board);
    bool setBreakpoint(std::string_view board, std::uint32_t address,
                       BreakpointKind kind, std::uint32_t length = 4);
    bool removeBreakpoint(std::string_view board, std::uint32_t address,
                          BreakpointKind kind, std::uint32_t length = 4);
    void clearBreakpoints(std::string_view board);
    void halt(std::string_view board);
    void resume(std::string_view board);
    bool isHalted(std::string_view board) const;

    std::string addResistor(std::string id, float ohms);
    std::string addLed(std::string id, float forward_voltage = 2.0F,
                       float max_current_ma = 20.0F);
    std::string addCapacitor(std::string id,
                             double capacitance_farads = 1.0e-6);
    std::string addDiode(
        std::string id,
        float forward_voltage = sim::parts::kSiliconDiodeForwardVoltage);
    std::string addRgbLed(std::string id);
    // Reapply persisted overcurrent latches after recreating a physical part.
    // These restoration-only operations never clear a fault or replay smoke.
    void restoreLedFault(std::string_view id);
    void restoreRgbLedFaults(std::string_view id,
                             std::array<bool, 3> faulted_channels);
    std::string addToggle(std::string id);
    std::string addRegulator(std::string id);
    std::string addQuadratureEncoder(std::string id);
    std::string addLogicGate(std::string id, sim::parts::LogicGate gate);
    std::string addShiftRegister595(std::string id);
    std::string addOled(std::string id);
    std::string addPanel(std::string id, std::uint32_t width,
                         std::uint32_t height);
    std::string addKeyboardMatrix(std::string id);
    void pressKey(std::string_view id, unsigned row, unsigned column);
    void releaseKey(std::string_view id, unsigned row, unsigned column);
    std::string addCardSlot(std::string id, bool inserted = true);
    void setCardInserted(std::string_view id, bool inserted);
    std::string addButton(std::string id);
    std::string addPad(std::string id, std::string board = {});
    std::string addPotentiometer(std::string id,
                                 float resistance_ohms = 10'000.0F);
    void setPotentiometer(std::string_view id, float position);
    void setToggle(std::string_view id, bool on);
    void setRegulatorEnabled(std::string_view id, bool enabled);
    void rotateEncoder(std::string_view id, int detents);
    std::string addEchoCrystal(std::string id);
    std::string addEntangledPin(std::string id, std::string channel_id);
    void setEntangledChannel(std::string_view id, std::string channel_id);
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
    // Queue a strong host input; each sample enters the normal net resolver at
    // 96 kHz and is consumed by the next corresponding simulation sample.
    void queueAnalogSamples(const PinRef& pin,
                            std::span<const float> samples);

    // Advances exactly `quanta` blocks, each containing 64 samples at 96 kHz.
    void step(std::uint32_t quanta = 1);

    BoardSnapshot board(std::string_view id) const;
    LedSnapshot led(std::string_view id) const;
    RgbLedSnapshot rgbLed(std::string_view id) const;
    RegulatorSnapshot regulator(std::string_view id) const;
    OledSnapshot oled(std::string_view id) const;
    PanelSnapshot panel(std::string_view id) const;
    KeyboardMatrixSnapshot keyboardMatrix(std::string_view id) const;
    EtherSenseSnapshot etherSense(std::string_view id) const;
    CardSlotSnapshot cardSlot(std::string_view id) const;
    ButtonSnapshot button(std::string_view id) const;
    ChronoSnapshot chrono(std::string_view id) const;
    PotentiometerSnapshot potentiometer(std::string_view id) const;
    EchoCrystalSnapshot echoCrystal(std::string_view id) const;
    EntangledPinSnapshot entangledPin(std::string_view id) const;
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
