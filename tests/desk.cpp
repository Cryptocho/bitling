#include "sim/desk.hpp"

#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace bitling;

namespace {

template <std::size_t N>
std::vector<std::uint8_t> image(const std::array<std::uint32_t, N>& words) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(N * 4);
    for (const std::uint32_t word : words) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return bytes;
}

constexpr std::array<std::uint32_t, 6> kDriveGpio0High = {
    0x400010b7U, // lui x1,0x40001: GPIO base
    0x00100113U, // addi x2,x0,1
    0x0020a023U, // sw x2,0(x1): GPIO direction
    0x00100113U, // addi x2,x0,1
    0x0020a223U, // sw x2,4(x1): GPIO output high
    0x0000006fU, // jal x0,0
};

constexpr std::array<std::uint32_t, 1> kLoop = {0x0000006fU};

std::uint32_t encodeI(int immediate, unsigned rs1, unsigned funct3,
                      unsigned rd, unsigned opcode) {
    return ((static_cast<std::uint32_t>(immediate) & 0xfffU) << 20) |
           (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode;
}

std::uint32_t encodeS(int immediate, unsigned rs1, unsigned rs2,
                      unsigned funct3) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0xfffU;
    return ((value >> 5) << 25) | (rs2 << 20) | (rs1 << 15) |
           (funct3 << 12) | ((value & 0x1fU) << 7) | 0x23U;
}

std::uint32_t encodeB(int immediate, unsigned rs1, unsigned rs2,
                      unsigned funct3) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0x1fffU;
    return (((value >> 12) & 1U) << 31) |
           (((value >> 5) & 0x3fU) << 25) | (rs2 << 20) | (rs1 << 15) |
           (funct3 << 12) | (((value >> 1) & 0xfU) << 8) |
           (((value >> 11) & 1U) << 7) | 0x63U;
}

std::vector<std::uint8_t> dacFirmware(std::uint32_t value) {
    const std::uint32_t loadValue =
        value < 2048 ? encodeI(static_cast<int>(value), 0, 0, 2, 0x13)
                     : 0x00001137U; // lui x2,1
    const std::uint32_t adjust =
        value < 2048 ? 0x00000013U
                     : encodeI(static_cast<int>(value) - 4096, 2, 0, 2,
                               0x13);
    return image(std::array<std::uint32_t, 5>{
        0x400080b7U, // lui x1,0x40008: ADC/DAC base
        loadValue,
        adjust,
        encodeS(8, 1, 2, 2), // sw x2,DAC0(x1)
        0x0000006fU,         // jal x0,0
    });
}

void testLedCurrentAndOvercurrent() {
    const auto firmware = image(kDriveGpio0High);
    Desk safe;
    const std::string board = safe.addBoard("safe", Chip::M0);
    safe.flash(board, firmware);
    const std::string resistor = safe.addResistor("R1", 220.0F);
    const std::string led = safe.addLed("LED1");
    safe.connect({board, Pin::Gpio0}, {resistor, Pin::A});
    safe.connect({resistor, Pin::B}, {led, Pin::A});
    safe.connect({led, Pin::B}, {board, Pin::Gnd});
    safe.step();

    const LedSnapshot safeLed = safe.led(led);
    assert(!safeLed.fault);
    assert(safeLed.lit);
    assert(safeLed.lit_samples > 0);
    assert(std::abs(safeLed.current_ma - 5.9F) < 0.2F);
    assert(safeLed.peak_current_ma < 20.0F);
    assert(!safe.board(board).electrical_fault);
    assert(safe.inspect({board, Pin::Gpio0}).voltage > 3.2F);

    Desk unsafe;
    const std::string unsafeBoard = unsafe.addBoard("unsafe", Chip::M0);
    unsafe.flash(unsafeBoard, firmware);
    const std::string bareLed = unsafe.addLed("bare-led");
    unsafe.connect({unsafeBoard, Pin::Gpio0}, {bareLed, Pin::A});
    unsafe.connect({bareLed, Pin::B}, {unsafeBoard, Pin::Gnd});
    unsafe.step();

    const LedSnapshot faultedLed = unsafe.led(bareLed);
    assert(faultedLed.fault == ComponentFault::Overcurrent);
    assert(faultedLed.smoke_events == 1);
    assert(faultedLed.current_ma == 0.0F);
    assert(faultedLed.peak_current_ma > 20.0F);
    unsafe.reset(unsafeBoard);
    assert(unsafe.led(bareLed).fault == ComponentFault::Overcurrent);
    assert(unsafe.led(bareLed).smoke_events == 1);
}

