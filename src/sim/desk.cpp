#include "desk.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <bitling_mmio.h>

namespace bitling {
namespace {

constexpr float kSupplyVoltage = 3.3F;
constexpr float kLogicThreshold = 1.65F;
constexpr float kLedInternalResistance = 1.0F;
constexpr float kPullResistance = 100'000.0F;
constexpr std::size_t kHistoryCapacity = 65'536;
constexpr std::size_t kAdcFifoCapacity = 4'096;
constexpr std::size_t kUartFifoCapacity = 256;
constexpr std::uint32_t kEchoMaxDelaySamples = 2 * kSampleRateHz;

bool isGpio(Pin pin) {
    return static_cast<unsigned>(pin) <=
           static_cast<unsigned>(Pin::Gpio31);
}

unsigned gpioIndex(Pin pin) {
    return static_cast<unsigned>(pin);
}

struct PinRefLess {
    bool operator()(const PinRef& a, const PinRef& b) const {
        return std::tie(a.device, a.pin) < std::tie(b.device, b.pin);
    }
};

bool sameWire(const PinRef& a, const PinRef& b,
              const PinRef& c, const PinRef& d) {
    return (a == c && b == d) || (a == d && b == c);
}

std::uint32_t clockHz(Chip chip) {
    return chip == Chip::M0 ? 4'000'000U : 32'000'000U;
}

unsigned adcChannelCount(Chip chip) {
    return chip == Chip::M0 ? 2U : 4U;
}

unsigned dacChannelCount(Chip chip) {
    return chip == Chip::M0 ? 1U : 4U;
}

std::optional<DebugBreakpoint::Kind> toCpuBreakpointKind(
    BreakpointKind kind) {
    switch (kind) {
    case BreakpointKind::Software:
        return DebugBreakpoint::Kind::Software;
    case BreakpointKind::Hardware:
        return DebugBreakpoint::Kind::Hardware;
    }
    return std::nullopt;
}

bool decodeAdcDacAddress(std::uint32_t addr, unsigned& channel,
                        unsigned& offset) {
    if (addr < BITLING_ADC_DAC_BASE ||
        addr >= BITLING_ADC_DAC_BASE + 4U * 0x10U) {
        return false;
    }
    const unsigned byteOffset = addr - BITLING_ADC_DAC_BASE;
    channel = byteOffset / 0x10U;
    offset = byteOffset % 0x10U;
    return true;
}

float clampVoltage(float value) {
    return std::clamp(value, 0.0F, kSupplyVoltage);
}

std::uint16_t toAdc(float voltage) {
    const float scaled = clampVoltage(voltage) * (4095.0F / kSupplyVoltage);
    return static_cast<std::uint16_t>(
        std::clamp(std::lround(scaled), 0L, 4095L));
}

class UnionFind {
public:
    explicit UnionFind(std::size_t size) : parent_(size), rank_(size, 0) {
        std::iota(parent_.begin(), parent_.end(), std::size_t{0});
    }

    std::size_t find(std::size_t value) {
        if (parent_[value] != value) {
            parent_[value] = find(parent_[value]);
        }
        return parent_[value];
    }

    void join(std::size_t a, std::size_t b) {
        a = find(a);
        b = find(b);
        if (a == b) {
            return;
        }
        if (rank_[a] < rank_[b]) {
            std::swap(a, b);
        }
        parent_[b] = a;
        if (rank_[a] == rank_[b]) {
            ++rank_[a];
        }
    }

private:
    std::vector<std::size_t> parent_;
    std::vector<unsigned> rank_;
};

struct SampleHistory {
    std::array<float, kHistoryCapacity> samples{};
    std::size_t begin = 0;
    std::size_t size = 0;

    void push(float value) {
        if (size < samples.size()) {
            samples[(begin + size) % samples.size()] = value;
            ++size;
            return;
        }
        samples[begin] = value;
        begin = (begin + 1) % samples.size();
    }

    std::vector<float> tail(std::size_t requested) const {
        const std::size_t count =
            requested == 0 ? size : std::min(requested, size);
        const std::size_t first = (begin + size - count) % samples.size();
        std::vector<float> result;
        result.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            result.push_back(samples[(first + i) % samples.size()]);
        }
        return result;
    }
};

struct DelayedValue {
    bool active = false;
    float voltage = 0.0F;
};

struct GpioEvent {
    std::size_t sample = 0;
    std::uint32_t direction = 0;
    std::uint32_t output = 0;
};

struct UartEvent {
    enum class Kind : std::uint8_t { Baud, Tx };
    std::size_t sample = 0;
    Kind kind = Kind::Baud;
    std::uint32_t value = 0;
};

struct UartRuntime {
    std::uint32_t baud = 0;
    std::uint32_t startupSamples = 0;
    std::deque<std::uint8_t> txQueue;
    bool transmitting = false;
    std::uint8_t txByte = 0;
    unsigned txBit = 0;
    std::uint64_t txFraction = 0;

    enum class RxState : std::uint8_t { Idle, Start, Data, Stop };
    RxState rxState = RxState::Idle;
    std::uint32_t rxCountdown = 0;
    std::uint8_t rxByte = 0;
    unsigned rxBit = 0;
    std::deque<std::uint8_t> rxQueue;
};

void advanceUartTx(UartRuntime& uart, std::uint32_t baud,
                   float& txVoltage) {
    txVoltage = kSupplyVoltage;
    if (baud != 0 && uart.startupSamples != 0) {
        --uart.startupSamples;
        return;
    }
    if (baud == 0) {
        return;
    }
    if (!uart.transmitting && !uart.txQueue.empty()) {
        uart.txByte = uart.txQueue.front();
        uart.txQueue.pop_front();
        uart.transmitting = true;
        uart.txBit = 0;
        uart.txFraction = 0;
    }
    if (!uart.transmitting) {
        return;
    }

    bool high = true;
    if (uart.txBit == 0) {
        high = false;
    } else if (uart.txBit <= 8) {
        high = ((uart.txByte >> (uart.txBit - 1)) & 1U) != 0;
    }
    txVoltage = high ? kSupplyVoltage : 0.0F;
    uart.txFraction += baud;
    while (uart.txFraction >= kSampleRateHz) {
        uart.txFraction -= kSampleRateHz;
        ++uart.txBit;
        if (uart.txBit >= 10) {
            uart.transmitting = false;
            break;
        }
    }
}

void sampleUartReceiver(UartRuntime& uart, std::uint32_t baud, bool powered,
                       float rxVoltage,
                       const std::function<void(std::uint8_t)>* callback = nullptr) {
    if (!powered || baud == 0) {
        uart.rxState = UartRuntime::RxState::Idle;
        uart.rxCountdown = 0;
        return;
    }
    const std::uint32_t samplesPerBit =
        std::max(1U, (kSampleRateHz + baud / 2U) / baud);
    const bool high = rxVoltage >= kLogicThreshold;
    switch (uart.rxState) {
    case UartRuntime::RxState::Idle:
        if (!high) {
            uart.rxState = UartRuntime::RxState::Start;
            uart.rxCountdown = std::max(1U, samplesPerBit / 2);
        }
        break;
    case UartRuntime::RxState::Start:
        if (uart.rxCountdown > 1) {
            --uart.rxCountdown;
        } else if (high) {
            uart.rxState = UartRuntime::RxState::Idle;
        } else {
            uart.rxState = UartRuntime::RxState::Data;
            uart.rxCountdown = samplesPerBit;
            uart.rxByte = 0;
            uart.rxBit = 0;
        }
        break;
    case UartRuntime::RxState::Data:
        if (uart.rxCountdown > 1) {
            --uart.rxCountdown;
        } else {
            if (high) {
                uart.rxByte |= static_cast<std::uint8_t>(1U << uart.rxBit);
            }
            ++uart.rxBit;
            uart.rxCountdown = samplesPerBit;
            if (uart.rxBit == 8) {
                uart.rxState = UartRuntime::RxState::Stop;
            }
        }
        break;
    case UartRuntime::RxState::Stop:
        if (uart.rxCountdown > 1) {
            --uart.rxCountdown;
        } else {
            if (high) {
                if (callback && *callback) {
                    (*callback)(uart.rxByte);
                } else if (uart.rxQueue.size() < kUartFifoCapacity) {
                    uart.rxQueue.push_back(uart.rxByte);
                }
            }
            uart.rxState = UartRuntime::RxState::Idle;
        }
        break;
    }
}

struct SpiCommit {
    std::vector<std::uint8_t> bytes;
    bool faulted = false;
};

struct Board {
    Board(std::string boardId, Chip boardChip)
        : id(std::move(boardId)), chip(boardChip), cpu(boardChip) {}

    std::string id;
    Chip chip;
    Cpu cpu;
    bool powered = true;
    bool halted = false;
    std::uint64_t clockRemainder = 0;
    std::optional<NetFault> electricalFault;
    std::uint32_t flashDataWord = 0;
    std::string chronoCellId;

    std::uint32_t gpioDirection = 0;
    std::uint32_t gpioOutput = 0;
    std::uint32_t gpioInput = 0;
    GpioEvent sampleGpio;
    std::size_t gpioCursor = 0;
    std::size_t uartCursor = 0;
    std::vector<GpioEvent> gpioEvents;
    std::uint32_t uartBaudRegister = 0;
    std::vector<UartEvent> uartEvents;
    UartRuntime uart;
    bool spiSelected = false;
    bool spiTransactionFaulted = false;
    std::vector<std::uint8_t> spiBurst;
    std::vector<std::uint8_t> spiActivity;
    std::vector<SpiCommit> spiCommits;
    std::array<std::deque<std::uint16_t>, 4> adcFifos;
    std::array<std::deque<std::uint16_t>, 4> dacFifos;
    std::array<float, 4> dacVoltages{};

    std::uint64_t runCycleBase = 0;
    std::uint32_t runBudget = 0;

