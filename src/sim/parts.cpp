#include "sim/parts.hpp"

#include <array>
#include <cmath>
#include <stdexcept>

namespace bitling::sim::parts {

bool logicHigh(float voltage) noexcept {
    return std::isfinite(voltage) && voltage >= kLogicThresholdVoltage;
}

float logicGateVoltage(LogicGate gate, float aVoltage,
                       float bVoltage) noexcept {
    const bool a = logicHigh(aVoltage);
    const bool b = logicHigh(bVoltage);
    bool result = false;
    switch (gate) {
    case LogicGate::And:
        result = a && b;
        break;
    case LogicGate::Or:
        result = a || b;
        break;
    case LogicGate::Xor:
        result = a != b;
        break;
    case LogicGate::Nand:
        result = !(a && b);
        break;
    case LogicGate::Nor:
        result = !(a || b);
        break;
    case LogicGate::Not:
        result = !a;
        break;
    }
    return result ? kLogicHighVoltage : 0.0F;
}

bool controlOn(float normalizedValue) noexcept {
    return std::isfinite(normalizedValue) && normalizedValue >= 0.5F;
}

void ShiftRegister595::sample(float serialData, float shiftClock,
                              float latchClock, float shiftClearN,
                              float outputEnableN) noexcept {
    const bool shiftHigh = logicHigh(shiftClock);
    const bool latchHigh = logicHigh(latchClock);
    if (!logicHigh(shiftClearN)) {
        shift_ = 0;
    } else if (shiftHigh && !previousShiftClock_) {
        shift_ = static_cast<std::uint8_t>(
            (static_cast<unsigned>(shift_) << 1U) |
            static_cast<unsigned>(logicHigh(serialData)));
    }
    if (latchHigh && !previousLatchClock_) {
        output_ = shift_;
    }
    previousShiftClock_ = shiftHigh;
    previousLatchClock_ = latchHigh;
    outputsEnabled_ = !logicHigh(outputEnableN);
}

std::uint8_t ShiftRegister595::outputBits() const noexcept { return output_; }

std::optional<std::uint8_t>
ShiftRegister595::parallelOutputs() const noexcept {
    if (!outputsEnabled_) {
        return std::nullopt;
    }
    return output_;
}

bool ShiftRegister595::serialOut() const noexcept {
    return (shift_ & 0x80U) != 0;
}

void QuadratureEncoder::rotate(int detents) {
    if (detents == 0) {
        return;
    }
    const int direction = detents > 0 ? 1 : -1;
    const auto count = detents > 0
                           ? static_cast<unsigned long long>(detents)
                           : static_cast<unsigned long long>(
                                 -static_cast<long long>(detents));
    constexpr std::array<EncoderContacts, 4> states{{
        {false, false},
        {true, false},
        {true, true},
        {false, true},
    }};
    for (unsigned long long detent = 0; detent < count; ++detent) {
        for (unsigned edge = 0; edge < states.size(); ++edge) {
            phase_ = static_cast<unsigned>((static_cast<int>(phase_) +
                                            direction + 4) %
                                           4);
            pending_.push_back(states[phase_]);
        }
    }
}

EncoderContacts QuadratureEncoder::sample() noexcept {
    if (!pending_.empty()) {
        contacts_ = pending_.front();
        pending_.pop_front();
    }
    return contacts_;
}

EncoderContacts QuadratureEncoder::contacts() const noexcept {
    return contacts_;
}

void ToggleSwitch::setPosition(float normalizedValue) noexcept {
    on_ = controlOn(normalizedValue);
}

RegulatorRails regulatorRails(bool enabled) noexcept {
    if (!enabled) {
        return {};
    }
    return {0.0F, 5.0F, kLogicHighVoltage};
}

bool diodeConducts(float anodeVoltage, float cathodeVoltage,
                   float forwardVoltage) noexcept {
    return std::isfinite(anodeVoltage) && std::isfinite(cathodeVoltage) &&
           std::isfinite(forwardVoltage) && forwardVoltage >= 0.0F &&
           anodeVoltage - cathodeVoltage > forwardVoltage + 1.0e-5F;
}

Capacitor::Capacitor(double capacitanceFarads)
    : capacitanceFarads_(capacitanceFarads) {
    if (!std::isfinite(capacitanceFarads_) || capacitanceFarads_ <= 0.0) {
        throw std::invalid_argument("capacitor value must be finite and positive");
    }
}

CapacitorCompanion Capacitor::companion(double sampleDtSeconds) const {
    if (!std::isfinite(sampleDtSeconds) || sampleDtSeconds <= 0.0) {
        throw std::invalid_argument("sample dt must be finite and positive");
    }
    const double conductance = capacitanceFarads_ / sampleDtSeconds;
    if (!std::isfinite(conductance)) {
        throw std::overflow_error("capacitor companion conductance overflow");
    }
    return {conductance, voltage_};
}

void Capacitor::sample(float voltageAcross) {
    if (!std::isfinite(voltageAcross)) {
        throw std::invalid_argument("capacitor voltage must be finite");
    }
    voltage_ = voltageAcross;
}

float RgbLedSample::currentMa(RgbChannel channel) const noexcept {
    switch (channel) {
    case RgbChannel::Red:
        return channelCurrentMa[0];
    case RgbChannel::Green:
        return channelCurrentMa[1];
    case RgbChannel::Blue:
        return channelCurrentMa[2];
    }
    return 0.0F;
}

float RgbLedSample::totalCurrentMa() const noexcept {
    return channelCurrentMa[0] + channelCurrentMa[1] + channelCurrentMa[2];
}

}  // namespace bitling::sim::parts