void testButtonPullUpAndEditableNets() {
    Desk desk;
    const std::string board = desk.addBoard("buttons", Chip::M0);
    const auto loop = image(kLoop);
    desk.flash(board, loop);
    const std::string button = desk.addButton("hold");
    const std::string pad = desk.addPad("hole-0");
    desk.connect({board, Pin::Gpio1}, {button, Pin::A});
    desk.connect({button, Pin::B}, {board, Pin::Gnd});
    desk.solder({board, Pin::Gpio2}, {pad, Pin::A});
    desk.setPull({board, Pin::Gpio1}, Pull::Up);
    desk.step();
    assert(std::abs(desk.inspect({board, Pin::Gpio1}).voltage - 3.3F) < 0.01F);
    assert(desk.inspectNet({board, Pin::Gpio2}).pins.size() == 2);
    assert(desk.connections().size() == 3);

    desk.pressButton(button);
    desk.step();
    assert(desk.button(button).pressed);
    assert(desk.inspect({board, Pin::Gpio1}).voltage < 0.01F);
    desk.releaseButton(button);
    desk.step();
    assert(!desk.button(button).pressed);
    assert(std::abs(desk.inspect({board, Pin::Gpio1}).voltage - 3.3F) < 0.01F);

    desk.desolder({pad, Pin::A}, {board, Pin::Gpio2});
    assert(desk.connections().size() == 2);
    desk.removeComponent(pad);
}

void testInterboardSampleDelay() {
    Desk desk;
    const auto sourceFirmware = image(kDriveGpio0High);
    const auto sinkFirmware = image(kLoop);
    const std::string source = desk.addBoard("source", Chip::M0);
    const std::string sink = desk.addBoard("sink", Chip::DSP1);
    desk.flash(source, sourceFirmware);
    desk.flash(sink, sinkFirmware);
    const std::string sourcePad = desk.addPad("source-pad", source);
    const std::string sinkPad = desk.addPad("sink-pad", sink);
    desk.connect({source, Pin::Gpio0}, {sourcePad, Pin::A});
    desk.connect({sourcePad, Pin::A}, {sinkPad, Pin::A});
    desk.connect({sinkPad, Pin::A}, {sink, Pin::Adc0});
    desk.step(2);

    const auto tx = desk.pinSamples({source, Pin::Gpio0});
    const auto adc = desk.adcSamples(sink, 0);
    assert(tx.size() == 2 * kSamplesPerQuantum);
    assert(adc.size() == tx.size());
    for (std::size_t i = 0; i < kSamplesPerQuantum; ++i) {
        assert(std::abs(adc[kSamplesPerQuantum + i] - tx[i]) < 1.0e-6F);
    }
    assert(desk.inspectNet({source, Pin::Gpio0}).fault == std::nullopt);
}

