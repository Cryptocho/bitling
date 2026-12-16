#include "circuit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace bitling::workbench {
namespace {

constexpr std::string_view kBoardIds[kBoardCount] = {"m0", "dsp1"};
constexpr float kDefaultResistanceOhms = 220.0f;

struct PadHash final {
    std::size_t operator()(Pad pad) const noexcept {
        const auto board = static_cast<std::size_t>(pad.board);
        const auto x = static_cast<std::size_t>(pad.x);
        const auto z = static_cast<std::size_t>(pad.z);
        return (board << 16U) ^ (x << 8U) ^ z;
    }
};

bool padLess(Pad a, Pad b) noexcept {
    return std::tie(a.board, a.x, a.z) < std::tie(b.board, b.x, b.z);
}

Link canonical(Link link) noexcept {
    if (padLess(link.to, link.from)) {
        std::swap(link.from, link.to);
    }
    return link;
}

bool validPad(Pad pad) noexcept {
    return pad.board < kBoardCount && pad.x >= 0 && pad.x < 20 && pad.z >= 0 && pad.z < 14;
}

std::string_view boardId(std::uint8_t index) {
    if (index >= kBoardCount) {
        throw std::out_of_range("board index must be 0 or 1");
    }
    return kBoardIds[index];
}

std::vector<Pad> m0PinPositions() {
    std::vector<Pad> positions;
    positions.reserve(20);
    for (int x = 4; x <= 13; ++x) {
        positions.push_back({kM0BoardIndex, x, 7});
    }
    for (int x = 13; x >= 4; --x) {
        positions.push_back({kM0BoardIndex, x, 3});
    }
    return positions;
}

std::vector<Pad> dsp1PinPositions() {
    std::vector<Pad> positions;
    positions.reserve(36);
    for (int x = 1; x <= 18; ++x) {
        positions.push_back({kDsp1BoardIndex, x, 8});
    }
    for (int x = 18; x >= 1; --x) {
        positions.push_back({kDsp1BoardIndex, x, 2});
    }
    return positions;
}

std::array<Pin, 20> m0Pins() {
    std::array<Pin, 20> pins{};
    for (std::size_t i = 0; i < 16; ++i) {
        pins[i] = static_cast<Pin>(static_cast<unsigned>(Pin::Gpio0) + i);
    }
    pins[16] = Pin::Uart0Tx;
    pins[17] = Pin::Uart0Rx;
    pins[18] = Pin::Gnd;
    pins[19] = Pin::Vcc;
    return pins;
}

std::array<Pin, 36> dsp1Pins() {
    std::array<Pin, 36> pins{};
    // GPIO0/GPIO1 sit above the RUN and HOLD footprints to keep their copper short.
    constexpr std::array<Pin, 16> gpioPins = {
        Pin::Gpio2,  Pin::Gpio3,  Pin::Gpio4,  Pin::Gpio5,
        Pin::Gpio6,  Pin::Gpio0,  Pin::Gpio7,  Pin::Gpio8,
        Pin::Gpio9,  Pin::Gpio10, Pin::Gpio11, Pin::Gpio12,
        Pin::Gpio13, Pin::Gpio1,  Pin::Gpio14, Pin::Gpio15,
    };
    std::copy(gpioPins.begin(), gpioPins.end(), pins.begin());
    pins[16] = Pin::Uart0Tx;
    pins[17] = Pin::Uart0Rx;
    pins[18] = Pin::Gnd;
    pins[19] = Pin::Vcc;
    pins[20] = Pin::Adc1;
    pins[21] = Pin::Adc0;
    pins[22] = Pin::Dac0;
    pins[23] = Pin::Gnd;
    pins[24] = Pin::Vcc;
    pins[25] = Pin::Gnd;
    pins[26] = Pin::Spi0Cs;
    pins[27] = Pin::Spi0Mosi;
    pins[28] = Pin::Spi0Sck;
    // The remaining physical contacts are duplicate power rails, not extra signals.
    for (std::size_t i = 29; i < pins.size(); ++i) {
        pins[i] = i % 2 == 0 ? Pin::Gnd : Pin::Vcc;
    }
    return pins;
}

PinRef boardPin(std::uint8_t board, Pin pin) {
    return {std::string(boardId(board)), pin};
}

std::optional<std::array<Pad, 2>> twoLeadPads(const ComponentPlacement& component) {
    if (component.kind == "button") {
        const int q = component.quarterTurns % 4U;
        const std::array<std::array<int, 2>, 4> right{{{1, 0}, {0, 1}, {-1, 0}, {0, -1}}};
        const std::array<std::array<int, 2>, 4> back{{{0, -1}, {1, 0}, {0, 1}, {-1, 0}}};
        const int ax = static_cast<int>(std::round(component.center.x)) - right[q][0] + back[q][0];
        const int az = static_cast<int>(std::round(component.center.z)) - right[q][1] + back[q][1];
        const int bx = static_cast<int>(std::round(component.center.x)) + right[q][0] + back[q][0];
        const int bz = static_cast<int>(std::round(component.center.z)) + right[q][1] + back[q][1];
        if (std::abs(component.center.x - std::round(component.center.x)) > 0.001f ||
            std::abs(component.center.z - std::round(component.center.z)) > 0.001f) {
            return std::nullopt;
        }
        return std::array<Pad, 2>{Pad{component.board, ax, az}, Pad{component.board, bx, bz}};
    }

    float offset = 0.0f;
    if (component.kind == "led") {
        offset = 0.5f;
    } else if (component.kind == "resistor") {
        offset = 2.0f;
    } else {
        return std::nullopt;
    }

    const bool alongX = component.quarterTurns % 2U == 0U;
    const float ax = component.center.x - (alongX ? offset : 0.0f);
    const float az = component.center.z - (alongX ? 0.0f : offset);
    const float bx = component.center.x + (alongX ? offset : 0.0f);
    const float bz = component.center.z + (alongX ? 0.0f : offset);
    const auto integral = [](float value) {
        return std::abs(value - std::round(value)) < 0.001f;
    };
    if (!integral(ax) || !integral(az) || !integral(bx) || !integral(bz)) {
        return std::nullopt;
    }
    return std::array<Pad, 2>{
        Pad{component.board, static_cast<int>(std::round(ax)), static_cast<int>(std::round(az))},
        Pad{component.board, static_cast<int>(std::round(bx)), static_cast<int>(std::round(bz))},
    };
}

} // namespace

