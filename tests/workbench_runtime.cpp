#include "workbench/circuit.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using namespace bitling::workbench;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

bool different(const bitling::OledSnapshot& a, const bitling::OledSnapshot& b) {
    return !std::equal(a.framebuffer.begin(), a.framebuffer.end(), b.framebuffer.begin());
}

} // namespace

int main(int argc, char** argv) try {
    require(argc == 3, "expected uart.elf scope.elf");
    const auto uart = loadFirmwareImage(argv[1]);
    const auto scope = loadFirmwareImage(argv[2]);
    Circuit circuit(uart, scope);

    // 50 ms of guest execution produces an ADC/OLED trace without wall-clock sleeping.
    circuit.step(75);
    const auto runBoard = circuit.board(kDsp1BoardIndex);
    const auto runLed = circuit.led("led-dsp1");
    const auto runButton = circuit.button("button-dsp1");
    const auto runOled = circuit.oled("oled-dsp1");
    const auto adcBeforeHold = circuit.adcSamples(kDsp1BoardIndex, 0).size();
    const auto gpio1Run = circuit.inspect({kDsp1BoardIndex, 14, 8});
    require(runBoard.cycles > 0 && runBoard.powered, "scope guest did not execute");
    require(!runButton.pressed && gpio1Run && gpio1Run->voltage > 3.0f,
            "scope HOLD input is not released high");
    require(runLed.lit, "DSP1 GPIO0 RUN lamp did not turn on");
    require(runOled.frame_count > 0, "scope guest did not commit an OLED frame");
    require(adcBeforeHold > 0, "scope guest did not consume and retain ADC0 samples");

    const std::uint64_t cyclesBeforeHold = runBoard.cycles;
    require(circuit.pressButton("button-dsp1"), "scope HOLD button could not be pressed");
    circuit.step(75);
    const auto heldBoard = circuit.board(kDsp1BoardIndex);
    const auto heldLed = circuit.led("led-dsp1");
    const auto heldButton = circuit.button("button-dsp1");
    const auto heldOled = circuit.oled("oled-dsp1");
    const auto gpio1Held = circuit.inspect({kDsp1BoardIndex, 14, 8});
    const auto adcDuringHold = circuit.adcSamples(kDsp1BoardIndex, 0).size();
    require(heldButton.pressed && gpio1Held && gpio1Held->voltage < 0.2f,
            "HOLD button did not pull DSP1 GPIO1 low");
    require(heldBoard.cycles > cyclesBeforeHold, "HOLD paused CPU/simulation instead of only capture output");
    require(adcDuringHold > adcBeforeHold, "scope stopped draining/recording ADC0 while held");
    require(heldOled.frame_count == runOled.frame_count,
            "scope emitted OLED frames while HOLD was active");
    require(!heldLed.lit, "GPIO0 RUN lamp stayed lit while HOLD was active");

    require(circuit.releaseButton("button-dsp1"), "scope HOLD button could not be released");
    circuit.step(75);
    const auto resumedBoard = circuit.board(kDsp1BoardIndex);
    const auto resumedLed = circuit.led("led-dsp1");
    const auto resumedOled = circuit.oled("oled-dsp1");
    const auto gpio1Resumed = circuit.inspect({kDsp1BoardIndex, 14, 8});
    require(resumedBoard.cycles > heldBoard.cycles, "scope guest did not continue after HOLD release");
    require(gpio1Resumed && gpio1Resumed->voltage > 3.0f, "GPIO1 did not return high after release");
    require(resumedLed.lit, "GPIO0 RUN lamp did not return after HOLD release");
    require(resumedOled.frame_count > heldOled.frame_count && different(heldOled, resumedOled),
            "released scope did not commit the latest ADC trace");

    std::cout << "scope HOLD passed: cycles " << runBoard.cycles << " -> " << heldBoard.cycles
              << " -> " << resumedBoard.cycles << ", ADC " << adcBeforeHold << " -> "
              << adcDuringHold << ", OLED frames " << runOled.frame_count << " -> "
              << heldOled.frame_count << " -> " << resumedOled.frame_count << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench runtime test: " << error.what() << '\n';
    return 1;
}
