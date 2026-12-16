#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace bitling;
using bitling::sim::parts::LogicGate;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

bool near(float actual, float expected, float tolerance = 0.02F) {
    return std::abs(actual - expected) <= tolerance;
}

std::string poweredM0(Desk& desk, const std::string& id = "mcu") {
    const std::string board = desk.addBoard(id, Chip::M0);
    constexpr std::array<std::uint8_t, 4> loop{0x6f, 0x00, 0x00, 0x00};
    desk.flash(board, loop);
    return board;
}

std::vector<float> samples(float value) {
    return std::vector<float>(kSamplesPerQuantum, value);
}

void queue(Desk& desk, const PinRef& pin, float value) {
    const auto block = samples(value);
    desk.queueAnalogSamples(pin, block);
}

void testResistorDiodeCurrentAndShortFault() {
    Desk desk;
    const std::string board = poweredM0(desk);
    const std::string resistor = desk.addResistor("R1", 1'000.0F);
    const std::string diode = desk.addDiode("D1");
    desk.connect({board, Pin::Vcc}, {resistor, Pin::A});
    desk.connect({resistor, Pin::B}, {diode, Pin::A});
    desk.connect({diode, Pin::K}, {board, Pin::Gnd});
    desk.step();

    const float source = desk.inspect({board, Pin::Vcc}).voltage;
    const float anode = desk.inspect({diode, Pin::A}).voltage;
    const float cathode = desk.inspect({diode, Pin::K}).voltage;
    const float resistorCurrentMa = (source - anode) / 1'000.0F * 1'000.0F;
    const float diodeCurrentMa = (anode - cathode - 0.7F) * 1'000.0F;
    require(near(source, 3.3F) && near(cathode, 0.0F),
            "regulator board rails were not resolved");
    require(anode > 0.69F && anode < 0.72F,
            "forward diode did not clamp near its forward drop");
    require(resistorCurrentMa > 2.4F && resistorCurrentMa < 2.8F &&
                near(resistorCurrentMa, diodeCurrentMa, 0.08F),
            "series resistor and diode currents do not agree");

    Desk reverse;
    const std::string reverseBoard = poweredM0(reverse);
    const auto reverseResistor = reverse.addResistor("R1", 1'000.0F);
    const auto reverseDiode = reverse.addDiode("D1");
    reverse.connect({reverseBoard, Pin::Vcc}, {reverseResistor, Pin::A});
    reverse.connect({reverseResistor, Pin::B}, {reverseDiode, Pin::K});
    reverse.connect({reverseDiode, Pin::A}, {reverseBoard, Pin::Gnd});
    reverse.step();
    require(reverse.inspect({reverseDiode, Pin::K}).voltage > 3.2F &&
                reverse.inspect({reverseDiode, Pin::A}).voltage < 0.1F,
            "reverse-biased diode passed current");
    require(std::abs(reverse.inspect({reverseResistor, Pin::B}).voltage -
                     reverse.inspect({reverseResistor, Pin::A}).voltage) <
                0.01F,
            "reverse-biased diode caused a resistor voltage drop");

    Desk shorted;
    const std::string shortBoard = poweredM0(shorted);
    shorted.connect({shortBoard, Pin::Vcc}, {shortBoard, Pin::Gnd});
    shorted.step();
    require(shorted.board(shortBoard).electrical_fault == NetFault::ShortCircuit,
            "strong supply short did not trip board protection");
    require(shorted.inspect({shortBoard, Pin::Vcc}).fault ==
                NetFault::ShortCircuit,
            "short fault was not retained on the resolved net");
}

void testCapacitorBackwardEulerUsesSampleDt() {
    Desk desk;
    const std::string board = poweredM0(desk);
    const auto resistor = desk.addResistor("R1", 1'000.0F);
    const auto capacitor = desk.addCapacitor("C1");
    desk.connect({board, Pin::Vcc}, {resistor, Pin::A});
    desk.connect({resistor, Pin::B}, {capacitor, Pin::Plus});
    desk.connect({capacitor, Pin::Minus}, {board, Pin::Gnd});
    desk.step();

    const auto voltage = desk.pinSamples({capacitor, Pin::Plus});
    require(voltage.size() == kSamplesPerQuantum,
            "capacitor did not publish each solved sample");
    const float finalVoltage = voltage.back();
    const float resistorCurrentMa = (3.3F - finalVoltage) / 1'000.0F * 1'000.0F;
    const float capacitorCurrentMa =
        1.0e-6F * static_cast<float>(kSampleRateHz) *
        (voltage.back() - voltage[voltage.size() - 2]) * 1'000.0F;
    require(finalVoltage > 1.4F && finalVoltage < 1.9F,
            "1uF RC charge did not evolve at the 96kHz sample rate");
    require(resistorCurrentMa > 1.3F && resistorCurrentMa < 2.0F &&
                near(resistorCurrentMa, capacitorCurrentMa, 0.04F),
            "capacitor companion current does not match the series resistor");
}

void testGateAnalogThresholdAndInputImpedance() {
    Desk desk;
    const std::string board = poweredM0(desk);
    const auto resistor = desk.addResistor("R1", 10'000.0F);
    const auto gate = desk.addLogicGate("NOT1", LogicGate::Not);
    desk.connect({board, Pin::Vcc}, {resistor, Pin::A});
    desk.connect({resistor, Pin::B}, {gate, Pin::A});
    desk.setPull({gate, Pin::A}, Pull::Down);
    desk.step();

    const float dividedInput = desk.inspect({gate, Pin::A}).voltage;
    require(near(dividedInput, 3.0F, 0.04F),
            "logic input impedance changed the 10k/100k analog divider");
    require(desk.inspect({gate, Pin::Y}).voltage < 0.1F,
            "NOT gate did not invert an analog high input");

    queue(desk, {gate, Pin::A}, 1.4F);
    desk.step();
    require(desk.inspect({gate, Pin::A}).voltage < 1.65F &&
                desk.inspect({gate, Pin::Y}).voltage > 3.2F,
            "analog input below threshold was not read as logic low");
    queue(desk, {gate, Pin::A}, 2.2F);
    desk.step();
    require(desk.inspect({gate, Pin::A}).voltage > 1.65F &&
                desk.inspect({gate, Pin::Y}).voltage < 0.1F,
            "analog input above threshold was not read as logic high");

    Desk conflict;
    const auto conflictBoard = poweredM0(conflict);
    queue(conflict, {conflictBoard, Pin::Vcc}, 0.0F);
    conflict.step();
    require(conflict.board(conflictBoard).electrical_fault ==
                NetFault::ShortCircuit,
            "analog strong input did not conflict with the physical Vcc driver");
}

void testToggleAndQuadratureContactsAreWireable() {
    Desk desk;
    const std::string board = poweredM0(desk);
    const auto toggle = desk.addToggle("SW1");
    desk.connect({board, Pin::Vcc}, {toggle, Pin::A});
    desk.connect({toggle, Pin::B}, {board, Pin::Gpio0});
    desk.setPull({board, Pin::Gpio0}, Pull::Down);
    desk.step();
    require(desk.inspect({board, Pin::Gpio0}).voltage < 0.1F,
            "open toggle connected its contacts");
    desk.setToggle(toggle, true);
    desk.step();
    require(desk.inspect({board, Pin::Gpio0}).voltage > 3.2F,
            "closed toggle did not connect its two leads");
    desk.setToggle(toggle, false);
    desk.step();
    require(desk.inspect({board, Pin::Gpio0}).voltage < 0.1F,
            "opening toggle did not disconnect its leads");

    Desk encoderDesk;
    const std::string encoderBoard = poweredM0(encoderDesk);
    const auto encoder = encoderDesk.addQuadratureEncoder("ENC1");
    encoderDesk.connect({encoderBoard, Pin::Gpio0}, {encoder, Pin::A});
    encoderDesk.connect({encoderBoard, Pin::Gpio1}, {encoder, Pin::B});
    encoderDesk.connect({encoder, Pin::Common}, {encoderBoard, Pin::Gnd});
    encoderDesk.setPull({encoderBoard, Pin::Gpio0}, Pull::Up);
    encoderDesk.setPull({encoderBoard, Pin::Gpio1}, Pull::Up);
    encoderDesk.rotateEncoder(encoder, 1);
    encoderDesk.step();

    const auto a = encoderDesk.pinSamples({encoderBoard, Pin::Gpio0});
    const auto b = encoderDesk.pinSamples({encoderBoard, Pin::Gpio1});
    require(a.size() == kSamplesPerQuantum && b.size() == kSamplesPerQuantum,
            "encoder contact transitions were not sampled");
    const std::array<float, 5> expectedA{3.3F, 0.0F, 0.0F, 3.3F, 3.3F};
    const std::array<float, 5> expectedB{3.3F, 3.3F, 0.0F, 0.0F, 3.3F};
    for (std::size_t sample = 0; sample < expectedA.size(); ++sample) {
        require(near(a[sample], expectedA[sample], 0.01F) &&
                    near(b[sample], expectedB[sample], 0.01F),
                "clockwise encoder A/B Gray-code sequence was wrong");
    }
}

void testPowered595ShiftLatchAndOutputEnable() {
    Desk desk;
    const std::string board = poweredM0(desk);
    const auto chip = desk.addShiftRegister595("U1");
    const std::array<Pin, 16> contacts{
        Pin::Contact0, Pin::Contact1, Pin::Contact2, Pin::Contact3,
        Pin::Contact4, Pin::Contact5, Pin::Contact6, Pin::Contact7,
        Pin::Contact8, Pin::Contact9, Pin::Contact10, Pin::Contact11,
        Pin::Contact12, Pin::Contact13, Pin::Contact14, Pin::Contact15,
    };
    desk.connect({board, Pin::Vcc}, {chip, contacts[15]});
    desk.connect({board, Pin::Gnd}, {chip, contacts[7]});

    constexpr std::uint8_t pattern = 0xA5;
    auto serial = samples(0.0F);
    auto shiftClock = samples(0.0F);
    auto latchClock = samples(0.0F);
    auto clearN = samples(3.3F);
    auto outputEnableN = samples(0.0F);
    for (int bit = 7, edge = 0; bit >= 0; --bit, ++edge) {
        const std::size_t start = 1U + static_cast<std::size_t>(edge) * 3U;
        const float data = ((pattern >> bit) & 1U) ? 3.3F : 0.0F;
        serial[start] = data;
        serial[start + 1] = data;
        serial[start + 2] = data;
        shiftClock[start + 1] = 3.3F;
    }
    latchClock[25] = 3.3F;
    desk.queueAnalogSamples({chip, contacts[13]}, serial);
    desk.queueAnalogSamples({chip, contacts[10]}, shiftClock);
    desk.queueAnalogSamples({chip, contacts[11]}, latchClock);
    desk.queueAnalogSamples({chip, contacts[9]}, clearN);
    desk.queueAnalogSamples({chip, contacts[12]}, outputEnableN);
    desk.step();

    require(desk.inspect({chip, contacts[14]}).voltage > 3.2F &&
                desk.inspect({chip, contacts[0]}).voltage < 0.1F &&
                desk.inspect({chip, contacts[6]}).voltage > 3.2F &&
                desk.inspect({chip, contacts[8]}).voltage > 3.2F,
            "595 did not shift/latch QA..QH and QH' through real nets");

    desk.setPull({chip, contacts[14]}, Pull::Down);
    queue(desk, {chip, contacts[13]}, 0.0F);
    queue(desk, {chip, contacts[10]}, 0.0F);
    queue(desk, {chip, contacts[11]}, 0.0F);
    queue(desk, {chip, contacts[9]}, 3.3F);
    queue(desk, {chip, contacts[12]}, 3.3F);
    desk.step();
    require(desk.inspect({chip, contacts[14]}).voltage < 0.1F &&
                !desk.inspect({chip, contacts[14]}).floating,
            "595 /OE high did not release QA to an external pull-down");
    require(desk.inspect({chip, contacts[8]}).voltage > 3.2F,
            "595 QH' was incorrectly disabled by /OE");
}

void testRegulatorRailsHiZAndShortFault() {
    Desk desk;
    const auto regulator = desk.addRegulator("PS1");
    desk.step();
    const auto off = desk.regulator(regulator);
    require(off.five_volt.floating && off.three_volt3.floating,
            "disabled regulator should leave both rails HiZ");

    desk.setRegulatorEnabled(regulator, true);
    desk.step();
    const auto on = desk.regulator(regulator);
    require(near(on.five_volt.voltage, 5.0F, 0.001F) &&
                near(on.three_volt3.voltage, 3.3F, 0.001F) &&
                !on.five_volt.floating && !on.three_volt3.floating,
            "enabled regulator did not resolve independent 5V/3.3V rails");
    desk.setRegulatorEnabled(regulator, false);
    desk.step();
    const auto released = desk.regulator(regulator);
    require(released.five_volt.floating && released.three_volt3.floating,
            "regulator off did not release both positive rails");

    Desk shorted;
    const auto shortRegulator = shorted.addRegulator("PS1");
    shorted.setRegulatorEnabled(shortRegulator, true);
    shorted.connect({shortRegulator, Pin::V5},
                    {shortRegulator, Pin::Vcc});
    shorted.step();
    const auto faulted = shorted.regulator(shortRegulator);
    require(faulted.five_volt.fault == NetFault::ShortCircuit &&
                faulted.three_volt3.fault == NetFault::ShortCircuit,
            "shorting regulator outputs did not fault both resolved terminals");
}

void testRgbChannelsUseIndependentLedBranches() {
    Desk safe;
    const auto board = poweredM0(safe);
    const auto rgb = safe.addRgbLed("LED1");
    const auto redResistor = safe.addResistor("RR", 1'000.0F);
    const auto greenResistor = safe.addResistor("RG", 220.0F);
    safe.connect({board, Pin::Vcc}, {redResistor, Pin::A});
    safe.connect({redResistor, Pin::B}, {rgb, Pin::R});
    safe.connect({board, Pin::Vcc}, {greenResistor, Pin::A});
    safe.connect({greenResistor, Pin::B}, {rgb, Pin::G});
    safe.connect({rgb, Pin::K}, {board, Pin::Gnd});
    safe.step();
    const auto lit = safe.rgbLed(rgb);
    require(lit.current_ma[0] > 1.2F && lit.current_ma[0] < 1.4F &&
                lit.current_ma[1] > 5.5F && lit.current_ma[1] < 6.2F &&
                lit.current_ma[2] == 0.0F,
            "RGB channel current did not follow its own series resistor");
    require(lit.brightness[0] > 0.0F && lit.brightness[1] > lit.brightness[0] &&
                lit.common_cathode_voltage < 0.1F,
            "RGB current/brightness or shared cathode sample was wrong");

    Desk faultedDesk;
    const auto faultBoard = poweredM0(faultedDesk);
    const auto faultRgb = faultedDesk.addRgbLed("LED1");
    const auto greenLimiter = faultedDesk.addResistor("RG", 1'000.0F);
    faultedDesk.connect({faultBoard, Pin::Vcc}, {faultRgb, Pin::R});
    faultedDesk.connect({faultBoard, Pin::Vcc}, {greenLimiter, Pin::A});
    faultedDesk.connect({greenLimiter, Pin::B}, {faultRgb, Pin::G});
    faultedDesk.connect({faultRgb, Pin::K}, {faultBoard, Pin::Gnd});
    faultedDesk.step();
    const auto faulted = faultedDesk.rgbLed(faultRgb);
    require(faulted.faulted[0] && !faulted.faulted[1] &&
                !faulted.faulted[2] && faulted.current_ma[0] == 0.0F &&
                faulted.current_ma[1] > 1.2F,
            "RGB overcurrent did not open only the faulted die");
}

void testRestoredLedFaultsStayOpenUntilReplacement() {
    Desk desk;
    const auto board = poweredM0(desk);
    const auto led = desk.addLed("LED1");
    desk.connect({board, Pin::Vcc}, {led, Pin::A});
    desk.connect({led, Pin::B}, {board, Pin::Gnd});
    desk.restoreLedFault(led);
    desk.step();
    const auto restored = desk.led(led);
    require(restored.fault == ComponentFault::Overcurrent &&
                restored.current_ma == 0.0F && restored.smoke_events == 0,
            "restored LED fault replayed smoke or current");

    desk.removeComponent(led);
    const auto resistor = desk.addResistor("R1", 220.0F);
    const auto replacement = desk.addLed(led);
    desk.connect({board, Pin::Vcc}, {resistor, Pin::A});
    desk.connect({resistor, Pin::B}, {replacement, Pin::A});
    desk.connect({replacement, Pin::B}, {board, Pin::Gnd});
    desk.step();
    const auto healthyReplacement = desk.led(replacement);
    require(!healthyReplacement.fault && healthyReplacement.current_ma > 5.0F &&
                healthyReplacement.smoke_events == 0,
            "physical LED replacement inherited its predecessor's fault");

    Desk rgbDesk;
    const auto rgbBoard = poweredM0(rgbDesk);
    const auto rgb = rgbDesk.addRgbLed("RGB1");
    const auto greenResistor = rgbDesk.addResistor("RG", 1'000.0F);
    rgbDesk.connect({rgbBoard, Pin::Vcc}, {rgb, Pin::R});
    rgbDesk.connect({rgbBoard, Pin::Vcc}, {greenResistor, Pin::A});
    rgbDesk.connect({greenResistor, Pin::B}, {rgb, Pin::G});
    rgbDesk.connect({rgbBoard, Pin::Vcc}, {rgb, Pin::B});
    rgbDesk.connect({rgb, Pin::K}, {rgbBoard, Pin::Gnd});
    rgbDesk.restoreRgbLedFaults(rgb, {true, false, true});
    rgbDesk.step();
    const auto restoredRgb = rgbDesk.rgbLed(rgb);
    require(restoredRgb.faulted[0] && !restoredRgb.faulted[1] &&
                restoredRgb.faulted[2] && restoredRgb.current_ma[0] == 0.0F &&
                restoredRgb.current_ma[1] > 1.2F &&
                restoredRgb.current_ma[2] == 0.0F,
            "restored RGB channel latches were not independently open");
}

void testNoNewPartsAreRequired() {
    Desk empty;
    empty.step(2);
    require(empty.connections().empty(),
            "empty Desk created synthetic component connections");
}

}  // namespace

int main() try {
    testResistorDiodeCurrentAndShortFault();
    testCapacitorBackwardEulerUsesSampleDt();
    testGateAnalogThresholdAndInputImpedance();
    testToggleAndQuadratureContactsAreWireable();
    testPowered595ShiftLatchAndOutputEnable();
    testRegulatorRailsHiZAndShortFault();
    testRgbChannelsUseIndependentLedBranches();
    testRestoredLedFaultsStayOpenUntilReplacement();
    testNoNewPartsAreRequired();
    std::cout << "desk parts integration tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "desk parts integration tests failed: " << error.what()
              << '\n';
    return 1;
}