    struct Terminal {
        std::size_t group;
        PinSnapshot* snapshot;
    };
    std::array<Terminal, static_cast<unsigned>(Pin::Vcc) + 1> terminals{};
    std::size_t group(Pin pin, unsigned channel = 0) const {
        return terminals[static_cast<unsigned>(pin) + channel].group;
    }
    const PinSnapshot& snapshot(Pin pin) const {
        return *terminals[static_cast<unsigned>(pin)].snapshot;
    }
};

struct Resistor {
    std::string id;
    PinRef a;
    PinRef b;
    float ohms = 1.0F;
};

struct Led {
    std::string id;
    PinRef anode;
    PinRef cathode;
    float forwardVoltage = 2.0F;
    float maxCurrentMa = 20.0F;
    float currentMa = 0.0F;
    float brightness = 0.0F;
    float peakCurrentMa = 0.0F;
    std::uint64_t litSamples = 0;
    std::uint64_t smokeEvents = 0;
    bool faulted = false;
};

struct Oled {
    std::string id;
    PinRef sck;
    PinRef mosi;
    PinRef cs;
    std::array<std::uint8_t, kOledFramebufferBytes> framebuffer{};
    std::uint64_t frameCount = 0;
};

struct Button {
    std::string id;
    PinRef a;
    PinRef b;
    bool pressed = false;
};

struct Pad {
    std::string id;
    PinRef terminal;
    std::string board;
};

struct Potentiometer {
    std::string id;
    PinRef a;
    PinRef wiper;
    PinRef b;
    float resistanceOhms = 10'000.0F;
    float position = 0.5F;
};

struct EchoCrystal {
    std::string id;
    PinRef input;
    PinRef output;
    PinRef delayCv;
    PinRef feedbackCv;
    std::vector<float> delayLine;
    std::size_t writeIndex = 0;
    std::uint32_t delaySamples = 1;
    float feedback = 0.0F;
    float outputVoltage = 0.0F;
};

struct EntangledPin {
    std::string id;
    PinRef terminal;
    std::string channelId;
};

struct UartBridge {
    std::string id;
    PinRef tx;
    PinRef rx;
    std::uint32_t baud = 9'600;
    UartRuntime uart;
    std::function<void(std::uint8_t)> rxCallback;
};

struct ChronoCell {
    std::string id;
    std::uint64_t elapsedSeconds = 0;
    std::uint64_t unixEpochSeconds = 0;
};

struct Connection {
    PinRef a;
    PinRef b;
    ConnectionKind kind = ConnectionKind::Wire;
    bool interboard = false;
    bool aToBPrimed = false;
    bool bToAPrimed = false;
    std::array<DelayedValue, kSamplesPerQuantum> aToB{};
    std::array<DelayedValue, kSamplesPerQuantum> bToA{};
};

struct Branch {
    std::size_t a = 0;
    std::size_t b = 0;
    double conductance = 0.0;
};

struct DiodeBranch {
    Led* led;
    std::size_t anode = 0;
    std::size_t cathode = 0;
    bool active = false;
    float current = 0.0F;
};

struct Drivers {
    double sum = 0.0;
    unsigned count = 0;
    float minimum = kSupplyVoltage;
    float maximum = 0.0F;

    void add(float voltage) {
        voltage = clampVoltage(voltage);
        sum += voltage;
        ++count;
        minimum = std::min(minimum, voltage);
        maximum = std::max(maximum, voltage);
    }
};

struct Group {
    std::uint32_t seed = 2166136261U;
    double pullConductance = 0.0;
    double pullRhs = 0.0;
    PinSnapshot result;
    double fixedVoltage = 0.0;
    bool fixed = false;
    bool reached = false;
    std::size_t row = 0;

    double noise(std::uint32_t phase) const {
        const int offset = static_cast<int>((seed + phase) % 9U) - 4;
        return static_cast<double>(kLogicThreshold) + offset * 0.01;
    }
};

struct PinBinding {
    std::size_t group;
    PinSnapshot* snapshot;
    SampleHistory* history;
};

struct DelayedLink {
    Connection* connection;
    std::size_t a;
    std::size_t b;
    DelayedValue localA;
    DelayedValue localB;
};

struct Topology {
    std::map<PinRef, std::size_t, PinRefLess> groupOf;
    std::vector<std::vector<PinRef>> members;
    std::vector<Group> groups;
    std::vector<PinBinding> pins;
    std::vector<std::pair<Board*, Pin>> boardPins;
    std::vector<DelayedLink> links;
    std::vector<Branch> resistors;
    std::vector<DiodeBranch> diodes;

    // Only groups incident on a resistor or diode enter the DC system.
    struct Edge {
        std::size_t other;
        const DiodeBranch* diode;
    };
    std::vector<std::vector<Edge>> edges;
    std::vector<std::size_t> analog;
    std::vector<std::size_t> pending;
    std::vector<double> matrix;
    std::vector<double> rhs;
    std::vector<Drivers> networkDrivers;

    void propagateSources(bool strongOnly);
    void solveVoltages(std::uint32_t phase);
    bool resolveSample(const std::vector<Drivers>& drivers, std::uint32_t phase);
};

} // namespace

struct Desk::Impl final : Mmio {
    std::map<std::string, Board, std::less<>> boards;
    std::map<std::string, Resistor, std::less<>> resistors;
    std::map<std::string, Led, std::less<>> leds;
    std::map<std::string, Oled, std::less<>> oleds;
    std::map<std::string, Button, std::less<>> buttons;
    std::map<std::string, Pad, std::less<>> pads;
    std::map<std::string, ChronoCell, std::less<>> chronos;
    std::map<std::string, UartBridge, std::less<>> uartBridges;
    std::map<std::string, Potentiometer, std::less<>> potentiometers;
    std::map<std::string, EchoCrystal, std::less<>> echoCrystals;
    std::map<std::string, EntangledPin, std::less<>> entangledPins;
    std::vector<Connection> connections;
    std::map<PinRef, Pull, PinRefLess> pulls;
    std::map<PinRef, std::deque<float>, PinRefLess> analogInputs;
    std::map<PinRef, SampleHistory, PinRefLess> histories;
    std::map<PinRef, PinSnapshot, PinRefLess> currentPins;
    std::vector<PinSnapshot*> latchedPinFaults;
    std::vector<DiagnosticEvent> diagnosticEvents;
    std::uint64_t elapsedSamples = 0;
    Board* activeBoard = nullptr;
    Topology topology;
    std::vector<Drivers> localDrivers;
    bool topologyDirty = true;

    bool read(std::uint32_t addr, std::uint32_t& value) override;
    bool write(std::uint32_t addr, std::uint32_t value) override;

    bool hasId(std::string_view id) const;
    void validatePin(const PinRef& pin) const;
    std::vector<PinRef> allPins() const;
    void ensureHistory(const PinRef& pin);
    void clearHardware(Board& board);
    void clearLatchedFaults();
    std::size_t eventSample(const Board& board) const;
    void buildTopology();
    void ensureTopology();
    void driveSample(Board& board, std::size_t sample);
    bool resolveNetwork(std::size_t sample);
    void processEchoCrystals();
    void runQuantum();
    void runUartSample(Board& board, std::size_t sample,
                       std::size_t& eventCursor, float& txVoltage);
    void sampleUartRx(Board& board, float rxVoltage);
    void commitSpiBursts();
    bool spiWired(const Board& board, const Oled& oled) const;
    void tripLedFaults();
    void latchElectricalFaults();
    void resetBoard(Board& board);
    std::uint32_t readInputs(const Board& board) const;
};

bool Desk::Impl::hasId(std::string_view id) const {
    return boards.find(id) != boards.end() ||
           resistors.find(id) != resistors.end() ||
           leds.find(id) != leds.end() ||
           oleds.find(id) != oleds.end() ||
           buttons.find(id) != buttons.end() ||
           pads.find(id) != pads.end() ||
           chronos.find(id) != chronos.end() ||
           potentiometers.find(id) != potentiometers.end() ||
           echoCrystals.find(id) != echoCrystals.end() ||
           entangledPins.find(id) != entangledPins.end() ||
           uartBridges.find(id) != uartBridges.end();
}

void Desk::Impl::validatePin(const PinRef& pin) const {
    if (pin.device.empty()) {
        throw std::invalid_argument("pin device ID must not be empty");
    }
    if (const auto board = boards.find(pin.device); board != boards.end()) {
        const auto value = static_cast<unsigned>(pin.pin);
        if (isGpio(pin.pin)) {
            if (gpioIndex(pin.pin) < 16 ||
                board->second.chip == Chip::DSP1) {
                return;
            }
            throw std::invalid_argument("M0 exposes only GPIO0 through GPIO15");
        }
        if (board->second.chip == Chip::M0 &&
            (pin.pin == Pin::Adc2 || pin.pin == Pin::Adc3 ||
             pin.pin == Pin::Dac1 || pin.pin == Pin::Dac2 ||
             pin.pin == Pin::Dac3)) {
            throw std::invalid_argument("pin is not present on an M0 board");
        }
        if (value >= static_cast<unsigned>(Pin::Uart0Tx) &&
            value <= static_cast<unsigned>(Pin::Vcc)) {
            return;
        }
        throw std::invalid_argument("pin is not present on board " + pin.device);
    }
    if (pads.contains(pin.device)) {
        if (pin.pin == Pin::A) {
            return;
        }
        throw std::invalid_argument("pad has only an A terminal");
    }
    if (potentiometers.contains(pin.device)) {
        if (pin.pin == Pin::A || pin.pin == Pin::Wiper ||
            pin.pin == Pin::B) {
            return;
        }
        throw std::invalid_argument("potentiometer has A, Wiper, and B pins");
    }
    if (echoCrystals.contains(pin.device)) {
        if (pin.pin == Pin::In || pin.pin == Pin::Out ||
            pin.pin == Pin::DelayCv || pin.pin == Pin::FeedbackCv) {
            return;
        }
        throw std::invalid_argument("echo crystal pin is not available");
    }
    if (entangledPins.contains(pin.device)) {
        if (pin.pin == Pin::A) {
            return;
        }
        throw std::invalid_argument("entangled pin has only an A terminal");
    }
    if (uartBridges.contains(pin.device)) {
        if (pin.pin == Pin::Tx || pin.pin == Pin::Rx) {
            return;
        }
        throw std::invalid_argument("UART bridge has only Tx and Rx pins");
    }
    if (resistors.contains(pin.device) || leds.contains(pin.device) ||
        buttons.contains(pin.device)) {
        if (pin.pin == Pin::A || pin.pin == Pin::B) {
            return;
        }
        throw std::invalid_argument("component has only A and B pins");
    }
    if (oleds.contains(pin.device)) {
        if (pin.pin == Pin::Sck || pin.pin == Pin::Mosi ||
            pin.pin == Pin::Cs) {
            return;
        }
        throw std::invalid_argument("OLED has only Sck, Mosi, and Cs pins");
    }
    throw std::out_of_range("unknown pin device: " + pin.device);
}