std::vector<ComponentPlacement> makeDefaultComponents() {
    return {
        {"m0", "BL-M0", kM0BoardIndex, {8.5f, 5.0f}},
        {"header-m0", "header", kM0BoardIndex, {17.0f, 10.0f}},
        {"button-m0", "button", kM0BoardIndex, {3.0f, 11.0f}},
        {"resistor-m0", "resistor", kM0BoardIndex, {8.0f, 10.0f}},
        {"led-m0", "led", kM0BoardIndex, {13.5f, 11.0f}},
        {"dsp1", "BL-DSP1", kDsp1BoardIndex, {9.5f, 5.0f}},
        {"oled-dsp1", "oled", kDsp1BoardIndex, {9.5f, 4.5f}},
        {"header-dsp1", "header", kDsp1BoardIndex, {2.0f, 11.0f}},
        {"button-dsp1", "button", kDsp1BoardIndex, {15.0f, 11.0f}},
        {"resistor-dsp1", "resistor", kDsp1BoardIndex, {8.0f, 11.0f}},
        {"led-dsp1", "led", kDsp1BoardIndex, {18.5f, 11.0f}},
    };
}

std::vector<Link> makeDefaultWires() {
    return {
        {{kM0BoardIndex, 16, 10}, {kDsp1BoardIndex, 2, 11}}, // UART TX -> scope ADC0
        {{kM0BoardIndex, 17, 10}, {kDsp1BoardIndex, 1, 11}}, // UART RX <- DSP1 TX
        {{kM0BoardIndex, 18, 10}, {kDsp1BoardIndex, 3, 11}}, // Shared ground
    };
}