void testResistiveCableDriveAndShortProtection() {
    const auto loop = image(kLoop);
    Desk signal;
    const std::string source = signal.addBoard("resistive-source", Chip::M0);
    const std::string sink = signal.addBoard("resistive-sink", Chip::DSP1);
    signal.flash(source, loop);
    signal.flash(sink, loop);
    const std::string resistor = signal.addResistor("source-resistor", 220.0F);
    const std::string sourcePad = signal.addPad("source-hole", source);
    const std::string sinkPad = signal.addPad("sink-hole", sink);
    signal.connect({source, Pin::Vcc}, {resistor, Pin::A});
    signal.connect({resistor, Pin::B}, {source, Pin::Gpio1});
    signal.connect({source, Pin::Gpio1}, {sourcePad, Pin::A});
    signal.connect({sourcePad, Pin::A}, {sinkPad, Pin::A});
    signal.connect({sinkPad, Pin::A}, {sink, Pin::Adc0});
    signal.step(2);
    const auto samples = signal.adcSamples(sink, 0);
    assert(samples.size() == 2 * kSamplesPerQuantum);
    for (std::size_t i = kSamplesPerQuantum; i < samples.size(); ++i) {
        assert(samples[i] > 3.2F);
    }

    Desk localShort;
    const std::string local = localShort.addBoard("local-short", Chip::M0);
    localShort.flash(local, loop);
    localShort.connect({local, Pin::Vcc}, {local, Pin::Gnd});
    localShort.step();
    const BoardSnapshot tripped = localShort.board(local);
    assert(!tripped.powered);
    assert(tripped.electrical_fault == NetFault::ShortCircuit);
    assert(localShort.inspect({local, Pin::Gnd}).fault ==
           NetFault::ShortCircuit);
    assert(localShort.diagnostics().size() == 1);

    Desk cableShort;
    const std::string left = cableShort.addBoard("left", Chip::M0);
    const std::string right = cableShort.addBoard("right", Chip::M0);
    cableShort.flash(left, loop);
    cableShort.flash(right, loop);
    cableShort.connect({left, Pin::Vcc}, {right, Pin::Gnd});
    cableShort.step(3);
    assert(!cableShort.board(left).powered);
    assert(!cableShort.board(right).powered);
    assert(cableShort.board(left).electrical_fault == NetFault::ShortCircuit);
    assert(cableShort.board(right).electrical_fault ==
           NetFault::ShortCircuit);
    assert(cableShort.inspect({left, Pin::Vcc}).fault ==
           NetFault::ShortCircuit);
    assert(cableShort.diagnostics().size() == 2);
}

