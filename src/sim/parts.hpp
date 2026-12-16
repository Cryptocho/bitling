#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace bitling::sim::parts {

inline constexpr float kLogicHighVoltage = 3.3F;
inline constexpr float kLogicThresholdVoltage = 1.65F;
inline constexpr float kSiliconDiodeForwardVoltage = 0.7F;

[[nodiscard]] bool logicHigh(float voltage) noexcept;

// A/B-to-Y behavior for gate_{and,or,xor,nand,nor} and gate_not parts.
enum class LogicGate : std::uint8_t { And, Or, Xor, Nand, Nor, Not };

[[nodiscard]] float logicGateVoltage(LogicGate gate, float aVoltage,
                                     float bVoltage = 0.0F) noexcept;

[[nodiscard]] bool controlOn(float normalizedValue) noexcept;

// Asset pin order 0..15 is QB,QC,QD,QE,QF,QG,QH,GND,QH',/SRCLR,SRCLK,
// RCLK,/OE,SER,QA,VCC. Bits 0..7 below instead correspond to QA..QH.
// Clock edges are sampled once per simulation sample; changes affect outputs
// from the following sample.
class ShiftRegister595 final {
public:
    void sample(float serialData, float shiftClock, float latchClock,
                float shiftClearN, float outputEnableN) noexcept;

    [[nodiscard]] std::uint8_t outputBits() const noexcept;
    [[nodiscard]] std::optional<std::uint8_t> parallelOutputs() const noexcept;
    [[nodiscard]] bool serialOut() const noexcept;

private:
    std::uint8_t shift_ = 0;
    std::uint8_t output_ = 0;
    bool previousShiftClock_ = false;
    bool previousLatchClock_ = false;
    bool outputsEnabled_ = true;
};

struct EncoderContacts final {
    bool aClosed = false;
    bool bClosed = false;

    friend bool operator==(const EncoderContacts&,
                           const EncoderContacts&) = default;
};

// A detent queues four Gray-code A/B closures to Common. Positive (clockwise)
// motion follows 00->10->11->01->00; negative motion follows the reverse.
class QuadratureEncoder final {
public:
    void rotate(int detents);
    [[nodiscard]] EncoderContacts sample() noexcept;
    [[nodiscard]] EncoderContacts contacts() const noexcept;

private:
    unsigned phase_ = 0;
    EncoderContacts contacts_{};
    std::deque<EncoderContacts> pending_;
};

class ToggleSwitch final {
public:
    explicit ToggleSwitch(bool on = false) noexcept : on_(on) {}

    void setOn(bool on) noexcept { on_ = on; }
    void setPosition(float normalizedValue) noexcept;
    [[nodiscard]] bool on() const noexcept { return on_; }
    [[nodiscard]] bool contactsClosed() const noexcept { return on_; }

private:
    bool on_ = false;
};

// Assets regulator leads are GND, 5V, 3V3. It is a self-powered module:
// ground remains common; its positive rails are HiZ while disabled.
struct RegulatorRails final {
    float groundVoltage = 0.0F;
    std::optional<float> fiveVolt;
    std::optional<float> threeVolt3;
};

[[nodiscard]] RegulatorRails regulatorRails(bool enabled) noexcept;

// A/K threshold helper only: Desk's existing diode branch remains responsible
// for solving branch current and voltage.
[[nodiscard]] bool diodeConducts(
    float anodeVoltage, float cathodeVoltage,
    float forwardVoltage = kSiliconDiodeForwardVoltage) noexcept;

struct CapacitorCompanion final {
    double conductanceSiemens = 0.0;
    float memoryVoltage = 0.0F;
};

// Backward-Euler companion for a capacitor between + and -. `sample`
// receives V(+)-V(-) after each solve; `companion` supplies the conductance
// and stored voltage for the next one.
class Capacitor final {
public:
    explicit Capacitor(double capacitanceFarads);

    [[nodiscard]] CapacitorCompanion companion(double sampleDtSeconds) const;
    void sample(float voltageAcross);
    [[nodiscard]] float voltage() const noexcept { return voltage_; }

private:
    double capacitanceFarads_;
    float voltage_ = 0.0F;
};

enum class RgbChannel : std::uint8_t { Red, Green, Blue };

// Assets lead order is R/K/G/B. Currents are supplied by the three existing
// LED/diode branches; K voltage is shared, channel currents remain separate.
struct RgbLedSample final {
    std::array<float, 3> channelCurrentMa{};
    float commonCathodeVoltage = 0.0F;

    [[nodiscard]] float currentMa(RgbChannel channel) const noexcept;
    [[nodiscard]] float totalCurrentMa() const noexcept;
};

}  // namespace bitling::sim::parts