std::vector<std::uint8_t> loadFirmwareImage(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        throw std::runtime_error("cannot open firmware image: " + path.string());
    }
    const std::streamoff size = input.tellg();
    if (size <= 0) {
        throw std::runtime_error("firmware image is empty: " + path.string());
    }
    std::vector<std::uint8_t> image(static_cast<std::size_t>(size));
    input.seekg(0, std::ios::beg);
    if (!input.read(reinterpret_cast<char*>(image.data()), size)) {
        throw std::runtime_error("cannot read firmware image: " + path.string());
    }
    return image;
}

struct Circuit::Impl final {
    Desk desk;
    std::vector<ComponentPlacement> components = makeDefaultComponents();
    std::vector<Link> traces;
    std::vector<Link> wires;
    std::vector<Pad> solderPads;
    std::unordered_map<Pad, PinRef, PadHash> boardPins;
    std::unordered_map<Pad, PinRef, PadHash> genericPads;
    std::unordered_map<Pad, PinRef, PadHash> componentLeads;
    std::unordered_map<Pad, std::string, PadHash> componentLeadOwners;
    std::unordered_map<Pad, PinRef, PadHash> componentSolderBases;
    std::array<std::uint8_t, kOledFramebufferBytes> oled{};
    std::uint64_t nextComponentId = 1;

    explicit Impl(std::span<const std::uint8_t> m0Firmware,
                  std::span<const std::uint8_t> dsp1Firmware) {
        desk.addBoard(std::string(kBoardIds[kM0BoardIndex]), Chip::M0);
        desk.addBoard(std::string(kBoardIds[kDsp1BoardIndex]), Chip::DSP1);
        if (!m0Firmware.empty()) {
            desk.flash(kBoardIds[kM0BoardIndex], m0Firmware);
        }
        if (!dsp1Firmware.empty()) {
            desk.flash(kBoardIds[kDsp1BoardIndex], dsp1Firmware);
        }

        registerBoardPins(kM0BoardIndex, m0PinPositions(), m0Pins());
        registerBoardPins(kDsp1BoardIndex, dsp1PinPositions(), dsp1Pins());
        // The three-pin headers expose TX, RX, GND from left to right.
        boardPins.insert_or_assign(Pad{kM0BoardIndex, 16, 10},
                                   boardPin(kM0BoardIndex, Pin::Uart0Tx));
        boardPins.insert_or_assign(Pad{kM0BoardIndex, 17, 10},
                                   boardPin(kM0BoardIndex, Pin::Uart0Rx));
        boardPins.insert_or_assign(Pad{kM0BoardIndex, 18, 10},
                                   boardPin(kM0BoardIndex, Pin::Gnd));
        boardPins.insert_or_assign(Pad{kDsp1BoardIndex, 1, 11},
                                   boardPin(kDsp1BoardIndex, Pin::Uart0Tx));
        boardPins.insert_or_assign(Pad{kDsp1BoardIndex, 2, 11},
                                   boardPin(kDsp1BoardIndex, Pin::Adc0));
        boardPins.insert_or_assign(Pad{kDsp1BoardIndex, 3, 11},
                                   boardPin(kDsp1BoardIndex, Pin::Gnd));

        addDefaultElectricalComponents();
        connectDefaultCircuit();
        desk.setPull(boardPin(kM0BoardIndex, Pin::Gpio1), Pull::Up);
        desk.setPull(boardPin(kDsp1BoardIndex, Pin::Gpio1), Pull::Up);
        refreshSnapshots();
    }

    void registerBoardPins(std::uint8_t board, const std::vector<Pad>& positions,
                           const auto& pins) {
        for (std::size_t i = 0; i < positions.size(); ++i) {
            boardPins.insert_or_assign(positions[i], boardPin(board, pins[i]));
        }
    }

    void registerComponentLead(Pad pad, PinRef ref, std::string_view owner) {
        if (!validPad(pad)) {
            throw std::logic_error("component pin falls outside the perfboard grid");
        }
        if (componentLeadOwners.contains(pad)) {
            throw std::logic_error("default components overlap a perfboard hole");
        }
        componentLeads.emplace(pad, std::move(ref));
        componentLeadOwners.emplace(pad, owner);
    }

