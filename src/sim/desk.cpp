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
    std::uint64_t clockRemainder = 0;
    std::optional<NetFault> electricalFault;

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
    std::vector<Connection> connections;
    std::map<PinRef, Pull, PinRefLess> pulls;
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
           pads.find(id) != pads.end();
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
                 pads.size());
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

    txVoltage = kSupplyVoltage;
    if (board.uart.baud != 0 && board.uart.startupSamples != 0) {
        --board.uart.startupSamples;
    } else if (board.uart.baud != 0) {
        if (!board.uart.transmitting && !board.uart.txQueue.empty()) {
            board.uart.txByte = board.uart.txQueue.front();
            board.uart.txQueue.pop_front();
            board.uart.transmitting = true;
            board.uart.txBit = 0;
            board.uart.txFraction = 0;
        }
        if (board.uart.transmitting) {
            bool high = true;
            if (board.uart.txBit == 0) {
                high = false;
            } else if (board.uart.txBit <= 8) {
                high = ((board.uart.txByte >> (board.uart.txBit - 1)) & 1U) != 0;
            }
            txVoltage = high ? kSupplyVoltage : 0.0F;
            board.uart.txFraction += board.uart.baud;
            while (board.uart.txFraction >= kSampleRateHz) {
                board.uart.txFraction -= kSampleRateHz;
                ++board.uart.txBit;
                if (board.uart.txBit >= 10) {
                    board.uart.transmitting = false;
                    break;
                }
            }
        }
    }

}

void Desk::Impl::sampleUartRx(Board& board, float rxVoltage) {
    if (!board.powered || board.uart.baud == 0) {
        board.uart.rxState = UartRuntime::RxState::Idle;
        board.uart.rxCountdown = 0;
        return;
    }
    const std::uint32_t samplesPerBit =
        std::max(1U, (kSampleRateHz + board.uart.baud / 2U) /
                         board.uart.baud);
    const bool high = rxVoltage >= kLogicThreshold;
    switch (board.uart.rxState) {
    case UartRuntime::RxState::Idle:
        if (!high) {
            board.uart.rxState = UartRuntime::RxState::Start;
            board.uart.rxCountdown = std::max(1U, samplesPerBit / 2);
        }
        break;
    case UartRuntime::RxState::Start:
        if (board.uart.rxCountdown > 1) {
            --board.uart.rxCountdown;
        } else if (high) {
            board.uart.rxState = UartRuntime::RxState::Idle;
        } else {
            board.uart.rxState = UartRuntime::RxState::Data;
            board.uart.rxCountdown = samplesPerBit;
            board.uart.rxByte = 0;
            board.uart.rxBit = 0;
        }
        break;
    case UartRuntime::RxState::Data:
        if (board.uart.rxCountdown > 1) {
            --board.uart.rxCountdown;
        } else {
            if (high) {
                board.uart.rxByte |=
                    static_cast<std::uint8_t>(1U << board.uart.rxBit);
            }
            ++board.uart.rxBit;
            board.uart.rxCountdown = samplesPerBit;
            if (board.uart.rxBit == 8) {
                board.uart.rxState = UartRuntime::RxState::Stop;
            }
        }
        break;
    case UartRuntime::RxState::Stop:
        if (board.uart.rxCountdown > 1) {
            --board.uart.rxCountdown;
        } else {
            if (high && board.uart.rxQueue.size() < kUartFifoCapacity) {
                board.uart.rxQueue.push_back(board.uart.rxByte);
            }
            board.uart.rxState = UartRuntime::RxState::Idle;
        }
        break;
    }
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

void Desk::Impl::runQuantum() {
    ensureTopology();
    const auto uartIdleHigh = [this](std::size_t group) {
        const auto& members = topology.members[group];
        return std::any_of(members.begin(), members.end(), [](const PinRef& pin) {
            return pin.pin == Pin::Uart0Tx;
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
        board.gpioEvents.clear();
        board.uartEvents.clear();
        board.spiActivity.clear();
        board.spiCommits.clear();
        board.sampleGpio = {0, board.gpioDirection, board.gpioOutput};
        board.gpioCursor = 0;
        board.uartCursor = 0;
        if (!board.powered) {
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
    }

    for (std::size_t sample = 0; sample < kSamplesPerQuantum; ++sample) {
        std::fill(localDrivers.begin(), localDrivers.end(), Drivers{});
        for (auto& [id, board] : boards) {
            (void)id;
            driveSample(board, sample);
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

void Desk::removeComponent(std::string_view id) {
    const std::string key(id);
    const bool removed = impl_->resistors.erase(key) + impl_->leds.erase(key) +
                        impl_->oleds.erase(key) + impl_->buttons.erase(key) +
                        impl_->pads.erase(key) != 0;
    if (!removed) {
        throw std::out_of_range("unknown component: " + key);
    }
    std::erase_if(impl_->connections, [&key](const Connection& connection) {
        return connection.a.device == key || connection.b.device == key;
    });
    std::erase_if(impl_->pulls, [&key](const auto& entry) {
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
        return pad == impl.pads.end() ? std::string{} : pad->second.board;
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
    impl_->topologyDirty = true;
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
