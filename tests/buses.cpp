#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using bitling::Chip;
using bitling::Desk;
using bitling::NetFault;
using bitling::Pin;
using bitling::PinRef;
using bitling::kSamplesPerQuantum;

constexpr std::uint32_t kResultsAddress = UINT32_C(0x20000100);
constexpr float kLogicThreshold = 1.65F;
constexpr std::uint32_t kChronoUnixSeconds = UINT32_C(0x12345678);

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::vector<std::uint8_t> readImage(const char* path) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "cannot open guest ELF");
    const std::vector<char> raw{std::istreambuf_iterator<char>(input),
                                std::istreambuf_iterator<char>()};
    std::vector<std::uint8_t> image;
    image.reserve(raw.size());
    for (const char byte : raw) {
        image.push_back(static_cast<std::uint8_t>(
            static_cast<unsigned char>(byte)));
    }
    require(!image.empty(), "guest ELF is empty");
    return image;
}

template <std::size_t N>
std::array<std::uint32_t, N> readResultWords(const Desk& desk,
                                              std::string_view board) {
    std::array<std::uint8_t, N * sizeof(std::uint32_t)> bytes{};
    require(desk.readPhysical(board, kResultsAddress, bytes),
            "could not read guest result SRAM");
    std::array<std::uint32_t, N> words{};
    for (std::size_t i = 0; i < N; ++i) {
        const std::size_t offset = i * sizeof(std::uint32_t);
        words[i] = static_cast<std::uint32_t>(bytes[offset]) |
                   (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
                   (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
                   (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
    }
    return words;
}

void connect(Desk& desk, std::string_view deviceA, Pin pinA,
             std::string_view deviceB, Pin pinB) {
    desk.connect({std::string(deviceA), pinA}, {std::string(deviceB), pinB});
}

std::string addChrono(Desk& desk, std::string_view board,
                      std::string_view id) {
    const std::string chrono = desk.addChronoCell(
        std::string(id), 17, kChronoUnixSeconds);
    desk.attachChronoCell(board, chrono);
    connect(desk, board, Pin::I2c0Scl, chrono, Pin::Scl);
    connect(desk, board, Pin::I2c0Sda, chrono, Pin::Sda);
    connect(desk, board, Pin::Gnd, chrono, Pin::Gnd);
    return chrono;
}

void connectI2cOled(Desk& desk, std::string_view board,
                    std::string_view oled) {
    connect(desk, board, Pin::I2c0Scl, oled, Pin::Scl);
    connect(desk, board, Pin::I2c0Sda, oled, Pin::Sda);
}

void connectSpi1Oled(Desk& desk, std::string_view board,
                     std::string_view oled) {
    connect(desk, board, Pin::Spi1Sck, oled, Pin::Sck);
    connect(desk, board, Pin::Spi1Mosi, oled, Pin::Mosi);
    connect(desk, board, Pin::Spi1Cs, oled, Pin::Cs);
}

void connectParallelPanel(Desk& desk, std::string_view board,
                          std::string_view panel) {
    connect(desk, board, Pin::Gpio0, panel, Pin::Mosi);
    connect(desk, board, Pin::Gpio1, panel, Pin::D1);
    connect(desk, board, Pin::Gpio2, panel, Pin::D2);
    connect(desk, board, Pin::Gpio3, panel, Pin::D3);
    connect(desk, board, Pin::Gpio4, panel, Pin::Sck);
    connect(desk, board, Pin::Gpio5, panel, Pin::Dc);
    connect(desk, board, Pin::Gpio6, panel, Pin::Cs);
}

std::size_t transitions(const std::vector<float>& samples) {
    std::size_t count = 0;
    bool previous = false;
    bool initialized = false;
    for (const float voltage : samples) {
        const bool high = voltage >= kLogicThreshold;
        if (initialized && high != previous) {
            ++count;
        }
        previous = high;
        initialized = true;
    }
    return count;
}

void testFastUartAcrossBoards(const std::vector<std::uint8_t>& firmware) {
    Desk desk;
    const std::string a = desk.addBoard("uart-a", Chip::DSP1);
    const std::string b = desk.addBoard("uart-b", Chip::DSP1);
    desk.flash(a, firmware);
    desk.flash(b, firmware);
    desk.setFlashDataWord(a, 0);
    desk.setFlashDataWord(b, 1);
    connect(desk, a, Pin::Uart0Tx, b, Pin::Uart0Rx);
    connect(desk, b, Pin::Uart0Tx, a, Pin::Uart0Rx);
    desk.step();
    require(readResultWords<10>(desk, a)[0] == 0 &&
                readResultWords<10>(desk, b)[0] == 0,
            "fast UART sideband bypassed the quantum boundary");
    desk.step();

    const auto aResult = readResultWords<10>(desk, a);
    const auto bResult = readResultWords<10>(desk, b);
    require(aResult[0] == 1 && aResult[1] == UINT32_C(0x3c),
            "DSP1 A did not receive the fast UART byte from B");
    require(bResult[0] == 1 && bResult[1] == UINT32_C(0xa5),
            "DSP1 B did not receive the fast UART byte from A");

    const auto txA = desk.pinSamples({a, Pin::Uart0Tx},
                                     12 * kSamplesPerQuantum);
    const auto txB = desk.pinSamples({b, Pin::Uart0Tx},
                                     12 * kSamplesPerQuantum);
    const auto rx = desk.pinSamples({b, Pin::Uart0Rx}, 12 * kSamplesPerQuantum);
    require(transitions(txA) >= 4 && transitions(txB) >= 4,
            "fast UART TX waveform did not reflect the transmitted byte");
    require(txA != txB,
            "fast UART TX waveform ignored the guest's different data byte");
    require(transitions(rx) >= 4,
            "fast UART RX waveform did not follow the connected byte path");
    desk.step(10);
    require(readResultWords<10>(desk, a)[0] == 1 &&
                readResultWords<10>(desk, b)[0] == 1,
            "fast UART queued duplicate bytes after the boundary delivery");

    Desk disconnected;
    const std::string sender = disconnected.addBoard("sender", Chip::DSP1);
    const std::string receiver =
        disconnected.addBoard("receiver", Chip::DSP1);
    disconnected.flash(sender, firmware);
    disconnected.flash(receiver, firmware);
    connect(disconnected, sender, Pin::Uart0Tx, receiver, Pin::Uart0Rx);
    connect(disconnected, receiver, Pin::Uart0Tx, sender, Pin::Uart0Rx);
    disconnected.disconnect({sender, Pin::Uart0Tx},
                            {receiver, Pin::Uart0Rx});
    disconnected.step(12);
    const auto receiverResult = readResultWords<10>(disconnected, receiver);
    require(receiverResult[0] == 0,
            "fast UART delivered a byte across a disconnected TX/RX net");
}

void testFastUartHostBridge(const std::vector<std::uint8_t>& firmware) {
    Desk desk;
    const std::string board = desk.addBoard("bridge-dsp", Chip::DSP1);
    desk.flash(board, firmware);
    desk.setFlashDataWord(board, 0);
    const std::string bridge =
        desk.addUartBridge("fast-host", UINT32_C(38400));
    connect(desk, bridge, Pin::Tx, board, Pin::Uart0Rx);
    connect(desk, board, Pin::Uart0Tx, bridge, Pin::Rx);
    std::vector<std::uint8_t> received;
    desk.setUartBridgeRxCallback(
        bridge, [&received](std::uint8_t byte) { received.push_back(byte); });
    require(desk.enqueueUartBridgeTx(bridge, UINT8_C(0x5a)),
            "fast UART host bridge rejected an available TX byte");

    desk.step();
    require(received == std::vector<std::uint8_t>{UINT8_C(0xa5)},
            "fast UART host callback did not receive the guest byte");
    require(readResultWords<10>(desk, board)[0] == 0,
            "fast UART host bridge bypassed the MCU quantum boundary");
    desk.step();
    const auto result = readResultWords<10>(desk, board);
    require(result[0] == 1 && result[1] == UINT32_C(0x5a),
            "fast UART host bridge byte did not reach the guest RX FIFO");
    require(transitions(desk.pinSamples({bridge, Pin::Tx})) >= 4 &&
                transitions(desk.pinSamples({board, Pin::Uart0Rx})) >= 4,
            "fast UART host bridge did not expose connected line activity");
}

void testWireValidatedDisplaysAndWaveforms(
    const std::vector<std::uint8_t>& firmware) {
    Desk desk;
    const std::string board = desk.addBoard("dsp", Chip::DSP1);
    desk.flash(board, firmware);
    const std::string spiOled = desk.addOled("spi-oled");
    const std::string i2cOled = desk.addOled("i2c-oled");
    const std::string panel = desk.addPanel("parallel-panel", 2, 1);
    connectSpi1Oled(desk, board, spiOled);
    connectI2cOled(desk, board, i2cOled);
    connectParallelPanel(desk, board, panel);
    const std::string chrono = addChrono(desk, board, "chrono");
    (void)chrono;
    desk.step(16);

    const auto result = readResultWords<10>(desk, board);
    require(result[2] == 1, "SPI1 guest did not finish its byte frame");
    require(result[3] == 1, "parallel GPIO guest did not finish its frame");
    require(result[4] == 1, "I2C0 guest did not finish its OLED write");
    require(result[5] == 4, "I2C0 guest did not read all wired Chrono bytes");
    require(result[6] == UINT32_C(0x78) &&
                result[7] == UINT32_C(0x56) &&
                result[8] == UINT32_C(0x34) &&
                result[9] == UINT32_C(0x12),
            "I2C0 Chrono data did not match the attached cell");

    const auto spiFrame = desk.oled(spiOled);
    require(spiFrame.frame_count == 1,
            "SPI1 display did not accept one correctly wired frame");
    require(spiFrame.framebuffer[0] == UINT8_C(0x55) &&
                spiFrame.framebuffer[1] == UINT8_C(0xaa),
            "SPI1 display bytes did not match the guest burst");
    for (std::size_t i = 0; i < spiFrame.framebuffer.size(); ++i) {
        require(spiFrame.framebuffer[i] ==
                    ((i & 1U) == 0 ? UINT8_C(0x55) : UINT8_C(0xaa)),
                "SPI1 display frame differs from the guest byte pattern");
    }

    const auto i2cFrame = desk.oled(i2cOled);
    require(i2cFrame.frame_count == 1,
            "I2C0 display did not accept one correctly wired frame");
    require(i2cFrame.framebuffer[0] == UINT8_C(0x55) &&
                i2cFrame.framebuffer[1] == UINT8_C(0xaa),
            "I2C0 display bytes did not match the guest burst");
    for (std::size_t i = 0; i < i2cFrame.framebuffer.size(); ++i) {
        require(i2cFrame.framebuffer[i] ==
                    ((i & 1U) == 0 ? UINT8_C(0x55) : UINT8_C(0xaa)),
                "I2C0 display frame differs from the guest byte pattern");
    }

    const auto parallelFrame = desk.panel(panel);
    require(parallelFrame.frame_count == 1,
            "GPIO parallel panel did not accept one complete frame");
    require(parallelFrame.framebuffer ==
                std::vector<std::uint8_t>{0xf8, 0x00, 0x07, 0xe0},
            "GPIO parallel panel did not latch the guest's 4-bit transfer");

    require(transitions(desk.pinSamples({board, Pin::Spi1Sck})) > 8,
            "SPI1 clock has no burst activity in the probe history");
    require(transitions(desk.pinSamples({board, Pin::Spi1Mosi})) > 8,
            "SPI1 data waveform does not reflect frame bytes");
    require(transitions(desk.pinSamples({board, Pin::I2c0Scl})) > 8,
            "I2C0 clock has no byte activity in the probe history");
    require(transitions(desk.pinSamples({board, Pin::I2c0Sda})) > 8,
            "I2C0 data waveform does not reflect addressed traffic");
    require(transitions(desk.pinSamples({board, Pin::Gpio0})) > 2,
            "parallel GPIO data waveform has no visible nibble activity");
}

void testM0I2cOledAndChrono(
    const std::vector<std::uint8_t>& firmware) {
    Desk desk;
    const std::string board = desk.addBoard("m0-i2c", Chip::M0);
    desk.flash(board, firmware);
    const std::string oled = desk.addOled("m0-oled");
    connectI2cOled(desk, board, oled);
    const std::string chrono = addChrono(desk, board, "m0-chrono");
    (void)chrono;
    desk.step(16);

    const auto result = readResultWords<6>(desk, board);
    require(result[0] == 1 && result[1] == 4,
            "M0 I2C0 guest did not complete the OLED write and Chrono read");
    require(result[2] == UINT32_C(0x78) &&
                result[3] == UINT32_C(0x56) &&
                result[4] == UINT32_C(0x34) &&
                result[5] == UINT32_C(0x12),
            "M0 I2C0 Chrono response did not match the wired cell");
    const auto frame = desk.oled(oled);
    require(frame.frame_count == 1,
            "M0 I2C0 did not update its correctly wired OLED");
    for (std::size_t i = 0; i < frame.framebuffer.size(); ++i) {
        require(frame.framebuffer[i] ==
                    ((i & 1U) == 0 ? UINT8_C(0x55) : UINT8_C(0xaa)),
                "M0 I2C0 OLED frame differs from guest data");
    }
    require(transitions(desk.pinSamples({board, Pin::I2c0Scl})) > 8 &&
                transitions(desk.pinSamples({board, Pin::I2c0Sda})) > 8,
            "M0 I2C0 pin histories omit the wired bus waveform");
}

void testSoc1Spi1(const std::vector<std::uint8_t>& firmware) {
    Desk desk;
    const std::string board = desk.addBoard("soc1-spi1", Chip::SOC1);
    desk.flash(board, firmware);
    const std::string oled = desk.addOled("soc1-oled");
    connectSpi1Oled(desk, board, oled);
    desk.step(4);
    const auto frame = desk.oled(oled);
    require(frame.frame_count == 1 &&
                frame.framebuffer[0] == UINT8_C(0x55) &&
                frame.framebuffer[1] == UINT8_C(0xaa),
            "SOC1 SPI1 did not transfer the guest OLED frame");
    require(transitions(desk.pinSamples({board, Pin::Spi1Sck})) > 8,
            "SOC1 SPI1 clock waveform is not visible");
}

void testDisconnectedBuses(const std::vector<std::uint8_t>& busFirmware,
                           const std::vector<std::uint8_t>& i2cFirmware) {
    Desk spiDesk;
    const std::string dsp = spiDesk.addBoard("spi-disconnected", Chip::DSP1);
    spiDesk.flash(dsp, busFirmware);
    const std::string spiOled = spiDesk.addOled("spi-oled");
    connectSpi1Oled(spiDesk, dsp, spiOled);
    spiDesk.disconnect({dsp, Pin::Spi1Sck}, {spiOled, Pin::Sck});
    const std::string chrono = spiDesk.addChronoCell("chrono", 0, 0x12345678);
    spiDesk.attachChronoCell(dsp, chrono);
    connect(spiDesk, dsp, Pin::I2c0Scl, chrono, Pin::Scl);
    connect(spiDesk, dsp, Pin::I2c0Sda, chrono, Pin::Sda);
    connect(spiDesk, dsp, Pin::Gnd, chrono, Pin::Gnd);
    spiDesk.step(16);
    require(spiDesk.oled(spiOled).frame_count == 0,
            "SPI1 burst reached a display after disconnecting SCK");

    Desk i2cDesk;
    const std::string m0 = i2cDesk.addBoard("i2c-disconnected", Chip::M0);
    i2cDesk.flash(m0, i2cFirmware);
    const std::string i2cOled = i2cDesk.addOled("i2c-oled");
    connectI2cOled(i2cDesk, m0, i2cOled);
    const std::string cell = i2cDesk.addChronoCell("chrono", 0, 0x12345678);
    i2cDesk.attachChronoCell(m0, cell);
    connect(i2cDesk, m0, Pin::I2c0Scl, cell, Pin::Scl);
    connect(i2cDesk, m0, Pin::I2c0Sda, cell, Pin::Sda);
    connect(i2cDesk, m0, Pin::Gnd, cell, Pin::Gnd);
    i2cDesk.disconnect({m0, Pin::I2c0Sda}, {i2cOled, Pin::Sda});
    i2cDesk.disconnect({m0, Pin::I2c0Sda}, {cell, Pin::Sda});
    i2cDesk.step(16);
    require(i2cDesk.oled(i2cOled).frame_count == 0,
            "I2C0 burst reached an OLED after disconnecting SDA");
    const auto result = readResultWords<6>(i2cDesk, m0);
    require(result[1] == 0,
            "I2C0 returned Chrono bytes without a complete wired bus");
}

void testBusShortsAndInvalidPins(
    const std::vector<std::uint8_t>& busFirmware,
    const std::vector<std::uint8_t>& i2cFirmware) {
    Desk spiDesk;
    const std::string dsp = spiDesk.addBoard("spi-short", Chip::DSP1);
    spiDesk.flash(dsp, busFirmware);
    const std::string spiOled = spiDesk.addOled("spi-oled");
    connectSpi1Oled(spiDesk, dsp, spiOled);
    connect(spiDesk, dsp, Pin::Spi1Sck, dsp, Pin::Gnd);
    const std::string chrono = spiDesk.addChronoCell("chrono", 0, 0x12345678);
    spiDesk.attachChronoCell(dsp, chrono);
    connect(spiDesk, dsp, Pin::I2c0Scl, chrono, Pin::Scl);
    connect(spiDesk, dsp, Pin::I2c0Sda, chrono, Pin::Sda);
    connect(spiDesk, dsp, Pin::Gnd, chrono, Pin::Gnd);
    spiDesk.step(16);
    require(spiDesk.board(dsp).electrical_fault == NetFault::ShortCircuit,
            "SPI1 clock short did not trip the board");
    require(spiDesk.oled(spiOled).frame_count == 0,
            "SPI1 display accepted a burst while its clock net was shorted");

    Desk i2cDesk;
    const std::string m0 = i2cDesk.addBoard("i2c-short", Chip::M0);
    i2cDesk.flash(m0, i2cFirmware);
    const std::string i2cOled = i2cDesk.addOled("i2c-oled");
    connectI2cOled(i2cDesk, m0, i2cOled);
    const std::string cell = i2cDesk.addChronoCell("chrono", 0, 0x12345678);
    i2cDesk.attachChronoCell(m0, cell);
    connect(i2cDesk, m0, Pin::I2c0Scl, cell, Pin::Scl);
    connect(i2cDesk, m0, Pin::I2c0Sda, cell, Pin::Sda);
    connect(i2cDesk, m0, Pin::Gnd, cell, Pin::Gnd);
    connect(i2cDesk, m0, Pin::I2c0Scl, m0, Pin::Gnd);
    i2cDesk.step(16);
    require(i2cDesk.board(m0).electrical_fault == NetFault::ShortCircuit,
            "I2C0 clock short did not trip the board");
    require(i2cDesk.oled(i2cOled).frame_count == 0,
            "I2C0 display accepted a burst while its clock net was shorted");

    Desk invalid;
    const std::string m0Board = invalid.addBoard("m0", Chip::M0);
    const std::string pad = invalid.addPad("pad");
    bool rejected = false;
    try {
        invalid.connect({m0Board, Pin::Spi1Sck}, {pad, Pin::A});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected, "M0 accepted an SPI1 pin that it does not implement");
}

} // namespace

int main(int argc, char** argv) {
    require(argc == 3, "usage: bitling_bus_tests bus_test.elf i2c_test.elf");
    const auto busFirmware = readImage(argv[1]);
    const auto i2cFirmware = readImage(argv[2]);
    testFastUartAcrossBoards(busFirmware);
    testFastUartHostBridge(busFirmware);
    testWireValidatedDisplaysAndWaveforms(busFirmware);
    testM0I2cOledAndChrono(i2cFirmware);
    testSoc1Spi1(busFirmware);
    testDisconnectedBuses(busFirmware, i2cFirmware);
    testBusShortsAndInvalidPins(busFirmware, i2cFirmware);
    return 0;
}