    void addDefaultElectricalComponents() {
        for (const auto& component : components) {
            if (component.kind == "led") {
                desk.addLed(component.id);
                const auto leads = twoLeadPads(component).value();
                registerComponentLead(leads[0], {component.id, Pin::A}, component.id);
                registerComponentLead(leads[1], {component.id, Pin::B}, component.id);
            } else if (component.kind == "resistor") {
                desk.addResistor(component.id, kDefaultResistanceOhms);
                const auto leads = twoLeadPads(component).value();
                registerComponentLead(leads[0], {component.id, Pin::A}, component.id);
                registerComponentLead(leads[1], {component.id, Pin::B}, component.id);
            } else if (component.kind == "button") {
                desk.addButton(component.id);
                const auto leads = twoLeadPads(component).value();
                registerComponentLead(leads[0], {component.id, Pin::A}, component.id);
                registerComponentLead(leads[1], {component.id, Pin::B}, component.id);
            } else if (component.kind == "oled") {
                desk.addOled(component.id);
                registerComponentLead({component.board, 8, 0}, {component.id, Pin::Sck}, component.id);
                registerComponentLead({component.board, 9, 0}, {component.id, Pin::Mosi}, component.id);
                registerComponentLead({component.board, 10, 0}, {component.id, Pin::Cs}, component.id);
            }
        }
    }

    std::optional<PinRef> existingPinAt(Pad pad) const {
        if (const auto lead = componentLeads.find(pad); lead != componentLeads.end()) {
            return lead->second;
        }
        if (const auto board = boardPins.find(pad); board != boardPins.end()) {
            return board->second;
        }
        if (const auto generic = genericPads.find(pad); generic != genericPads.end()) {
            return generic->second;
        }
        return std::nullopt;
    }

    PinRef basePadAt(Pad pad) {
        if (!validPad(pad)) {
            throw std::out_of_range("pad is outside the 20x14 board grid");
        }
        if (const auto board = boardPins.find(pad); board != boardPins.end()) {
            return board->second;
        }
        if (const auto generic = genericPads.find(pad); generic != genericPads.end()) {
            return generic->second;
        }
        const std::string id = "pad-" + std::string(kBoardIds[pad.board]) + "-" +
                               std::to_string(pad.x) + "-" + std::to_string(pad.z);
        desk.addPad(id, std::string(boardId(pad.board)));
        PinRef ref{id, Pin::A};
        genericPads.emplace(pad, ref);
        return ref;
    }

    PinRef pinAt(Pad pad) {
        if (!validPad(pad)) {
            throw std::out_of_range("pad is outside the 20x14 board grid");
        }
        if (const auto lead = componentLeads.find(pad); lead != componentLeads.end()) {
            return lead->second;
        }
        return basePadAt(pad);
    }

    bool containsLink(const std::vector<Link>& links, Link link) const {
        const Link key = canonical(link);
        return std::find_if(links.begin(), links.end(), [&key](const Link& entry) {
                   return canonical(entry) == key;
               }) != links.end();
    }

    void addPath(std::initializer_list<Pad> waypoints, bool xFirst) {
        if (waypoints.size() < 2) {
            return;
        }
        auto it = waypoints.begin();
        Pad current = *it++;
        for (; it != waypoints.end(); ++it) {
            const Pad target = *it;
            if (current.board != target.board) {
                throw std::logic_error("solder trace cannot cross boards");
            }
            // Walk one grid hole at a time so the copper route is an actual sim net.
            const auto stepAxis = [this, &current, &target](bool xAxis) {
                int& coordinate = xAxis ? current.x : current.z;
                const int destination = xAxis ? target.x : target.z;
                if (coordinate == destination) {
                    return;
                }
                const int delta = destination > coordinate ? 1 : -1;
                while (coordinate != destination) {
                    const Pad previous = current;
                    coordinate += delta;
                    if (!containsLink(traces, {previous, current}) &&
                        !solderPair(previous, current)) {
                        throw std::logic_error("failed to install default solder route");
                    }
                }
            };
            if (xFirst) {
                stepAxis(true);
                stepAxis(false);
            } else {
                stepAxis(false);
                stepAxis(true);
            }
        }
    }

