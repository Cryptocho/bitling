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

struct DelayedWire {
    PinRef a;
    PinRef b;
    ConnectionKind kind = ConnectionKind::Wire;
    bool interboard = false;
    std::array<DelayedValue, kSamplesPerQuantum> aToB{};
    std::array<DelayedValue, kSamplesPerQuantum> bToA{};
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
    std::uint32_t gpioDirectionAtStart = 0;
    std::uint32_t gpioOutputAtStart = 0;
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
    std::string id;
    std::size_t anode = 0;
    std::size_t cathode = 0;
};

struct Topology {
    std::map<PinRef, std::size_t, PinRefLess> groupOf;
    std::vector<std::vector<PinRef>> members;
    std::vector<Branch> resistors;
    std::vector<DiodeBranch> diodes;
};

std::vector<bool> stronglyPoweredGroups(
    const Topology& topology,
    const std::map<PinRef, std::vector<float>, PinRefLess>& drivers,
    const std::vector<float>& diodeCurrents) {
    std::vector<std::vector<std::size_t>> adjacency(topology.members.size());
    const auto addEdge = [&adjacency](std::size_t a, std::size_t b) {
        if (a == b) {
            return;
        }
        adjacency[a].push_back(b);
        adjacency[b].push_back(a);
    };
    for (const Branch& resistor : topology.resistors) {
        addEdge(resistor.a, resistor.b);
    }
    const std::size_t diodeCount =
        std::min(topology.diodes.size(), diodeCurrents.size());
    for (std::size_t i = 0; i < diodeCount; ++i) {
        if (diodeCurrents[i] > 0.0F) {
            addEdge(topology.diodes[i].anode, topology.diodes[i].cathode);
        }
    }

    std::vector<bool> reached(topology.members.size(), false);
    std::deque<std::size_t> pending;
    for (const auto& [pin, values] : drivers) {
        if (values.empty()) {
            continue;
        }
        const auto group = topology.groupOf.find(pin);
        if (group != topology.groupOf.end() && !reached[group->second]) {
            reached[group->second] = true;
            pending.push_back(group->second);
        }
    }
    while (!pending.empty()) {
        const std::size_t group = pending.front();
        pending.pop_front();
        for (const std::size_t adjacent : adjacency[group]) {
            if (!reached[adjacent]) {
                reached[adjacent] = true;
                pending.push_back(adjacent);
            }
        }
    }
    return reached;
}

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
    std::map<std::string, std::array<SampleHistory, 4>, std::less<>> adcHistories;
    std::map<PinRef, NetFault, PinRefLess> latchedPinFaults;
    std::vector<DiagnosticEvent> diagnosticEvents;
    std::uint64_t elapsedSamples = 0;
    Board* activeBoard = nullptr;
    Topology topology;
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
    std::vector<float> solveVoltages(
        const std::vector<std::vector<float>>& strongDrivers,
        const std::vector<std::vector<std::pair<float, float>>>& weakDrivers,
        const std::vector<bool>& activeDiodes,
        const std::vector<bool>& conflict,
        std::vector<bool>& floating) const;
    std::vector<float> resolveSample(
        const std::map<PinRef, std::vector<float>, PinRefLess>& drivers,
        std::map<PinRef, PinSnapshot, PinRefLess>& resolved,
        std::vector<float>& diodeCurrents);
    void runQuantum();
    void runUartSample(Board& board, std::size_t sample,
                       std::size_t& eventCursor, float& txVoltage);
    void sampleUartRx(Board& board, float rxVoltage);
    void commitSpiBursts();
    bool spiWired(const Board& board, const Oled& oled) const;
    void tripLedFaults(const std::vector<float>& diodeCurrents);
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
    board.gpioDirectionAtStart = 0;
    board.gpioOutputAtStart = 0;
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
    for (const PinRef& pin : pins) {
        const std::size_t root = sets.find(indexOf.at(pin));
        auto [entry, inserted] =
            groupForRoot.try_emplace(root, next.members.size());
        if (inserted) {
            next.members.emplace_back();
        }
        const std::size_t group = entry->second;
        next.groupOf.emplace(pin, group);
        next.members[group].push_back(pin);
    }

    for (const auto& [id, resistor] : resistors) {
        (void)id;
        const std::size_t a = next.groupOf.at(resistor.a);
        const std::size_t b = next.groupOf.at(resistor.b);
        if (a != b) {
            next.resistors.push_back(
                {a, b, 1.0 / static_cast<double>(resistor.ohms)});
        }
    }
    for (const auto& [id, led] : leds) {
        const std::size_t a = next.groupOf.at(led.anode);
        const std::size_t b = next.groupOf.at(led.cathode);
        if (a != b && !led.faulted) {
            next.diodes.push_back({id, a, b});
        }
    }
    topology = std::move(next);
    topologyDirty = false;
}