std::vector<PinRef> Desk::Impl::allPins() const {
    std::vector<PinRef> pins;
    pins.reserve(boards.size() * 47 + resistors.size() * 2 +
                 leds.size() * 2 + oleds.size() * 3 + buttons.size() * 2 +
                 pads.size() + potentiometers.size() * 3 +
                 echoCrystals.size() * 4 + entangledPins.size() +
                 uartBridges.size() * 2);
    for (const auto& [id, board] : boards) {
        const unsigned gpioCount = board.chip == Chip::M0 ? 16U : 32U;
        for (unsigned pin = 0; pin < gpioCount; ++pin) {
            pins.push_back({id, static_cast<Pin>(pin)});
        }
        for (Pin pin : {Pin::Uart0Tx, Pin::Uart0Rx, Pin::Spi0Sck,
                        Pin::Spi0Mosi, Pin::Spi0Cs, Pin::Adc0, Pin::Adc1,
                        Pin::Dac0, Pin::Gnd, Pin::Vcc}) {
            pins.push_back({id, pin});
        }
        if (board.chip == Chip::DSP1) {
            for (Pin pin : {Pin::Adc2, Pin::Adc3, Pin::Dac1, Pin::Dac2,
                            Pin::Dac3}) {
                pins.push_back({id, pin});
            }
        }
    }
    const auto addAb = [&pins](const auto& components) {
        for (const auto& [id, component] : components) {
            (void)component;
            pins.push_back({id, Pin::A});
            pins.push_back({id, Pin::B});
        }
    };
    addAb(resistors);
    addAb(leds);
    addAb(buttons);
    for (const auto& [id, pad] : pads) {
        (void)id;
        pins.push_back(pad.terminal);
    }
    for (const auto& [id, potentiometer] : potentiometers) {
        (void)id;
        pins.push_back(potentiometer.a);
        pins.push_back(potentiometer.wiper);
        pins.push_back(potentiometer.b);
    }
    for (const auto& [id, echo] : echoCrystals) {
        (void)id;
        pins.push_back(echo.input);
        pins.push_back(echo.output);
        pins.push_back(echo.delayCv);
        pins.push_back(echo.feedbackCv);
    }
    for (const auto& [id, entangled] : entangledPins) {
        (void)id;
        pins.push_back(entangled.terminal);
    }
    for (const auto& [id, bridge] : uartBridges) {
        (void)id;
        pins.push_back(bridge.tx);
        pins.push_back(bridge.rx);
    }
    for (const auto& [id, oled] : oleds) {
        (void)oled;
        pins.push_back({id, Pin::Sck});
        pins.push_back({id, Pin::Mosi});
        pins.push_back({id, Pin::Cs});
    }
    return pins;
}

void Desk::Impl::ensureHistory(const PinRef& pin) {
    histories.try_emplace(pin);
    currentPins.try_emplace(pin, PinSnapshot{});
}

void Desk::Impl::clearHardware(Board& board) {
    board.halted = false;
    board.gpioDirection = 0;
    board.gpioOutput = 0;
    board.gpioEvents.clear();
    board.uartBaudRegister = 0;
    board.uartEvents.clear();
    board.uart = UartRuntime{};
    board.spiSelected = false;
    board.spiTransactionFaulted = false;
    board.spiBurst.clear();
    board.spiActivity.clear();
    board.spiCommits.clear();
    for (auto& fifo : board.adcFifos) {
        fifo.clear();
    }
    for (auto& fifo : board.dacFifos) {
        fifo.clear();
    }
    board.dacVoltages.fill(0.0F);
    board.electricalFault.reset();
    clearLatchedFaults();
}

void Desk::Impl::clearLatchedFaults() {
    latchedPinFaults.clear();
    for (auto& [pin, snapshot] : currentPins) {
        (void)pin;
        snapshot.fault.reset();
    }
}

void Desk::Impl::resetBoard(Board& board) {
    board.cpu.reset();
    clearHardware(board);
}

std::size_t Desk::Impl::eventSample(const Board& board) const {
    if (board.runBudget == 0) {
        return 0;
    }
    const std::uint64_t elapsed =
        board.cpu.cycles() >= board.runCycleBase
            ? board.cpu.cycles() - board.runCycleBase
            : 0;
    const std::uint64_t sample =
        elapsed * kSamplesPerQuantum / board.runBudget;
    return static_cast<std::size_t>(
        std::min<std::uint64_t>(sample, kSamplesPerQuantum - 1));
}

void Desk::Impl::buildTopology() {
    const std::vector<PinRef> pins = allPins();
    std::map<PinRef, std::size_t, PinRefLess> indexOf;
    for (std::size_t i = 0; i < pins.size(); ++i) {
        indexOf.emplace(pins[i], i);
    }

    UnionFind sets(pins.size());
    for (const Connection& connection : connections) {
        if (connection.interboard) {
            continue;
        }
        sets.join(indexOf.at(connection.a), indexOf.at(connection.b));
    }
    for (const auto& [id, button] : buttons) {
        (void)id;
        if (button.pressed) {
            sets.join(indexOf.at(button.a), indexOf.at(button.b));
        }
    }
    std::map<std::string, std::size_t, std::less<>> entangledChannels;
    for (const auto& [id, pin] : entangledPins) {
        (void)id;
        if (pin.channelId.empty()) {
            continue;
        }
        const std::size_t terminal = indexOf.at(pin.terminal);
        const auto [channel, inserted] =
            entangledChannels.try_emplace(pin.channelId, terminal);
        if (!inserted) {
            sets.join(channel->second, terminal);
        }
    }
    for (const auto& [id, potentiometer] : potentiometers) {
        (void)id;
        if (potentiometer.position <= 0.0F) {
            sets.join(indexOf.at(potentiometer.a),
                      indexOf.at(potentiometer.wiper));
        } else if (potentiometer.position >= 1.0F) {
            sets.join(indexOf.at(potentiometer.wiper),
                      indexOf.at(potentiometer.b));
        }
    }

    std::map<std::size_t, std::size_t> groupForRoot;
    Topology next;
    // Every edit invalidates this compiled view before the next sample.
    // The owning maps keep histories and snapshots stable across rebuilds.
    for (const PinRef& pin : pins) {
        const std::size_t root = sets.find(indexOf.at(pin));
        auto [entry, inserted] =
            groupForRoot.try_emplace(root, next.members.size());
        if (inserted) {
            next.members.emplace_back();
            next.groups.emplace_back();
        }
        const std::size_t group = entry->second;
        next.groupOf.emplace(pin, group);
        next.members[group].push_back(pin);
        next.pins.push_back({group, &currentPins.at(pin), &histories.at(pin)});
        auto& seed = next.groups[group].seed;
        for (const unsigned char ch : pin.device) {
            seed = (seed ^ ch) * 16777619U;
        }
        seed = (seed ^ static_cast<unsigned>(pin.pin)) * 16777619U;
        if (auto board = boards.find(pin.device); board != boards.end()) {
            board->second.terminals[static_cast<unsigned>(pin.pin)] =
                {group, next.pins.back().snapshot};
            next.boardPins.emplace_back(&board->second, pin.pin);
        }
    }
    for (const auto& [pin, pull] : pulls) {
        Group& group = next.groups[next.groupOf.at(pin)];
        const double conductance = 1.0F / kPullResistance;
        group.pullConductance += conductance;
        if (pull == Pull::Up) {
            group.pullRhs += conductance * kSupplyVoltage;
        }
    }
    for (const auto& [id, bridge] : uartBridges) {
        (void)id;
        if (pulls.contains(bridge.rx)) {
            continue;
        }
        Group& group = next.groups[next.groupOf.at(bridge.rx)];
        const double conductance = 1.0 / kPullResistance;
        group.pullConductance += conductance;
        group.pullRhs += conductance * kSupplyVoltage;
    }
    for (const auto& [id, board] : boards) {
        if (!board.powered) {
            continue;
        }
        const PinRef rx{id, Pin::Uart0Rx};
        if (pulls.contains(rx)) {
            continue;
        }
        Group& group = next.groups[next.groupOf.at(rx)];
        const double conductance = 1.0 / kPullResistance;
        group.pullConductance += conductance;
        group.pullRhs += conductance * kSupplyVoltage;
    }
    for (Connection& connection : connections) {
        if (connection.interboard) {
            next.links.push_back({&connection, next.groupOf.at(connection.a),
                                  next.groupOf.at(connection.b), {}, {}});
        }
    }

    next.edges.resize(next.groups.size());
    for (const auto& [id, resistor] : resistors) {
        (void)id;
        const std::size_t a = next.groupOf.at(resistor.a);
        const std::size_t b = next.groupOf.at(resistor.b);
        if (a != b) {
            next.resistors.push_back(
                {a, b, 1.0 / static_cast<double>(resistor.ohms)});
            next.edges[a].push_back({b, nullptr});
            next.edges[b].push_back({a, nullptr});
        }
    }
    for (const auto& [id, potentiometer] : potentiometers) {
        (void)id;
        const float position = potentiometer.position;
        const std::size_t a = next.groupOf.at(potentiometer.a);
        const std::size_t wiper = next.groupOf.at(potentiometer.wiper);
        const std::size_t b = next.groupOf.at(potentiometer.b);
        if (position > 0.0F) {
            const float ohms = position >= 1.0F
                                   ? potentiometer.resistanceOhms
                                   : potentiometer.resistanceOhms * position;
            if (a != wiper) {
                const double conductance = 1.0 / static_cast<double>(ohms);
                next.resistors.push_back({a, wiper, conductance});
                next.edges[a].push_back({wiper, nullptr});
                next.edges[wiper].push_back({a, nullptr});
            }
        }
        if (position < 1.0F) {
            const float ohms = position <= 0.0F
                                   ? potentiometer.resistanceOhms
                                   : potentiometer.resistanceOhms *
                                         (1.0F - position);
            if (wiper != b) {
                const double conductance = 1.0 / static_cast<double>(ohms);
                next.resistors.push_back({wiper, b, conductance});
                next.edges[wiper].push_back({b, nullptr});
                next.edges[b].push_back({wiper, nullptr});
            }
        }
    }
    for (auto& [id, led] : leds) {
        (void)id;
        const std::size_t a = next.groupOf.at(led.anode);
        const std::size_t b = next.groupOf.at(led.cathode);
        if (a != b && !led.faulted) {
            next.diodes.push_back({&led, a, b});
        }
    }
    for (const DiodeBranch& diode : next.diodes) {
        next.edges[diode.anode].push_back({diode.cathode, &diode});
        next.edges[diode.cathode].push_back({diode.anode, &diode});
    }
    for (std::size_t i = 0; i < next.groups.size(); ++i) {
        if (!next.edges[i].empty()) {
            next.analog.push_back(i);
        }
    }
    localDrivers.resize(next.groups.size());
    topology = std::move(next);
    topologyDirty = false;
}