    bool solderPair(Pad a, Pad b) {
        if (!validPad(a) || !validPad(b) || a == b || a.board != b.board) {
            return false;
        }
        const Link link = canonical({a, b});
        if (containsLink(traces, link)) {
            return false;
        }
        const PinRef aRef = pinAt(a);
        const PinRef bRef = pinAt(b);
        if (aRef == bRef) {
            return false;
        }
        desk.solder(aRef, bRef);
        traces.push_back(link);
        return true;
    }

    void connectDefaultCircuit() {
        // M0 UART firmware heartbeat drives a real series resistor and indicator LED.
        addPath({{0, 4, 7}, {0, 4, 8}, {0, 6, 8}, {0, 6, 10}}, true);
        addPath({{0, 10, 10}, {0, 10, 11}, {0, 13, 11}}, false);
        // LED return joins the button's ground trace on row 12, staying clear of GPIO1 at (5,7).
        addPath({{0, 14, 11}, {0, 14, 12}}, false);

        // HOLD buttons are active-low on GPIO1 with explicit pull-ups.
        addPath({{0, 2, 10}, {0, 2, 6}, {0, 5, 6}, {0, 5, 7}}, true);
        addPath({{0, 4, 10}, {0, 4, 12}, {0, 18, 12}, {0, 18, 10}}, false);
        addPath({{1, 14, 10}, {1, 14, 8}}, false);
        addPath({{1, 16, 10}, {1, 19, 10}, {1, 19, 11}}, true);

        // DSP1 RUN lamp is GPIO0 -> 220 ohm resistor -> LED -> GND.
        addPath({{1, 6, 8}, {1, 6, 11}}, false);
        addPath({{1, 10, 11}, {1, 18, 11}}, true);
        addPath({{1, 19, 11}, {1, 19, 13}, {1, 3, 13}, {1, 3, 11}}, false);

        // The scope OLED is wired to the DSP1 SPI0 signals.
        addPath({{1, 8, 2}, {1, 8, 0}}, false);
        addPath({{1, 9, 2}, {1, 9, 0}}, false);
        addPath({{1, 10, 2}, {1, 10, 0}}, false);

        for (const Link wire : makeDefaultWires()) {
            const PinRef a = pinAt(wire.from);
            const PinRef b = pinAt(wire.to);
            desk.connect(a, b);
            wires.push_back(canonical(wire));
        }
    }

    void refreshSnapshots() {
        for (auto& component : components) {
            if (component.kind == "led") {
                component.lit = desk.led(component.id).lit;
            } else if (component.kind == "button") {
                component.pressed = desk.button(component.id).pressed;
            }
        }
        oled = desk.oled("oled-dsp1").framebuffer;
    }