void Desk::Impl::ensureTopology() {
    if (topologyDirty) {
        buildTopology();
    }
}

std::vector<float> Desk::Impl::solveVoltages(
    const std::vector<std::vector<float>>& strongDrivers,
    const std::vector<std::vector<std::pair<float, float>>>& weakDrivers,
    const std::vector<bool>& activeDiodes,
    const std::vector<bool>& conflict,
    std::vector<bool>& floating) const {
    const std::size_t groupCount = topology.members.size();
    std::vector<bool> fixed(groupCount, false);
    std::vector<double> fixedVoltage(groupCount, 0.0);
    floating.assign(groupCount, true);

    for (std::size_t group = 0; group < groupCount; ++group) {
        if (!strongDrivers[group].empty()) {
            fixed[group] = true;
            const double sum = std::accumulate(strongDrivers[group].begin(),
                                               strongDrivers[group].end(), 0.0);
            fixedVoltage[group] =
                conflict[group] ? 0.0 : sum / strongDrivers[group].size();
            floating[group] = false;
        } else if (!weakDrivers[group].empty()) {
            floating[group] = false;
        }
    }

    std::vector<std::vector<std::size_t>> adjacency(groupCount);
    const auto connectGroups = [&adjacency](std::size_t a, std::size_t b) {
        if (a == b) {
            return;
        }
        adjacency[a].push_back(b);
        adjacency[b].push_back(a);
    };
    for (const Branch& resistor : topology.resistors) {
        connectGroups(resistor.a, resistor.b);
    }
    for (std::size_t i = 0; i < topology.diodes.size(); ++i) {
        if (activeDiodes[i]) {
            connectGroups(topology.diodes[i].anode,
                          topology.diodes[i].cathode);
        }
    }
    std::deque<std::size_t> reachable;
    std::vector<bool> hasSource = fixed;
    for (std::size_t group = 0; group < groupCount; ++group) {
        if (!weakDrivers[group].empty()) {
            hasSource[group] = true;
        }
        if (hasSource[group]) {
            reachable.push_back(group);
        }
    }
    while (!reachable.empty()) {
        const std::size_t group = reachable.front();
        reachable.pop_front();
        for (const std::size_t next : adjacency[group]) {
            if (!hasSource[next]) {
                hasSource[next] = true;
                reachable.push_back(next);
            }
        }
    }
    floating = hasSource;
    for (std::size_t group = 0; group < groupCount; ++group) {
        floating[group] = !hasSource[group];
    }

    std::vector<std::size_t> unknownIndex(groupCount, groupCount);
    std::vector<std::size_t> unknownGroups;
    for (std::size_t group = 0; group < groupCount; ++group) {
        if (!fixed[group]) {
            unknownIndex[group] = unknownGroups.size();
            unknownGroups.push_back(group);
        }
    }
    const std::size_t unknownCount = unknownGroups.size();
    std::vector<std::vector<double>> matrix(
        unknownCount, std::vector<double>(unknownCount, 0.0));
    std::vector<double> rhs(unknownCount, 0.0);

    const auto addConductance = [&](std::size_t a, std::size_t b,
                                    double conductance, double offset) {
        if (a == b || conductance <= 0.0) {
            return;
        }
        const bool aFixed = fixed[a];
        const bool bFixed = fixed[b];
        if (!aFixed) {
            const std::size_t ia = unknownIndex[a];
            matrix[ia][ia] += conductance;
            if (!bFixed) {
                matrix[ia][unknownIndex[b]] -= conductance;
            } else {
                rhs[ia] += conductance * fixedVoltage[b];
            }
            rhs[ia] += conductance * offset;
        }
        if (!bFixed) {
            const std::size_t ib = unknownIndex[b];
            matrix[ib][ib] += conductance;
            if (!aFixed) {
                matrix[ib][unknownIndex[a]] -= conductance;
            } else {
                rhs[ib] += conductance * fixedVoltage[a];
            }
            rhs[ib] -= conductance * offset;
        }
    };
    const auto addPull = [&](std::size_t group, double voltage,
                             double conductance) {
        if (!fixed[group]) {
            const std::size_t index = unknownIndex[group];
            matrix[index][index] += conductance;
            rhs[index] += conductance * voltage;
        }
    };

    for (std::size_t group = 0; group < groupCount; ++group) {
        for (const auto& [voltage, conductance] : weakDrivers[group]) {
            addPull(group, voltage, conductance);
        }
        if (floating[group]) {
            const auto& members = topology.members[group];
            std::uint32_t seed = 2166136261U;
            for (const PinRef& pin : members) {
                for (const unsigned char ch : pin.device) {
                    seed = (seed ^ ch) * 16777619U;
                }
                seed = (seed ^ static_cast<unsigned>(pin.pin)) * 16777619U;
            }
            const auto phase = static_cast<int>(
                (seed + static_cast<std::uint32_t>(elapsedSamples * 13U)) % 9U);
            const double noise =
                static_cast<double>(kLogicThreshold) +
                static_cast<double>(phase - 4) * 0.01;
            addPull(group, noise, 1.0e-6);
        }
    }
    for (const Branch& resistor : topology.resistors) {
        addConductance(resistor.a, resistor.b, resistor.conductance, 0.0);
    }
    for (std::size_t i = 0; i < topology.diodes.size(); ++i) {
        if (activeDiodes[i]) {
            const Led& led = leds.at(topology.diodes[i].id);
            addConductance(topology.diodes[i].anode,
                           topology.diodes[i].cathode,
                           1.0 / kLedInternalResistance,
                           led.forwardVoltage);
        }
    }

    for (std::size_t pivot = 0; pivot < unknownCount; ++pivot) {
        std::size_t best = pivot;
        for (std::size_t row = pivot + 1; row < unknownCount; ++row) {
            if (std::abs(matrix[row][pivot]) >
                std::abs(matrix[best][pivot])) {
                best = row;
            }
        }
        if (std::abs(matrix[best][pivot]) < 1.0e-18) {
            continue;
        }
        if (best != pivot) {
            std::swap(matrix[best], matrix[pivot]);
            std::swap(rhs[best], rhs[pivot]);
        }
        const double divisor = matrix[pivot][pivot];
        for (std::size_t col = pivot; col < unknownCount; ++col) {
            matrix[pivot][col] /= divisor;
        }
        rhs[pivot] /= divisor;
        for (std::size_t row = 0; row < unknownCount; ++row) {
            if (row == pivot) {
                continue;
            }
            const double factor = matrix[row][pivot];
            if (factor == 0.0) {
                continue;
            }
            for (std::size_t col = pivot; col < unknownCount; ++col) {
                matrix[row][col] -= factor * matrix[pivot][col];
            }
            rhs[row] -= factor * rhs[pivot];
        }
    }

    std::vector<float> voltage(groupCount, 0.0F);
    for (std::size_t group = 0; group < groupCount; ++group) {
        if (fixed[group]) {
            voltage[group] = static_cast<float>(fixedVoltage[group]);
        } else {
            const double value = unknownIndex[group] < rhs.size()
                                     ? rhs[unknownIndex[group]]
                                     : kLogicThreshold;
            voltage[group] = clampVoltage(static_cast<float>(value));
        }
    }
    return voltage;
}