void Desk::Impl::ensureTopology() {
    if (topologyDirty) {
        buildTopology();
    }
}

void Topology::propagateSources(bool strongOnly) {
    // A pull anchors a DC island, but must not become a strong cable driver.
    pending.clear();
    for (std::size_t id : analog) {
        Group& group = groups[id];
        group.reached = group.fixed || (!strongOnly && group.pullConductance > 0);
        if (group.reached) {
            pending.push_back(id);
        }
    }
    for (std::size_t i = 0; i < pending.size(); ++i) {
        for (const Edge& edge : edges[pending[i]]) {
            Group& other = groups[edge.other];
            if (other.reached) {
                continue;
            }
            if (edge.diode && !(strongOnly ? edge.diode->current > 0.0F
                                          : edge.diode->active)) {
                continue;
            }
            other.reached = true;
            pending.push_back(edge.other);
        }
    }
}

void Topology::solveVoltages(std::uint32_t phase) {
    propagateSources(false);
    std::size_t n = 0;
    for (std::size_t id : analog) {
        Group& group = groups[id];
        group.result.floating = !group.reached;
        if (!group.fixed) {
            group.row = n++;
        }
    }
    if (n == 0) {
        return;
    }
    matrix.assign(n * n, 0.0);
    rhs.resize(n);
    const auto row = [&](std::size_t i) { return matrix.data() + i * n; };
    for (std::size_t id : analog) {
        const Group& group = groups[id];
        if (group.fixed) {
            continue;
        }
        const std::size_t i = group.row;
        if (group.result.floating) {
            row(i)[i] = 1.0e-6;
            rhs[i] = 1.0e-6 * group.noise(phase);
        } else {
            row(i)[i] = group.pullConductance;
            rhs[i] = group.pullRhs;
        }
    }
    const auto stamp = [&](std::size_t a, std::size_t b, double conductance,
                           double offset) {
        const Group& from = groups[a];
        const Group& to = groups[b];
        if (from.fixed) {
            return;
        }
        const std::size_t i = from.row;
        row(i)[i] += conductance;
        if (to.fixed) {
            rhs[i] += conductance * to.fixedVoltage;
        } else {
            row(i)[to.row] -= conductance;
        }
        rhs[i] += conductance * offset;
    };
    for (const Branch& resistor : resistors) {
        stamp(resistor.a, resistor.b, resistor.conductance, 0.0);
        stamp(resistor.b, resistor.a, resistor.conductance, 0.0);
    }
    for (const DiodeBranch& diode : diodes) {
        if (diode.active) {
            const double conductance = 1.0 / kLedInternalResistance;
            stamp(diode.anode, diode.cathode, conductance, diode.led->forwardVoltage);
            stamp(diode.cathode, diode.anode, conductance, -diode.led->forwardVoltage);
        }
    }

    // Preserve the original group and pivot order after dropping isolated rows.
    for (std::size_t pivot = 0; pivot < n; ++pivot) {
        std::size_t best = pivot;
        for (std::size_t i = pivot + 1; i < n; ++i) {
            if (std::abs(row(i)[pivot]) > std::abs(row(best)[pivot])) {
                best = i;
            }
        }
        if (std::abs(row(best)[pivot]) < 1.0e-18) {
            continue;
        }
        if (best != pivot) {
            std::swap_ranges(row(best), row(best) + n, row(pivot));
            std::swap(rhs[best], rhs[pivot]);
        }
        const double divisor = row(pivot)[pivot];
        for (std::size_t col = pivot; col < n; ++col) {
            row(pivot)[col] /= divisor;
        }
        rhs[pivot] /= divisor;
        for (std::size_t i = 0; i < n; ++i) {
            const double factor = row(i)[pivot];
            if (i == pivot || factor == 0.0) {
                continue;
            }
            for (std::size_t col = pivot; col < n; ++col) {
                row(i)[col] -= factor * row(pivot)[col];
            }
            rhs[i] -= factor * rhs[pivot];
        }
    }
    for (std::size_t id : analog) {
        Group& group = groups[id];
        if (!group.fixed) {
            group.result.voltage = clampVoltage(static_cast<float>(rhs[group.row]));
        }
    }
}