    bool removeComponent(std::string_view id) {
        const auto component = std::find_if(components.begin(), components.end(),
                                            [id](const ComponentPlacement& entry) {
                                                return entry.id == id;
                                            });
        if (component == components.end() ||
            (component->kind != "led" && component->kind != "resistor" &&
             component->kind != "button")) {
            return false;
        }
        const std::string ownedId = component->id;
        const auto touches = [this, &ownedId](Link link) {
            const auto a = existingPinAt(link.from);
            const auto b = existingPinAt(link.to);
            return (a && a->device == ownedId) || (b && b->device == ownedId);
        };
        std::erase_if(traces, touches);
        std::erase_if(wires, touches);
        std::erase_if(solderPads, [this, &ownedId](Pad pad) {
            const auto owner = componentLeadOwners.find(pad);
            return owner != componentLeadOwners.end() && owner->second == ownedId;
        });
        for (auto it = componentSolderBases.begin(); it != componentSolderBases.end();) {
            const auto owner = componentLeadOwners.find(it->first);
            if (owner != componentLeadOwners.end() && owner->second == ownedId) {
                it = componentSolderBases.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = componentLeads.begin(); it != componentLeads.end();) {
            const auto owner = componentLeadOwners.find(it->first);
            if (owner != componentLeadOwners.end() && owner->second == ownedId) {
                componentLeadOwners.erase(owner);
                it = componentLeads.erase(it);
            } else {
                ++it;
            }
        }
        desk.removeComponent(ownedId);
        components.erase(component);
        refreshSnapshots();
        return true;
    }
};

Circuit::Circuit(std::span<const std::uint8_t> m0Firmware,
                 std::span<const std::uint8_t> dsp1Firmware)
    : impl_(std::make_unique<Impl>(m0Firmware, dsp1Firmware)) {}
Circuit::~Circuit() = default;

void Circuit::step(std::uint32_t quanta) {
    impl_->desk.step(quanta);
    impl_->refreshSnapshots();
}

bool Circuit::place(std::string_view kind, std::uint8_t board, GridPoint center,
                    std::uint8_t quarterTurns) {
    if (board >= kBoardCount ||
        (kind != "led" && kind != "resistor" && kind != "button")) {
        return false;
    }
    ComponentPlacement component{"", std::string(kind), board, center,
                                 static_cast<std::uint8_t>(quarterTurns % 4U)};
    const auto leads = twoLeadPads(component);
    if (!leads || !validPad((*leads)[0]) || !validPad((*leads)[1]) ||
        impl_->componentLeadOwners.contains((*leads)[0]) ||
        impl_->componentLeadOwners.contains((*leads)[1])) {
        return false;
    }

    const std::string id = std::string(kind) + "-" + std::to_string(impl_->nextComponentId++);
    if (kind == "led") {
        impl_->desk.addLed(id);
    } else if (kind == "resistor") {
        impl_->desk.addResistor(id, kDefaultResistanceOhms);
    } else {
        impl_->desk.addButton(id);
    }
    component.id = id;
    impl_->registerComponentLead((*leads)[0], {id, Pin::A}, id);
    impl_->registerComponentLead((*leads)[1], {id, Pin::B}, id);
    impl_->components.push_back(std::move(component));
    impl_->refreshSnapshots();
    return true;
}

bool Circuit::removeComponent(std::string_view id) {
    return impl_->removeComponent(id);
}

bool Circuit::solderPad(Pad pad) {
    if (!validPad(pad) ||
        std::find(impl_->solderPads.begin(), impl_->solderPads.end(), pad) !=
            impl_->solderPads.end()) {
        return false;
    }
    const auto lead = impl_->componentLeads.find(pad);
    if (lead != impl_->componentLeads.end()) {
        const PinRef base = impl_->basePadAt(pad);
        if (base != lead->second) {
            impl_->desk.solder(lead->second, base);
            impl_->componentSolderBases.emplace(pad, base);
        }
    } else {
        (void)impl_->basePadAt(pad);
    }
    impl_->solderPads.push_back(pad);
    return true;
}

bool Circuit::desolderPad(Pad pad) {
    const auto found = std::find(impl_->solderPads.begin(), impl_->solderPads.end(), pad);
    if (found == impl_->solderPads.end()) {
        return false;
    }
    if (const auto base = impl_->componentSolderBases.find(pad);
        base != impl_->componentSolderBases.end()) {
        if (const auto lead = impl_->componentLeads.find(pad);
            lead != impl_->componentLeads.end()) {
            impl_->desk.desolder(lead->second, base->second);
        }
        impl_->componentSolderBases.erase(base);
    }
    impl_->solderPads.erase(found);
    return true;
}

bool Circuit::solder(Pad a, Pad b) {
    return impl_->solderPair(a, b);
}

bool Circuit::desolder(Pad a, Pad b) {
    if (!validPad(a) || !validPad(b) || a == b || a.board != b.board) {
        return false;
    }
    const Link key = canonical({a, b});
    const auto found = std::find_if(impl_->traces.begin(), impl_->traces.end(),
                                    [&key](const Link& entry) {
                                        return canonical(entry) == key;
                                    });
    if (found == impl_->traces.end()) {
        return false;
    }
    const PinRef aRef = impl_->pinAt(a);
    const PinRef bRef = impl_->pinAt(b);
    impl_->desk.desolder(aRef, bRef);
    impl_->traces.erase(found);
    return true;
}

bool Circuit::connect(Pad a, Pad b) {
    if (!validPad(a) || !validPad(b) || a == b) {
        return false;
    }
    const Link link = canonical({a, b});
    if (impl_->containsLink(impl_->wires, link)) {
        return false;
    }
    const PinRef aRef = impl_->pinAt(a);
    const PinRef bRef = impl_->pinAt(b);
    if (aRef == bRef) {
        return false;
    }
    impl_->desk.connect(aRef, bRef);
    impl_->wires.push_back(link);
    return true;
}

bool Circuit::disconnect(Pad a, Pad b) {
    if (!validPad(a) || !validPad(b) || a == b) {
        return false;
    }
    const Link key = canonical({a, b});
    const auto found = std::find_if(impl_->wires.begin(), impl_->wires.end(),
                                    [&key](const Link& entry) {
                                        return canonical(entry) == key;
                                    });
    if (found == impl_->wires.end()) {
        return false;
    }
    const PinRef aRef = impl_->pinAt(a);
    const PinRef bRef = impl_->pinAt(b);
    impl_->desk.disconnect(aRef, bRef);
    impl_->wires.erase(found);
    return true;
}

bool Circuit::pressButton(std::string_view id) {
    const auto found = std::find_if(impl_->components.begin(), impl_->components.end(),
                                    [id](const ComponentPlacement& c) {
                                        return c.id == id && c.kind == "button";
                                    });
    if (found == impl_->components.end()) {
        return false;
    }
    impl_->desk.pressButton(id);
    impl_->refreshSnapshots();
    return true;
}

bool Circuit::releaseButton(std::string_view id) {
    const auto found = std::find_if(impl_->components.begin(), impl_->components.end(),
                                    [id](const ComponentPlacement& c) {
                                        return c.id == id && c.kind == "button";
                                    });
    if (found == impl_->components.end()) {
        return false;
    }
    impl_->desk.releaseButton(id);
    impl_->refreshSnapshots();
    return true;
}

bool Circuit::setPowered(std::uint8_t boardIndex, bool powered) {
    if (boardIndex >= kBoardCount) {
        return false;
    }
    impl_->desk.setPowered(boardId(boardIndex), powered);
    impl_->refreshSnapshots();
    return true;
}

std::optional<PinRef> Circuit::pinAt(Pad pad) {
    if (!validPad(pad)) {
        return std::nullopt;
    }
    return impl_->pinAt(pad);
}

std::optional<PinSnapshot> Circuit::inspect(Pad pad) {
    const auto pin = pinAt(pad);
    if (!pin) {
        return std::nullopt;
    }
    return impl_->desk.inspect(*pin);
}

std::optional<NetSnapshot> Circuit::inspectNet(Pad pad) {
    const auto pin = pinAt(pad);
    if (!pin) {
        return std::nullopt;
    }
    return impl_->desk.inspectNet(*pin);
}

std::vector<float> Circuit::pinSamples(Pad pad, std::size_t maxSamples) {
    const auto pin = pinAt(pad);
    return pin ? impl_->desk.pinSamples(*pin, maxSamples) : std::vector<float>{};
}

std::vector<float> Circuit::adcSamples(std::uint8_t boardIndex, unsigned channel,
                                       std::size_t maxSamples) const {
    return impl_->desk.adcSamples(boardId(boardIndex), channel, maxSamples);
}

BoardSnapshot Circuit::board(std::uint8_t index) const {
    return impl_->desk.board(boardId(index));
}

LedSnapshot Circuit::led(std::string_view id) const {
    return impl_->desk.led(id);
}

OledSnapshot Circuit::oled(std::string_view id) const {
    return impl_->desk.oled(id);
}

ButtonSnapshot Circuit::button(std::string_view id) const {
    return impl_->desk.button(id);
}

const std::vector<ComponentPlacement>& Circuit::components() const noexcept {
    return impl_->components;
}

const std::vector<Link>& Circuit::traces() const noexcept {
    return impl_->traces;
}

const std::vector<Link>& Circuit::wires() const noexcept {
    return impl_->wires;
}

const std::vector<Pad>& Circuit::solderPads() const noexcept {
    return impl_->solderPads;
}

std::span<const std::uint8_t> Circuit::oledFramebuffer() const noexcept {
    return impl_->oled;
}

} // namespace bitling::workbench