std::vector<float> Desk::Impl::resolveSample(
    const std::map<PinRef, std::vector<float>, PinRefLess>& drivers,
    std::map<PinRef, PinSnapshot, PinRefLess>& resolved,
    std::vector<float>& diodeCurrents) {
    ensureTopology();
    const std::size_t groupCount = topology.members.size();
    std::vector<std::vector<float>> strong(groupCount);
    std::vector<std::vector<std::pair<float, float>>> weak(groupCount);
    std::vector<bool> conflict(groupCount, false);

    for (const auto& [pin, values] : drivers) {
        const auto groupEntry = topology.groupOf.find(pin);
        if (groupEntry == topology.groupOf.end()) {
            continue;
        }
        for (float voltage : values) {
            strong[groupEntry->second].push_back(clampVoltage(voltage));
        }
    }
    for (const auto& [pin, pull] : pulls) {
        const auto groupEntry = topology.groupOf.find(pin);
        if (groupEntry == topology.groupOf.end() ||
            pull == Pull::None) {
            continue;
        }
        const float voltage = pull == Pull::Up ? kSupplyVoltage : 0.0F;
        weak[groupEntry->second].push_back(
            {voltage, 1.0F / kPullResistance});
    }
    for (std::size_t group = 0; group < groupCount; ++group) {
        if (strong[group].size() > 1) {
            const auto [minimum, maximum] =
                std::minmax_element(strong[group].begin(), strong[group].end());
            conflict[group] = *maximum - *minimum > 0.01F;
        }
    }

    std::vector<bool> activeDiodes(topology.diodes.size(), false);
    std::vector<bool> floating;
    std::vector<float> groupVoltages;
    for (std::size_t iteration = 0; iteration <= topology.diodes.size() + 1;
         ++iteration) {
        groupVoltages = solveVoltages(strong, weak, activeDiodes, conflict,
                                      floating);
        bool changed = false;
        for (std::size_t i = 0; i < topology.diodes.size(); ++i) {
            const DiodeBranch& diode = topology.diodes[i];
            const Led& led = leds.at(diode.id);
            const bool shouldConduct =
                groupVoltages[diode.anode] - groupVoltages[diode.cathode] >
                led.forwardVoltage + 1.0e-5F;
            if (shouldConduct != activeDiodes[i]) {
                activeDiodes[i] = shouldConduct;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }

    groupVoltages = solveVoltages(strong, weak, activeDiodes, conflict,
                                  floating);
    diodeCurrents.assign(topology.diodes.size(), 0.0F);
    for (std::size_t i = 0; i < topology.diodes.size(); ++i) {
        if (!activeDiodes[i]) {
            continue;
        }
        const DiodeBranch& diode = topology.diodes[i];
        const Led& led = leds.at(diode.id);
        const float current =
            (groupVoltages[diode.anode] - groupVoltages[diode.cathode] -
             led.forwardVoltage) /
            kLedInternalResistance;
        diodeCurrents[i] = std::max(0.0F, current);
    }

    for (std::size_t group = 0; group < groupCount; ++group) {
        const std::optional<NetFault> fault =
            conflict[group] ? std::optional<NetFault>(NetFault::ShortCircuit)
                            : std::nullopt;
        for (const PinRef& pin : topology.members[group]) {
            resolved[pin] = {groupVoltages[group], floating[group], fault};
        }
    }
    return groupVoltages;
}

std::uint32_t Desk::Impl::readInputs(const Board& board) const {
    std::uint32_t result = 0;
    const unsigned gpioCount = board.chip == Chip::M0 ? 16U : 32U;
    for (unsigned bit = 0; bit < gpioCount; ++bit) {
        const PinRef pin{board.id, static_cast<Pin>(bit)};
        const auto entry = currentPins.find(pin);
        if (entry != currentPins.end() &&
            entry->second.voltage >= kLogicThreshold) {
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
        value = readInputs(board) & 0xffffU;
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
            value = readInputs(board) >> 16;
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

void Desk::Impl::tripLedFaults(const std::vector<float>& diodeCurrents) {
    bool changed = false;
    for (std::size_t i = 0; i < topology.diodes.size(); ++i) {
        Led& led = leds.at(topology.diodes[i].id);
        const float currentMa = diodeCurrents[i] * 1000.0F;
        led.peakCurrentMa = std::max(led.peakCurrentMa, currentMa);
        if (currentMa > led.maxCurrentMa && !led.faulted) {
            led.faulted = true;
            led.smokeEvents = 1;
            led.currentMa = 0.0F;
            led.brightness = 0.0F;
            changed = true;
        }
    }
    if (changed) {
        topologyDirty = true;
    }
}

void Desk::Impl::latchElectricalFaults() {
    for (auto& [id, board] : boards) {
        if (board.electricalFault) {
            continue;
        }
        const unsigned gpioCount = board.chip == Chip::M0 ? 16U : 32U;
        std::vector<PinRef> pins;
        pins.reserve(gpioCount + 20U);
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
        for (const PinRef& pin : pins) {
            const auto resolved = currentPins.find(pin);
            if (resolved == currentPins.end() || !resolved->second.fault) {
                continue;
            }
            board.electricalFault = NetFault::ShortCircuit;
            board.powered = false;
            diagnosticEvents.push_back(
                {elapsedSamples, id, pin, NetFault::ShortCircuit});
            const auto group = topology.groupOf.find(pin);
            if (group != topology.groupOf.end()) {
                for (const PinRef& member : topology.members[group->second]) {
                    latchedPinFaults[member] = NetFault::ShortCircuit;
                }
            }
            break;
        }
    }
    for (const auto& [pin, fault] : latchedPinFaults) {
        const auto found = currentPins.find(pin);
        if (found != currentPins.end()) {
            found->second.fault = fault;
        }
    }
}

void Desk::Impl::runQuantum() {
    ensureTopology();
    for (Connection& connection : connections) {
        if (!connection.interboard) {
            continue;
        }
        const auto uartIdleHigh = [this](const PinRef& endpoint) {
            const auto group = topology.groupOf.find(endpoint);
            if (group == topology.groupOf.end()) {
                return false;
            }
            for (const PinRef& member : topology.members[group->second]) {
                if (member.pin == Pin::Uart0Tx &&
                    boards.contains(member.device)) {
                    return true;
                }
            }
            return false;
        };
        if (!connection.aToBPrimed && uartIdleHigh(connection.a)) {
            connection.aToB.fill({true, kSupplyVoltage});
            connection.aToBPrimed = true;
        }
        if (!connection.bToAPrimed && uartIdleHigh(connection.b)) {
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
        board.gpioDirectionAtStart = board.gpioDirection;
        board.gpioOutputAtStart = board.gpioOutput;
        if (!board.powered) {
            continue;
        }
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

    std::map<std::string, std::uint32_t, std::less<>> gpioDirection;
    std::map<std::string, std::uint32_t, std::less<>> gpioOutput;
    std::map<std::string, std::size_t, std::less<>> gpioEventCursor;
    std::map<std::string, std::size_t, std::less<>> uartEventCursor;
    for (auto& [id, board] : boards) {
        gpioDirection[id] = board.gpioDirectionAtStart;
        gpioOutput[id] = board.gpioOutputAtStart;
        gpioEventCursor[id] = 0;
        uartEventCursor[id] = 0;
    }

    for (std::size_t sample = 0; sample < kSamplesPerQuantum; ++sample) {
        std::map<PinRef, std::vector<float>, PinRefLess> drivers;
        const auto drive = [&drivers](const PinRef& pin, float voltage) {
            drivers[pin].push_back(voltage);
        };
        for (auto& [id, board] : boards) {
            std::size_t& gpioCursor = gpioEventCursor[id];
            while (gpioCursor < board.gpioEvents.size() &&
                   board.gpioEvents[gpioCursor].sample <= sample) {
                const GpioEvent& event = board.gpioEvents[gpioCursor++];
                gpioDirection[id] = event.direction;
                gpioOutput[id] = event.output;
            }
            if (board.powered) {
                drive({id, Pin::Gnd}, 0.0F);
                drive({id, Pin::Vcc}, kSupplyVoltage);
                const unsigned gpioCount =
                    board.chip == Chip::M0 ? 16U : 32U;
                for (unsigned bit = 0; bit < gpioCount; ++bit) {
                    if (((gpioDirection[id] >> bit) & 1U) != 0U) {
                        const float voltage =
                            ((gpioOutput[id] >> bit) & 1U) != 0U
                                ? kSupplyVoltage
                                : 0.0F;
                        drive({id, static_cast<Pin>(bit)}, voltage);
                    }
                }
                float txVoltage = kSupplyVoltage;
                std::size_t& uartCursor = uartEventCursor[id];
                runUartSample(board, sample, uartCursor, txVoltage);
                drive({id, Pin::Uart0Tx}, txVoltage);

                const bool activity = !board.spiActivity.empty();
                if (activity) {
                    const std::size_t bit = sample % 8;
                    const std::size_t byteIndex =
                        (sample / 8) % board.spiActivity.size();
                    const bool mosiHigh =
                        ((board.spiActivity[byteIndex] >> (7U - bit)) & 1U) !=
                        0U;
                    const bool releasedAtQuantumEnd =
                        !board.spiSelected &&
                        sample + 1 == kSamplesPerQuantum;
                    drive({id, Pin::Spi0Cs},
                          releasedAtQuantumEnd ? kSupplyVoltage : 0.0F);
                    drive({id, Pin::Spi0Sck},
                          (sample & 1U) != 0U ? kSupplyVoltage : 0.0F);
                    drive({id, Pin::Spi0Mosi},
                          mosiHigh ? kSupplyVoltage : 0.0F);
                } else {
                    drive({id, Pin::Spi0Cs},
                          board.spiSelected ? 0.0F : kSupplyVoltage);
                    drive({id, Pin::Spi0Sck}, 0.0F);
                    drive({id, Pin::Spi0Mosi}, 0.0F);
                }
                for (unsigned channel = 0;
                     channel < dacChannelCount(board.chip); ++channel) {
                    auto& fifo = board.dacFifos[channel];
                    if (!fifo.empty()) {
                        board.dacVoltages[channel] =
                            static_cast<float>(fifo.front()) *
                            (kSupplyVoltage / 4095.0F);
                        fifo.pop_front();
                    }
                    const auto pin =
                        static_cast<Pin>(static_cast<unsigned>(Pin::Dac0) +
                                         channel);
                    drive({id, pin}, board.dacVoltages[channel]);
                }
            }
        }

        std::map<PinRef, PinSnapshot, PinRefLess> localPins;
        std::vector<float> localDiodeCurrents;
        std::vector<float> diodeCurrents;
        std::vector<bool> localStrongReach;
        std::map<PinRef, std::vector<float>, PinRefLess> networkDrivers;
        for (std::size_t retry = 0; retry <= leds.size(); ++retry) {
            (void)resolveSample(drivers, localPins, localDiodeCurrents);
            localStrongReach =
                stronglyPoweredGroups(topology, drivers, localDiodeCurrents);
            networkDrivers = drivers;
            for (const Connection& connection : connections) {
                if (!connection.interboard) {
                    continue;
                }
                const DelayedValue fromA = connection.aToB[sample];
                const DelayedValue fromB = connection.bToA[sample];
                if (fromA.active) {
                    networkDrivers[connection.b].push_back(fromA.voltage);
                }
                if (fromB.active) {
                    networkDrivers[connection.a].push_back(fromB.voltage);
                }
            }
            (void)resolveSample(networkDrivers, currentPins, diodeCurrents);
            tripLedFaults(diodeCurrents);
            if (!topologyDirty) {
                break;
            }
            ensureTopology();
        }
        for (std::size_t i = 0; i < topology.diodes.size(); ++i) {
            Led& led = leds.at(topology.diodes[i].id);
            led.currentMa = diodeCurrents[i] * 1000.0F;
            led.brightness =
                std::clamp(led.currentMa / led.maxCurrentMa, 0.0F, 1.0F);
            if (led.currentMa > 0.05F) {
                ++led.litSamples;
            }
        }
        latchElectricalFaults();
        for (auto& [id, board] : boards) {
            sampleUartRx(board, currentPins.at({id, Pin::Uart0Rx}).voltage);
        }

        for (const auto& [id, board] : boards) {
            (void)board;
            const PinRef sck{id, Pin::Spi0Sck};
            const PinRef mosi{id, Pin::Spi0Mosi};
            const PinRef cs{id, Pin::Spi0Cs};
            const auto faulted = [this](const PinRef& pin) {
                const auto found = currentPins.find(pin);
                return found != currentPins.end() && found->second.fault.has_value();
            };
            if (faulted(sck) || faulted(mosi) || faulted(cs)) {
                Board& current = boards.at(id);
                const bool csFaulted = faulted(cs);
                if (current.spiSelected || !current.spiActivity.empty() ||
                    csFaulted) {
                    current.spiTransactionFaulted = true;
                    for (SpiCommit& commit : current.spiCommits) {
                        commit.faulted = true;
                    }
                }
            }
        }

        for (const auto& pin : allPins()) {
            const auto current = currentPins.find(pin);
            const float voltage =
                current == currentPins.end() ? 0.0F : current->second.voltage;
            histories[pin].push(voltage);
        }

        for (auto& [id, board] : boards) {
            for (unsigned channel = 0;
                 channel < adcChannelCount(board.chip); ++channel) {
                const auto pin =
                    static_cast<Pin>(static_cast<unsigned>(Pin::Adc0) +
                                     channel);
                const float voltage = currentPins.at({id, pin}).voltage;
                adcHistories[id][channel].push(voltage);
                if (board.powered) {
                    auto& fifo = board.adcFifos[channel];
                    if (fifo.size() >= kAdcFifoCapacity) {
                        fifo.pop_front();
                    }
                    fifo.push_back(toAdc(voltage));
                }
            }
        }

        for (Connection& connection : connections) {
            if (!connection.interboard) {
                continue;
            }
            const std::size_t groupA = topology.groupOf.at(connection.a);
            const std::size_t groupB = topology.groupOf.at(connection.b);
            const PinSnapshot localA = localPins.at(connection.a);
            const PinSnapshot localB = localPins.at(connection.b);
            connection.aToB[sample] = {
                localStrongReach[groupA] && !localA.floating, localA.voltage};
            connection.bToA[sample] = {
                localStrongReach[groupB] && !localB.floating, localB.voltage};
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
    impl_->adcHistories.try_emplace(result);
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
    return impl_->adcHistories.at(board->first)[channel].tail(maxSamples);
}

} // namespace bitling
