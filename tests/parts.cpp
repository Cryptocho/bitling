#include "sim/parts.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

using namespace bitling::sim::parts;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

bool near(double actual, double expected, double tolerance = 1.0e-5) {
    return std::abs(actual - expected) <= tolerance;
}

template <typename Exception, typename Action>
void requireThrows(Action action, const std::string& message) {
    try {
        action();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error(message);
}

float level(bool high) { return high ? kLogicHighVoltage : 0.0F; }

void testLogicGates() {
    require(!logicHigh(1.64F) && logicHigh(1.65F),
            "digital input threshold is wrong");
    require(!logicHigh(std::numeric_limits<float>::quiet_NaN()),
            "NaN should not be a digital high");

    constexpr std::array<LogicGate, 6> gates{
        LogicGate::And, LogicGate::Or,  LogicGate::Xor,
        LogicGate::Nand, LogicGate::Nor, LogicGate::Not,
    };
    constexpr std::array<std::array<bool, 3>, 4> cases{{
        {false, false, false},
        {false, true, false},
        {true, false, false},
        {true, true, true},
    }};
    for (const auto& test : cases) {
        const bool a = test[0];
        const bool b = test[1];
        const std::array<bool, 6> expected{
            a && b, a || b, a != b, !(a && b), !(a || b), !a,
        };
        for (std::size_t i = 0; i < gates.size(); ++i) {
            const float actual =
                logicGateVoltage(gates[i], level(a), level(b));
            require(actual == level(expected[i]),
                    "logic gate truth table mismatch");
        }
    }
}

void testShiftRegister595() {
    ShiftRegister595 reg;
    require(reg.outputBits() == 0 && reg.parallelOutputs() == 0,
            "595 should start with deterministic zero outputs");

    constexpr std::uint8_t pattern = 0xA5;
    for (int bit = 7; bit >= 0; --bit) {
        const float data = level((pattern & (1U << bit)) != 0);
        reg.sample(data, 0.0F, 0.0F, kLogicHighVoltage, 0.0F);
        reg.sample(data, kLogicHighVoltage, 0.0F, kLogicHighVoltage, 0.0F);
        reg.sample(data, 0.0F, 0.0F, kLogicHighVoltage, 0.0F);
    }
    require(reg.serialOut(), "595 QH' did not expose the shift-register MSB");
    require(reg.outputBits() == 0,
            "595 shift clocks changed the output latch without RCLK");

    reg.sample(0.0F, 0.0F, 0.0F, kLogicHighVoltage, 0.0F);
    reg.sample(0.0F, 0.0F, kLogicHighVoltage, kLogicHighVoltage, 0.0F);
    require(reg.outputBits() == pattern &&
                reg.parallelOutputs() == pattern,
            "595 RCLK did not copy the shift register to its outputs");

    reg.sample(0.0F, 0.0F, 0.0F, kLogicHighVoltage,
               kLogicHighVoltage);
    require(!reg.parallelOutputs(),
            "595 /OE high should release the parallel outputs");
    require(reg.outputBits() == pattern,
            "595 /OE changed the output latch contents");

    reg.sample(0.0F, 0.0F, 0.0F, 0.0F, 0.0F);
    require(!reg.serialOut() && reg.outputBits() == pattern,
            "/SRCLR should clear only the shift register");
    reg.sample(0.0F, 0.0F, kLogicHighVoltage, 0.0F, 0.0F);
    require(reg.outputBits() == 0,
            "595 did not latch the cleared shift-register value");
}

void testQuadratureEncoderBothDirections() {
    constexpr std::array<EncoderContacts, 4> clockwise{{
        {true, false}, {true, true}, {false, true}, {false, false},
    }};
    constexpr std::array<EncoderContacts, 4> counterClockwise{{
        {false, true}, {true, true}, {true, false}, {false, false},
    }};

    QuadratureEncoder encoder;
    require(encoder.contacts() == EncoderContacts{},
            "encoder should start at the detent state");
    encoder.rotate(1);
    for (const EncoderContacts expected : clockwise) {
        require(encoder.sample() == expected,
                "clockwise encoder transition was wrong");
    }
    encoder.rotate(-1);
    for (const EncoderContacts expected : counterClockwise) {
        require(encoder.sample() == expected,
                "counter-clockwise encoder transition was wrong");
    }
    encoder.rotate(0);
    require(encoder.sample() == EncoderContacts{},
            "zero encoder motion changed the contact state");
}

void testToggleAndRegulator() {
    require(!controlOn(0.49F) && controlOn(0.5F) && controlOn(1.0F),
            "normalized switch threshold is wrong");
    require(!controlOn(std::numeric_limits<float>::quiet_NaN()),
            "non-finite normalized switch value should be off");

    ToggleSwitch toggle;
    require(!toggle.on() && !toggle.contactsClosed(),
            "toggle should start open");
    toggle.setPosition(0.5F);
    require(toggle.on() && toggle.contactsClosed(),
            "toggle on-state did not close its contacts");
    toggle.setPosition(0.49F);
    require(!toggle.contactsClosed(),
            "toggle off-state did not open its contacts");
    toggle.setOn(true);
    require(toggle.contactsClosed(),
            "direct toggle state update did not close its contacts");

    const RegulatorRails off = regulatorRails(false);
    require(off.groundVoltage == 0.0F && !off.fiveVolt && !off.threeVolt3,
            "disabled regulator should keep ground common and release both rails");
    const RegulatorRails on = regulatorRails(true);
    require(on.groundVoltage == 0.0F && on.fiveVolt == 5.0F &&
                on.threeVolt3 == kLogicHighVoltage,
            "enabled regulator did not drive its 5V and 3.3V rails");
}

void testDiodePolarityAndThreshold() {
    require(diodeConducts(0.701F, 0.0F),
            "forward-biased silicon diode should conduct");
    require(!diodeConducts(0.7F, 0.0F),
            "diode should not conduct below its branch threshold");
    require(!diodeConducts(0.0F, 3.3F),
            "reverse-biased diode should not conduct");
}

void testCapacitorUsesSampleDt() {
    constexpr double dt = 1.0 / 96'000.0;
    constexpr double capacitance = 1.0e-6;
    constexpr double sourceResistance = 1'000.0;
    constexpr double inputVoltage = 3.3;
    constexpr double sourceConductance = 1.0 / sourceResistance;

    Capacitor capacitor(capacitance);
    const auto first = capacitor.companion(dt);
    require(near(first.conductanceSiemens, capacitance / dt),
            "capacitor companion did not use the supplied sample dt");
    require(first.memoryVoltage == 0.0F,
            "new capacitor should start uncharged");

    // Solve the one-resistor RC network with the companion branch a Desk
    // sample at a time: Gs*Vin + Gc*Vmemory = (Gs + Gc)*Vnode.
    for (unsigned sample = 0; sample < 96; ++sample) {
        const auto branch = capacitor.companion(dt);
        const double nodeVoltage =
            (sourceConductance * inputVoltage +
             branch.conductanceSiemens * branch.memoryVoltage) /
            (sourceConductance + branch.conductanceSiemens);
        capacitor.sample(static_cast<float>(nodeVoltage));
    }
    require(capacitor.voltage() > 1.9F && capacitor.voltage() < 2.2F,
            "RC charge did not evolve on the 96kHz sample timebase");
    require(near(capacitor.companion(dt * 2.0).conductanceSiemens,
                 capacitance / (dt * 2.0)),
            "capacitor companion ignored a changed sample dt");

    requireThrows<std::invalid_argument>(
        [] { Capacitor invalid(0.0); },
        "zero capacitance should be rejected");
    requireThrows<std::invalid_argument>(
        [&] { (void)capacitor.companion(0.0); },
        "zero sample dt should be rejected");
    requireThrows<std::invalid_argument>(
        [&] { capacitor.sample(std::numeric_limits<float>::infinity()); },
        "non-finite capacitor voltage should be rejected");
}

void testRgbChannelsShareCathodeButKeepSeparateCurrents() {
    const RgbLedSample sample{{4.0F, 0.0F, 2.5F}, 0.2F};
    require(sample.currentMa(RgbChannel::Red) == 4.0F &&
                sample.currentMa(RgbChannel::Green) == 0.0F &&
                sample.currentMa(RgbChannel::Blue) == 2.5F,
            "RGB channel currents were not kept independent");
    require(sample.totalCurrentMa() == 6.5F,
            "RGB total current did not sum the three diode branches");
    require(sample.commonCathodeVoltage == 0.2F,
            "RGB channels did not report their shared cathode voltage");
}

}  // namespace

int main() try {
    testLogicGates();
    testShiftRegister595();
    testQuadratureEncoderBothDirections();
    testToggleAndRegulator();
    testDiodePolarityAndThreshold();
    testCapacitorUsesSampleDt();
    testRgbChannelsShareCathodeButKeepSeparateCurrents();
    std::cout << "parts tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "parts tests failed: " << error.what() << '\n';
    return 1;
}
