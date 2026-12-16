#include "desk.hpp"
#include "soc_devices.hpp"
#include "wave_units.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <numeric>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

#include <bitling_bus.h>
#include <bitling_mmio.h>

namespace bitling {
namespace {

constexpr float kSupplyVoltage = 3.3F;
constexpr float kMaximumNetVoltage = 5.0F;
constexpr float kLogicThreshold = 1.65F;
constexpr float kLedInternalResistance = 1.0F;
constexpr float kPullResistance = 100'000.0F;
constexpr double kAnalogOutputConductance = 1.0 / 1'000.0;
constexpr std::size_t kHistoryCapacity = 65'536;
constexpr std::size_t kAdcFifoCapacity = 4'096;
constexpr std::size_t kUartFifoCapacity = 256;
constexpr std::uint32_t kEchoMaxDelaySamples = 2 * kSampleRateHz;
constexpr std::size_t kMaximumRfPayloadBytes = 4'096;
constexpr std::size_t kMaximumPanelBytes = 1'048'576;
constexpr unsigned kKeyboardRows = 4;
constexpr unsigned kKeyboardColumns = 10;
constexpr unsigned kKeyboardKeys = kKeyboardRows * kKeyboardColumns;
constexpr std::array<Pin, 16> kIndexedContactPins = {
    Pin::Contact0, Pin::Contact1, Pin::Contact2, Pin::Contact3,
    Pin::Contact4, Pin::Contact5, Pin::Contact6, Pin::Contact7,
    Pin::Contact8, Pin::Contact9, Pin::Contact10, Pin::Contact11,
    Pin::Contact12, Pin::Contact13, Pin::Contact14, Pin::Contact15,
};

bool isGpio(Pin pin) {
    const unsigned value = static_cast<unsigned>(pin);
    return value <= static_cast<unsigned>(Pin::Gpio31) ||
           (value >= static_cast<unsigned>(Pin::Gpio32) &&
            value <= static_cast<unsigned>(Pin::Gpio47));
}

unsigned gpioIndex(Pin pin) {
    const unsigned value = static_cast<unsigned>(pin);
    return value <= static_cast<unsigned>(Pin::Gpio31)
               ? value
               : 32U + value - static_cast<unsigned>(Pin::Gpio32);
}

Pin gpioPin(unsigned index) {
    return index < 32U ? static_cast<Pin>(index)
                       : static_cast<Pin>(
                             static_cast<unsigned>(Pin::Gpio32) + index - 32U);
}

unsigned gpioCount(Chip chip) {
    return chip == Chip::M0 ? 16U : (chip == Chip::DSP1 ? 32U : 48U);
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
    switch (chip) {
    case Chip::M0:
        return 4'000'000U;
    case Chip::DSP1:
        return 32'000'000U;
    case Chip::SOC1:
        return 64'000'000U;
    }
    return 0;
}

unsigned adcChannelCount(Chip chip) {
    return chip == Chip::M0 ? 2U : (chip == Chip::DSP1 ? 4U : 0U);
}

unsigned dacChannelCount(Chip chip) {
    return chip == Chip::M0 ? 1U : (chip == Chip::DSP1 ? 4U : 0U);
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

bool decodeUartAddress(std::uint32_t addr, unsigned& channel,
                       unsigned& offset) {
    if (addr >= BITLING_UART0_BASE && addr < BITLING_UART0_BASE + 0x10U) {
        channel = 0;
        offset = addr - BITLING_UART0_BASE;
        return true;
    }
    if (addr >= BITLING_UART1_BASE && addr < BITLING_UART1_BASE + 0x10U) {
        channel = 1;
        offset = addr - BITLING_UART1_BASE;
        return true;
    }
    return false;
}

bool decodeSpiAddress(std::uint32_t addr, unsigned& channel,
                      unsigned& offset) {
    if (addr >= BITLING_SPI0_BASE && addr < BITLING_SPI0_BASE + 0x10U) {
        channel = 0;
        offset = addr - BITLING_SPI0_BASE;
        return true;
    }
    if (addr >= BITLING_SPI1_BASE && addr < BITLING_SPI1_BASE + 0x10U) {
        channel = 1;
        offset = addr - BITLING_SPI1_BASE;
        return true;
    }
    return false;
}

float clampVoltage(float value) {
    return std::clamp(value, 0.0F, kMaximumNetVoltage);
}

std::uint16_t toAdc(float voltage) {
    const float scaled =
        std::clamp(voltage, 0.0F, kSupplyVoltage) *
        (4095.0F / kSupplyVoltage);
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

    void append(std::span<const float> values) {
        const std::size_t end = (begin + size) % samples.size();
        const std::size_t first = std::min(values.size(), samples.size() - end);
        std::copy_n(values.begin(), first, samples.begin() + end);
        std::copy(values.begin() + first, values.end(), samples.begin());
        size += values.size();
        if (size > samples.size()) {
            begin = (begin + size - samples.size()) % samples.size();
            size = samples.size();
        }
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
    double conductance = 0.0;
};

struct GpioEvent {
    std::size_t sample = 0;
    std::uint64_t direction = 0;
    std::uint64_t output = 0;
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
                       float rxVoltage) {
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
            if (high && uart.rxQueue.size() < kUartFifoCapacity) {
                uart.rxQueue.push_back(uart.rxByte);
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

struct SpiRuntime {
    bool selected = false;
    bool transactionFaulted = false;
    std::vector<std::uint8_t> burst;
    std::vector<std::uint8_t> activity;
    std::vector<SpiCommit> commits;
};

struct I2cEvent {
    enum class Kind : std::uint8_t { Start, Write, Read, Stop };
    Kind kind = Kind::Start;
    std::size_t sample = 0;
    std::uint32_t value = 0;
};

struct I2cRuntime {
    std::uint32_t control = 0;
    std::uint32_t address = 0;
    std::uint32_t data = 0;
    bool selected = false;
    bool reading = false;
    bool ack = false;
    std::uint8_t wireAddress = 0;
    bool wireSelected = false;
    bool wireReading = false;
    std::uint8_t chronoRegister = 0;
    unsigned chronoByteOffset = 0;
    bool chronoRegisterSet = false;
    std::vector<std::uint8_t> oledBytes;
    std::vector<I2cEvent> activity;
    std::deque<std::uint8_t> rxQueue;
    std::array<float, kSamplesPerQuantum> clockWave{};
    std::array<float, kSamplesPerQuantum> dataWave{};
};

struct FastUartByte {
    std::uint8_t value = 0;
    std::uint32_t baud = 0;
};

struct DacSample {
    std::uint16_t value = 0;
    std::uint64_t availableAt = 0;
};

struct Board {
    Board(std::string boardId, Chip boardChip, std::size_t socRamBytes,
          WaveDmaAccess dmaAccess)
        : id(std::move(boardId)), chip(boardChip),
          cpu(boardChip, socRamBytes),
          waveUnits(boardChip, std::move(dmaAccess)) {
        if (chip == Chip::SOC1) {
            socDevices = std::make_unique<SocDevices>(false);
        }
    }

    std::string id;
    Chip chip;
    Cpu cpu;
    WaveUnits waveUnits;
    std::unique_ptr<SocDevices> socDevices;
    bool powered = true;
    bool halted = false;
    std::uint64_t clockRemainder = 0;
    std::optional<NetFault> electricalFault;
    std::uint32_t flashDataWord = 0;
    std::string chronoCellId;

    std::uint64_t gpioDirection = 0;
    std::uint64_t gpioOutput = 0;
    std::uint64_t gpioInput = 0;
    std::vector<std::uint64_t> sharedGpioMasks;
    GpioEvent sampleGpio;
    std::size_t gpioCursor = 0;
    std::vector<GpioEvent> gpioEvents;
    std::array<std::size_t, 2> uartCursor{};
    std::array<std::uint32_t, 2> uartBaudRegister{};
    std::array<std::vector<UartEvent>, 2> uartEvents;
    std::array<UartRuntime, 2> uart;
    std::array<std::vector<FastUartByte>, 2> fastUartTx;
    std::array<SpiRuntime, 2> spi;
    I2cRuntime i2c;
    std::array<std::deque<std::uint16_t>, 4> adcFifos;
    std::array<std::deque<DacSample>, 4> dacFifos;
    std::array<float, 4> dacVoltages{};
    std::string rfTrx1Id;
    std::uint32_t rfFrequencyHz = BITLING_RF_DEFAULT_FREQUENCY_HZ;
    std::uint32_t rfBandwidthHz = BITLING_RF_DEFAULT_BANDWIDTH_HZ;
    std::uint32_t rfTxLength = 0;
    std::vector<std::uint8_t> rfTxFifo;
    std::vector<std::vector<std::uint8_t>> rfPendingTransmits;
    std::deque<RfReception> rfRxQueue;
    std::size_t rfRxOffset = 0;
    std::int32_t rfRssiDbm = -90;

    std::uint64_t runCycleBase = 0;
    std::uint32_t runBudget = 0;
    std::exception_ptr runError;

    struct Terminal {
        std::size_t group;
        PinSnapshot* snapshot;
    };
    std::array<Terminal, static_cast<unsigned>(Pin::G) + 1> terminals{};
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

struct DiodePart {
    std::string id;
    PinRef anode;
    PinRef cathode;
    float forwardVoltage = sim::parts::kSiliconDiodeForwardVoltage;
    float currentMa = 0.0F;
};

struct CapacitorPart {
    std::string id;
    PinRef positive;
    PinRef negative;
    sim::parts::Capacitor behavior;
};

struct RgbLedPart {
    std::string id;
    std::array<Led, 3> channels;
};

struct TogglePart {
    std::string id;
    PinRef a;
    PinRef b;
    sim::parts::ToggleSwitch behavior;
};

struct RegulatorPart {
    std::string id;
    PinRef ground;
    PinRef fiveVolt;
    PinRef threeVolt3;
    bool enabled = false;
};

struct EncoderPart {
    std::string id;
    PinRef a;
    PinRef common;
    PinRef b;
    sim::parts::QuadratureEncoder behavior;
    sim::parts::EncoderContacts contacts;
};

struct LogicGatePart {
    std::string id;
    PinRef a;
    PinRef b;
    PinRef y;
    sim::parts::LogicGate kind;
    float outputVoltage = 0.0F;
};

struct ShiftRegisterPart {
    std::string id;
    std::array<PinRef, 16> pins;
    sim::parts::ShiftRegister595 behavior;
};

struct Oled {
    std::string id;
    PinRef sck;
    PinRef mosi;
    PinRef cs;
    PinRef scl;
    PinRef sda;
    std::array<std::uint8_t, kOledFramebufferBytes> framebuffer{};
    std::uint64_t frameCount = 0;
};

struct Panel {
    std::string id;
    PinRef sck;
    PinRef mosi;
    PinRef cs;
    PinRef d1;
    PinRef d2;
    PinRef d3;
    PinRef dc;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> framebuffer;
    std::uint64_t frameCount = 0;
    std::vector<std::uint8_t> parallelBytes;
    std::uint8_t parallelHighNibble = 0;
    bool parallelHighNibblePending = false;
    bool parallelActive = false;
    bool parallelPreviousClock = false;
    bool parallelPreviousCsHigh = true;
    bool parallelFaulted = false;
};

struct KeyboardMatrix {
    std::string id;
    std::array<PinRef, kKeyboardRows> rows;
    std::array<PinRef, kKeyboardColumns> columns;
    std::array<bool, kKeyboardKeys> keys{};
};

struct RfModule {
    std::string id;
    std::string board;
};

struct EtherSense {
    std::string id;
    std::string receiverId;
    PinRef output;
    RfPosition position{};
    float outputVoltage = 0.0F;
    double powerMw = 0.0;
    double rssiDbm = -90.0;
    std::size_t outputGroup = 0;
};

struct CardSlot {
    std::string id;
    PinRef present;
    PinRef vcc;
    std::array<PinRef, 4> contacts;
    bool inserted = true;
    bool available = false;
    std::size_t presentGroup = 0;
    std::size_t vccGroup = 0;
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
    std::size_t inputGroup = 0;
    std::size_t outputGroup = 0;
    std::size_t delayGroup = 0;
    std::size_t feedbackGroup = 0;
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
    std::vector<FastUartByte> fastTx;
    std::function<void(std::uint8_t)> rxCallback;
    std::size_t txGroup = 0;
    std::size_t rxGroup = 0;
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
    double offset = 0.0;
};

struct CapacitorBranch {
    CapacitorPart* component = nullptr;
    std::size_t branchIndex = 0;
};

struct DiodeBranch {
    Led* led = nullptr;
    DiodePart* diode = nullptr;
    std::size_t anode = 0;
    std::size_t cathode = 0;
    float forwardVoltage = 0.0F;
    bool active = false;
    float current = 0.0F;
};

struct Drivers {
    double sum = 0.0;
    float analogConductance = 0.0F;
    float analogRhs = 0.0F;
    unsigned count = 0;
    float minimum = kMaximumNetVoltage;
    float maximum = 0.0F;

    void add(float voltage) {
        voltage = clampVoltage(voltage);
        sum += voltage;
        ++count;
        minimum = std::min(minimum, voltage);
        maximum = std::max(maximum, voltage);
    }

    void addAnalog(float voltage, double conductance) {
        voltage = clampVoltage(voltage);
        const float sourceConductance = static_cast<float>(conductance);
        analogConductance += sourceConductance;
        analogRhs += sourceConductance * voltage;
    }

    bool conflict() const { return maximum - minimum > 0.01F; }

    double voltage() const {
        return count == 0 || conflict() ? 0.0 : sum / count;
    }

    double analogVoltage() const {
        return analogConductance == 0.0 ? 0.0
                                        : analogRhs / analogConductance;
    }
};

struct Group {
    std::uint32_t seed = 2166136261U;
    double pullConductance = 0.0;
    double pullRhs = 0.0;
    double analogConductance = 0.0;
    double analogRhs = 0.0;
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
    std::vector<Branch> branches;
    std::vector<CapacitorBranch> capacitors;
    std::vector<DiodeBranch> diodes;

    // Only groups incident on passive or diode branches enter the DC solve.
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

struct Desk::Impl {
    std::map<std::string, Board, std::less<>> boards;
    std::map<std::string, Resistor, std::less<>> resistors;
    std::map<std::string, Led, std::less<>> leds;
    std::map<std::string, DiodePart, std::less<>> diodes;
    std::map<std::string, CapacitorPart, std::less<>> capacitors;
    std::map<std::string, RgbLedPart, std::less<>> rgbLeds;
    std::map<std::string, TogglePart, std::less<>> toggles;
    std::map<std::string, RegulatorPart, std::less<>> regulators;
    std::map<std::string, EncoderPart, std::less<>> encoders;
    std::map<std::string, LogicGatePart, std::less<>> logicGates;
    std::map<std::string, ShiftRegisterPart, std::less<>> shiftRegisters;
    std::map<std::string, Oled, std::less<>> oleds;
    std::map<std::string, Panel, std::less<>> panels;
    std::map<std::string, KeyboardMatrix, std::less<>> keyboardMatrices;
    std::map<std::string, CardSlot, std::less<>> cardSlots;
    std::map<std::string, Button, std::less<>> buttons;
    std::map<std::string, Pad, std::less<>> pads;
    std::map<std::string, ChronoCell, std::less<>> chronos;
    std::map<std::string, UartBridge, std::less<>> uartBridges;
    std::map<std::string, Potentiometer, std::less<>> potentiometers;
    std::map<std::string, EchoCrystal, std::less<>> echoCrystals;
    std::map<std::string, EntangledPin, std::less<>> entangledPins;
    std::map<std::string, RfModule, std::less<>> rfModules;
    std::map<std::string, EtherSense, std::less<>> etherSenses;
    std::vector<Connection> connections;
    std::map<PinRef, Pull, PinRefLess> pulls;
    std::map<PinRef, std::deque<float>, PinRefLess> analogInputs;
    std::map<PinRef, SampleHistory, PinRefLess> histories;
    std::map<PinRef, PinSnapshot, PinRefLess> currentPins;
    std::vector<PinSnapshot*> latchedPinFaults;
    std::vector<DiagnosticEvent> diagnosticEvents;
    std::uint64_t elapsedSamples = 0;
    RfEther rfEther;
    std::function<void(RfAirFrame)> rfTxCallback;
    Topology topology;
    std::vector<Drivers> localDrivers;
    std::vector<std::array<float, kSamplesPerQuantum>> voltageBlocks;
    bool topologyDirty = true;

    bool read(Board& board, std::uint32_t addr, std::uint32_t& value);
    bool write(Board& board, std::uint32_t addr, std::uint32_t value);
    std::uint64_t nowSamples(const Board& board) const;
    std::uint32_t pendingInterrupts(const Board& board) const;

    bool hasId(std::string_view id) const;
    void validatePin(const PinRef& pin) const;
    std::vector<PinRef> allPins() const;
    bool connected(const PinRef& a, const PinRef& b) const;
    bool healthy(const PinRef& pin) const;
    void ensureHistory(const PinRef& pin);
    void clearHardware(Board& board);
    void clearLatchedFaults();
    std::size_t eventSample(const Board& board) const;
    void buildTopology();
    void ensureTopology();
    void driveSample(Board& board, std::size_t sample);
    void driveNewParts();
    bool resolveNetwork(std::size_t sample);
    void processEchoCrystals();
    void sampleNewParts();
    void runCpu(Board& board) noexcept;
    void computeBoards();
    void runQuantum();
    void runUartSample(Board& board, unsigned channel, std::size_t sample,
                       float& txVoltage);
    void sampleUartRx(Board& board, unsigned channel, float rxVoltage);
    void commitRfQuantum();
    void commitSpiBursts();
    void commitFastUart();
    void commitI2cBursts();
    void commitParallelPanels();
    void prepareI2cWaveforms();
    bool spiWired(const Board& board, unsigned channel,
                  const PinRef& sck, const PinRef& mosi,
                  const PinRef& cs) const;
    bool i2cWired(const Board& board, const PinRef& scl,
                  const PinRef& sda) const;
    bool parallelWired(const Board& board, const Panel& panel) const;
    bool cardSlotSupplyConnected(const CardSlot& slot) const;
    void updateBlockSlotPresence(bool preflight);
    void tripLedFaults();
    void latchElectricalFaults();
    void resetBoard(Board& board);
    std::uint64_t readInputs(const Board& board) const;
    std::uint64_t readInputsAt(const Board& board, std::size_t sample) const;

    struct BoardBus final : Mmio {
        Impl& impl;
        Board& board;

        BoardBus(Impl& implementation, Board& target)
            : impl(implementation), board(target) {}

        bool read(std::uint32_t addr, std::uint32_t& value) override {
            return impl.read(board, addr, value);
        }
        bool write(std::uint32_t addr, std::uint32_t value) override {
            return impl.write(board, addr, value);
        }
        std::uint32_t pendingInterrupts() const override {
            return impl.pendingInterrupts(board);
        }
        std::uint64_t time() const override {
            return impl.nowSamples(board);
        }
    };

    // A worker writes only its assigned board. Shared inputs (e.g. chrono
    // cells) stay read-only until the scheduler has acquired every done.
    struct CpuWorker {
        Board* target = nullptr;
        std::binary_semaphore start{0};
        std::binary_semaphore done{0};
        std::jthread thread;

        explicit CpuWorker(Impl& desk) : thread([this, &desk] {
            for (;;) {
                start.acquire();
                if (!target) {
                    return;
                }
                desk.runCpu(*target);
                done.release();
            }
        }) {}

        ~CpuWorker() {
            target = nullptr;
            start.release();
        }
    };
    std::vector<Board*> activeBoards;
    std::deque<CpuWorker> workers;
};

bool Desk::Impl::hasId(std::string_view id) const {
    return boards.find(id) != boards.end() ||
           resistors.find(id) != resistors.end() ||
           leds.find(id) != leds.end() ||
           diodes.find(id) != diodes.end() ||
           capacitors.find(id) != capacitors.end() ||
           rgbLeds.find(id) != rgbLeds.end() ||
           toggles.find(id) != toggles.end() ||
           regulators.find(id) != regulators.end() ||
           encoders.find(id) != encoders.end() ||
           logicGates.find(id) != logicGates.end() ||
           shiftRegisters.find(id) != shiftRegisters.end() ||
           oleds.find(id) != oleds.end() ||
           panels.find(id) != panels.end() ||
           keyboardMatrices.find(id) != keyboardMatrices.end() ||
           cardSlots.find(id) != cardSlots.end() ||
           buttons.find(id) != buttons.end() ||
           pads.find(id) != pads.end() ||
           chronos.find(id) != chronos.end() ||
           potentiometers.find(id) != potentiometers.end() ||
           echoCrystals.find(id) != echoCrystals.end() ||
           entangledPins.find(id) != entangledPins.end() ||
           uartBridges.find(id) != uartBridges.end() ||
           rfModules.find(id) != rfModules.end() ||
           etherSenses.find(id) != etherSenses.end();
}

void Desk::Impl::validatePin(const PinRef& pin) const {
    if (pin.device.empty()) {
        throw std::invalid_argument("pin device ID must not be empty");
    }
    if (const auto board = boards.find(pin.device); board != boards.end()) {
        if (isGpio(pin.pin)) {
            if (gpioIndex(pin.pin) < gpioCount(board->second.chip)) {
                return;
            }
        }
        if (pin.pin == Pin::Uart0Tx || pin.pin == Pin::Uart0Rx ||
            pin.pin == Pin::Spi0Sck || pin.pin == Pin::Spi0Mosi ||
            pin.pin == Pin::Spi0Cs || pin.pin == Pin::I2c0Scl ||
            pin.pin == Pin::I2c0Sda || pin.pin == Pin::Gnd ||
            pin.pin == Pin::Vcc) {
            return;
        }
        if (board->second.chip != Chip::M0 &&
            (pin.pin == Pin::Spi1Sck || pin.pin == Pin::Spi1Mosi ||
             pin.pin == Pin::Spi1Cs)) {
            return;
        }
        if (board->second.chip != Chip::M0 &&
            (pin.pin == Pin::Uart1Tx || pin.pin == Pin::Uart1Rx)) {
            return;
        }
        if (board->second.chip == Chip::SOC1 &&
            pin.pin == Pin::BlockPresent) {
            return;
        }
        const unsigned value = static_cast<unsigned>(pin.pin);
        if (value >= static_cast<unsigned>(Pin::Adc0) &&
            value <= static_cast<unsigned>(Pin::Adc3) &&
            value - static_cast<unsigned>(Pin::Adc0) <
                adcChannelCount(board->second.chip)) {
            return;
        }
        if (value >= static_cast<unsigned>(Pin::Dac0) &&
            value <= static_cast<unsigned>(Pin::Dac3) &&
            value - static_cast<unsigned>(Pin::Dac0) <
                dacChannelCount(board->second.chip)) {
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
    if (chronos.contains(pin.device)) {
        if (pin.pin == Pin::Scl || pin.pin == Pin::Sda ||
            pin.pin == Pin::Gnd) {
            return;
        }
        throw std::invalid_argument("chrono_cell has Scl, Sda, and Gnd pins");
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
    if (panels.contains(pin.device)) {
        if (pin.pin == Pin::Sck || pin.pin == Pin::Mosi ||
            pin.pin == Pin::Cs || pin.pin == Pin::D1 ||
            pin.pin == Pin::D2 || pin.pin == Pin::D3 ||
            pin.pin == Pin::Dc) {
            return;
        }
        throw std::invalid_argument(
            "panel has Sck, Mosi, Cs, D1, D2, D3, and Dc pins");
    }
    if (keyboardMatrices.contains(pin.device)) {
        if ((pin.pin >= Pin::Column0 && pin.pin <= Pin::Column9) ||
            (pin.pin >= Pin::Row0 && pin.pin <= Pin::Row3)) {
            return;
        }
        throw std::invalid_argument("keyboard matrix pin is not available");
    }
    if (cardSlots.contains(pin.device)) {
        const auto& slot = cardSlots.at(pin.device);
        if (pin == slot.present || pin == slot.vcc ||
            std::find(slot.contacts.begin(), slot.contacts.end(), pin) !=
                slot.contacts.end()) {
            return;
        }
        throw std::invalid_argument("card slot pin is not available");
    }
    if (etherSenses.contains(pin.device)) {
        if (pin.pin == Pin::A) {
            return;
        }
        throw std::invalid_argument("ether_sense has only an A output pin");
    }
    if (resistors.contains(pin.device) || leds.contains(pin.device) ||
        buttons.contains(pin.device)) {
        if (pin.pin == Pin::A || pin.pin == Pin::B) {
            return;
        }
        throw std::invalid_argument("component has only A and B pins");
    }
    if (diodes.contains(pin.device)) {
        if (pin.pin == Pin::A || pin.pin == Pin::K) {
            return;
        }
        throw std::invalid_argument("diode has only A and K pins");
    }
    if (capacitors.contains(pin.device)) {
        if (pin.pin == Pin::Plus || pin.pin == Pin::Minus) {
            return;
        }
        throw std::invalid_argument("capacitor has only Plus and Minus pins");
    }
    if (rgbLeds.contains(pin.device)) {
        if (pin.pin == Pin::R || pin.pin == Pin::K ||
            pin.pin == Pin::G || pin.pin == Pin::B) {
            return;
        }
        throw std::invalid_argument("RGB LED has R, K, G, and B pins");
    }
    if (toggles.contains(pin.device)) {
        if (pin.pin == Pin::A || pin.pin == Pin::B) {
            return;
        }
        throw std::invalid_argument("toggle has only A and B pins");
    }
    if (regulators.contains(pin.device)) {
        if (pin.pin == Pin::Gnd || pin.pin == Pin::V5 ||
            pin.pin == Pin::Vcc) {
            return;
        }
        throw std::invalid_argument("regulator has Gnd, V5, and Vcc pins");
    }
    if (encoders.contains(pin.device)) {
        if (pin.pin == Pin::A || pin.pin == Pin::Common ||
            pin.pin == Pin::B) {
            return;
        }
        throw std::invalid_argument("encoder has A, Common, and B pins");
    }
    if (logicGates.contains(pin.device)) {
        const LogicGatePart& gate = logicGates.at(pin.device);
        if (pin.pin == Pin::A || pin.pin == Pin::Y ||
            (pin.pin == Pin::B &&
             gate.kind != sim::parts::LogicGate::Not)) {
            return;
        }
        throw std::invalid_argument("logic gate pin is not available");
    }
    if (shiftRegisters.contains(pin.device)) {
        if (std::find(kIndexedContactPins.begin(), kIndexedContactPins.end(),
                      pin.pin) != kIndexedContactPins.end()) {
            return;
        }
        throw std::invalid_argument("74HC595 has indexed contacts 0 through 15");
    }
    if (oleds.contains(pin.device)) {
        if (pin.pin == Pin::Sck || pin.pin == Pin::Mosi ||
            pin.pin == Pin::Cs || pin.pin == Pin::Scl ||
            pin.pin == Pin::Sda) {
            return;
        }
        throw std::invalid_argument(
            "OLED has Sck, Mosi, Cs, Scl, and Sda pins");
    }
    throw std::out_of_range("unknown pin device: " + pin.device);
}

std::vector<PinRef> Desk::Impl::allPins() const {
    std::vector<PinRef> pins;
    pins.reserve(boards.size() * 64 + resistors.size() * 2 +
                 leds.size() * 2 + diodes.size() * 2 +
                 capacitors.size() * 2 + rgbLeds.size() * 4 +
                 toggles.size() * 2 + regulators.size() * 3 +
                 encoders.size() * 3 + logicGates.size() * 3 +
                 shiftRegisters.size() * 16 + oleds.size() * 5 +
                 buttons.size() * 2 +
                 panels.size() * 7 + keyboardMatrices.size() * 14 +
                 cardSlots.size() * 6 +
                 pads.size() + potentiometers.size() * 3 +
                 echoCrystals.size() * 4 + entangledPins.size() +
                 uartBridges.size() * 2 + etherSenses.size());
    for (const auto& [id, board] : boards) {
        for (unsigned pin = 0; pin < gpioCount(board.chip); ++pin) {
            pins.push_back({id, gpioPin(pin)});
        }
        for (Pin pin : {Pin::Uart0Tx, Pin::Uart0Rx, Pin::Spi0Sck,
                        Pin::Spi0Mosi, Pin::Spi0Cs, Pin::I2c0Scl,
                        Pin::I2c0Sda, Pin::Gnd, Pin::Vcc}) {
            pins.push_back({id, pin});
        }
        if (board.chip != Chip::M0) {
            pins.push_back({id, Pin::Uart1Tx});
            pins.push_back({id, Pin::Uart1Rx});
            for (Pin pin : {Pin::Spi1Sck, Pin::Spi1Mosi, Pin::Spi1Cs}) {
                pins.push_back({id, pin});
            }
        }
        if (board.chip == Chip::SOC1) {
            pins.push_back({id, Pin::BlockPresent});
        }
        for (unsigned channel = 0; channel < adcChannelCount(board.chip);
             ++channel) {
            pins.push_back({id, static_cast<Pin>(
                                    static_cast<unsigned>(Pin::Adc0) + channel)});
        }
        for (unsigned channel = 0; channel < dacChannelCount(board.chip);
             ++channel) {
            pins.push_back({id, static_cast<Pin>(
                                    static_cast<unsigned>(Pin::Dac0) + channel)});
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
    for (const auto& [id, diode] : diodes) {
        (void)diode;
        pins.push_back({id, Pin::A});
        pins.push_back({id, Pin::K});
    }
    for (const auto& [id, capacitor] : capacitors) {
        (void)capacitor;
        pins.push_back({id, Pin::Plus});
        pins.push_back({id, Pin::Minus});
    }
    for (const auto& [id, led] : rgbLeds) {
        (void)led;
        for (Pin pin : {Pin::R, Pin::K, Pin::G, Pin::B}) {
            pins.push_back({id, pin});
        }
    }
    for (const auto& [id, toggle] : toggles) {
        (void)toggle;
        pins.push_back({id, Pin::A});
        pins.push_back({id, Pin::B});
    }
    for (const auto& [id, regulator] : regulators) {
        (void)regulator;
        pins.push_back({id, Pin::Gnd});
        pins.push_back({id, Pin::V5});
        pins.push_back({id, Pin::Vcc});
    }
    for (const auto& [id, encoder] : encoders) {
        (void)encoder;
        pins.push_back({id, Pin::A});
        pins.push_back({id, Pin::Common});
        pins.push_back({id, Pin::B});
    }
    for (const auto& [id, gate] : logicGates) {
        pins.push_back({id, Pin::A});
        if (gate.kind != sim::parts::LogicGate::Not) {
            pins.push_back({id, Pin::B});
        }
        pins.push_back({id, Pin::Y});
    }
    for (const auto& [id, shiftRegister] : shiftRegisters) {
        (void)id;
        pins.insert(pins.end(), shiftRegister.pins.begin(),
                    shiftRegister.pins.end());
    }
    for (const auto& [id, pad] : pads) {
        (void)id;
        pins.push_back(pad.terminal);
    }
    for (const auto& [id, chrono] : chronos) {
        (void)chrono;
        pins.push_back({id, Pin::Scl});
        pins.push_back({id, Pin::Sda});
        pins.push_back({id, Pin::Gnd});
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
        pins.push_back({id, Pin::Scl});
        pins.push_back({id, Pin::Sda});
    }
    for (const auto& [id, panel] : panels) {
        (void)panel;
        pins.push_back({id, Pin::Sck});
        pins.push_back({id, Pin::Mosi});
        pins.push_back({id, Pin::Cs});
        pins.push_back({id, Pin::D1});
        pins.push_back({id, Pin::D2});
        pins.push_back({id, Pin::D3});
        pins.push_back({id, Pin::Dc});
    }
    for (const auto& [id, matrix] : keyboardMatrices) {
        (void)id;
        pins.insert(pins.end(), matrix.columns.begin(), matrix.columns.end());
        pins.insert(pins.end(), matrix.rows.begin(), matrix.rows.end());
    }
    for (const auto& [id, slot] : cardSlots) {
        (void)id;
        pins.push_back(slot.present);
        pins.push_back(slot.vcc);
        pins.insert(pins.end(), slot.contacts.begin(), slot.contacts.end());
    }
    for (const auto& [id, sense] : etherSenses) {
        (void)id;
        pins.push_back(sense.output);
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
    board.gpioInput = 0;
    board.gpioEvents.clear();
    board.uartBaudRegister.fill(0);
    board.uartCursor.fill(0);
    for (auto& events : board.uartEvents) {
        events.clear();
    }
    board.uart = {};
    board.waveUnits.reset();
    for (auto& events : board.fastUartTx) {
        events.clear();
    }
    board.spi = {};
    board.i2c = {};
    for (auto& fifo : board.adcFifos) {
        fifo.clear();
    }
    for (auto& fifo : board.dacFifos) {
        fifo.clear();
    }
    board.dacVoltages.fill(0.0F);
    board.rfFrequencyHz = BITLING_RF_DEFAULT_FREQUENCY_HZ;
    board.rfBandwidthHz = BITLING_RF_DEFAULT_BANDWIDTH_HZ;
    board.rfTxLength = 0;
    board.rfTxFifo.clear();
    board.rfPendingTransmits.clear();
    board.rfRxQueue.clear();
    board.rfRxOffset = 0;
    board.rfRssiDbm = -90;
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
    for (const auto& [id, toggle] : toggles) {
        (void)id;
        if (toggle.behavior.contactsClosed()) {
            sets.join(indexOf.at(toggle.a), indexOf.at(toggle.b));
        }
    }
    for (const auto& [id, encoder] : encoders) {
        (void)id;
        if (encoder.contacts.aClosed) {
            sets.join(indexOf.at(encoder.a), indexOf.at(encoder.common));
        }
        if (encoder.contacts.bClosed) {
            sets.join(indexOf.at(encoder.b), indexOf.at(encoder.common));
        }
    }
    for (const auto& [id, matrix] : keyboardMatrices) {
        (void)id;
        for (unsigned row = 0; row < kKeyboardRows; ++row) {
            for (unsigned column = 0; column < kKeyboardColumns; ++column) {
                if (matrix.keys[row * kKeyboardColumns + column]) {
                    sets.join(indexOf.at(matrix.rows[row]),
                              indexOf.at(matrix.columns[column]));
                }
            }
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
    // Within a quantum an output immediately drives its own board's GPIOs
    // on the same ideal net (including a closed keyboard matrix contact).
    for (auto& [id, board] : boards) {
        (void)id;
        std::map<std::size_t, std::uint64_t> masks;
        for (unsigned bit = 0; bit < gpioCount(board.chip); ++bit) {
            masks[board.group(gpioPin(bit))] |= std::uint64_t{1} << bit;
        }
        board.sharedGpioMasks.clear();
        for (const auto& [group, mask] : masks) {
            (void)group;
            if (!std::has_single_bit(mask)) {
                board.sharedGpioMasks.push_back(mask);
            }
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
    for (auto& [id, echo] : echoCrystals) {
        (void)id;
        echo.inputGroup = next.groupOf.at(echo.input);
        echo.outputGroup = next.groupOf.at(echo.output);
        echo.delayGroup = next.groupOf.at(echo.delayCv);
        echo.feedbackGroup = next.groupOf.at(echo.feedbackCv);
    }
    for (auto& [id, sense] : etherSenses) {
        (void)id;
        sense.outputGroup = next.groupOf.at(sense.output);
    }
    for (auto& [id, slot] : cardSlots) {
        (void)id;
        slot.presentGroup = next.groupOf.at(slot.present);
        slot.vccGroup = next.groupOf.at(slot.vcc);
    }
    for (auto& [id, bridge] : uartBridges) {
        (void)id;
        bridge.txGroup = next.groupOf.at(bridge.tx);
        bridge.rxGroup = next.groupOf.at(bridge.rx);
        if (pulls.contains(bridge.rx)) {
            continue;
        }
        Group& group = next.groups[bridge.rxGroup];
        const double conductance = 1.0 / kPullResistance;
        group.pullConductance += conductance;
        group.pullRhs += conductance * kSupplyVoltage;
    }
    for (const auto& [id, matrix] : keyboardMatrices) {
        (void)id;
        for (const PinRef& column : matrix.columns) {
            if (pulls.contains(column)) {
                continue;
            }
            Group& group = next.groups[next.groupOf.at(column)];
            const double conductance = 1.0 / kPullResistance;
            group.pullConductance += conductance;
            group.pullRhs += conductance * kSupplyVoltage;
        }
    }
    for (const auto& [id, board] : boards) {
        if (!board.powered) {
            continue;
        }
        for (Pin rxPin : {Pin::Uart0Rx, Pin::Uart1Rx,
                          Pin::BlockPresent}) {
            if ((rxPin == Pin::Uart1Rx && board.chip == Chip::M0) ||
                (rxPin == Pin::BlockPresent && board.chip != Chip::SOC1)) {
                continue;
            }
            const PinRef rx{id, rxPin};
            if (pulls.contains(rx)) {
                continue;
            }
            Group& group = next.groups[next.groupOf.at(rx)];
            const double conductance = 1.0 / kPullResistance;
            group.pullConductance += conductance;
            group.pullRhs += conductance * kSupplyVoltage;
        }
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
            next.branches.push_back(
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
                next.branches.push_back({a, wiper, conductance});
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
                next.branches.push_back({wiper, b, conductance});
                next.edges[wiper].push_back({b, nullptr});
                next.edges[b].push_back({wiper, nullptr});
            }
        }
    }
    for (auto& [id, capacitor] : capacitors) {
        (void)id;
        const std::size_t plus = next.groupOf.at(capacitor.positive);
        const std::size_t minus = next.groupOf.at(capacitor.negative);
        if (plus == minus) {
            continue;
        }
        const auto companion = capacitor.behavior.companion(
            1.0 / static_cast<double>(kSampleRateHz));
        const std::size_t branch = next.branches.size();
        next.branches.push_back(
            {plus, minus, companion.conductanceSiemens,
             static_cast<double>(companion.memoryVoltage)});
        next.capacitors.push_back({&capacitor, branch});
        next.edges[plus].push_back({minus, nullptr});
        next.edges[minus].push_back({plus, nullptr});
    }
    for (auto& [id, led] : leds) {
        (void)id;
        const std::size_t a = next.groupOf.at(led.anode);
        const std::size_t b = next.groupOf.at(led.cathode);
        if (a != b && !led.faulted) {
            next.diodes.push_back(
                {&led, nullptr, a, b, led.forwardVoltage, false, 0.0F});
        }
    }
    for (auto& [id, diode] : diodes) {
        (void)id;
        const std::size_t a = next.groupOf.at(diode.anode);
        const std::size_t cathode = next.groupOf.at(diode.cathode);
        if (a != cathode) {
            next.diodes.push_back({nullptr, &diode, a, cathode,
                                   diode.forwardVoltage, false, 0.0F});
        }
    }
    for (auto& [id, rgb] : rgbLeds) {
        (void)id;
        constexpr std::array<Pin, 3> pins{Pin::R, Pin::G, Pin::B};
        for (std::size_t channel = 0; channel < rgb.channels.size(); ++channel) {
            Led& led = rgb.channels[channel];
            led.anode = {rgb.id, pins[channel]};
            led.cathode = {rgb.id, Pin::K};
            const std::size_t a = next.groupOf.at(led.anode);
            const std::size_t cathode = next.groupOf.at(led.cathode);
            if (a != cathode && !led.faulted) {
                next.diodes.push_back({&led, nullptr, a, cathode,
                                       led.forwardVoltage, false, 0.0F});
            }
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
    voltageBlocks.resize(next.groups.size());
    topology = std::move(next);
    topologyDirty = false;
}

void Desk::Impl::ensureTopology() {
    if (topologyDirty) {
        buildTopology();
    }
}

bool Desk::Impl::healthy(const PinRef& pin) const {
    const auto group = topology.groupOf.find(pin);
    const auto snapshot = currentPins.find(pin);
    if (group == topology.groupOf.end() || snapshot == currentPins.end() ||
        snapshot->second.fault ||
        topology.groups[group->second].result.fault) {
        return false;
    }
    return true;
}

bool Desk::Impl::connected(const PinRef& a, const PinRef& b) const {
    const auto aGroup = topology.groupOf.find(a);
    const auto bGroup = topology.groupOf.find(b);
    if (aGroup == topology.groupOf.end() || bGroup == topology.groupOf.end() ||
        !healthy(a) || !healthy(b)) {
        return false;
    }
    if (aGroup->second == bGroup->second) {
        return true;
    }

    std::vector<bool> visited(topology.groups.size(), false);
    std::vector<std::size_t> pending{aGroup->second};
    visited[aGroup->second] = true;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const std::size_t group = pending[i];
        for (const DelayedLink& link : topology.links) {
            std::size_t next = topology.groups.size();
            if (link.a == group) {
                next = link.b;
            } else if (link.b == group) {
                next = link.a;
            }
            if (next == topology.groups.size() || visited[next]) {
                continue;
            }
            const bool groupHealthy =
                !topology.groups[next].result.fault &&
                std::none_of(topology.members[next].begin(),
                             topology.members[next].end(),
                             [this](const PinRef& pin) {
                                 const auto found = currentPins.find(pin);
                                 return found != currentPins.end() &&
                                        found->second.fault.has_value();
                             });
            if (!groupHealthy) {
                continue;
            }
            if (next == bGroup->second) {
                return true;
            }
            visited[next] = true;
            pending.push_back(next);
        }
    }
    return false;
}

void Topology::propagateSources(bool strongOnly) {
    // A pull anchors a DC island, but must not become a strong cable driver.
    pending.clear();
    for (std::size_t id : analog) {
        Group& group = groups[id];
        group.reached = group.fixed || group.analogConductance > 0.0 ||
                        (!strongOnly && group.pullConductance > 0.0);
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
            row(i)[i] = group.pullConductance + group.analogConductance;
            rhs[i] = group.pullRhs + group.analogRhs;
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
    for (const Branch& branch : branches) {
        stamp(branch.a, branch.b, branch.conductance, branch.offset);
        stamp(branch.b, branch.a, branch.conductance, -branch.offset);
    }
    for (const DiodeBranch& diode : diodes) {
        if (diode.active) {
            const double conductance = 1.0 / kLedInternalResistance;
            stamp(diode.anode, diode.cathode, conductance, diode.forwardVoltage);
            stamp(diode.cathode, diode.anode, conductance, -diode.forwardVoltage);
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
    for (const CapacitorBranch& capacitor : capacitors) {
        branches[capacitor.branchIndex].offset =
            capacitor.component->behavior.voltage();
    }
    bool conflict = false;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        Group& group = groups[i];
        const Drivers& drive = drivers[i];
        group.fixed = drive.count != 0;
        group.reached = group.fixed;
        group.analogConductance = drive.analogConductance;
        group.analogRhs = drive.analogRhs;
        group.result.fault.reset();
        if (group.fixed) {
            if (drive.conflict()) {
                group.result.fault = NetFault::ShortCircuit;
                conflict = true;
            }
            group.fixedVoltage = drive.voltage();
            group.result.voltage = static_cast<float>(group.fixedVoltage);
            group.result.floating = false;
        } else if (edges[i].empty()) {
            const double conductance =
                group.pullConductance + group.analogConductance;
            group.result.floating = conductance == 0.0;
            const double voltage =
                group.result.floating
                    ? group.noise(phase)
                    : (group.pullRhs + group.analogRhs) / conductance;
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
            const bool conduct =
                drop(diode) > diode.forwardVoltage + 1.0e-5F;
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
            ? std::max(0.0F, (drop(diode) - diode.forwardVoltage) /
                                  kLedInternalResistance)
            : 0.0F;
    }
    return conflict;
}

std::uint64_t Desk::Impl::readInputs(const Board& board) const {
    std::uint64_t result = 0;
    for (unsigned bit = 0; bit < gpioCount(board.chip); ++bit) {
        if (board.snapshot(gpioPin(bit)).voltage >= kLogicThreshold) {
            result |= (std::uint64_t{1} << bit);
        }
    }
    return result;
}

std::uint64_t Desk::Impl::readInputsAt(const Board& board,
                                       std::size_t sample) const {
    GpioEvent state = board.sampleGpio;
    for (const GpioEvent& event : board.gpioEvents) {
        if (event.sample > sample) {
            break;
        }
        state = event;
    }
    std::uint64_t result = (board.gpioInput & ~state.direction) |
                           (state.output & state.direction);
    for (const std::uint64_t mask : board.sharedGpioMasks) {
        const std::uint64_t driven = state.direction & mask;
        if (driven != 0) {
            // Only unanimously high drivers read high; conflicts clamp low.
            result = (state.output & driven) == driven ? result | mask
                                                       : result & ~mask;
        }
    }
    return result;
}

std::uint64_t Desk::Impl::nowSamples(const Board& board) const {
    return elapsedSamples + eventSample(board);
}

std::uint32_t Desk::Impl::pendingInterrupts(const Board& board) const {
    return board.socDevices
               ? board.socDevices->pendingInterruptsAt(nowSamples(board))
               : 0U;
}

bool Desk::Impl::read(Board& board, std::uint32_t addr,
                      std::uint32_t& value) {
    if ((addr & 0x3U) != 0U) {
        return false;
    }
    if (addr == BITLING_SYS_ELAPSED_TICKS) {
        value = static_cast<std::uint32_t>(nowSamples(board));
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
        value = static_cast<std::uint32_t>(board.gpioDirection) & 0xffffU;
        return true;
    }
    if (addr == BITLING_GPIO_OUTPUT) {
        value = static_cast<std::uint32_t>(board.gpioOutput) & 0xffffU;
        return true;
    }
    if (addr == BITLING_GPIO_INPUT) {
        const std::uint64_t inputs =
            board.runBudget == 0
                ? board.gpioInput
                : readInputsAt(board, eventSample(board));
        value = static_cast<std::uint32_t>(inputs) & 0xffffU;
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION_HIGH ||
        addr == BITLING_GPIO_OUTPUT_HIGH || addr == BITLING_GPIO_INPUT_HIGH) {
        if (board.chip == Chip::M0) {
            return false;
        }
        if (addr == BITLING_GPIO_DIRECTION_HIGH) {
            value = static_cast<std::uint32_t>(board.gpioDirection >> 16) &
                    0xffffU;
        } else if (addr == BITLING_GPIO_OUTPUT_HIGH) {
            value = static_cast<std::uint32_t>(board.gpioOutput >> 16) &
                    0xffffU;
        } else {
            const std::uint64_t inputs =
                board.runBudget == 0
                    ? board.gpioInput
                    : readInputsAt(board, eventSample(board));
            value = static_cast<std::uint32_t>(inputs >> 16) &
                    0xffffU;
        }
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION_HIGH2 ||
        addr == BITLING_GPIO_OUTPUT_HIGH2 || addr == BITLING_GPIO_INPUT_HIGH2) {
        if (board.chip != Chip::SOC1) {
            return false;
        }
        if (addr == BITLING_GPIO_DIRECTION_HIGH2) {
            value = static_cast<std::uint32_t>(board.gpioDirection >> 32) &
                    0xffffU;
        } else if (addr == BITLING_GPIO_OUTPUT_HIGH2) {
            value = static_cast<std::uint32_t>(board.gpioOutput >> 32) &
                    0xffffU;
        } else {
            const std::uint64_t inputs =
                board.runBudget == 0
                    ? board.gpioInput
                    : readInputsAt(board, eventSample(board));
            value = static_cast<std::uint32_t>(inputs >> 32) &
                    0xffffU;
        }
        return true;
    }

    unsigned uartChannel = 0;
    unsigned uartOffset = 0;
    if (decodeUartAddress(addr, uartChannel, uartOffset)) {
        if (uartChannel == 1 && board.chip == Chip::M0) {
            return false;
        }
        UartRuntime& uart = board.uart[uartChannel];
        if (uartOffset == 0) {
            value = board.uartBaudRegister[uartChannel];
            return true;
        }
        if (uartOffset == 8) {
            std::size_t pending = uart.txQueue.size() +
                                  (uart.transmitting ? 1U : 0U) +
                                  board.fastUartTx[uartChannel].size();
            for (const UartEvent& event : board.uartEvents[uartChannel]) {
                pending += event.kind == UartEvent::Kind::Tx ? 1U : 0U;
            }
            value = pending < kUartFifoCapacity
                        ? BITLING_UART_STATUS_TX_READY
                        : 0U;
            if (!uart.rxQueue.empty()) {
                value |= BITLING_UART_STATUS_RX_AVAILABLE;
            }
            return true;
        }
        if (uartOffset == 12) {
            if (uart.rxQueue.empty()) {
                value = 0;
            } else {
                value = uart.rxQueue.front();
                uart.rxQueue.pop_front();
            }
            return true;
        }
        return false;
    }

    unsigned spiChannel = 0;
    unsigned spiOffset = 0;
    if (decodeSpiAddress(addr, spiChannel, spiOffset)) {
        if (spiChannel == 1 && board.chip == Chip::M0) {
            return false;
        }
        if (spiOffset == 0) {
            value = board.spi[spiChannel].selected ? BITLING_SPI_CS_ACTIVE
                                                   : BITLING_SPI_CS_INACTIVE;
            return true;
        }
        if (spiOffset == 8) {
            value = BITLING_SPI_STATUS_READY;
            return true;
        }
        return false;
    }

    if (addr >= BITLING_I2C0_BASE &&
        addr < BITLING_I2C0_BASE + UINT32_C(0x10)) {
        const unsigned offset = addr - BITLING_I2C0_BASE;
        if (offset == 0) {
            value = board.i2c.control;
            return true;
        }
        if (offset == 4) {
            value = board.i2c.address;
            return true;
        }
        if (offset == 8) {
            if (board.i2c.rxQueue.empty()) {
                value = 0;
            } else {
                value = board.i2c.rxQueue.front();
                board.i2c.rxQueue.pop_front();
            }
            return true;
        }
        if (offset == 12) {
            value = BITLING_I2C_STATUS_READY;
            if (!board.i2c.rxQueue.empty()) {
                value |= BITLING_I2C_STATUS_RX_AVAILABLE;
            }
            if (board.i2c.ack) {
                value |= BITLING_I2C_STATUS_ACK;
            }
            if (board.i2c.selected) {
                value |= BITLING_I2C_STATUS_BUSY;
            }
            return true;
        }
        return false;
    }

    if (addr >= BITLING_RF_TRX1_BASE &&
        addr <= BITLING_RF_TRX1_BASE + 0x20U) {
        if (board.chip == Chip::M0 || board.rfTrx1Id.empty()) {
            return false;
        }
        switch (addr - BITLING_RF_TRX1_BASE) {
        case 0x00:
            value = board.rfFrequencyHz;
            return true;
        case 0x04:
            value = board.rfBandwidthHz;
            return true;
        case 0x08:
            value = board.rfPendingTransmits.size() < 16U &&
                            (board.rfTxLength == 0 ||
                             board.rfTxFifo.size() < board.rfTxLength)
                        ? BITLING_RF_STATUS_TX_READY
                        : 0U;
            if (!board.rfRxQueue.empty()) {
                value |= BITLING_RF_STATUS_RX_AVAILABLE;
                if (board.rfRxQueue.front().crc_ok) {
                    value |= BITLING_RF_STATUS_RX_VALID;
                }
            }
            return true;
        case 0x0c:
            value = board.rfTxLength;
            return true;
        case 0x18:
            value = board.rfRxQueue.empty()
                        ? 0U
                        : static_cast<std::uint32_t>(
                              board.rfRxQueue.front().payload.size());
            return true;
        case 0x1c:
            if (board.rfRxQueue.empty() ||
                board.rfRxOffset >= board.rfRxQueue.front().payload.size()) {
                value = 0;
                return true;
            }
            value = board.rfRxQueue.front().payload[board.rfRxOffset++];
            if (board.rfRxOffset ==
                board.rfRxQueue.front().payload.size()) {
                board.rfRxQueue.pop_front();
                board.rfRxOffset = 0;
                if (board.socDevices) {
                    board.socDevices->setExternalInterrupt(
                        !board.rfRxQueue.empty());
                }
            }
            return true;
        case 0x20:
            value = static_cast<std::uint32_t>(board.rfRssiDbm);
            return true;
        default:
            return false;
        }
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

    if (board.socDevices &&
        board.socDevices->readAt(addr, value, nowSamples(board))) {
        return true;
    }
    return board.waveUnits.read(addr, value);
}

bool Desk::Impl::write(Board& board, std::uint32_t addr,
                       std::uint32_t value) {
    if ((addr & 0x3U) != 0U) {
        return false;
    }
    if (addr == BITLING_SYS_PERSISTENT_WORD) {
        board.flashDataWord = value;
        return true;
    }

    constexpr std::uint64_t bankMask = 0xffffULL;
    if (addr == BITLING_GPIO_DIRECTION ||
        addr == BITLING_GPIO_OUTPUT) {
        auto& target = addr == BITLING_GPIO_DIRECTION ? board.gpioDirection
                                                      : board.gpioOutput;
        target = (target & ~bankMask) | (value & 0xffffU);
        board.gpioEvents.push_back(
            {eventSample(board), board.gpioDirection, board.gpioOutput});
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION_HIGH ||
        addr == BITLING_GPIO_OUTPUT_HIGH) {
        if (board.chip == Chip::M0) {
            return false;
        }
        const unsigned shift = 16;
        const std::uint64_t mask = bankMask << shift;
        auto& target = addr == BITLING_GPIO_DIRECTION_HIGH
                           ? board.gpioDirection
                           : board.gpioOutput;
        target = (target & ~mask) |
                 (static_cast<std::uint64_t>(value & 0xffffU) << shift);
        board.gpioEvents.push_back(
            {eventSample(board), board.gpioDirection, board.gpioOutput});
        return true;
    }
    if (addr == BITLING_GPIO_DIRECTION_HIGH2 ||
        addr == BITLING_GPIO_OUTPUT_HIGH2) {
        if (board.chip != Chip::SOC1) {
            return false;
        }
        constexpr unsigned shift = 32;
        constexpr std::uint64_t mask = bankMask << shift;
        auto& target = addr == BITLING_GPIO_DIRECTION_HIGH2
                           ? board.gpioDirection
                           : board.gpioOutput;
        target = (target & ~mask) |
                 (static_cast<std::uint64_t>(value & 0xffffU) << shift);
        board.gpioEvents.push_back(
            {eventSample(board), board.gpioDirection, board.gpioOutput});
        return true;
    }

    unsigned uartChannel = 0;
    unsigned uartOffset = 0;
    if (decodeUartAddress(addr, uartChannel, uartOffset)) {
        if (uartChannel == 1 && board.chip == Chip::M0) {
            return false;
        }
        if (uartOffset == 0) {
            board.uartBaudRegister[uartChannel] = value;
            board.uartEvents[uartChannel].push_back(
                {eventSample(board), UartEvent::Kind::Baud, value});
            return true;
        }
        if (uartOffset == 4) {
            UartRuntime& uart = board.uart[uartChannel];
            std::size_t pending = uart.txQueue.size() +
                                  (uart.transmitting ? 1U : 0U);
            for (const UartEvent& event : board.uartEvents[uartChannel]) {
                pending += event.kind == UartEvent::Kind::Tx ? 1U : 0U;
            }
            if (pending >= kUartFifoCapacity) {
                return false;
            }
            board.uartEvents[uartChannel].push_back(
                {eventSample(board), UartEvent::Kind::Tx, value & 0xffU});
            return true;
        }
        return false;
    }

    unsigned spiChannel = 0;
    unsigned spiOffset = 0;
    if (decodeSpiAddress(addr, spiChannel, spiOffset)) {
        if (spiChannel == 1 && board.chip == Chip::M0) {
            return false;
        }
        SpiRuntime& spi = board.spi[spiChannel];
        if (spiOffset == 0) {
            const bool select = value == BITLING_SPI_CS_ACTIVE;
            if (select && !spi.selected) {
                spi.burst.clear();
                spi.transactionFaulted = false;
            } else if (!select && spi.selected) {
                if (!spi.burst.empty()) {
                    spi.commits.push_back(
                        {std::move(spi.burst), spi.transactionFaulted});
                    spi.burst.clear();
                }
                spi.transactionFaulted = false;
            }
            spi.selected = select;
            return true;
        }
        if (spiOffset == 4) {
            if (spi.selected) {
                const auto byte =
                    static_cast<std::uint8_t>(value & 0xffU);
                spi.burst.push_back(byte);
                spi.activity.push_back(byte);
            }
            return true;
        }
        return false;
    }

    if (addr >= BITLING_I2C0_BASE &&
        addr < BITLING_I2C0_BASE + UINT32_C(0x10)) {
        I2cRuntime& i2c = board.i2c;
        const unsigned offset = addr - BITLING_I2C0_BASE;
        if (offset == 0) {
            i2c.control = value;
            const std::size_t sample = eventSample(board);
            if ((value & BITLING_I2C_CONTROL_START) != 0) {
                const bool repeated = i2c.selected;
                i2c.selected = true;
                i2c.ack = false;
                i2c.reading =
                    (value & BITLING_I2C_CONTROL_READ) != 0;
                const std::uint32_t startValue =
                    (i2c.address & UINT32_C(0x7f)) |
                    (i2c.reading ? UINT32_C(0x100) : 0) |
                    (repeated ? UINT32_C(0x200) : 0);
                i2c.activity.push_back(
                    {I2cEvent::Kind::Start, sample, startValue});
                return true;
            }
            if ((value & BITLING_I2C_CONTROL_STOP) != 0) {
                if (i2c.selected) {
                    i2c.activity.push_back(
                        {I2cEvent::Kind::Stop, sample, 0});
                    i2c.selected = false;
                    i2c.reading = false;
                }
                return true;
            }
            if ((value & BITLING_I2C_CONTROL_WRITE) != 0) {
                if (i2c.selected) {
                    const std::uint32_t byte = i2c.data & UINT32_C(0xff);
                    i2c.activity.push_back(
                        {I2cEvent::Kind::Write, sample, byte});
                }
                return true;
            }
            if ((value & BITLING_I2C_CONTROL_READ) != 0) {
                if (i2c.selected) {
                    const std::uint32_t acknowledge =
                        (value & BITLING_I2C_CONTROL_ACK) != 0 ? 1U : 0U;
                    i2c.activity.push_back(
                        {I2cEvent::Kind::Read, sample, acknowledge});
                }
                return true;
            }
            return false;
        }
        if (offset == 4) {
            i2c.address = value & UINT32_C(0x7f);
            return true;
        }
        if (offset == 8) {
            i2c.data = value & UINT32_C(0xff);
            return true;
        }
        return false;
    }

    if (addr >= BITLING_RF_TRX1_BASE &&
        addr <= BITLING_RF_TRX1_BASE + 0x20U) {
        if (board.chip == Chip::M0 || board.rfTrx1Id.empty()) {
            return false;
        }
        switch (addr - BITLING_RF_TRX1_BASE) {
        case 0x00:
            if (value < BITLING_RF_MIN_FREQUENCY_HZ ||
                value > BITLING_RF_MAX_FREQUENCY_HZ) {
                return false;
            }
            board.rfFrequencyHz = value;
            return true;
        case 0x04:
            if (value == 0) {
                return false;
            }
            board.rfBandwidthHz = value;
            return true;
        case 0x0c:
            if (value > kMaximumRfPayloadBytes ||
                !board.rfTxFifo.empty() ||
                board.rfPendingTransmits.size() >= 16U) {
                return false;
            }
            board.rfTxLength = value;
            return true;
        case 0x10:
            if (board.rfTxFifo.size() >= board.rfTxLength ||
                board.rfTxFifo.size() >= kMaximumRfPayloadBytes) {
                return false;
            }
            board.rfTxFifo.push_back(static_cast<std::uint8_t>(value));
            return true;
        case 0x14:
            if (value != BITLING_RF_TX_COMMIT_START ||
                board.rfTxFifo.size() != board.rfTxLength ||
                board.rfPendingTransmits.size() >= 16U) {
                return false;
            }
            board.rfPendingTransmits.push_back(std::move(board.rfTxFifo));
            board.rfTxFifo.clear();
            board.rfTxLength = 0;
            return true;
        default:
            return false;
        }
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
        fifo.push_back({static_cast<std::uint16_t>(std::min(value, 4095U)),
                        nowSamples(board)});
        return true;
    }

    if (board.waveUnits.writeAt(addr, value, nowSamples(board))) {
        return true;
    }
    if (board.socDevices) {
        if (addr == soc1::kMtimeLow || addr == soc1::kMtimeHigh) {
            return false;
        }
        return board.socDevices->write(addr, value);
    }
    return false;
}

void Desk::Impl::runUartSample(Board& board, unsigned channel,
                               std::size_t sample, float& txVoltage) {
    auto& uart = board.uart.at(channel);
    auto& events = board.uartEvents.at(channel);
    auto& eventCursor = board.uartCursor.at(channel);
    while (eventCursor < events.size() &&
           events[eventCursor].sample <= sample) {
        const UartEvent& event = events[eventCursor++];
        if (event.kind == UartEvent::Kind::Baud) {
            const std::uint32_t previous = uart.baud;
            uart.baud = event.value;
            if (previous == 0 && uart.baud != 0) {
                uart.startupSamples = 10;
            }
            if (uart.baud == 0) {
                uart.transmitting = false;
                uart.txQueue.clear();
                uart.startupSamples = 0;
            }
        } else if (uart.txQueue.size() < kUartFifoCapacity) {
            const auto byte = static_cast<std::uint8_t>(event.value);
            uart.txQueue.push_back(byte);
            if (uart.baud >= BITLING_UART_SIDEBAND_MIN_BAUD &&
                board.fastUartTx[channel].size() < kUartFifoCapacity) {
                board.fastUartTx[channel].push_back({byte, uart.baud});
            }
        }
    }
    advanceUartTx(uart, uart.baud, txVoltage);
}

void Desk::Impl::sampleUartRx(Board& board, unsigned channel,
                              float rxVoltage) {
    auto& uart = board.uart.at(channel);
    if (uart.baud >= BITLING_UART_SIDEBAND_MIN_BAUD) {
        uart.rxState = UartRuntime::RxState::Idle;
        uart.rxCountdown = 0;
        return;
    }
    sampleUartReceiver(uart, uart.baud, board.powered, rxVoltage);
}

bool Desk::Impl::spiWired(const Board& board, unsigned channel,
                          const PinRef& deviceSck, const PinRef& deviceMosi,
                          const PinRef& deviceCs) const {
    if (channel >= 2 || (channel == 1 && board.chip == Chip::M0)) {
        return false;
    }
    const Pin sck = channel == 0 ? Pin::Spi0Sck : Pin::Spi1Sck;
    const Pin mosi = channel == 0 ? Pin::Spi0Mosi : Pin::Spi1Mosi;
    const Pin cs = channel == 0 ? Pin::Spi0Cs : Pin::Spi1Cs;
    return connected({board.id, sck}, deviceSck) &&
           connected({board.id, mosi}, deviceMosi) &&
           connected({board.id, cs}, deviceCs);
}

bool Desk::Impl::i2cWired(const Board& board, const PinRef& deviceScl,
                          const PinRef& deviceSda) const {
    return connected({board.id, Pin::I2c0Scl}, deviceScl) &&
           connected({board.id, Pin::I2c0Sda}, deviceSda);
}

bool Desk::Impl::parallelWired(const Board& board,
                               const Panel& panel) const {
    if (gpioCount(board.chip) < 7) {
        return false;
    }
    return connected({board.id, Pin::Gpio0}, panel.mosi) &&
           connected({board.id, Pin::Gpio1}, panel.d1) &&
           connected({board.id, Pin::Gpio2}, panel.d2) &&
           connected({board.id, Pin::Gpio3}, panel.d3) &&
           connected({board.id, Pin::Gpio4}, panel.sck) &&
           connected({board.id, Pin::Gpio5}, panel.dc) &&
           connected({board.id, Pin::Gpio6}, panel.cs);
}

void Desk::Impl::prepareI2cWaveforms() {
    for (auto& [id, board] : boards) {
        (void)id;
        board.i2c.clockWave.fill(kSupplyVoltage);
        board.i2c.dataWave.fill(kSupplyVoltage);
        if (board.i2c.activity.empty()) {
            continue;
        }

        std::vector<std::uint8_t> bytes;
        bytes.reserve(board.i2c.activity.size());
        for (const I2cEvent& event : board.i2c.activity) {
            switch (event.kind) {
            case I2cEvent::Kind::Start:
                bytes.push_back(static_cast<std::uint8_t>(
                    ((event.value & UINT32_C(0x7f)) << 1) |
                    ((event.value >> 8) & 1U)));
                break;
            case I2cEvent::Kind::Write:
                bytes.push_back(static_cast<std::uint8_t>(event.value));
                break;
            case I2cEvent::Kind::Read:
            case I2cEvent::Kind::Stop:
                bytes.push_back(UINT8_C(0xff));
                break;
            }
        }
        if (bytes.empty()) {
            continue;
        }
        for (std::size_t sample = 0; sample < kSamplesPerQuantum; ++sample) {
            const std::size_t index =
                sample * bytes.size() / kSamplesPerQuantum;
            const unsigned bit = static_cast<unsigned>(sample % 8);
            const bool dataHigh =
                ((bytes[index] >> (7U - bit)) & 1U) != 0;
            board.i2c.clockWave[sample] =
                (sample & 1U) != 0 ? kSupplyVoltage : 0.0F;
            board.i2c.dataWave[sample] =
                dataHigh ? kSupplyVoltage : 0.0F;
        }
        if (board.i2c.activity.front().kind == I2cEvent::Kind::Start) {
            board.i2c.clockWave[0] = kSupplyVoltage;
            board.i2c.dataWave[0] = 0.0F;
        }
        if (board.i2c.activity.back().kind == I2cEvent::Kind::Stop) {
            board.i2c.clockWave.back() = kSupplyVoltage;
            board.i2c.dataWave.back() = kSupplyVoltage;
        }
    }
}

bool Desk::Impl::cardSlotSupplyConnected(const CardSlot& slot) const {
    for (const auto& [id, board] : boards) {
        (void)id;
        if (board.chip == Chip::SOC1 && board.powered &&
            board.group(Pin::Vcc) == slot.vccGroup) {
            return true;
        }
    }
    return false;
}

void Desk::Impl::updateBlockSlotPresence(bool preflight) {
    for (auto& [id, slot] : cardSlots) {
        (void)id;
        slot.available = false;
    }
    for (auto& [id, board] : boards) {
        if (!board.socDevices) {
            continue;
        }
        bool present = false;
        const PinRef blockPresent{id, Pin::BlockPresent};
        const PinRef boardVcc{id, Pin::Vcc};
        const PinRef boardGnd{id, Pin::Gnd};
        const auto blockGroup = topology.groupOf.find(blockPresent);
        const auto vccGroup = topology.groupOf.find(boardVcc);
        const auto gndGroup = topology.groupOf.find(boardGnd);
        if (board.powered && blockGroup != topology.groupOf.end() &&
            vccGroup != topology.groupOf.end() &&
            gndGroup != topology.groupOf.end()) {
            for (auto& [slotId, slot] : cardSlots) {
                (void)slotId;
                if (!slot.inserted ||
                    !cardSlotSupplyConnected(slot)) {
                    continue;
                }
                const auto presentGroup = topology.groupOf.find(slot.present);
                const auto slotVccGroup = topology.groupOf.find(slot.vcc);
                if (presentGroup == topology.groupOf.end() ||
                    slotVccGroup == topology.groupOf.end() ||
                    presentGroup->second != blockGroup->second ||
                    slotVccGroup->second != vccGroup->second ||
                    blockGroup->second == vccGroup->second ||
                    blockGroup->second == gndGroup->second ||
                    vccGroup->second == gndGroup->second) {
                    continue;
                }
                if (currentPins.at(blockPresent).fault ||
                    currentPins.at(slot.present).fault ||
                    currentPins.at(boardVcc).fault ||
                    currentPins.at(slot.vcc).fault) {
                    continue;
                }
                if (!preflight &&
                    (topology.groups[blockGroup->second].result.voltage >=
                         kLogicThreshold ||
                     topology.groups[vccGroup->second].result.voltage <
                         kLogicThreshold)) {
                    continue;
                }
                present = true;
                slot.available = true;
            }
        }
        board.socDevices->setBlockSlotPresent(present);
    }
}

void Desk::Impl::commitSpiBursts() {
    for (auto& [boardId, board] : boards) {
        (void)boardId;
        for (unsigned channel = 0; channel < board.spi.size(); ++channel) {
            if (channel == 1 && board.chip == Chip::M0) {
                continue;
            }
            SpiRuntime& spi = board.spi[channel];
            for (const SpiCommit& commit : spi.commits) {
                if (commit.faulted || !board.powered) {
                    continue;
                }
                for (auto& [oledId, oled] : oleds) {
                    (void)oledId;
                    if (commit.bytes.size() != kOledFramebufferBytes ||
                        !spiWired(board, channel, oled.sck, oled.mosi,
                                  oled.cs)) {
                        continue;
                    }
                    std::copy(commit.bytes.begin(), commit.bytes.end(),
                              oled.framebuffer.begin());
                    ++oled.frameCount;
                }
                for (auto& [panelId, panel] : panels) {
                    (void)panelId;
                    if (commit.bytes.size() != panel.framebuffer.size() ||
                        !spiWired(board, channel, panel.sck, panel.mosi,
                                  panel.cs)) {
                        continue;
                    }
                    std::copy(commit.bytes.begin(), commit.bytes.end(),
                              panel.framebuffer.begin());
                    ++panel.frameCount;
                }
            }
            spi.commits.clear();
        }
    }
}

void Desk::Impl::commitFastUart() {
    const auto txPin = [](unsigned channel) {
        return channel == 0 ? Pin::Uart0Tx : Pin::Uart1Tx;
    };
    const auto rxPin = [](unsigned channel) {
        return channel == 0 ? Pin::Uart0Rx : Pin::Uart1Rx;
    };
    const auto deliver = [&](const PinRef& tx, const FastUartByte& event) {
        for (auto& [receiverId, receiver] : boards) {
            if (!receiver.powered) {
                continue;
            }
            for (unsigned rxChannel = 0; rxChannel < receiver.uart.size();
                 ++rxChannel) {
                if ((rxChannel == 1 && receiver.chip == Chip::M0) ||
                    receiver.uart[rxChannel].baud != event.baud ||
                    receiver.uart[rxChannel].rxQueue.size() >=
                        kUartFifoCapacity) {
                    continue;
                }
                const PinRef rx{receiverId, rxPin(rxChannel)};
                if (connected(tx, rx)) {
                    receiver.uart[rxChannel].rxQueue.push_back(event.value);
                }
            }
        }
        for (auto& [bridgeId, bridge] : uartBridges) {
            (void)bridgeId;
            if (bridge.baud != event.baud || !connected(tx, bridge.rx)) {
                continue;
            }
            if (bridge.rxCallback) {
                bridge.rxCallback(event.value);
            } else if (bridge.uart.rxQueue.size() < kUartFifoCapacity) {
                bridge.uart.rxQueue.push_back(event.value);
            }
        }
    };

    for (auto& [sourceId, source] : boards) {
        for (unsigned txChannel = 0; txChannel < source.fastUartTx.size();
             ++txChannel) {
            if (source.powered) {
                const PinRef tx{sourceId, txPin(txChannel)};
                for (const FastUartByte& event : source.fastUartTx[txChannel]) {
                    deliver(tx, event);
                }
            }
            source.fastUartTx[txChannel].clear();
        }
    }
    for (auto& [bridgeId, bridge] : uartBridges) {
        for (const FastUartByte& event : bridge.fastTx) {
            deliver(bridge.tx, event);
        }
        bridge.fastTx.clear();
    }
}

void Desk::Impl::commitI2cBursts() {
    constexpr std::uint8_t kOledAddress = BITLING_I2C_OLED_ADDRESS;
    constexpr std::uint8_t kChronoAddress = BITLING_I2C_CHRONO_ADDRESS;
    for (auto& [boardId, board] : boards) {
        (void)boardId;
        if (!board.powered) {
            board.i2c.activity.clear();
            continue;
        }
        I2cRuntime& i2c = board.i2c;
        std::uint8_t address = i2c.wireAddress;
        bool reading = i2c.wireReading;
        bool selected = i2c.wireSelected;
        for (const I2cEvent& event : i2c.activity) {
            switch (event.kind) {
            case I2cEvent::Kind::Start: {
                const bool repeated = (event.value & UINT32_C(0x200)) != 0;
                address = static_cast<std::uint8_t>(event.value & 0x7fU);
                reading = (event.value & UINT32_C(0x100)) != 0;
                selected = true;
                if (!repeated) {
                    i2c.chronoRegisterSet = false;
                    i2c.chronoByteOffset = 0;
                    i2c.oledBytes.clear();
                }
                bool found = false;
                if (address == kOledAddress && !reading) {
                    for (const auto& [oledId, oled] : oleds) {
                        (void)oledId;
                        found = found ||
                                i2cWired(board, oled.scl, oled.sda);
                    }
                } else if (address == kChronoAddress) {
                    for (const auto& [chronoId, chrono] : chronos) {
                        (void)chronoId;
                        found =
                            found ||
                            i2cWired(board, {chrono.id, Pin::Scl},
                                     {chrono.id, Pin::Sda});
                    }
                }
                i2c.ack = found;
                break;
            }
            case I2cEvent::Kind::Write:
                if (!selected || reading) {
                    break;
                }
                if (address == kOledAddress) {
                    const bool wired = std::any_of(
                        oleds.begin(), oleds.end(),
                        [this, &board](const auto& entry) {
                            return i2cWired(board, entry.second.scl,
                                            entry.second.sda);
                        });
                    if (wired &&
                        i2c.oledBytes.size() < kMaximumPanelBytes + 1U) {
                        i2c.oledBytes.push_back(
                            static_cast<std::uint8_t>(event.value));
                        i2c.ack = true;
                    }
                } else if (address == kChronoAddress &&
                           !i2c.chronoRegisterSet) {
                    const auto chrono = std::find_if(
                        chronos.begin(), chronos.end(),
                        [this, &board](const auto& entry) {
                            return i2cWired(board, {entry.second.id, Pin::Scl},
                                            {entry.second.id, Pin::Sda});
                        });
                    if (chrono != chronos.end()) {
                        i2c.chronoRegister =
                            static_cast<std::uint8_t>(event.value);
                        i2c.chronoRegisterSet = true;
                        i2c.chronoByteOffset = 0;
                        i2c.ack = true;
                    }
                }
                break;
            case I2cEvent::Kind::Read: {
                if (!selected || !reading || address != kChronoAddress ||
                    i2c.rxQueue.size() >= kUartFifoCapacity) {
                    break;
                }
                const auto chrono = std::find_if(
                    chronos.begin(), chronos.end(),
                    [this, &board](const auto& entry) {
                        return i2cWired(board, {entry.second.id, Pin::Scl},
                                        {entry.second.id, Pin::Sda});
                    });
                if (chrono == chronos.end()) {
                    break;
                }
                const ChronoCell& cell = chrono->second;
                std::uint32_t word = 0;
                switch (i2c.chronoRegister) {
                case BITLING_I2C_CHRONO_REG_ELAPSED_SECONDS_LOW:
                    word = static_cast<std::uint32_t>(cell.elapsedSeconds);
                    break;
                case BITLING_I2C_CHRONO_REG_ELAPSED_SECONDS_HIGH:
                    word = static_cast<std::uint32_t>(
                        cell.elapsedSeconds >> 32);
                    break;
                case BITLING_I2C_CHRONO_REG_UNIX_SECONDS_LOW:
                    word = static_cast<std::uint32_t>(cell.unixEpochSeconds);
                    break;
                case BITLING_I2C_CHRONO_REG_UNIX_SECONDS_HIGH:
                    word = static_cast<std::uint32_t>(
                        cell.unixEpochSeconds >> 32);
                    break;
                default:
                    break;
                }
                i2c.rxQueue.push_back(static_cast<std::uint8_t>(
                    word >> (i2c.chronoByteOffset * 8U)));
                if (++i2c.chronoByteOffset == 4) {
                    i2c.chronoByteOffset = 0;
                    ++i2c.chronoRegister;
                }
                i2c.ack = true;
                break;
            }
            case I2cEvent::Kind::Stop:
                if (selected && address == kOledAddress &&
                    i2c.oledBytes.size() == kOledFramebufferBytes + 1U &&
                    i2c.oledBytes.front() == UINT8_C(0x40)) {
                    for (auto& [oledId, oled] : oleds) {
                        (void)oledId;
                        if (!i2cWired(board, oled.scl, oled.sda)) {
                            continue;
                        }
                        std::copy(i2c.oledBytes.begin() + 1,
                                  i2c.oledBytes.end(),
                                  oled.framebuffer.begin());
                        ++oled.frameCount;
                    }
                }
                selected = false;
                reading = false;
                i2c.oledBytes.clear();
                break;
            }
        }
        i2c.wireAddress = address;
        i2c.wireReading = reading;
        i2c.wireSelected = selected;
        i2c.activity.clear();
    }
}

void Desk::Impl::commitParallelPanels() {
    const auto voltage = [this](const PinRef& pin, std::size_t sample) {
        const auto group = topology.groupOf.find(pin);
        return group == topology.groupOf.end()
                   ? 0.0F
                   : voltageBlocks[group->second][sample];
    };
    for (auto& [panelId, panel] : panels) {
        (void)panelId;
        const Board* driver = nullptr;
        for (const auto& [boardId, board] : boards) {
            (void)boardId;
            if (board.powered && parallelWired(board, panel)) {
                driver = &board;
                break;
            }
        }
        if (!driver) {
            panel.parallelBytes.clear();
            panel.parallelActive = false;
            panel.parallelHighNibblePending = false;
            panel.parallelPreviousCsHigh = true;
            panel.parallelPreviousClock = false;
            panel.parallelFaulted = false;
            continue;
        }

        for (std::size_t sample = 0; sample < kSamplesPerQuantum; ++sample) {
            const bool csHigh = voltage(panel.cs, sample) >= kLogicThreshold;
            const bool clockHigh = voltage(panel.sck, sample) >= kLogicThreshold;
            if (csHigh) {
                if (panel.parallelActive && !panel.parallelFaulted &&
                    !panel.parallelHighNibblePending &&
                    panel.parallelBytes.size() == panel.framebuffer.size()) {
                    std::copy(panel.parallelBytes.begin(),
                              panel.parallelBytes.end(),
                              panel.framebuffer.begin());
                    ++panel.frameCount;
                }
                if (panel.parallelActive) {
                    panel.parallelBytes.clear();
                    panel.parallelActive = false;
                    panel.parallelHighNibblePending = false;
                    panel.parallelFaulted = false;
                }
                panel.parallelPreviousCsHigh = true;
                panel.parallelPreviousClock = clockHigh;
                continue;
            }
            if (!panel.parallelActive) {
                panel.parallelBytes.clear();
                panel.parallelHighNibblePending = false;
                panel.parallelFaulted = false;
                panel.parallelActive = true;
                panel.parallelPreviousCsHigh = false;
                panel.parallelPreviousClock = clockHigh;
                continue;
            }

            if (!panel.parallelPreviousClock && clockHigh) {
                if (voltage(panel.dc, sample) < kLogicThreshold) {
                    panel.parallelFaulted = true;
                } else {
                    const std::uint8_t nibble =
                        static_cast<std::uint8_t>(
                            (voltage(panel.mosi, sample) >= kLogicThreshold
                                 ? 1U
                                 : 0U) |
                            (voltage(panel.d1, sample) >= kLogicThreshold
                                 ? 2U
                                 : 0U) |
                            (voltage(panel.d2, sample) >= kLogicThreshold
                                 ? 4U
                                 : 0U) |
                            (voltage(panel.d3, sample) >= kLogicThreshold
                                 ? 8U
                                 : 0U));
                    if (!panel.parallelHighNibblePending) {
                        panel.parallelHighNibble = nibble;
                        panel.parallelHighNibblePending = true;
                    } else {
                        if (panel.parallelBytes.size() <
                            panel.framebuffer.size()) {
                            panel.parallelBytes.push_back(
                                static_cast<std::uint8_t>(
                                    (panel.parallelHighNibble << 4) | nibble));
                        } else {
                            panel.parallelFaulted = true;
                        }
                        panel.parallelHighNibblePending = false;
                    }
                }
            }
            panel.parallelPreviousCsHigh = false;
            panel.parallelPreviousClock = clockHigh;
        }
    }
}

void Desk::Impl::tripLedFaults() {
    for (const DiodeBranch& diode : topology.diodes) {
        if (!diode.led) {
            continue;
        }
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
    for (unsigned bit = 0; bit < gpioCount(board.chip); ++bit) {
        const std::uint64_t mask = std::uint64_t{1} << bit;
        bool pwmOverride = false;
        if (board.chip == Chip::M0 && bit == BITLING_PWM0_GPIO &&
            board.waveUnits.pwmOutputEnabled(0, elapsedSamples)) {
            drive(gpioPin(bit),
                  board.waveUnits.pwmOutput(0, elapsedSamples)
                      ? kSupplyVoltage
                      : 0.0F);
            pwmOverride = true;
        } else if (board.chip == Chip::M0 && bit == BITLING_PWM1_GPIO &&
                   board.waveUnits.pwmOutputEnabled(1, elapsedSamples)) {
            drive(gpioPin(bit),
                  board.waveUnits.pwmOutput(1, elapsedSamples)
                      ? kSupplyVoltage
                      : 0.0F);
            pwmOverride = true;
        }
        if (!pwmOverride && (board.sampleGpio.direction & mask)) {
            drive(gpioPin(bit), board.sampleGpio.output & mask
                                    ? kSupplyVoltage
                                    : 0.0F);
        }
    }
    float txVoltage = kSupplyVoltage;
    runUartSample(board, 0, sample, txVoltage);
    drive(Pin::Uart0Tx, txVoltage);
    if (board.chip != Chip::M0) {
        runUartSample(board, 1, sample, txVoltage);
        drive(Pin::Uart1Tx, txVoltage);
    }

    for (unsigned channel = 0; channel < board.spi.size(); ++channel) {
        if (channel == 1 && board.chip == Chip::M0) {
            continue;
        }
        const SpiRuntime& spi = board.spi[channel];
        const bool activity = !spi.activity.empty();
        const bool selected =
            spi.selected || (activity && sample + 1 < kSamplesPerQuantum);
        const Pin cs = channel == 0 ? Pin::Spi0Cs : Pin::Spi1Cs;
        const Pin sck = channel == 0 ? Pin::Spi0Sck : Pin::Spi1Sck;
        const Pin mosi = channel == 0 ? Pin::Spi0Mosi : Pin::Spi1Mosi;
        drive(cs, selected ? 0.0F : kSupplyVoltage);
        drive(sck, activity && (sample & 1U) ? kSupplyVoltage : 0.0F);
        bool mosiHigh = false;
        if (activity) {
            const std::size_t index =
                sample * spi.activity.size() / kSamplesPerQuantum;
            mosiHigh =
                ((spi.activity[index] >> (7U - sample % 8)) & 1U) != 0;
        }
        drive(mosi, mosiHigh ? kSupplyVoltage : 0.0F);
    }
    drive(Pin::I2c0Scl, board.i2c.clockWave[sample]);
    drive(Pin::I2c0Sda, board.i2c.dataWave[sample]);
    for (unsigned channel = 0; channel < dacChannelCount(board.chip); ++channel) {
        auto& fifo = board.dacFifos[channel];
        if (!fifo.empty() && fifo.front().availableAt <= elapsedSamples) {
            board.dacVoltages[channel] =
                static_cast<float>(fifo.front().value) *
                (kSupplyVoltage / 4095.0F);
            fifo.pop_front();
        }
        localDrivers[board.group(Pin::Dac0, channel)].addAnalog(
            board.dacVoltages[channel], kAnalogOutputConductance);
    }
}

bool Desk::Impl::resolveNetwork(std::size_t sample) {
    const auto phase = static_cast<std::uint32_t>(elapsedSamples * 13U);
    if (topology.links.empty()) {
        return topology.resolveSample(localDrivers, phase);
    }

    // Capture outputs before injecting the previous quantum's inputs. An
    // endpoint without a direct driver can only source a cable through an
    // analog branch. Only that case needs a separate local DC solution.
    const auto indirect = [&](std::size_t id) {
        return !localDrivers[id].count && !topology.edges[id].empty();
    };
    const bool needsLocal = std::any_of(
        topology.links.begin(), topology.links.end(), [&](const DelayedLink& link) {
            return indirect(link.a) || indirect(link.b);
        });
    bool conflict = false;
    if (needsLocal) {
        conflict = topology.resolveSample(localDrivers, phase);
        topology.propagateSources(true);
    }
    const auto local = [&](std::size_t id) {
        if (!needsLocal) {
            const Drivers& drive = localDrivers[id];
            if (drive.count != 0) {
                return DelayedValue{true, static_cast<float>(drive.voltage())};
            }
            return DelayedValue{
                drive.analogConductance != 0.0,
                static_cast<float>(drive.analogVoltage()),
                drive.analogConductance};
        }
        const Drivers& drive = localDrivers[id];
        if (drive.count != 0) {
            return DelayedValue{true, static_cast<float>(drive.voltage())};
        }
        if (drive.analogConductance != 0.0) {
            return DelayedValue{true, static_cast<float>(drive.analogVoltage()),
                                drive.analogConductance};
        }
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
            if (fromA.conductance > 0.0) {
                topology.networkDrivers[link.b].addAnalog(
                    fromA.voltage, fromA.conductance);
            } else {
                topology.networkDrivers[link.b].add(fromA.voltage);
            }
            incoming = true;
        }
        if (fromB.active) {
            if (fromB.conductance > 0.0) {
                topology.networkDrivers[link.a].addAnalog(
                    fromB.voltage, fromB.conductance);
            } else {
                topology.networkDrivers[link.a].add(fromB.voltage);
            }
            incoming = true;
        }
    }
    if (incoming || !needsLocal) {
        conflict = topology.resolveSample(topology.networkDrivers, phase);
    }
    return conflict;
}

void Desk::Impl::processEchoCrystals() {
    const std::size_t capacity = kEchoMaxDelaySamples + 1U;
    for (auto& [id, echo] : echoCrystals) {
        (void)id;
        const float delayCv = topology.groups[echo.delayGroup].result.voltage;
        const float feedbackCv = topology.groups[echo.feedbackGroup].result.voltage;
        const auto requestedDelay = static_cast<std::uint32_t>(
            std::lround(clampVoltage(delayCv) / kSupplyVoltage *
                        static_cast<float>(kEchoMaxDelaySamples)));
        echo.delaySamples =
            std::clamp(requestedDelay, 1U, kEchoMaxDelaySamples);
        echo.feedback =
            std::clamp(clampVoltage(feedbackCv) / kSupplyVoltage * 0.95F,
                       0.0F, 0.95F);
        const float input = topology.groups[echo.inputGroup].result.voltage;
        echo.delayLine[echo.writeIndex] =
            clampVoltage(input + echo.outputVoltage * echo.feedback);
        echo.writeIndex = (echo.writeIndex + 1U) % capacity;
        const std::size_t readIndex =
            (echo.writeIndex + capacity - echo.delaySamples) % capacity;
        echo.outputVoltage = echo.delayLine[readIndex];
    }
}

void Desk::Impl::driveNewParts() {
    const auto drive = [this](const PinRef& pin, float voltage) {
        localDrivers[topology.groupOf.at(pin)].add(voltage);
    };
    for (const auto& [id, regulator] : regulators) {
        (void)id;
        const auto rails = sim::parts::regulatorRails(regulator.enabled);
        drive(regulator.ground, rails.groundVoltage);
        if (rails.fiveVolt) {
            drive(regulator.fiveVolt, *rails.fiveVolt);
        }
        if (rails.threeVolt3) {
            drive(regulator.threeVolt3, *rails.threeVolt3);
        }
    }
    for (const auto& [id, gate] : logicGates) {
        (void)id;
        drive(gate.y, gate.outputVoltage);
    }
    constexpr std::array<Pin, 8> outputPins{
        Pin::Contact14, Pin::Contact0, Pin::Contact1, Pin::Contact2,
        Pin::Contact3,  Pin::Contact4, Pin::Contact5, Pin::Contact6,
    };
    for (const auto& [id, shiftRegister] : shiftRegisters) {
        (void)id;
        const float ground =
            topology.groups[topology.groupOf.at(shiftRegister.pins[7])].result.voltage;
        const float vcc =
            topology.groups[topology.groupOf.at(shiftRegister.pins[15])].result.voltage;
        if (vcc - ground < 2.0F) {
            continue;
        }
        if (const auto outputs = shiftRegister.behavior.parallelOutputs()) {
            for (std::size_t bit = 0; bit < outputPins.size(); ++bit) {
                const bool high = (*outputs & (1U << bit)) != 0;
                drive({shiftRegister.id, outputPins[bit]},
                      high ? kSupplyVoltage : 0.0F);
            }
        }
        drive(shiftRegister.pins[8],
              shiftRegister.behavior.serialOut() ? kSupplyVoltage : 0.0F);
    }
}

void Desk::Impl::sampleNewParts() {
    const auto voltage = [this](const PinRef& pin) {
        return topology.groups[topology.groupOf.at(pin)].result.voltage;
    };
    for (auto& [id, capacitor] : capacitors) {
        (void)id;
        capacitor.behavior.sample(voltage(capacitor.positive) -
                                  voltage(capacitor.negative));
    }
    for (auto& [id, gate] : logicGates) {
        (void)id;
        gate.outputVoltage = sim::parts::logicGateVoltage(
            gate.kind, voltage(gate.a),
            gate.kind == sim::parts::LogicGate::Not ? 0.0F : voltage(gate.b));
    }
    for (auto& [id, shiftRegister] : shiftRegisters) {
        (void)id;
        const float ground = voltage(shiftRegister.pins[7]);
        const float vcc = voltage(shiftRegister.pins[15]);
        if (vcc - ground < 2.0F) {
            continue;
        }
        shiftRegister.behavior.sample(
            voltage(shiftRegister.pins[13]),
            voltage(shiftRegister.pins[10]),
            voltage(shiftRegister.pins[11]),
            voltage(shiftRegister.pins[9]),
            voltage(shiftRegister.pins[12]));
    }
    for (auto& [id, encoder] : encoders) {
        (void)id;
        const auto next = encoder.behavior.sample();
        if (next != encoder.contacts) {
            encoder.contacts = next;
            topologyDirty = true;
        }
    }
}

void Desk::Impl::commitRfQuantum() {
    for (auto& [id, board] : boards) {
        (void)id;
        if (board.rfTrx1Id.empty()) {
            continue;
        }
        rfEther.tune(board.rfTrx1Id, board.rfFrequencyHz,
                     board.rfBandwidthHz);
        for (auto& payload : board.rfPendingTransmits) {
            RfAirFrame frame = rfEther.transmit(board.rfTrx1Id, payload);
            if (rfTxCallback) {
                rfTxCallback(std::move(frame));
            }
        }
        board.rfPendingTransmits.clear();
    }

    rfEther.step();
    for (auto& [id, board] : boards) {
        (void)id;
        if (board.rfTrx1Id.empty()) {
            continue;
        }
        const RfSignal signal = rfEther.signal(board.rfTrx1Id);
        board.rfRssiDbm = static_cast<std::int32_t>(std::lround(signal.rssi_dbm));
        while (auto reception = rfEther.receive(board.rfTrx1Id)) {
            if (board.rfRxQueue.size() < 16U) {
                board.rfRxQueue.push_back(std::move(*reception));
            }
        }
        if (board.socDevices) {
            board.socDevices->setExternalInterrupt(!board.rfRxQueue.empty());
        }
    }
    for (auto& [id, sense] : etherSenses) {
        (void)id;
        const RfSignal signal = rfEther.signal(sense.receiverId);
        sense.powerMw = signal.power_mw;
        sense.rssiDbm = signal.rssi_dbm;
        sense.outputVoltage =
            clampVoltage(static_cast<float>(signal.power_mw * kSupplyVoltage));
        while (rfEther.receive(sense.receiverId)) {
        }
    }
}

void Desk::Impl::runCpu(Board& board) noexcept {
    board.runError = nullptr;
    try {
        BoardBus bus{*this, board};
        board.cpu.run(board.runBudget, bus);
        if (board.cpu.debugBreakpointHit()) {
            board.halted = true;
        }
    } catch (...) {
        // Propagate on the scheduler thread after all boards have stopped.
        board.runError = std::current_exception();
    }
}

void Desk::Impl::computeBoards() {
    activeBoards.clear();
    for (auto& [id, board] : boards) {
        (void)id;
        board.sampleGpio = {0, board.gpioDirection, board.gpioOutput};
        board.gpioCursor = 0;
        board.uartCursor.fill(0);
        if (!board.powered || board.halted) {
            continue;
        }
        // Latch the previous sample before overlaying local GPIO writes.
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
        activeBoards.push_back(&board);
    }
    if (activeBoards.empty()) {
        return;
    }

    // DSPs normally consume their full budget. Run them concurrently with
    // the shorter M0 and interrupt-driven SOC jobs on the scheduler thread.
    const auto split = std::partition(
        activeBoards.begin(), activeBoards.end(),
        [](const Board* board) { return board->chip == Chip::DSP1; });
    const std::size_t dsps = split - activeBoards.begin();
    static const auto cores = std::max(1U, std::thread::hardware_concurrency());
    const auto count = std::min<std::size_t>(
        {dsps, activeBoards.size() - 1, cores - 1});
    while (workers.size() < count) {
        workers.emplace_back(*this);
    }
    for (std::size_t i = 0; i < count; ++i) {
        workers[i].target = activeBoards[i];
        workers[i].start.release();
    }
    for (std::size_t i = count; i < activeBoards.size(); ++i) {
        runCpu(*activeBoards[i]);
    }
    for (std::size_t i = 0; i < count; ++i) {
        workers[i].done.acquire();
    }
    for (Board* board : activeBoards) {
        if (board->runError) {
            std::rethrow_exception(board->runError);
        }
    }
}

void Desk::Impl::runQuantum() {
    ensureTopology();
    updateBlockSlotPresence(true);
    const auto uartIdleHigh = [this](std::size_t group) {
        const auto& members = topology.members[group];
        return std::any_of(members.begin(), members.end(), [](const PinRef& pin) {
            return pin.pin == Pin::Uart0Tx || pin.pin == Pin::Uart1Tx ||
                   pin.pin == Pin::Tx;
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
        board.waveUnits.beginQuantum(elapsedSamples);
    }
    computeBoards();
    prepareI2cWaveforms();
    commitRfQuantum();
    const bool hasNewPartOutputs =
        !regulators.empty() || !logicGates.empty() || !shiftRegisters.empty();
    const bool hasNewPartInputs =
        !capacitors.empty() || !encoders.empty() || !logicGates.empty() ||
        !shiftRegisters.empty();

    // Gather by net, then write contiguous blocks to the per-pin rings.
    // UART observers and faults still see the exact current sample.
    std::size_t published = 0;
    const auto publish = [&](std::size_t end) {
        if (published == end) {
            return;
        }
        for (const PinBinding& pin : topology.pins) {
            *pin.snapshot = topology.groups[pin.group].result;
            pin.history->append(std::span(voltageBlocks[pin.group])
                                    .subspan(published, end - published));
        }
        published = end;
    };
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
            localDrivers[bridge.txGroup].add(voltage);
        }
        for (const auto& [id, sense] : etherSenses) {
            (void)id;
            localDrivers[sense.outputGroup].addAnalog(
                sense.outputVoltage, kAnalogOutputConductance);
        }
        for (const auto& [id, slot] : cardSlots) {
            (void)id;
            if (slot.inserted && cardSlotSupplyConnected(slot)) {
                localDrivers[slot.presentGroup].add(0.0F);
            }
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
            localDrivers[echo.outputGroup].addAnalog(
                echo.outputVoltage, kAnalogOutputConductance);
        }
        if (hasNewPartOutputs) {
            driveNewParts();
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
            if (diode.led) {
                Led& led = *diode.led;
                led.currentMa = diode.current * 1000.0F;
                led.brightness =
                    std::clamp(led.currentMa / led.maxCurrentMa, 0.0F, 1.0F);
                if (led.currentMa > 0.05F) {
                    ++led.litSamples;
                }
            } else if (diode.diode) {
                diode.diode->currentMa = diode.current * 1000.0F;
            }
        }
        for (std::size_t i = 0; i < topology.groups.size(); ++i) {
            voltageBlocks[i][sample] = topology.groups[i].result.voltage;
        }
        if (conflict || !latchedPinFaults.empty() ||
            sample + 1 == kSamplesPerQuantum) {
            publish(sample + 1);
        }
        for (auto& [id, bridge] : uartBridges) {
            (void)id;
            const float rxVoltage =
                topology.groups[bridge.rxGroup].result.voltage;
            if (bridge.baud < BITLING_UART_SIDEBAND_MIN_BAUD) {
                sampleUartReceiver(bridge.uart, bridge.baud, true, rxVoltage);
            } else {
                bridge.uart.rxState = UartRuntime::RxState::Idle;
                bridge.uart.rxCountdown = 0;
            }
            if (bridge.rxCallback && !bridge.uart.rxQueue.empty()) {
                publish(sample + 1);
                const auto byte = bridge.uart.rxQueue.front();
                bridge.uart.rxQueue.pop_front();
                bridge.rxCallback(byte);
            }
        }
        processEchoCrystals();
        if (conflict) {
            latchElectricalFaults();
        }
        if (conflict || !latchedPinFaults.empty()) {
            for (PinSnapshot* pin : latchedPinFaults) {
                pin->fault = NetFault::ShortCircuit;
            }
            for (auto& [id, board] : boards) {
                (void)id;
                for (unsigned channel = 0; channel < board.spi.size();
                     ++channel) {
                    if (channel == 1 && board.chip == Chip::M0) {
                        continue;
                    }
                    const Pin sck =
                        channel == 0 ? Pin::Spi0Sck : Pin::Spi1Sck;
                    const Pin mosi =
                        channel == 0 ? Pin::Spi0Mosi : Pin::Spi1Mosi;
                    const Pin cs =
                        channel == 0 ? Pin::Spi0Cs : Pin::Spi1Cs;
                    SpiRuntime& spi = board.spi[channel];
                    const bool badData = board.snapshot(sck).fault ||
                                         board.snapshot(mosi).fault;
                    if (board.snapshot(cs).fault ||
                        (badData &&
                         (spi.selected || !spi.activity.empty()))) {
                        spi.transactionFaulted = true;
                        for (SpiCommit& commit : spi.commits) {
                            commit.faulted = true;
                        }
                    }
                }
            }
        }
        for (auto& [id, board] : boards) {
            (void)id;
            const auto voltage = [&](Pin pin, unsigned channel = 0) {
                return topology.groups[board.group(pin, channel)].result.voltage;
            };
            sampleUartRx(board, 0, voltage(Pin::Uart0Rx));
            if (board.chip != Chip::M0) {
                sampleUartRx(board, 1, voltage(Pin::Uart1Rx));
            }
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
        for (auto& [id, board] : boards) {
            (void)id;
            if (board.socDevices) {
                board.socDevices->tickSample();
            }
        }
        if (hasNewPartInputs) {
            sampleNewParts();
            if (topologyDirty) {
                publish(sample + 1);
                ensureTopology();
            }
        }
        ++elapsedSamples;
    }

    commitFastUart();
    commitI2cBursts();
    commitParallelPanels();
    commitSpiBursts();
    updateBlockSlotPresence(false);
    for (auto& [id, board] : boards) {
        (void)id;
        if (board.socDevices) {
            board.socDevices->completeQuantum();
        }
    }
    for (auto& [id, board] : boards) {
        (void)id;
        board.gpioEvents.clear();
        for (auto& events : board.uartEvents) {
            events.clear();
        }
        for (SpiRuntime& spi : board.spi) {
            spi.activity.clear();
        }
        board.i2c.activity.clear();
    }
}

Desk::Desk() : impl_(std::make_unique<Impl>()) {}
Desk::~Desk() = default;
Desk::Desk(Desk&&) noexcept = default;
Desk& Desk::operator=(Desk&&) noexcept = default;

std::string Desk::addBoard(std::string id, Chip chip) {
    return addBoard(std::move(id), chip, 0);
}

std::string Desk::addBoard(std::string id, Chip chip,
                           std::size_t socRamBytes) {
    if (id.empty()) {
        throw std::invalid_argument("board ID must not be empty");
    }
    if (impl_->hasId(id)) {
        throw std::invalid_argument("duplicate device ID: " + id);
    }
    const std::string result = id;
    Desk::Impl* const implementation = impl_.get();
    WaveDmaAccess dmaAccess;
    dmaAccess.readMemory =
        [implementation, boardId = result](
            std::uint32_t address, std::span<std::uint8_t> bytes) {
            const auto found = implementation->boards.find(boardId);
            return found != implementation->boards.end() &&
                   found->second.cpu.readDebugMemory(address, bytes);
        };
    dmaAccess.writeMemory =
        [implementation, boardId = result](
            std::uint32_t address, std::span<const std::uint8_t> bytes) {
            const auto found = implementation->boards.find(boardId);
            return found != implementation->boards.end() &&
                   found->second.cpu.writeDebugMemory(address, bytes);
        };
    dmaAccess.readPeripheral =
        [implementation, boardId = result](
            std::uint32_t address, std::uint32_t& value) {
            const auto found = implementation->boards.find(boardId);
            return found != implementation->boards.end() &&
                   implementation->read(found->second, address, value);
        };
    dmaAccess.writePeripheral =
        [implementation, boardId = result](std::uint32_t address,
                                           std::uint32_t value) {
            const auto found = implementation->boards.find(boardId);
            return found != implementation->boards.end() &&
                   implementation->write(found->second, address, value);
        };
    auto [entry, inserted] =
        impl_->boards.try_emplace(std::move(id), result, chip, socRamBytes,
                                  std::move(dmaAccess));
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

std::vector<std::uint8_t> Desk::blockImage(std::string_view boardId) const {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    if (!board->second.socDevices) {
        return {};
    }
    const auto image = board->second.socDevices->blockImage();
    return {image.begin(), image.end()};
}

bool Desk::restoreBlockImage(std::string_view boardId,
                             std::span<const std::uint8_t> image) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    return board->second.socDevices &&
           board->second.socDevices->restoreBlockImage(image);
}

bool Desk::blockDirty(std::string_view boardId) const {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    return board->second.socDevices &&
           board->second.socDevices->blockDirty();
}

void Desk::clearBlockDirty(std::string_view boardId) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    if (board->second.socDevices) {
        board->second.socDevices->clearBlockDirty();
    }
}

std::string Desk::addRfTrx1(std::string id, RfPosition position) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    RfTrx1 radio;
    radio.id = id;
    radio.position = position;
    impl_->rfEther.addTrx1(std::move(radio));
    impl_->rfModules.emplace(id, RfModule{id, {}});
    return id;
}

void Desk::attachRfTrx1(std::string_view boardId, std::string_view radioId) {
    const auto board = impl_->boards.find(boardId);
    if (board == impl_->boards.end()) {
        throw std::out_of_range("unknown board: " + std::string(boardId));
    }
    const auto module = impl_->rfModules.find(radioId);
    if (module == impl_->rfModules.end()) {
        throw std::out_of_range("unknown RF-TRX1: " + std::string(radioId));
    }
    if (board->second.chip == Chip::M0) {
        throw std::invalid_argument("RF-TRX1 requires a DSP1 or SOC1 board");
    }
    if (!board->second.rfTrx1Id.empty() ||
        (!module->second.board.empty() && module->second.board != boardId)) {
        throw std::invalid_argument("RF-TRX1 is already attached");
    }
    board->second.rfTrx1Id = radioId;
    module->second.board = boardId;
    const RfTrx1 config = impl_->rfEther.trx1(radioId);
    board->second.rfFrequencyHz = config.frequency_hz;
    board->second.rfBandwidthHz = config.bandwidth_hz;
}

void Desk::setRfPosition(std::string_view radioId, RfPosition position) {
    const auto radio = impl_->rfModules.find(radioId);
    if (radio != impl_->rfModules.end()) {
        impl_->rfEther.setPosition(radioId, position);
        return;
    }
    setEtherSensePosition(radioId, position);
}

std::string Desk::addEtherSense(std::string id, RfPosition position) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    EtherSense sense;
    sense.id = id;
    sense.receiverId = std::string("@ether-sense:") + id;
    sense.output = {id, Pin::A};
    sense.position = position;
    RfTrx1 receiver;
    receiver.id = sense.receiverId;
    receiver.position = position;
    receiver.frequency_hz = BITLING_RF_DEFAULT_FREQUENCY_HZ;
    receiver.bandwidth_hz = BITLING_RF_DEFAULT_BANDWIDTH_HZ;
    impl_->rfEther.addTrx1(std::move(receiver));
    impl_->etherSenses.emplace(id, std::move(sense));
    impl_->ensureHistory({id, Pin::A});
    impl_->topologyDirty = true;
    return id;
}

void Desk::setEtherSensePosition(std::string_view id, RfPosition position) {
    const auto sense = impl_->etherSenses.find(id);
    if (sense == impl_->etherSenses.end()) {
        throw std::out_of_range("unknown ether_sense: " + std::string(id));
    }
    impl_->rfEther.setPosition(sense->second.receiverId, position);
    sense->second.position = position;
}

RfEther& Desk::rfEther() noexcept { return impl_->rfEther; }

void Desk::setRfTxCallback(std::function<void(RfAirFrame)> callback) {
    impl_->rfTxCallback = std::move(callback);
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
    if (pending >= kUartFifoCapacity ||
        bridge->second.fastTx.size() >= kUartFifoCapacity) {
        return false;
    }
    uart.txQueue.push_back(byte);
    if (bridge->second.baud >= BITLING_UART_SIDEBAND_MIN_BAUD) {
        bridge->second.fastTx.push_back({byte, bridge->second.baud});
    }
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
    impl_->ensureHistory({result, Pin::Scl});
    impl_->ensureHistory({result, Pin::Sda});
    impl_->ensureHistory({result, Pin::Gnd});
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
    Desk::Impl::BoardBus bus{*impl_, board};
    board.cpu.debugStep(bus);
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

std::string Desk::addCapacitor(std::string id, double capacitanceFarads) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    CapacitorPart capacitor{id, {id, Pin::Plus}, {id, Pin::Minus},
                            sim::parts::Capacitor(capacitanceFarads)};
    impl_->capacitors.emplace(id, std::move(capacitor));
    impl_->ensureHistory({id, Pin::Plus});
    impl_->ensureHistory({id, Pin::Minus});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addDiode(std::string id, float forwardVoltage) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    if (!std::isfinite(forwardVoltage) || forwardVoltage <= 0.0F ||
        forwardVoltage >= kMaximumNetVoltage) {
        throw std::invalid_argument("invalid diode forward voltage");
    }
    impl_->diodes.emplace(
        id, DiodePart{id, {id, Pin::A}, {id, Pin::K}, forwardVoltage});
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::K});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addRgbLed(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    RgbLedPart rgb;
    rgb.id = id;
    rgb.channels = {{
        Led{id + ":R", {id, Pin::R}, {id, Pin::K}, 2.0F, 20.0F},
        Led{id + ":G", {id, Pin::G}, {id, Pin::K}, 2.0F, 20.0F},
        Led{id + ":B", {id, Pin::B}, {id, Pin::K}, 2.0F, 20.0F},
    }};
    impl_->rgbLeds.emplace(id, std::move(rgb));
    for (Pin pin : {Pin::R, Pin::K, Pin::G, Pin::B}) {
        impl_->ensureHistory({id, pin});
    }
    impl_->topologyDirty = true;
    return id;
}

void Desk::restoreLedFault(std::string_view id) {
    const auto found = impl_->leds.find(id);
    if (found == impl_->leds.end()) {
        throw std::out_of_range("unknown LED: " + std::string(id));
    }
    Led& led = found->second;
    led.faulted = true;
    led.currentMa = 0.0F;
    led.brightness = 0.0F;
    led.peakCurrentMa = 0.0F;
    led.smokeEvents = 0;
    impl_->topologyDirty = true;
}

void Desk::restoreRgbLedFaults(std::string_view id,
                               std::array<bool, 3> faultedChannels) {
    const auto found = impl_->rgbLeds.find(id);
    if (found == impl_->rgbLeds.end()) {
        throw std::out_of_range("unknown RGB LED: " + std::string(id));
    }
    for (std::size_t channel = 0; channel < faultedChannels.size(); ++channel) {
        if (!faultedChannels[channel]) {
            continue;
        }
        Led& led = found->second.channels[channel];
        led.faulted = true;
        led.currentMa = 0.0F;
        led.brightness = 0.0F;
        led.peakCurrentMa = 0.0F;
        led.smokeEvents = 0;
        impl_->topologyDirty = true;
    }
}

std::string Desk::addToggle(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    impl_->toggles.emplace(
        id, TogglePart{id, {id, Pin::A}, {id, Pin::B},
                       sim::parts::ToggleSwitch(false)});
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::B});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addRegulator(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    impl_->regulators.emplace(
        id, RegulatorPart{id, {id, Pin::Gnd}, {id, Pin::V5},
                          {id, Pin::Vcc}, false});
    impl_->ensureHistory({id, Pin::Gnd});
    impl_->ensureHistory({id, Pin::V5});
    impl_->ensureHistory({id, Pin::Vcc});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addQuadratureEncoder(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    impl_->encoders.emplace(
        id, EncoderPart{id, {id, Pin::A}, {id, Pin::Common}, {id, Pin::B},
                        sim::parts::QuadratureEncoder{},
                        sim::parts::EncoderContacts{}});
    impl_->ensureHistory({id, Pin::A});
    impl_->ensureHistory({id, Pin::Common});
    impl_->ensureHistory({id, Pin::B});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addLogicGate(std::string id, sim::parts::LogicGate kind) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    switch (kind) {
    case sim::parts::LogicGate::And:
    case sim::parts::LogicGate::Or:
    case sim::parts::LogicGate::Xor:
    case sim::parts::LogicGate::Nand:
    case sim::parts::LogicGate::Nor:
    case sim::parts::LogicGate::Not:
        break;
    default:
        throw std::invalid_argument("invalid logic gate kind");
    }
    impl_->logicGates.emplace(
        id, LogicGatePart{id, {id, Pin::A}, {id, Pin::B},
                          {id, Pin::Y}, kind});
    impl_->ensureHistory({id, Pin::A});
    if (kind != sim::parts::LogicGate::Not) {
        impl_->ensureHistory({id, Pin::B});
    }
    impl_->ensureHistory({id, Pin::Y});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addShiftRegister595(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    ShiftRegisterPart chip;
    chip.id = id;
    for (std::size_t pin = 0; pin < kIndexedContactPins.size(); ++pin) {
        chip.pins[pin] = {id, kIndexedContactPins[pin]};
        impl_->ensureHistory(chip.pins[pin]);
    }
    impl_->shiftRegisters.emplace(id, std::move(chip));
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addOled(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::string result = id;
    impl_->oleds.emplace(
        id, Oled{id, {id, Pin::Sck}, {id, Pin::Mosi}, {id, Pin::Cs},
                 {id, Pin::Scl}, {id, Pin::Sda}});
    impl_->ensureHistory({id, Pin::Sck});
    impl_->ensureHistory({id, Pin::Mosi});
    impl_->ensureHistory({id, Pin::Cs});
    impl_->ensureHistory({id, Pin::Scl});
    impl_->ensureHistory({id, Pin::Sda});
    impl_->topologyDirty = true;
    return result;
}

std::string Desk::addPanel(std::string id, std::uint32_t width,
                           std::uint32_t height) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(width) * height;
    if (width == 0 || height == 0 ||
        pixels > kMaximumPanelBytes / 2U) {
        throw std::invalid_argument("panel dimensions are empty or too large");
    }
    const std::uint64_t bytes = pixels * 2U;
    Panel panel;
    panel.id = id;
    panel.sck = {id, Pin::Sck};
    panel.mosi = {id, Pin::Mosi};
    panel.cs = {id, Pin::Cs};
    panel.d1 = {id, Pin::D1};
    panel.d2 = {id, Pin::D2};
    panel.d3 = {id, Pin::D3};
    panel.dc = {id, Pin::Dc};
    panel.width = width;
    panel.height = height;
    panel.framebuffer.resize(static_cast<std::size_t>(bytes), 0);
    impl_->panels.emplace(id, std::move(panel));
    impl_->ensureHistory({id, Pin::Sck});
    impl_->ensureHistory({id, Pin::Mosi});
    impl_->ensureHistory({id, Pin::Cs});
    impl_->ensureHistory({id, Pin::D1});
    impl_->ensureHistory({id, Pin::D2});
    impl_->ensureHistory({id, Pin::D3});
    impl_->ensureHistory({id, Pin::Dc});
    impl_->topologyDirty = true;
    return id;
}

std::string Desk::addKeyboardMatrix(std::string id) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    KeyboardMatrix matrix;
    matrix.id = id;
    for (unsigned row = 0; row < kKeyboardRows; ++row) {
        const Pin pin = static_cast<Pin>(
            static_cast<unsigned>(Pin::Row0) + row);
        matrix.rows[row] = {id, pin};
    }
    for (unsigned column = 0; column < kKeyboardColumns; ++column) {
        const Pin pin = static_cast<Pin>(
            static_cast<unsigned>(Pin::Column0) + column);
        matrix.columns[column] = {id, pin};
    }
    impl_->keyboardMatrices.emplace(id, std::move(matrix));
    const auto& stored = impl_->keyboardMatrices.at(id);
    for (const PinRef& pin : stored.columns) {
        impl_->ensureHistory(pin);
    }
    for (const PinRef& pin : stored.rows) {
        impl_->ensureHistory(pin);
    }
    impl_->topologyDirty = true;
    return id;
}

void Desk::pressKey(std::string_view id, unsigned row, unsigned column) {
    if (row >= kKeyboardRows || column >= kKeyboardColumns) {
        throw std::out_of_range("keyboard matrix row or column is out of range");
    }
    const auto matrix = impl_->keyboardMatrices.find(id);
    if (matrix == impl_->keyboardMatrices.end()) {
        throw std::out_of_range("unknown keyboard matrix: " + std::string(id));
    }
    const std::size_t index = row * kKeyboardColumns + column;
    if (!matrix->second.keys[index]) {
        matrix->second.keys[index] = true;
        impl_->clearLatchedFaults();
        impl_->topologyDirty = true;
    }
}

void Desk::releaseKey(std::string_view id, unsigned row, unsigned column) {
    if (row >= kKeyboardRows || column >= kKeyboardColumns) {
        throw std::out_of_range("keyboard matrix row or column is out of range");
    }
    const auto matrix = impl_->keyboardMatrices.find(id);
    if (matrix == impl_->keyboardMatrices.end()) {
        throw std::out_of_range("unknown keyboard matrix: " + std::string(id));
    }
    const std::size_t index = row * kKeyboardColumns + column;
    if (matrix->second.keys[index]) {
        matrix->second.keys[index] = false;
        impl_->clearLatchedFaults();
        impl_->topologyDirty = true;
    }
}

std::string Desk::addCardSlot(std::string id, bool inserted) {
    if (id.empty() || impl_->hasId(id)) {
        throw std::invalid_argument("empty or duplicate component ID: " + id);
    }
    CardSlot slot;
    slot.id = id;
    slot.present = {id, Pin::Present};
    slot.vcc = {id, Pin::Vcc};
    for (unsigned index = 0; index < slot.contacts.size(); ++index) {
        slot.contacts[index] = {
            id, static_cast<Pin>(static_cast<unsigned>(Pin::Contact2) + index)};
    }
    slot.inserted = inserted;
    impl_->cardSlots.emplace(id, std::move(slot));
    const auto& stored = impl_->cardSlots.at(id);
    impl_->ensureHistory(stored.present);
    impl_->ensureHistory(stored.vcc);
    for (const PinRef& pin : stored.contacts) {
        impl_->ensureHistory(pin);
    }
    impl_->topologyDirty = true;
    return id;
}

void Desk::setCardInserted(std::string_view id, bool inserted) {
    const auto slot = impl_->cardSlots.find(id);
    if (slot == impl_->cardSlots.end()) {
        throw std::out_of_range("unknown card slot: " + std::string(id));
    }
    if (slot->second.inserted != inserted) {
        slot->second.inserted = inserted;
        impl_->ensureTopology();
        impl_->updateBlockSlotPresence(true);
    }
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

void Desk::setToggle(std::string_view id, bool on) {
    const auto toggle = impl_->toggles.find(id);
    if (toggle == impl_->toggles.end()) {
        throw std::out_of_range("unknown toggle: " + std::string(id));
    }
    if (toggle->second.behavior.on() != on) {
        toggle->second.behavior.setOn(on);
        impl_->clearLatchedFaults();
        impl_->topologyDirty = true;
    }
}

void Desk::setRegulatorEnabled(std::string_view id, bool enabled) {
    const auto regulator = impl_->regulators.find(id);
    if (regulator == impl_->regulators.end()) {
        throw std::out_of_range("unknown regulator: " + std::string(id));
    }
    if (regulator->second.enabled != enabled) {
        regulator->second.enabled = enabled;
        impl_->clearLatchedFaults();
    }
}

void Desk::rotateEncoder(std::string_view id, int detents) {
    const auto encoder = impl_->encoders.find(id);
    if (encoder == impl_->encoders.end()) {
        throw std::out_of_range("unknown encoder: " + std::string(id));
    }
    if (detents != 0) {
        encoder->second.behavior.rotate(detents);
        impl_->clearLatchedFaults();
    }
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
    bool removed = false;
    if (const auto radio = impl_->rfModules.find(key);
        radio != impl_->rfModules.end()) {
        if (!radio->second.board.empty()) {
            const auto board = impl_->boards.find(radio->second.board);
            if (board != impl_->boards.end()) {
                board->second.rfTrx1Id.clear();
                board->second.rfTxFifo.clear();
                board->second.rfPendingTransmits.clear();
                board->second.rfRxQueue.clear();
                board->second.rfRxOffset = 0;
                if (board->second.socDevices) {
                    board->second.socDevices->setExternalInterrupt(false);
                }
            }
        }
        impl_->rfEther.removeTrx1(key);
        impl_->rfModules.erase(radio);
        removed = true;
    }
    if (const auto sense = impl_->etherSenses.find(key);
        sense != impl_->etherSenses.end()) {
        impl_->rfEther.removeTrx1(sense->second.receiverId);
        impl_->etherSenses.erase(sense);
        removed = true;
    }
    removed = impl_->resistors.erase(key) + impl_->leds.erase(key) +
                  impl_->diodes.erase(key) +
                  impl_->capacitors.erase(key) +
                  impl_->rgbLeds.erase(key) +
                  impl_->toggles.erase(key) +
                  impl_->regulators.erase(key) +
                  impl_->encoders.erase(key) +
                  impl_->logicGates.erase(key) +
                  impl_->shiftRegisters.erase(key) +
                  impl_->oleds.erase(key) + impl_->panels.erase(key) +
                  impl_->keyboardMatrices.erase(key) +
                  impl_->cardSlots.erase(key) + impl_->buttons.erase(key) +
                  impl_->pads.erase(key) + impl_->chronos.erase(key) +
                  impl_->potentiometers.erase(key) +
                  impl_->echoCrystals.erase(key) +
                  impl_->entangledPins.erase(key) +
                  impl_->uartBridges.erase(key) != 0 ||
              removed;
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
    impl_->ensureTopology();
    impl_->updateBlockSlotPresence(true);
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
        (connection.a.pin == Pin::Uart0Tx ||
         connection.a.pin == Pin::Uart1Tx)) {
        connection.aToB.fill({true, kSupplyVoltage});
        connection.aToBPrimed = true;
    }
    if (interboard && connection.b.device == ownerB &&
        (connection.b.pin == Pin::Uart0Tx ||
         connection.b.pin == Pin::Uart1Tx)) {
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

RgbLedSnapshot Desk::rgbLed(std::string_view id) const {
    const auto found = impl_->rgbLeds.find(id);
    if (found == impl_->rgbLeds.end()) {
        throw std::out_of_range("unknown RGB LED: " + std::string(id));
    }
    impl_->ensureTopology();
    RgbLedSnapshot result;
    result.id = found->second.id;
    for (std::size_t channel = 0; channel < found->second.channels.size();
         ++channel) {
        const Led& led = found->second.channels[channel];
        result.current_ma[channel] = led.currentMa;
        result.brightness[channel] = led.brightness;
        result.faulted[channel] = led.faulted;
    }
    result.common_cathode_voltage =
        inspect({found->second.id, Pin::K}).voltage;
    return result;
}

RegulatorSnapshot Desk::regulator(std::string_view id) const {
    const auto found = impl_->regulators.find(id);
    if (found == impl_->regulators.end()) {
        throw std::out_of_range("unknown regulator: " + std::string(id));
    }
    impl_->ensureTopology();
    return {found->second.id,
            inspect(found->second.fiveVolt),
            inspect(found->second.threeVolt3)};
}

OledSnapshot Desk::oled(std::string_view id) const {
    const auto found = impl_->oleds.find(id);
    if (found == impl_->oleds.end()) {
        throw std::out_of_range("unknown OLED: " + std::string(id));
    }
    return {found->second.id, found->second.framebuffer,
            found->second.frameCount};
}

PanelSnapshot Desk::panel(std::string_view id) const {
    const auto found = impl_->panels.find(id);
    if (found == impl_->panels.end()) {
        throw std::out_of_range("unknown panel: " + std::string(id));
    }
    return {found->second.id, found->second.width, found->second.height,
            found->second.framebuffer, found->second.frameCount};
}

KeyboardMatrixSnapshot Desk::keyboardMatrix(std::string_view id) const {
    const auto found = impl_->keyboardMatrices.find(id);
    if (found == impl_->keyboardMatrices.end()) {
        throw std::out_of_range("unknown keyboard matrix: " + std::string(id));
    }
    return {found->second.id, found->second.keys};
}

EtherSenseSnapshot Desk::etherSense(std::string_view id) const {
    const auto found = impl_->etherSenses.find(id);
    if (found == impl_->etherSenses.end()) {
        throw std::out_of_range("unknown ether_sense: " + std::string(id));
    }
    return {found->second.id, found->second.position,
            found->second.powerMw, found->second.rssiDbm,
            found->second.outputVoltage};
}

CardSlotSnapshot Desk::cardSlot(std::string_view id) const {
    const auto found = impl_->cardSlots.find(id);
    if (found == impl_->cardSlots.end()) {
        throw std::out_of_range("unknown card slot: " + std::string(id));
    }
    return {found->second.id, found->second.inserted,
            found->second.available};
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