bool Topology::resolveSample(const std::vector<Drivers>& drivers,
                             std::uint32_t phase) {
    bool conflict = false;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        Group& group = groups[i];
        const Drivers& drive = drivers[i];
        group.fixed = drive.count != 0;
        group.reached = group.fixed;
        group.result.fault.reset();
        if (group.fixed) {
            if (drive.maximum - drive.minimum > 0.01F) {
                group.result.fault = NetFault::ShortCircuit;
                conflict = true;
                group.fixedVoltage = 0.0;
            } else {
                group.fixedVoltage = drive.sum / drive.count;
            }
            group.result.voltage = static_cast<float>(group.fixedVoltage);
            group.result.floating = false;
        } else if (edges[i].empty()) {
            group.result.floating = group.pullConductance == 0.0;
            const double voltage = group.result.floating
                                       ? group.noise(phase)
                                       : group.pullRhs / group.pullConductance;
            group.result.voltage = clampVoltage(static_cast<float>(voltage));
        }
    }
    if (analog.empty()) {
        return conflict;
    }

    for (DiodeBranch& diode : diodes) {
        diode.active = false;
    }
    const auto drop = [&](const DiodeBranch& diode) {
        return groups[diode.anode].result.voltage - groups[diode.cathode].result.voltage;
    };
    solveVoltages(phase);
    for (std::size_t iteration = 0; iteration <= diodes.size() + 1; ++iteration) {
        bool changed = false;
        for (DiodeBranch& diode : diodes) {
            const bool conduct = drop(diode) > diode.led->forwardVoltage + 1.0e-5F;
            if (conduct != diode.active) {
                diode.active = conduct;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
        solveVoltages(phase);
    }
    for (DiodeBranch& diode : diodes) {
        diode.current = diode.active
            ? std::max(0.0F, (drop(diode) - diode.led->forwardVoltage) /
                                  kLedInternalResistance)
            : 0.0F;
    }
    return conflict;
}

std::uint32_t Desk::Impl::readInputs(const Board& board) const {
    std::uint32_t result = 0;
    const unsigned gpioCount = board.chip == Chip::M0 ? 16U : 32U;
    for (unsigned bit = 0; bit < gpioCount; ++bit) {
        if (board.snapshot(static_cast<Pin>(bit)).voltage >= kLogicThreshold) {
            result |= (1U << bit);
        }
    }
    return result;
}

bool Desk::Impl::read(std::uint32_t addr, std::uint32_t& value) {
    if (activeBoard == nullptr || (addr & 0x3U) != 0U) {
        return false;
    }
    Board& board = *activeBoard;
    if (addr == BITLING_SYS_ELAPSED_TICKS) {
        value = static_cast<std::uint32_t>(elapsedSamples);
        return true;
    }
    if (addr == BITLING_SYS_CLOCK_HZ) {
        value = clockHz(board.chip);
        return true;
    }
    if (addr == BITLING_SYS_PERSISTENT_WORD) {
        value = board.flashDataWord;
        return true;
    }
    if (addr == BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_LOW ||
        addr == BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_HIGH ||
        addr == BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_LOW ||
        addr == BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_HIGH) {
        std::uint64_t elapsed = 0;
        std::uint64_t epoch = 0;
        const auto chrono = chronos.find(board.chronoCellId);
        if (!board.chronoCellId.empty() && chrono != chronos.end()) {
            elapsed = chrono->second.elapsedSeconds;
            epoch = chrono->second.unixEpochSeconds;
        }
        if (addr == BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_LOW) {
            value = static_cast<std::uint32_t>(elapsed);
        } else if (addr == BITLING_EXT_BUS_CHRONO_OFFLINE_SECONDS_HIGH) {
            value = static_cast<std::uint32_t>(elapsed >> 32);
        } else if (addr == BITLING_EXT_BUS_CHRONO_UNIX_SECONDS_LOW) {
            value = static_cast<std::uint32_t>(epoch);
        } else {
            value = static_cast<std::uint32_t>(epoch >> 32);
        }
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION) {
        value = board.gpioDirection & 0xffffU;
        return true;
    }
    if (addr == BITLING_GPIO_OUTPUT) {
        value = board.gpioOutput & 0xffffU;
        return true;
    }
    if (addr == BITLING_GPIO_INPUT) {
        value = board.gpioInput & 0xffffU;
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION_HIGH ||
        addr == BITLING_GPIO_OUTPUT_HIGH || addr == BITLING_GPIO_INPUT_HIGH) {
        if (board.chip != Chip::DSP1) {
            return false;
        }
        if (addr == BITLING_GPIO_DIRECTION_HIGH) {
            value = board.gpioDirection >> 16;
        } else if (addr == BITLING_GPIO_OUTPUT_HIGH) {
            value = board.gpioOutput >> 16;
        } else {
            value = board.gpioInput >> 16;
        }
        return true;
    }
    if (addr == BITLING_UART0_BAUD) {
        value = board.uartBaudRegister;
        return true;
    }
    if (addr == BITLING_UART0_STATUS) {
        std::size_t pending = board.uart.txQueue.size() +
                              (board.uart.transmitting ? 1U : 0U);
        for (const UartEvent& event : board.uartEvents) {
            pending += event.kind == UartEvent::Kind::Tx ? 1U : 0U;
        }
        value = pending < kUartFifoCapacity
                    ? BITLING_UART_STATUS_TX_READY
                    : 0U;
        if (!board.uart.rxQueue.empty()) {
            value |= BITLING_UART_STATUS_RX_AVAILABLE;
        }
        return true;
    }
    if (addr == BITLING_UART0_RX) {
        if (board.uart.rxQueue.empty()) {
            value = 0;
        } else {
            value = board.uart.rxQueue.front();
            board.uart.rxQueue.pop_front();
        }
        return true;
    }
    if (addr == BITLING_SPI0_CS) {
        value = board.spiSelected ? BITLING_SPI_CS_ACTIVE
                                  : BITLING_SPI_CS_INACTIVE;
        return true;
    }
    if (addr == BITLING_SPI0_STATUS) {
        value = BITLING_SPI_STATUS_READY;
        return true;
    }
    unsigned channel = 0;
    unsigned offset = 0;
    if (decodeAdcDacAddress(addr, channel, offset)) {
        if (channel >= adcChannelCount(board.chip) ||
            (channel >= dacChannelCount(board.chip) &&
             (offset == 8 || offset == 12))) {
            return false;
        }
        if (offset == 0) {
            value = static_cast<std::uint32_t>(board.adcFifos[channel].size());
            return true;
        }
        if (offset == 4) {
            auto& fifo = board.adcFifos[channel];
            if (fifo.empty()) {
                value = 0;
            } else {
                value = fifo.front();
                fifo.pop_front();
            }
            return true;
        }
        if (offset == 12) {
            value = static_cast<std::uint32_t>(
                kAdcFifoCapacity - board.dacFifos[channel].size());
            return true;
        }
    }
    return false;
}

bool Desk::Impl::write(std::uint32_t addr, std::uint32_t value) {
    if (activeBoard == nullptr || (addr & 0x3U) != 0U) {
        return false;
    }
    Board& board = *activeBoard;
    if (addr == BITLING_SYS_PERSISTENT_WORD) {
        board.flashDataWord = value;
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION || addr == BITLING_GPIO_OUTPUT ||
        addr == BITLING_GPIO_DIRECTION_HIGH ||
        addr == BITLING_GPIO_OUTPUT_HIGH) {
        const bool high = addr == BITLING_GPIO_DIRECTION_HIGH ||
                          addr == BITLING_GPIO_OUTPUT_HIGH;
        if (high && board.chip != Chip::DSP1) {
            return false;
        }
        if (addr == BITLING_GPIO_DIRECTION) {
            board.gpioDirection =
                (board.gpioDirection & 0xffff0000U) | (value & 0xffffU);
        } else if (addr == BITLING_GPIO_DIRECTION_HIGH) {
            board.gpioDirection =
                (board.gpioDirection & 0xffffU) | ((value & 0xffffU) << 16);
        } else if (addr == BITLING_GPIO_OUTPUT) {
            board.gpioOutput =
                (board.gpioOutput & 0xffff0000U) | (value & 0xffffU);
        } else if (addr == BITLING_GPIO_OUTPUT_HIGH) {
            board.gpioOutput =
                (board.gpioOutput & 0xffffU) | ((value & 0xffffU) << 16);
        }
        board.gpioEvents.push_back(
            {eventSample(board), board.gpioDirection, board.gpioOutput});
        return true;
    }
    if (addr == BITLING_UART0_BAUD) {
        board.uartBaudRegister = value;
        board.uartEvents.push_back(
            {eventSample(board), UartEvent::Kind::Baud, value});
        return true;
    }
    if (addr == BITLING_UART0_TX) {
        std::size_t pending = board.uart.txQueue.size() +
                              (board.uart.transmitting ? 1U : 0U);
        for (const UartEvent& event : board.uartEvents) {
            pending += event.kind == UartEvent::Kind::Tx ? 1U : 0U;
        }
        if (pending >= kUartFifoCapacity) {
            return false;
        }
        board.uartEvents.push_back(
            {eventSample(board), UartEvent::Kind::Tx, value & 0xffU});
        return true;
    }
    if (addr == BITLING_SPI0_CS) {
        const bool select = value == BITLING_SPI_CS_ACTIVE;
        if (select && !board.spiSelected) {
            board.spiBurst.clear();
            board.spiTransactionFaulted = false;
        } else if (!select && board.spiSelected) {
            if (!board.spiBurst.empty()) {
                board.spiCommits.push_back(
                    {std::move(board.spiBurst), board.spiTransactionFaulted});
                board.spiBurst.clear();
            }
            board.spiTransactionFaulted = false;
        }
        board.spiSelected = select;
        return true;
    }
    if (addr == BITLING_SPI0_TX) {
        if (board.spiSelected) {
            const auto byte = static_cast<std::uint8_t>(value & 0xffU);
            board.spiBurst.push_back(byte);
            board.spiActivity.push_back(byte);
        }
        return true;
    }
    unsigned channel = 0;
    unsigned offset = 0;
    if (decodeAdcDacAddress(addr, channel, offset) && offset == 8) {
        if (channel >= dacChannelCount(board.chip)) {
            return false;
        }
        auto& fifo = board.dacFifos[channel];
        if (fifo.size() >= kAdcFifoCapacity) {
            return false;
        }
        fifo.push_back(static_cast<std::uint16_t>(std::min(value, 4095U)));
        return true;
    }
    return false;
}

void Desk::Impl::runUartSample(Board& board, std::size_t sample,
                               std::size_t& eventCursor, float& txVoltage) {
    while (eventCursor < board.uartEvents.size() &&
           board.uartEvents[eventCursor].sample <= sample) {
        const UartEvent& event = board.uartEvents[eventCursor++];
        if (event.kind == UartEvent::Kind::Baud) {
            const std::uint32_t previous = board.uart.baud;
            board.uart.baud = event.value;
            if (previous == 0 && board.uart.baud != 0) {
                board.uart.startupSamples = 10;
            }
            if (board.uart.baud == 0) {
                board.uart.transmitting = false;
                board.uart.txQueue.clear();
                board.uart.startupSamples = 0;
            }
        } else if (board.uart.txQueue.size() < kUartFifoCapacity) {
            board.uart.txQueue.push_back(
                static_cast<std::uint8_t>(event.value));
        }
    }
    advanceUartTx(board.uart, board.uart.baud, txVoltage);
}

void Desk::Impl::sampleUartRx(Board& board, float rxVoltage) {
    sampleUartReceiver(board.uart, board.uart.baud, board.powered, rxVoltage);
}

bool Desk::Impl::spiWired(const Board& board, const Oled& oled) const {
    const auto matches = [this](const PinRef& a, const PinRef& b) {
        const auto aGroup = topology.groupOf.find(a);
        const auto bGroup = topology.groupOf.find(b);
        return aGroup != topology.groupOf.end() &&
               bGroup != topology.groupOf.end() &&
               aGroup->second == bGroup->second;
    };
    return matches({board.id, Pin::Spi0Sck}, oled.sck) &&
           matches({board.id, Pin::Spi0Mosi}, oled.mosi) &&
           matches({board.id, Pin::Spi0Cs}, oled.cs);
}

void Desk::Impl::commitSpiBursts() {
    for (auto& [boardId, board] : boards) {
        (void)boardId;
        for (const SpiCommit& commit : board.spiCommits) {
            if (commit.faulted ||
                commit.bytes.size() != kOledFramebufferBytes) {
                continue;
            }
            for (auto& [oledId, oled] : oleds) {
                (void)oledId;
                if (!spiWired(board, oled)) {
                    continue;
                }
                std::copy(commit.bytes.begin(), commit.bytes.end(),
                          oled.framebuffer.begin());
                ++oled.frameCount;
            }
        }
        board.spiCommits.clear();
    }
}

void Desk::Impl::tripLedFaults() {
    for (const DiodeBranch& diode : topology.diodes) {
        Led& led = *diode.led;
        const float currentMa = diode.current * 1000.0F;
        led.peakCurrentMa = std::max(led.peakCurrentMa, currentMa);
        if (currentMa > led.maxCurrentMa && !led.faulted) {
            led.faulted = true;
            led.smokeEvents = 1;
            led.currentMa = 0.0F;
            led.brightness = 0.0F;
            topologyDirty = true;
        }
    }
}

void Desk::Impl::latchElectricalFaults() {
    // Preserve the original allPins order for the first fault on each board.
    for (const auto& [board, pin] : topology.boardPins) {
        if (board->electricalFault || !board->snapshot(pin).fault) {
            continue;
        }
        board->electricalFault = NetFault::ShortCircuit;
        board->powered = false;
        diagnosticEvents.push_back({elapsedSamples, board->id, {board->id, pin},
                                    NetFault::ShortCircuit});
        for (const PinRef& member : topology.members[board->group(pin)]) {
            latchedPinFaults.push_back(&currentPins.at(member));
        }
    }
}

void Desk::Impl::driveSample(Board& board, std::size_t sample) {
    if (!board.powered) {
        return;
    }
    while (board.gpioCursor < board.gpioEvents.size() &&
           board.gpioEvents[board.gpioCursor].sample <= sample) {
        board.sampleGpio = board.gpioEvents[board.gpioCursor++];
    }
    const auto drive = [&](Pin pin, float voltage) {
        localDrivers[board.group(pin)].add(voltage);
    };
    drive(Pin::Gnd, 0.0F);
    drive(Pin::Vcc, kSupplyVoltage);
    const unsigned gpioCount = board.chip == Chip::M0 ? 16U : 32U;
    for (unsigned bit = 0; bit < gpioCount; ++bit) {
        if (board.sampleGpio.direction & (1U << bit)) {
            drive(static_cast<Pin>(bit), board.sampleGpio.output & (1U << bit)
                                            ? kSupplyVoltage : 0.0F);
        }
    }
    float txVoltage = kSupplyVoltage;
    runUartSample(board, sample, board.uartCursor, txVoltage);
    drive(Pin::Uart0Tx, txVoltage);

    const bool activity = !board.spiActivity.empty();
    const bool selected = board.spiSelected ||
                          (activity && sample + 1 < kSamplesPerQuantum);
    drive(Pin::Spi0Cs, selected ? 0.0F : kSupplyVoltage);
    drive(Pin::Spi0Sck, activity && (sample & 1U) ? kSupplyVoltage : 0.0F);
    bool mosiHigh = false;
    if (activity) {
        const std::size_t index = (sample / 8) % board.spiActivity.size();
        mosiHigh = ((board.spiActivity[index] >> (7U - sample % 8)) & 1U) != 0;
    }
    drive(Pin::Spi0Mosi, mosiHigh ? kSupplyVoltage : 0.0F);
    for (unsigned channel = 0; channel < dacChannelCount(board.chip); ++channel) {
        auto& fifo = board.dacFifos[channel];
        if (!fifo.empty()) {
            board.dacVoltages[channel] = static_cast<float>(fifo.front()) *
                                         (kSupplyVoltage / 4095.0F);
            fifo.pop_front();
        }
        localDrivers[board.group(Pin::Dac0, channel)].add(board.dacVoltages[channel]);
    }
}

bool Desk::Impl::resolveNetwork(std::size_t sample) {
    const auto phase = static_cast<std::uint32_t>(elapsedSamples * 13U);
    bool conflict = topology.resolveSample(localDrivers, phase);
    if (topology.links.empty()) {
        return conflict;
    }
    // Capture the locally driven values before injecting last quantum's
    // signals, so an incoming jumper cannot echo back as a new source.
    topology.propagateSources(true);
    const auto local = [&](std::size_t id) {
        const Group& group = topology.groups[id];
        return DelayedValue{group.reached && !group.result.floating,
                            group.result.voltage};
    };
    topology.networkDrivers = localDrivers;
    bool incoming = false;
    for (DelayedLink& link : topology.links) {
        link.localA = local(link.a);
        link.localB = local(link.b);
        const DelayedValue fromA = link.connection->aToB[sample];
        const DelayedValue fromB = link.connection->bToA[sample];
        if (fromA.active) {
            topology.networkDrivers[link.b].add(fromA.voltage);
            incoming = true;
        }
        if (fromB.active) {
            topology.networkDrivers[link.a].add(fromB.voltage);
            incoming = true;
        }
    }
    if (incoming) {
        conflict = topology.resolveSample(topology.networkDrivers, phase);
    }
    return conflict;
}

void Desk::Impl::processEchoCrystals() {
    const std::size_t capacity = kEchoMaxDelaySamples + 1U;
    for (auto& [id, echo] : echoCrystals) {
        (void)id;
        const auto voltage = [this](const PinRef& pin) {
            return topology.groups[topology.groupOf.at(pin)].result.voltage;
        };
        const float delayCv = voltage(echo.delayCv);
        const float feedbackCv = voltage(echo.feedbackCv);
        const auto requestedDelay = static_cast<std::uint32_t>(
            std::lround(clampVoltage(delayCv) / kSupplyVoltage *
                        static_cast<float>(kEchoMaxDelaySamples)));
        echo.delaySamples =
            std::clamp(requestedDelay, 1U, kEchoMaxDelaySamples);
        echo.feedback =
            std::clamp(clampVoltage(feedbackCv) / kSupplyVoltage * 0.95F,
                       0.0F, 0.95F);
        const float input = voltage(echo.input);
        echo.delayLine[echo.writeIndex] =
            clampVoltage(input + echo.outputVoltage * echo.feedback);
        echo.writeIndex = (echo.writeIndex + 1U) % capacity;
        const std::size_t readIndex =
            (echo.writeIndex + capacity - echo.delaySamples) % capacity;
        echo.outputVoltage = echo.delayLine[readIndex];
    }
}

void Desk::Impl::runQuantum() {
    ensureTopology();
    const auto uartIdleHigh = [this](std::size_t group) {
        const auto& members = topology.members[group];
        return std::any_of(members.begin(), members.end(), [](const PinRef& pin) {
            return pin.pin == Pin::Uart0Tx || pin.pin == Pin::Tx;
        });
    };
    for (DelayedLink& link : topology.links) {
        Connection& connection = *link.connection;
        if (!connection.aToBPrimed && uartIdleHigh(link.a)) {
            connection.aToB.fill({true, kSupplyVoltage});
            connection.aToBPrimed = true;
        }
        if (!connection.bToAPrimed && uartIdleHigh(link.b)) {
            connection.bToA.fill({true, kSupplyVoltage});
            connection.bToAPrimed = true;
        }
    }
    for (auto& [id, board] : boards) {
        (void)id;
        board.sampleGpio = {0, board.gpioDirection, board.gpioOutput};
        board.gpioCursor = 0;
        board.uartCursor = 0;
        if (!board.powered || board.halted) {
            continue;
        }
        // GPIO reads during the compute phase all see the previous sample.
        board.gpioInput = readInputs(board);
        const std::uint64_t requested =
            static_cast<std::uint64_t>(clockHz(board.chip)) *
                kSamplesPerQuantum +
            board.clockRemainder;
        const std::uint32_t budget =
            static_cast<std::uint32_t>(requested / kSampleRateHz);
        board.clockRemainder = requested % kSampleRateHz;
        board.runCycleBase = board.cpu.cycles();
        board.runBudget = budget;
        activeBoard = &board;
        board.cpu.run(budget, *this);
        activeBoard = nullptr;
        if (board.cpu.debugBreakpointHit()) {
            board.halted = true;
        }
    }

    for (std::size_t sample = 0; sample < kSamplesPerQuantum; ++sample) {
        std::fill(localDrivers.begin(), localDrivers.end(), Drivers{});
        for (auto& [id, board] : boards) {
            (void)id;
            driveSample(board, sample);
        }
        for (auto& [id, bridge] : uartBridges) {
            (void)id;
            float voltage = kSupplyVoltage;
            advanceUartTx(bridge.uart, bridge.baud, voltage);
            localDrivers[topology.groupOf.at(bridge.tx)].add(voltage);
        }
        for (auto input = analogInputs.begin(); input != analogInputs.end();) {
            auto& samples = input->second;
            if (samples.empty()) {
                input = analogInputs.erase(input);
                continue;
            }
            localDrivers[topology.groupOf.at(input->first)].add(samples.front());
            samples.pop_front();
            if (samples.empty()) {
                input = analogInputs.erase(input);
            } else {
                ++input;
            }
        }
        for (const auto& [id, echo] : echoCrystals) {
            (void)id;
            localDrivers[topology.groupOf.at(echo.output)].add(
                echo.outputVoltage);
        }

        bool conflict;
        for (;;) {
            conflict = resolveNetwork(sample);
            tripLedFaults();
            if (!topologyDirty) {
                break;
            }
            // Each trip permanently opens at least one diode. Ideal-wire
            // groups and their drive indices are unchanged on this retry.
            ensureTopology();
        }
        for (const DiodeBranch& diode : topology.diodes) {
            Led& led = *diode.led;
            led.currentMa = diode.current * 1000.0F;
            led.brightness =
                std::clamp(led.currentMa / led.maxCurrentMa, 0.0F, 1.0F);
            if (led.currentMa > 0.05F) {
                ++led.litSamples;
            }
        }
        for (const PinBinding& pin : topology.pins) {
            const PinSnapshot& result = topology.groups[pin.group].result;
            *pin.snapshot = result;
            pin.history->push(result.voltage);
        }
        for (auto& [id, bridge] : uartBridges) {
            (void)id;
            const float rxVoltage =
                topology.groups[topology.groupOf.at(bridge.rx)].result.voltage;
            sampleUartReceiver(bridge.uart, bridge.baud, true, rxVoltage,
                               &bridge.rxCallback);
        }
        processEchoCrystals();
        if (conflict) {
            latchElectricalFaults();
        }
        for (PinSnapshot* pin : latchedPinFaults) {
            pin->fault = NetFault::ShortCircuit;
        }
        for (auto& [id, board] : boards) {
            (void)id;
            const bool badData = board.snapshot(Pin::Spi0Sck).fault ||
                                 board.snapshot(Pin::Spi0Mosi).fault;
            if (board.snapshot(Pin::Spi0Cs).fault ||
                (badData && (board.spiSelected || !board.spiActivity.empty()))) {
                board.spiTransactionFaulted = true;
                for (SpiCommit& commit : board.spiCommits) {
                    commit.faulted = true;
                }
            }
            const auto voltage = [&](Pin pin, unsigned channel = 0) {
                return topology.groups[board.group(pin, channel)].result.voltage;
            };
            sampleUartRx(board, voltage(Pin::Uart0Rx));
            if (!board.powered) {
                continue;
            }
            for (unsigned channel = 0; channel < adcChannelCount(board.chip); ++channel) {
                auto& fifo = board.adcFifos[channel];
                if (fifo.size() >= kAdcFifoCapacity) {
                    fifo.pop_front();
                }
                fifo.push_back(toAdc(voltage(Pin::Adc0, channel)));
            }
        }
        for (const DelayedLink& link : topology.links) {
            link.connection->aToB[sample] = link.localA;
            link.connection->bToA[sample] = link.localB;
        }
        ++elapsedSamples;
    }

    commitSpiBursts();
    for (auto& [id, board] : boards) {
        (void)id;
        board.gpioEvents.clear();
        board.uartEvents.clear();
        board.spiActivity.clear();
        board.spiCommits.clear();
    }
}

Desk::Desk() : impl_(std::make_unique<Impl>()) {}
Desk::~Desk() = default;
Desk::Desk(Desk&&) noexcept = default;
Desk& Desk::operator=(Desk&&) noexcept = default;

std::string Desk::addBoard(std::string id, Chip chip) {
    if (id.empty()) {
        throw std::invalid_argument("board ID must not be empty");
    }
    if (impl_->hasId(id)) {
        throw std::invalid_argument("duplicate device ID: " + id);
    }
    const std::string result = id;
    auto [entry, inserted] =
        impl_->boards.try_emplace(std::move(id), result, chip);
    (void)inserted;
    for (const PinRef& pin : impl_->allPins()) {
        if (pin.device == result) {
            impl_->ensureHistory(pin);
        }
    }
    impl_->topologyDirty = true;
    return entry->first;
}

void Desk::flash(std::string_view boardId,
                std::span<const std::uint8_t> image) {
    auto found = impl_->boards.find(boardId);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    found->second.cpu.flash(image);
    impl_->clearHardware(found->second);
}

void Desk::reset(std::string_view boardId) {
    auto found = impl_->boards.find(boardId);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    impl_->resetBoard(found->second);
}

void Desk::setPowered(std::string_view boardId, bool powered) {
    auto found = impl_->boards.find(boardId);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    Board& board = found->second;
    if (board.powered == powered) {
        return;
    }
    board.powered = powered;
    impl_->resetBoard(board);
    impl_->topologyDirty = true;
}

std::uint32_t Desk::flashDataWord(std::string_view boardId) const {
    const auto found = impl_->boards.find(boardId);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    return found->second.flashDataWord;
}

void Desk::setFlashDataWord(std::string_view boardId, std::uint32_t value) {
    const auto found = impl_->boards.find(boardId);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    found->second.flashDataWord = value;
}

std::string Desk::addUartBridge(std::string id, std::uint32_t baudHz) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    if (baudHz == 0 || baudHz > kSampleRateHz) {
        throw std::invalid_argument("UART bridge baud must be in (0,96k]");
    }
    const std::string result = id;
    UartBridge bridge;
    bridge.id = id;
    bridge.tx = {id, Pin::Tx};
    bridge.rx = {id, Pin::Rx};
    bridge.baud = baudHz;
    bridge.uart.baud = baudHz;
    bridge.uart.startupSamples = 10;
    impl_->uartBridges.emplace(id, std::move(bridge));
    impl_->ensureHistory({id, Pin::Tx});
    impl_->ensureHistory({id, Pin::Rx});
    impl_->topologyDirty = true;
    return result;
}