void testAnalogSourcesHaveFiniteImpedance() {
    constexpr std::uint32_t value = 2048;
    const float unloadedVoltage =
        static_cast<float>(value) * (3.3F / 4095.0F);
    const auto firmware = dacFirmware(value);

    Desk unloaded;
    const std::string unloadedBoard =
        unloaded.addBoard("unloaded-dac", Chip::DSP1);
    unloaded.flash(unloadedBoard, firmware);
    unloaded.step();
    assert(unloaded.inspect({unloadedBoard, Pin::Dac0}).voltage ==
           unloadedVoltage);

    Desk loaded;
    const std::string loadedBoard = loaded.addBoard("loaded-dac", Chip::DSP1);
    loaded.flash(loadedBoard, firmware);
    const std::string resistor = loaded.addResistor("dac-load", 1'000.0F);
    loaded.connect({loadedBoard, Pin::Dac0}, {resistor, Pin::A});
    loaded.connect({resistor, Pin::B}, {loadedBoard, Pin::Gnd});
    loaded.step();
    const float loadedVoltage =
        loaded.inspect({loadedBoard, Pin::Dac0}).voltage;
    assert(std::abs(loadedVoltage - unloadedVoltage / 2.0F) < 0.001F);
    assert(!loaded.board(loadedBoard).electrical_fault);

    Desk pulled;
    const std::string pulledBoard = pulled.addBoard("pulled-dac", Chip::DSP1);
    pulled.flash(pulledBoard, firmware);
    pulled.setPull({pulledBoard, Pin::Dac0}, Pull::Down);
    pulled.step();
    const float pulledVoltage = pulled.inspect({pulledBoard, Pin::Dac0}).voltage;
    assert(std::abs(pulledVoltage -
                    unloadedVoltage * (100'000.0F / 101'000.0F)) < 0.001F);

    Desk echo;
    const std::string echoBoard = echo.addBoard("echo-load-board", Chip::M0);
    echo.flash(echoBoard, image(kLoop));
    const std::string crystal = echo.addEchoCrystal("loaded-echo");
    const std::string echoLoad = echo.addResistor("echo-load", 1'000.0F);
    echo.connect({crystal, Pin::Out}, {echoLoad, Pin::A});
    echo.connect({echoLoad, Pin::B}, {echoBoard, Pin::Gnd});
    std::array<float, kSamplesPerQuantum> echoInput;
    echoInput.fill(3.3F);
    std::array<float, kSamplesPerQuantum> zeroCv{};
    echo.queueAnalogSamples({crystal, Pin::In}, echoInput);
    echo.queueAnalogSamples({crystal, Pin::DelayCv}, zeroCv);
    echo.queueAnalogSamples({crystal, Pin::FeedbackCv}, zeroCv);
    echo.step();
    assert(std::abs(echo.inspect({crystal, Pin::Out}).voltage - 1.65F) <
           0.01F);
    assert(!echo.board(echoBoard).electrical_fault);

    Desk paired;
    const std::string left = paired.addBoard("dac-left", Chip::DSP1);
    const std::string right = paired.addBoard("dac-right", Chip::DSP1);
    paired.flash(left, dacFirmware(2048));
    paired.flash(right, dacFirmware(1024));
    paired.connect({left, Pin::Dac0}, {right, Pin::Dac0});
    paired.step(2);
    const auto leftSamples = paired.pinSamples({left, Pin::Dac0});
    const auto rightSamples = paired.pinSamples({right, Pin::Dac0});
    assert(leftSamples.size() == 2 * kSamplesPerQuantum);
    assert(rightSamples.size() == 2 * kSamplesPerQuantum);
    const float firstVoltage = 2048.0F * (3.3F / 4095.0F);
    const float secondVoltage = 1024.0F * (3.3F / 4095.0F);
    const float sharedVoltage = (firstVoltage + secondVoltage) / 2.0F;
    assert(std::abs(leftSamples[kSamplesPerQuantum - 1] - firstVoltage) <
           0.001F);
    assert(std::abs(rightSamples[kSamplesPerQuantum - 1] - secondVoltage) <
           0.001F);
    assert(std::abs(leftSamples[kSamplesPerQuantum] - sharedVoltage) <
           0.001F);
    assert(std::abs(rightSamples[kSamplesPerQuantum] - sharedVoltage) <
           0.001F);
    assert(!paired.board(left).electrical_fault);
    assert(!paired.board(right).electrical_fault);

    Desk strongInput;
    const std::string strongBoard =
        strongInput.addBoard("strong-input", Chip::M0);
    strongInput.flash(strongBoard, image(kDriveGpio0High));
    const std::array<float, kSamplesPerQuantum> lowSamples{};
    strongInput.queueAnalogSamples({strongBoard, Pin::Gpio0}, lowSamples);
    strongInput.step();
    assert(strongInput.board(strongBoard).electrical_fault ==
           NetFault::ShortCircuit);
}

void testDsp1ExtendedGpioAndAdc1() {
    Desk desk;
    const std::string board = desk.addBoard("dsp", Chip::DSP1);
    const auto firmware = image(std::array<std::uint32_t, 15>{
        0x400081b7U,                         // lui x3,0x40008 ADC/DAC
        encodeI(0x10, 3, 2, 4, 0x03),        // lw x4,ADC1_FIFO_COUNT(x3)
        encodeB(-4, 4, 0, 0),                // beq x4,x0,wait
        encodeI(0x14, 3, 2, 5, 0x03),        // lw x5,ADC1_FIFO_POP(x3)
        0x40001237U,                         // lui x4,0x40001 GPIO
        encodeI(1, 0, 0, 6, 0x13),           // addi x6,x0,1
        encodeS(0x0c, 4, 6, 2),              // sw x6,GPIO_DIRECTION_HIGH
        encodeS(0x10, 4, 5, 2),              // sw x5,GPIO_OUTPUT_HIGH
        0x400083b7U,                         // lui x7,0x40008 ADC/DAC
        encodeI(-1, 0, 0, 8, 0x13),          // addi x8,x0,-1
        encodeS(0x08, 7, 8, 2),              // DAC0
        encodeS(0x18, 7, 8, 2),              // DAC1
        encodeS(0x28, 7, 8, 2),              // DAC2
        encodeS(0x38, 7, 8, 2),              // DAC3
        0x0000006fU,                         // jal x0,0
    });
    desk.flash(board, firmware);
    desk.connect({board, Pin::Adc0}, {board, Pin::Vcc});
    desk.connect({board, Pin::Adc1}, {board, Pin::Vcc});
    desk.connect({board, Pin::Adc2}, {board, Pin::Vcc});
    desk.connect({board, Pin::Adc3}, {board, Pin::Vcc});
    desk.step(2);

    const auto adc = desk.adcSamples(board, 1);
    assert(adc.size() == 2 * kSamplesPerQuantum);
    assert(std::abs(adc.back() - 3.3F) < 0.01F);
    assert(std::abs(desk.adcSamples(board, 2).back() - 3.3F) < 0.01F);
    assert(std::abs(desk.adcSamples(board, 3).back() - 3.3F) < 0.01F);
    assert(!desk.board(board).cpu_fault);
    assert(desk.inspect({board, Pin::Gpio16}).voltage > 3.2F);
    for (Pin pin : {Pin::Dac0, Pin::Dac1, Pin::Dac2, Pin::Dac3}) {
        assert(desk.inspect({board, pin}).voltage > 3.2F);
    }

    Desk m0;
    const std::string small = m0.addBoard("m0", Chip::M0);
    bool rejected = false;
    try {
        (void)m0.inspect({small, Pin::Gpio16});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    assert(rejected);
}

void testSpiFrameRequiresGoodWiringAndNoFault() {
    const auto firmware = image(std::array<std::uint32_t, 10>{
        0x400040b7U,                         // lui x1,0x40004 SPI0
        0x00000113U,                         // addi x2,x0,0
        0x0020a023U,                         // sw x2,SPI0_CS: active
        0x00000193U,                         // addi x3,x0,0
        encodeI(1, 3, 0, 3, 0x13),           // loop: addi x3,x3,1
        encodeS(4, 1, 3, 2),                 // sw x3,SPI0_TX
        encodeI(-1024, 3, 0, 2, 0x13),       // addi x2,x3,-1024
        encodeB(-12, 2, 0, 1),               // bne x2,x0,loop
        encodeI(1, 0, 0, 2, 0x13),           // addi x2,x0,1
        0x0020a023U,                         // release CS (follows below)
    });
    auto completeFirmware = firmware;
    const auto loop = image(std::array<std::uint32_t, 1>{0x0000006fU});
    completeFirmware.insert(completeFirmware.end(), loop.begin(), loop.end());

    Desk correct;
    const std::string board = correct.addBoard("spi", Chip::DSP1);
    correct.flash(board, completeFirmware);
    const std::string display = correct.addOled("oled");
    correct.connect({board, Pin::Spi0Sck}, {display, Pin::Sck});
    correct.connect({board, Pin::Spi0Mosi}, {display, Pin::Mosi});
    correct.connect({board, Pin::Spi0Cs}, {display, Pin::Cs});
    correct.step();
    const OledSnapshot frame = correct.oled(display);
    assert(frame.frame_count == 1);
    assert(frame.framebuffer[0] == 1);
    assert(frame.framebuffer[255] == 0);
    assert(frame.framebuffer[256] == 1);
    assert(frame.framebuffer.back() == 0);

    Desk miswired;
    const std::string badBoard = miswired.addBoard("bad-spi", Chip::DSP1);
    miswired.flash(badBoard, completeFirmware);
    const std::string badDisplay = miswired.addOled("bad-oled");
    miswired.connect({badBoard, Pin::Spi0Sck}, {badDisplay, Pin::Sck});
    miswired.connect({badBoard, Pin::Spi0Mosi}, {badDisplay, Pin::Mosi});
    miswired.step();
    assert(miswired.oled(badDisplay).frame_count == 0);

    Desk faulted;
    const std::string faultBoard = faulted.addBoard("short-spi", Chip::DSP1);
    faulted.flash(faultBoard, completeFirmware);
    const std::string faultDisplay = faulted.addOled("short-oled");
    faulted.connect({faultBoard, Pin::Spi0Sck}, {faultDisplay, Pin::Sck});
    faulted.connect({faultBoard, Pin::Spi0Mosi}, {faultDisplay, Pin::Mosi});
    faulted.connect({faultBoard, Pin::Spi0Cs}, {faultDisplay, Pin::Cs});
    faulted.connect({faultBoard, Pin::Spi0Sck}, {faultBoard, Pin::Gnd});
    faulted.step(2);
    assert(faulted.oled(faultDisplay).frame_count == 0);
    assert(faulted.board(faultBoard).electrical_fault ==
           NetFault::ShortCircuit);
}

void testUartRxBitPhaseAcrossQuanta() {
    const auto transmitter = image(std::array<std::uint32_t, 11>{
        0x400020b7U,                         // lui x1,0x40002 UART0
        0x00002137U,                         // lui x2,2
        encodeI(0x580, 2, 0, 2, 0x13),       // addi x2,x2,9600
        encodeS(0, 1, 2, 2),                 // sw x2,UART_BAUD(x1)
        encodeI(72, 0, 0, 3, 0x13),          // 'H'
        encodeS(4, 1, 3, 2),                 // sw x3,UART_TX
        encodeI(73, 0, 0, 3, 0x13),          // 'I'
        encodeS(4, 1, 3, 2),                 // sw x3,UART_TX
        encodeI(10, 0, 0, 3, 0x13),          // newline
        encodeS(4, 1, 3, 2),                 // sw x3,UART_TX
        0x0000006fU,                         // jal x0,0
    });
    const auto receiver = image(std::array<std::uint32_t, 13>{
        0x400021b7U,                         // lui x3,0x40002 UART0
        0x000020b7U,                         // lui x1,2
        encodeI(0x580, 1, 0, 1, 0x13),       // addi x1,x1,9600
        encodeS(0, 3, 1, 2),                 // sw x1,UART_BAUD(x3)
        0x40001237U,                         // lui x4,0x40001 GPIO
        encodeI(0xff, 0, 0, 5, 0x13),        // addi x5,x0,0xff
        encodeS(0, 4, 5, 2),                 // GPIO0..7 output
        encodeI(8, 3, 2, 2, 0x03),            // wait: lw x2,UART_STATUS
        encodeI(2, 2, 7, 2, 0x13),            // andi x2,x2,RX_AVAILABLE
        encodeB(-8, 2, 0, 0),                 // beq x2,x0,wait
        encodeI(12, 3, 2, 5, 0x03),           // lw x5,UART_RX
        encodeS(4, 4, 5, 2),                 // expose received byte on GPIO
        0xfedff06fU,                         // jal x0,-20
    });

    Desk desk;
    const std::string tx = desk.addBoard("uart-tx", Chip::M0);
    const std::string rx = desk.addBoard("uart-rx", Chip::M0);
    desk.flash(tx, transmitter);
    desk.flash(rx, receiver);
    desk.connect({tx, Pin::Uart0Tx}, {rx, Pin::Uart0Rx});
    desk.step(8);

    std::array<std::vector<float>, 8> bits;
    for (unsigned bit = 0; bit < bits.size(); ++bit) {
        bits[bit] = desk.pinSamples({rx, static_cast<Pin>(bit)});
    }
    assert(!desk.board(rx).cpu_fault);
    std::vector<std::uint8_t> observed;
    int previous = -1;
    for (std::size_t sample = 0; sample < bits[0].size(); ++sample) {
        int value = 0;
        for (unsigned bit = 0; bit < bits.size(); ++bit) {
            if (bits[bit][sample] >= 1.65F) {
                value |= 1 << bit;
            }
        }
        if (value != previous) {
            observed.push_back(static_cast<std::uint8_t>(value));
            previous = value;
        }
    }
    const std::array<std::uint8_t, 3> expected = {'H', 'I', '\n'};
    std::size_t matched = 0;
    for (const std::uint8_t value : observed) {
        if (matched < expected.size() && value == expected[matched]) {
            ++matched;
        }
    }
    assert(matched == expected.size());
}

} // namespace

int main() {
    testLedCurrentAndOvercurrent();
    testButtonPullUpAndEditableNets();
    testInterboardSampleDelay();
    testResistiveCableDriveAndShortProtection();
    testAnalogSourcesHaveFiniteImpedance();
    testDsp1ExtendedGpioAndAdc1();
    testSpiFrameRequiresGoodWiringAndNoFault();
    testUartRxBitPhaseAcrossQuanta();
}
