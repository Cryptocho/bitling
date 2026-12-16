#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <string>
#include <vector>

using namespace bitling;

namespace {

template <std::size_t N>
std::vector<std::uint8_t> image(const std::array<std::uint32_t, N>& words) {
    std::vector<std::uint8_t> result;
    result.reserve(N * sizeof(std::uint32_t));
    for (std::uint32_t word : words) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            result.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return result;
}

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

std::uint32_t encodeJ(int immediate, unsigned rd) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0x1fffffU;
    return (((value >> 20) & 1U) << 31) |
           (((value >> 1) & 0x3ffU) << 21) |
           (((value >> 11) & 1U) << 20) |
           (((value >> 12) & 0xffU) << 12) | (rd << 7) | 0x6fU;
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

void testEchoCrystal440HzDelay() {
    constexpr std::size_t delay = 9'600;
    constexpr std::size_t count = delay * 2;
    std::vector<float> input(count);
    std::vector<float> delayCv(count, 0.165F); // 100 ms of a 0..2 s CV range
    std::vector<float> feedbackCv(count, 0.0F);
    for (std::size_t sample = 0; sample < count; ++sample) {
        const double phase = 2.0 * std::numbers::pi_v<double> * 440.0 *
                             static_cast<double>(sample) /
                             static_cast<double>(kSampleRateHz);
        input[sample] =
            static_cast<float>(1.65 + 1.6 * std::sin(phase));
    }

    Desk desk;
    const std::string echo = desk.addEchoCrystal("echo");
    desk.queueAnalogSamples({echo, Pin::In}, input);
    desk.queueAnalogSamples({echo, Pin::DelayCv}, delayCv);
    desk.queueAnalogSamples({echo, Pin::FeedbackCv}, feedbackCv);
    desk.step(static_cast<std::uint32_t>(count / kSamplesPerQuantum));

    const auto output = desk.pinSamples({echo, Pin::Out});
    assert(output.size() == count);
    for (std::size_t sample = 0; sample < delay; ++sample) {
        assert(std::abs(output[sample]) < 1.0e-4F);
    }
    for (std::size_t sample = 0; sample < delay; ++sample) {
        assert(std::abs(output[delay + sample] - input[sample]) < 1.0e-3F);
    }
    assert(desk.echoCrystal(echo).delay_samples == delay);
    assert(desk.echoCrystal(echo).feedback == 0.0F);
}

void testEntangledPinsLinkWithoutCableAndCanBeRenamed() {
    Desk desk;
    const std::string boardA = desk.addBoard("board-a", Chip::M0);
    const std::string boardB = desk.addBoard("board-b", Chip::M0);
    const auto drive = image(kDriveGpio0High);
    const auto loop = image(kLoop);
    desk.flash(boardA, drive);
    desk.flash(boardB, loop);
    const std::string pinA = desk.addEntangledPin("pin-a", "alpha");
    const std::string pinB = desk.addEntangledPin("pin-b", "alpha");
    desk.connect({boardA, Pin::Gpio0}, {pinA, Pin::A});
    desk.connect({pinB, Pin::A}, {boardB, Pin::Gpio0});
    desk.step();
    assert(desk.inspect({boardB, Pin::Gpio0}).voltage > 3.2F);
    assert(desk.connections().size() == 2);

    desk.setEntangledChannel(pinB, "beta");
    desk.step();
    assert(desk.inspect({boardB, Pin::Gpio0}).voltage < 2.0F);

    desk.setEntangledChannel(pinB, "alpha");
    desk.step();
    assert(desk.inspect({boardB, Pin::Gpio0}).voltage > 3.2F);
    desk.removeComponent(pinA);
    desk.step();
    assert(desk.inspect({boardB, Pin::Gpio0}).voltage < 2.0F);
}

void testPotentiometerIsAnAdjustableDivider() {
    Desk desk;
    const std::string board = desk.addBoard("synth", Chip::DSP1);
    const auto loop = image(kLoop);
    desk.flash(board, loop);
    const std::string pot = desk.addPotentiometer("pitch", 10'000.0F);
    desk.connect({pot, Pin::A}, {board, Pin::Gnd});
    desk.connect({pot, Pin::B}, {board, Pin::Vcc});
    desk.connect({pot, Pin::Wiper}, {board, Pin::Adc0});

    desk.setPotentiometer(pot, 0.25F);
    desk.step();
    assert(std::abs(desk.inspect({board, Pin::Adc0}).voltage - 0.825F) <
           0.01F);
    desk.setPotentiometer(pot, 0.75F);
    desk.step();
    assert(std::abs(desk.inspect({board, Pin::Adc0}).voltage - 2.475F) <
           0.01F);
    assert(desk.potentiometer(pot).position == 0.75F);
}

void testSpeakerAndPiezoSourcesAreCapturable() {
    Desk desk;
    const std::string board = desk.addBoard("synth", Chip::DSP1);
    const auto firmware = image(std::array<std::uint32_t, 10>{
        0x400081b7U,                         // lui x3,0x40008 ADC/DAC
        encodeI(0, 0, 0, 4, 0x13),           // addi x4,x0,0
        encodeS(0x38, 3, 4, 2),              // DAC3 zero
        encodeI(-1, 0, 0, 4, 0x13),          // addi x4,x0,-1
        encodeS(0x38, 3, 4, 2),              // DAC3 full scale
        0x400012b7U,                         // lui x5,0x40001 GPIO
        encodeI(0x10, 0, 0, 6, 0x13),        // addi x6,x0,GPIO4
        encodeS(0, 5, 6, 2),                 // GPIO direction
        encodeS(4, 5, 6, 2),                 // GPIO output high
        0x0000006fU,                         // jal x0,0
    });
    desk.flash(board, firmware);
    const std::string speaker = desk.addPad("speaker-input", board);
    const std::string piezo = desk.addPad("piezo-input", board);
    desk.connect({board, Pin::Dac3}, {speaker, Pin::A});
    desk.connect({board, Pin::Gpio4}, {piezo, Pin::A});
    desk.step();

    const auto speakerSamples = desk.pinSamples({speaker, Pin::A});
    const auto piezoSamples = desk.pinSamples({piezo, Pin::A});
    assert(speakerSamples.size() == kSamplesPerQuantum);
    assert(speakerSamples[0] < 0.01F);
    assert(speakerSamples[1] > 3.2F);
    assert(piezoSamples.size() == kSamplesPerQuantum);
    assert(piezoSamples.back() > 3.2F);
}

void testPersistentWordChronoDebugAndUartBridge() {
    Desk desk;
    const std::string board = desk.addBoard("mcu", Chip::M0);
    const auto loop = image(kLoop);
    desk.flash(board, loop);
    desk.setFlashDataWord(board, 0x12345678U);
    desk.reset(board);
    assert(desk.flashDataWord(board) == 0x12345678U);

    const std::string chrono =
        desk.addChronoCell("clock", 10, 1'700'000'000ULL);
    desk.attachChronoCell(board, chrono);
    desk.setChronoTime(chrono, 42, 1'700'000'123ULL);
    assert(desk.chronoSeconds(chrono) == 42);
    assert(desk.chronoUnixSeconds(chrono) == 1'700'000'123ULL);

    // Read the guest-visible elapsed-seconds word and persist it through SYS.
    const auto readChrono = image(std::array<std::uint32_t, 5>{
        0x4000c0b7U,                         // lui x1,0x4000c EXT_BUS
        encodeI(0, 1, 2, 2, 0x03),            // lw x2,0(x1)
        0x400002b7U,                         // lui x5,0x40000 SYS
        encodeS(0x10, 5, 2, 2),              // sw x2,SYS_PERSISTENT_WORD
        0x0000006fU,
    });
    desk.flash(board, readChrono);
    desk.step();
    assert(desk.flashDataWord(board) == 42);

    std::array<std::uint8_t, 4> bytes{};
    assert(desk.readPhysical(board, 0, bytes));
    assert(!desk.writePhysical(board, 0, bytes));
    assert(desk.writePhysical(board, 0x20000000U, bytes));
    assert(desk.readPhysical(board, 0x20000000U, bytes));
    assert(desk.debugRegisterCount(board) == 33);
    std::array<std::uint32_t, 33> registers{};
    assert(desk.readDebugRegisters(board, registers));
    registers[1] = 99;
    assert(desk.writeDebugRegisters(board, registers));
    assert(desk.readDebugRegisters(board, registers));
    assert(registers[1] == 99);
    assert(desk.setBreakpoint(board, desk.board(board).pc,
                              BreakpointKind::Hardware));
    desk.clearBreakpoints(board);
    desk.halt(board);
    assert(desk.isHalted(board));
    desk.debugStep(board);
    assert(desk.isHalted(board));
    desk.resume(board);
    assert(!desk.isHalted(board));

    const auto uartFirmware = image(std::array<std::uint32_t, 11>{
        0x400020b7U,                         // lui x1,0x40002 UART0
        0x00002137U,                         // lui x2,2
        encodeI(0x580, 2, 0, 2, 0x13),       // addi x2,x2,9600
        encodeS(0, 1, 2, 2),                 // baud
        encodeI(72, 0, 0, 3, 0x13),           // 'H'
        encodeS(4, 1, 3, 2),
        encodeI(73, 0, 0, 3, 0x13),           // 'I'
        encodeS(4, 1, 3, 2),
        encodeI(10, 0, 0, 3, 0x13),          // newline
        encodeS(4, 1, 3, 2),
        0x0000006fU,
    });
    Desk uart;
    const std::string sender = uart.addBoard("sender", Chip::M0);
    const std::string hostUart = uart.addUartBridge("host_uart");
    uart.flash(sender, uartFirmware);
    uart.connect({sender, Pin::Uart0Tx}, {hostUart, Pin::Rx});
    std::vector<std::uint8_t> transmitted;
    uart.setUartBridgeRxCallback(hostUart, [&transmitted](std::uint8_t byte) {
        transmitted.push_back(byte);
    });
    uart.step(6);
    assert((transmitted == std::vector<std::uint8_t>{'H', 'I', '\n'}));

    const auto echoFirmware = image(std::array<std::uint32_t, 10>{
        0x400020b7U,                         // lui x1,0x40002 UART0
        0x00002137U,                         // lui x2,2
        encodeI(0x580, 2, 0, 2, 0x13),       // baud 9600
        encodeS(0, 1, 2, 2),                 // configure baud
        encodeI(8, 1, 2, 3, 0x03),            // poll status
        encodeI(2, 3, 7, 3, 0x13),            // RX_AVAILABLE
        encodeB(-8, 3, 0, 0),                // wait for a byte
        encodeI(12, 1, 2, 4, 0x03),           // pop RX byte
        encodeS(4, 1, 4, 2),                 // echo through TX FIFO
        encodeJ(-20, 0),                     // poll again
    });
    Desk pingPong;
    const std::string echoBoard = pingPong.addBoard("echo", Chip::M0);
    const std::string echoBridge = pingPong.addUartBridge("host_uart");
    pingPong.flash(echoBoard, echoFirmware);
    pingPong.connect({echoBridge, Pin::Tx}, {echoBoard, Pin::Uart0Rx});
    pingPong.connect({echoBoard, Pin::Uart0Tx}, {echoBridge, Pin::Rx});
    std::vector<std::uint8_t> echoed;
    pingPong.setUartBridgeRxCallback(
        echoBridge, [&echoed](std::uint8_t byte) { echoed.push_back(byte); });
    assert(pingPong.enqueueUartBridgeTx(echoBridge, 'P'));
    pingPong.step(8);
    assert((echoed == std::vector<std::uint8_t>{'P'}));

    Desk disconnectedRx;
    const std::string quietSender =
        disconnectedRx.addBoard("sender", Chip::M0);
    const std::string receiveEndpoint =
        disconnectedRx.addUartBridge("host_uart");
    disconnectedRx.flash(quietSender, uartFirmware);
    std::vector<std::uint8_t> silent;
    disconnectedRx.setUartBridgeRxCallback(
        receiveEndpoint,
        [&silent](std::uint8_t byte) { silent.push_back(byte); });
    disconnectedRx.step(6);
    assert(silent.empty());

    Desk hostToGuest;
    const std::string receiver = hostToGuest.addBoard("receiver", Chip::M0);
    const std::string transmitEndpoint =
        hostToGuest.addUartBridge("host_uart");
    hostToGuest.flash(receiver, image(kLoop));
    hostToGuest.connect({transmitEndpoint, Pin::Tx},
                        {receiver, Pin::Uart0Rx});
    assert(hostToGuest.enqueueUartBridgeTx(transmitEndpoint, 'A'));
    hostToGuest.step(6);
    const auto incoming =
        hostToGuest.pinSamples({receiver, Pin::Uart0Rx});
    assert(incoming.size() == 6 * kSamplesPerQuantum);
    assert(std::any_of(incoming.begin(), incoming.end(),
                       [](float voltage) { return voltage < 0.1F; }));

    Desk disconnectedTx;
    const std::string isolatedReceiver =
        disconnectedTx.addBoard("receiver", Chip::M0);
    const std::string isolatedEndpoint =
        disconnectedTx.addUartBridge("host_uart");
    disconnectedTx.flash(isolatedReceiver, echoFirmware);
    disconnectedTx.connect({isolatedReceiver, Pin::Uart0Tx},
                           {isolatedEndpoint, Pin::Rx});
    std::vector<std::uint8_t> noEcho;
    disconnectedTx.setUartBridgeRxCallback(
        isolatedEndpoint,
        [&noEcho](std::uint8_t byte) { noEcho.push_back(byte); });
    assert(disconnectedTx.enqueueUartBridgeTx(isolatedEndpoint, 'A'));
    disconnectedTx.step(6);
    const auto isolated =
        disconnectedTx.pinSamples({isolatedReceiver, Pin::Uart0Rx});
    assert(std::all_of(isolated.begin(), isolated.end(),
                       [](float voltage) { return voltage > 3.2F; }));
    assert(noEcho.empty());

    Desk removable;
    const std::string removableBoard = removable.addBoard("receiver", Chip::M0);
    std::string removableBridge = removable.addUartBridge("host_uart");
    removable.connect({removableBridge, Pin::Tx},
                      {removableBoard, Pin::Uart0Rx});
    assert(removable.enqueueUartBridgeTx(removableBridge, 'X'));
    removable.removeComponent(removableBridge);
    assert(removable.connections().empty());
    removableBridge = removable.addUartBridge("host_uart");
    std::vector<std::uint8_t> stale;
    removable.setUartBridgeRxCallback(
        removableBridge, [&stale](std::uint8_t byte) { stale.push_back(byte); });
    removable.step(2);
    assert(stale.empty());
}

} // namespace

int main() {
    testEchoCrystal440HzDelay();
    testEntangledPinsLinkWithoutCableAndCanBeRenamed();
    testPotentiometerIsAnAdjustableDivider();
    testSpeakerAndPiezoSourcesAreCapturable();
    testPersistentWordChronoDebugAndUartBridge();
}