bool Desk::enqueueUartBridgeTx(std::string_view id, std::uint8_t byte) {
    const auto bridge = impl_->uartBridges.find(id);
    if (bridge == impl_->uartBridges.end()) {
        return false;
    }
    auto& uart = bridge->second.uart;
    const std::size_t pending =
        uart.txQueue.size() + (uart.transmitting ? 1U : 0U);
    if (pending >= kUartFifoCapacity) {
        return false;
    }
    uart.txQueue.push_back(byte);
    return true;
}

void Desk::setUartBridgeRxCallback(
    std::string_view id, std::function<void(std::uint8_t)> callback) {
    const auto bridge = impl_->uartBridges.find(id);
    if (bridge == impl_->uartBridges.end()) {
        throw std::out_of_range("unknown UART bridge: " + std::string(id));
    }
    auto& uart = bridge->second.uart;
    bridge->second.rxCallback = std::move(callback);
    while (bridge->second.rxCallback && !uart.rxQueue.empty()) {
        bridge->second.rxCallback(uart.rxQueue.front());
        uart.rxQueue.pop_front();
    }
}

std::string Desk::addChronoCell(std::string id,
                                std::uint64_t initialElapsedSeconds,
                                std::uint64_t initialUnixEpochSeconds) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::string result = id;
    impl_->chronos.emplace(
        std::move(id),
        ChronoCell{result, initialElapsedSeconds, initialUnixEpochSeconds});
    return result;
}

void Desk::attachChronoCell(std::string_view boardId,
                            std::string_view chronoId) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    if (!impl_->chronos.contains(chronoId)) {
        throw std::out_of_range("unknown chrono cell: " + std::string(chronoId));
    }
    board->second.chronoCellId = chronoId;
}

void Desk::setChronoTime(std::string_view id,
                         std::uint64_t elapsedSeconds,
                         std::uint64_t unixEpochSeconds) {
    const auto chrono = impl_->chronos.find(id);
    if (chrono == impl_->chronos.end()) {
        throw std::out_of_range("unknown chrono cell: " + std::string(id));
    }
    chrono->second.elapsedSeconds = elapsedSeconds;
    chrono->second.unixEpochSeconds = unixEpochSeconds;
}

std::uint64_t Desk::chronoSeconds(std::string_view id) const {
    const auto chrono = impl_->chronos.find(id);
    if (chrono == impl_->chronos.end()) {
        throw std::out_of_range("unknown chrono cell: " + std::string(id));
    }
    return chrono->second.elapsedSeconds;
}

std::uint64_t Desk::chronoUnixSeconds(std::string_view id) const {
    const auto chrono = impl_->chronos.find(id);
    if (chrono == impl_->chronos.end()) {
        throw std::out_of_range("unknown chrono cell: " + std::string(id));
    }
    return chrono->second.unixEpochSeconds;
}

ChronoSnapshot Desk::chrono(std::string_view id) const {
    const auto chrono = impl_->chronos.find(id);
    if (chrono == impl_->chronos.end()) {
        throw std::out_of_range("unknown chrono cell: " + std::string(id));
    }
    return {chrono->second.id, chrono->second.elapsedSeconds,
            chrono->second.unixEpochSeconds};
}

std::size_t Desk::debugRegisterCount(std::string_view boardId) const {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    return board->second.cpu.debugRegisterCount();
}

bool Desk::readDebugRegisters(
    std::string_view boardId, std::span<std::uint32_t> registers) const {
    const auto board = impl_->boards.find(boardId);
    return board != impl_->boards.end() &&
           board->second.cpu.readDebugRegisters(registers);
}

bool Desk::writeDebugRegisters(
    std::string_view boardId,
    std::span<const std::uint32_t> registers) {
    const auto board = impl_->boards.find(boardId);
    return board != impl_->boards.end() &&
           board->second.cpu.writeDebugRegisters(registers);
}

std::optional<DebugBreakpoint> Desk::debugBreakpointHit(
    std::string_view boardId) const {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        return std::nullopt;
    }
    return board->second.cpu.debugBreakpointHit();
}

bool Desk::readPhysical(std::string_view boardId, std::uint32_t address,
                        std::span<std::uint8_t> bytes) const {
    const auto board = impl_->boards.find(boardId);
    return board != impl_->boards.end() &&
           board->second.cpu.readDebugMemory(address, bytes);
}

bool Desk::writePhysical(std::string_view boardId, std::uint32_t address,
                         std::span<const std::uint8_t> bytes) {
    const auto board = impl_->boards.find(boardId);
    return board != impl_->boards.end() &&
           board->second.cpu.writeDebugMemory(address, bytes);
}

void Desk::debugStep(std::string_view boardId) {
    const auto found = impl_->boards.find(boardId);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    Board& board = found->second;
    if (!board.powered) {
        throw std::logic_error("cannot debug-step a powered-off board");
    }
    board.halted = true;
    board.runCycleBase = board.cpu.cycles();
    board.runBudget = 0;
    impl_->activeBoard = &board;
    board.cpu.debugStep(*impl_);
    impl_->activeBoard = nullptr;
}

bool Desk::setBreakpoint(std::string_view boardId, std::uint32_t address,
                         BreakpointKind kind, std::uint32_t length) {
    const auto board = impl_->boards.find(boardId);
    const auto cpuKind = toCpuBreakpointKind(kind);
    if (board == impl_->boards.end() || !cpuKind) {
        return false;
    }
    return board->second.cpu.addDebugBreakpoint({*cpuKind, address, length});
}

bool Desk::removeBreakpoint(std::string_view boardId,
                            std::uint32_t address, BreakpointKind kind,
                            std::uint32_t length) {
    const auto board = impl_->boards.find(boardId);
    const auto cpuKind = toCpuBreakpointKind(kind);
    if (board == impl_->boards.end() || !cpuKind) {
        return false;
    }
    return board->second.cpu.removeDebugBreakpoint(
        {*cpuKind, address, length});
}

void Desk::clearBreakpoints(std::string_view boardId) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    board->second.cpu.clearDebugBreakpoints();
}

void Desk::halt(std::string_view boardId) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    board->second.halted = true;
}

void Desk::resume(std::string_view boardId) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    board->second.halted = false;
}

bool Desk::isHalted(std::string_view boardId) const {
    const auto board = impl_->boards.find(boardId);
    return board != impl_->boards.end() && board->second.halted;
}

std::string Desk::addResistor(std::string id, float ohms) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    if (!std::isfinite(ohms) || ohms <= 0.0F) {
        throw std::invalid_argument("resistance must be finite and positive");
    }
    const std::string result = id;
    impl_->resistors.emplace(id, Resistor{id, {id, Pin::A}, {id, Pin::B}, ohms});
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::B});
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addLed(std::string id, float forwardVoltage,
                        float maxCurrentMa) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    if (!std::isfinite(forwardVoltage) || forwardVoltage <= 0.0F ||
        forwardVoltage >= kSupplyVoltage ||
        !std::isfinite(maxCurrentMa) || maxCurrentMa <= 0.0F) {
        throw std::invalid_argument("invalid LED electrical parameters");
    }
    const std::string result = id;
    impl_->leds.emplace(
        id, Led{id, {id, Pin::A}, {id, Pin::B}, forwardVoltage, maxCurrentMa});
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::B});
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addOled(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::string result = id;
    impl_->oleds.emplace(
        id, Oled{id, {id, Pin::Sck}, {id, Pin::Mosi}, {id, Pin::Cs}});
    impl_->ensureHistory({id, Pin::Sck});
    impl_->ensureHistory({id, Pin::Mosi});
    impl_->ensureHistory({id, Pin::Cs});
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addButton(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::string result = id;
    impl_->buttons.emplace(
        id, Button{id, {id, Pin::A}, {id, Pin::B}, false});
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::B});
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addPad(std::string id, std::string boardId) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    if (!boardId.empty() && !impl_->boards.contains(boardId)) {
        throw std::out_of_range("unknown pad owner board: " + boardId);
    }
    const std::string result = id;
    const PinRef terminal{id, Pin::A};
    impl_->pads.emplace(id, Pad{id, terminal, std::move(boardId)});
    impl_->ensureHistory(terminal);
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addPotentiometer(std::string id, float resistanceOhms) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    if (!std::isfinite(resistanceOhms) || resistanceOhms <= 0.0F) {
        throw std::invalid_argument("potentiometer resistance must be positive");
    }
    const std::string result = id;
    Potentiometer pot{id,
                      {id, Pin::A},
                      {id, Pin::Wiper},
                      {id, Pin::B},
                      resistanceOhms,
                      0.5F};
    impl_->potentiometers.emplace(id, std::move(pot));
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::Wiper});
    impl_->ensureHistory({id, Pin::B});
    impl_->topologyDirty = true;
    return result;
}

void Desk::setPotentiometer(std::string_view id, float position) {
    if (!std::isfinite(position) || position < 0.0F || position > 1.0F) {
        throw std::invalid_argument("potentiometer position must be in [0,1]");
    }
    const auto pot = impl_->potentiometers.find(id);
    if (pot == impl_->potentiometers.end()) {
        throw std::out_of_range("unknown potentiometer: " + std::string(id));
    }
    pot->second.position = position;
    impl_->clearLatchedFaults();
    impl_->topologyDirty = true;
}

std::string Desk::addEchoCrystal(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::string result = id;
    EchoCrystal echo;
    echo.id = id;
    echo.input = {id, Pin::In};
    echo.output = {id, Pin::Out};
    echo.delayCv = {id, Pin::DelayCv};
    echo.feedbackCv = {id, Pin::FeedbackCv};
    echo.delayLine.assign(kEchoMaxDelaySamples + 1U, 0.0F);
    impl_->echoCrystals.emplace(id, std::move(echo));
    impl_->ensureHistory({id, Pin::In});
    impl_->ensureHistory({id, Pin::Out});
    impl_->ensureHistory({id, Pin::DelayCv});
    impl_->ensureHistory({id, Pin::FeedbackCv});
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addEntangledPin(std::string id, std::string channelId) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::string result = id;
    const PinRef terminal{id, Pin::A};
    impl_->entangledPins.emplace(
        id, EntangledPin{id, terminal, std::move(channelId)});
    impl_->ensureHistory(terminal);
    impl_->topologyDirty = true;
    return result;
}

void Desk::setEntangledChannel(std::string_view id, std::string channelId) {
    const auto pin = impl_->entangledPins.find(id);
    if (pin == impl_->entangledPins.end()) {
        throw std::out_of_range("unknown entangled pin: " + std::string(id));
    }
    if (pin->second.channelId != channelId) {
        impl_->clearLatchedFaults();
        pin->second.channelId = std::move(channelId);
        impl_->topologyDirty = true;
    }
}

void Desk::removeComponent(std::string_view id) {
    const std::string key(id);
    const bool removed = impl_->resistors.erase(key) + impl_->leds.erase(key) +
                        impl_->oleds.erase(key) + impl_->buttons.erase(key) +
                        impl_->pads.erase(key) + impl_->chronos.erase(key) +
                        impl_->potentiometers.erase(key) +
                        impl_->echoCrystals.erase(key) +
                        impl_->entangledPins.erase(key) +
                        impl_->uartBridges.erase(key) != 0;
    if (!removed) {
        throw std::out_of_range("unknown component: " + key);
    }
    for (auto& [boardId, board] : impl_->boards) {
        (void)boardId;
        if (board.chronoCellId == key) {
            board.chronoCellId.clear();
        }
    }
    std::erase_if(impl_->connections, [&key](const Connection& connection) {
        return connection.a.device == key || connection.b.device == key;
    });
    std::erase_if(impl_->pulls, [&key](const auto& entry) {
        return entry.first.device == key;
    });
    std::erase_if(impl_->analogInputs, [&key](const auto& entry) {
        return entry.first.device == key;
    });
    impl_->clearLatchedFaults();
    for (auto it = impl_->histories.begin(); it != impl_->histories.end();) {
        if (it->first.device == key) {
            impl_->currentPins.erase(it->first);
            it = impl_->histories.erase(it);
        } else {
            ++it;
        }
    }
    impl_->topologyDirty = true;
}

namespace {

template <typename DeskImpl>
void addConnection(DeskImpl& impl, PinRef a, PinRef b, ConnectionKind kind) {
    impl.validatePin(a);
    impl.validatePin(b);
    if (a == b) {
        throw std::invalid_argument("cannot connect a pin to itself");
    }
    const auto ownerBoard = [&impl](const PinRef& pin) {
        if (impl.boards.contains(pin.device)) {
            return pin.device;
        }
        const auto pad = impl.pads.find(pin.device);
        if (pad != impl.pads.end()) {
            return pad->second.board;
        }
        if (impl.uartBridges.contains(pin.device)) {
            return std::string("host:") + pin.device;
        }
        return std::string{};
    };
    const std::string ownerA = ownerBoard(a);
    const std::string ownerB = ownerBoard(b);
    const bool interboard = !ownerA.empty() && !ownerB.empty() &&
                            ownerA != ownerB;
    for (const Connection& existing : impl.connections) {
        if (existing.kind == kind &&
            sameWire(existing.a, existing.b, a, b)) {
            return;
        }
    }
    Connection connection;
    connection.a = std::move(a);
    connection.b = std::move(b);
    connection.kind = kind;
    connection.interboard = interboard;
    if (interboard && connection.a.device == ownerA &&
        connection.a.pin == Pin::Uart0Tx) {
        connection.aToB.fill({true, kSupplyVoltage});
        connection.aToBPrimed = true;
    }
    if (interboard && connection.b.device == ownerB &&
        connection.b.pin == Pin::Uart0Tx) {
        connection.bToA.fill({true, kSupplyVoltage});
        connection.bToAPrimed = true;
    }
    impl.connections.push_back(std::move(connection));
    impl.clearLatchedFaults();
    impl.topologyDirty = true;
}

template <typename DeskImpl>
void removeConnection(DeskImpl& impl, const PinRef& a, const PinRef& b,
                      ConnectionKind kind) {
    const auto found = std::find_if(
        impl.connections.begin(), impl.connections.end(),
        [&a, &b, kind](const Connection& connection) {
            return connection.kind == kind &&
                   sameWire(connection.a, connection.b, a, b);
        });
    if (found != impl.connections.end()) {
        impl.connections.erase(found);
        impl.clearLatchedFaults();
        impl.topologyDirty = true;
    }
}

} // namespace

void Desk::connect(PinRef a, PinRef b) {
    addConnection(*impl_, std::move(a), std::move(b), ConnectionKind::Wire);
}

void Desk::disconnect(const PinRef& a, const PinRef& b) {
    removeConnection(*impl_, a, b, ConnectionKind::Wire);
}

void Desk::solder(PinRef a, PinRef b) {
    addConnection(*impl_, std::move(a), std::move(b), ConnectionKind::Solder);
}

void Desk::desolder(const PinRef& a, const PinRef& b) {
    removeConnection(*impl_, a, b, ConnectionKind::Solder);
}

void Desk::pressButton(std::string_view id) {
    auto found = impl_->buttons.find(id);
    if (found == impl_->buttons.end()) {
        throw std::out_of_range("unknown button: " + std::string(id));
    }
    if (!found->second.pressed) {
        found->second.pressed = true;
        impl_->clearLatchedFaults();
        impl_->topologyDirty = true;
    }
}

void Desk::releaseButton(std::string_view id) {
    auto found = impl_->buttons.find(id);
    if (found == impl_->buttons.end()) {
        throw std::out_of_range("unknown button: " + std::string(id));
    }
    if (found->second.pressed) {
        found->second.pressed = false;
        impl_->clearLatchedFaults();
        impl_->topologyDirty = true;
    }
}

void Desk::setPull(const PinRef& pin, Pull pull) {
    impl_->validatePin(pin);
    if (pull == Pull::None) {
        impl_->pulls.erase(pin);
    } else {
        impl_->pulls[pin] = pull;
    }
    impl_->clearLatchedFaults();
    impl_->topologyDirty = true;
}

void Desk::queueAnalogSamples(const PinRef& pin,
                              std::span<const float> samples) {
    impl_->validatePin(pin);
    if (samples.empty()) {
        return;
    }
    for (float sample : samples) {
        if (!std::isfinite(sample)) {
            throw std::invalid_argument("analog input sample must be finite");
        }
    }
    auto& input = impl_->analogInputs[pin];
    for (float sample : samples) {
        input.push_back(clampVoltage(sample));
    }
}

void Desk::step(std::uint32_t quanta) {
    for (std::uint32_t quantum = 0; quantum < quanta; ++quantum) {
        impl_->runQuantum();
    }
}

BoardSnapshot Desk::board(std::string_view id) const {
    const auto found = impl_->boards.find(id);
    if (found == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(id));
    }
    const Board& board = found->second;
    return {board.id,
            board.chip,
            board.powered,
            board.halted,
            board.cpu.cycles(),
            board.cpu.pc(),
            board.cpu.fault(),
            board.electricalFault};
}

LedSnapshot Desk::led(std::string_view id) const {
    const auto found = impl_->leds.find(id);
    if (found == impl_->leds.end()) {
        throw std::out_of_range("unknown LED: " + std::string(id));
    }
    const Led& led = found->second;
    return {led.id, led.currentMa, led.currentMa > 0.05F,
            led.brightness, led.peakCurrentMa, led.litSamples,
            led.smokeEvents,
            led.faulted ? std::optional<ComponentFault>(
                              ComponentFault::Overcurrent)
                        : std::nullopt};
}

OledSnapshot Desk::oled(std::string_view id) const {
    const auto found = impl_->oleds.find(id);
    if (found == impl_->oleds.end()) {
        throw std::out_of_range("unknown OLED: " + std::string(id));
    }
    return {found->second.id, found->second.framebuffer,
            found->second.frameCount};
}

ButtonSnapshot Desk::button(std::string_view id) const {
    const auto found = impl_->buttons.find(id);
    if (found == impl_->buttons.end()) {
        throw std::out_of_range("unknown button: " + std::string(id));
    }
    return {found->second.id, found->second.pressed};
}

PotentiometerSnapshot Desk::potentiometer(std::string_view id) const {
    const auto found = impl_->potentiometers.find(id);
    if (found == impl_->potentiometers.end()) {
        throw std::out_of_range("unknown potentiometer: " + std::string(id));
    }
    impl_->ensureTopology();
    return {found->second.id, found->second.position,
            inspect(found->second.wiper).voltage};
}

EchoCrystalSnapshot Desk::echoCrystal(std::string_view id) const {
    const auto found = impl_->echoCrystals.find(id);
    if (found == impl_->echoCrystals.end()) {
        throw std::out_of_range("unknown echo crystal: " + std::string(id));
    }
    return {found->second.id, found->second.delaySamples,
            found->second.feedback, found->second.outputVoltage};
}

EntangledPinSnapshot Desk::entangledPin(std::string_view id) const {
    const auto found = impl_->entangledPins.find(id);
    if (found == impl_->entangledPins.end()) {
        throw std::out_of_range("unknown entangled pin: " + std::string(id));
    }
    impl_->ensureTopology();
    return {found->second.id, found->second.channelId,
            inspect(found->second.terminal).voltage};
}

PinSnapshot Desk::inspect(const PinRef& pin) const {
    impl_->validatePin(pin);
    const auto found = impl_->currentPins.find(pin);
    return found == impl_->currentPins.end() ? PinSnapshot{} : found->second;
}

NetSnapshot Desk::inspectNet(const PinRef& pin) const {
    impl_->validatePin(pin);
    impl_->ensureTopology();
    const std::size_t group = impl_->topology.groupOf.at(pin);
    NetSnapshot result;
    result.pins = impl_->topology.members[group];
    const PinSnapshot snapshot = inspect(pin);
    result.voltage = snapshot.voltage;
    result.fault = snapshot.fault;
    return result;
}

std::vector<ConnectionSnapshot> Desk::connections() const {
    std::vector<ConnectionSnapshot> result;
    result.reserve(impl_->connections.size());
    for (const Connection& connection : impl_->connections) {
        result.push_back({connection.a, connection.b, connection.kind});
    }
    return result;
}

std::vector<DiagnosticEvent> Desk::diagnostics() const {
    return impl_->diagnosticEvents;
}

std::vector<float> Desk::pinSamples(const PinRef& pin,
                                    std::size_t maxSamples) const {
    impl_->validatePin(pin);
    const auto found = impl_->histories.find(pin);
    return found == impl_->histories.end()
               ? std::vector<float>{}
               : found->second.tail(maxSamples);
}

std::vector<float> Desk::adcSamples(std::string_view boardId,
                                    unsigned channel,
                                    std::size_t maxSamples) const {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    if (channel >= adcChannelCount(board->second.chip)) {
        throw std::out_of_range("ADC channel is not present on board");
    }
    const auto pin = static_cast<Pin>(static_cast<unsigned>(Pin::Adc0) + channel);
    return pinSamples({board->first, pin}, maxSamples);
}

} // namespace bitling
