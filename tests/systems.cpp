#include "sim/desk.hpp"
#include "sim/soc_devices.hpp"

#include <algorithm>
#include <bitling_system.h>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace bitling;

namespace {

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::vector<std::uint8_t> readImage(const char* path) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "cannot open firmware ELF");
    const std::vector<char> raw{std::istreambuf_iterator<char>(input),
                                std::istreambuf_iterator<char>()};
    std::vector<std::uint8_t> image;
    image.reserve(raw.size());
    for (const char byte : raw) {
        image.push_back(static_cast<std::uint8_t>(
            static_cast<unsigned char>(byte)));
    }
    require(!image.empty(), "firmware ELF is empty");
    return image;
}

void connect(Desk& desk, std::string_view a, Pin aPin,
             std::string_view b, Pin bPin) {
    desk.connect({std::string(a), aPin}, {std::string(b), bPin});
}

bool contains(const std::vector<std::uint8_t>& bytes, std::string_view text) {
    return std::search(bytes.begin(), bytes.end(), text.begin(), text.end()) !=
           bytes.end();
}

bool isValidNoteFrame(const RfAirFrame& frame) {
    if (frame.bytes.size() < 4) {
        return false;
    }
    const std::size_t length = static_cast<std::size_t>(frame.bytes[0]) |
                               (static_cast<std::size_t>(frame.bytes[1]) << 8U);
    if (length != BITLING_RF_NOTE_PAYLOAD_BYTES ||
        frame.bytes.size() != length + 4U) {
        return false;
    }
    const std::span<const std::uint8_t> protectedBytes(frame.bytes.data(),
                                                       length + 2U);
    const std::uint16_t receivedCrc =
        static_cast<std::uint16_t>(frame.bytes[length + 2U]) |
        static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(frame.bytes[length + 3U]) << 8U);
    if (rfCrc16(protectedBytes) != receivedCrc) {
        return false;
    }
    return frame.bytes[2] == BITLING_RF_NOTE_MAGIC &&
           frame.bytes[3] == BITLING_RF_NOTE_VERSION &&
           frame.bytes[4] == BITLING_RF_NOTE_TYPE;
}

void testLivingDesk(const char* motherboardElf, const char* terminalElf,
                    const char* radioElf) {
    const auto motherboardImage = readImage(motherboardElf);
    const auto terminalImage = readImage(terminalElf);
    const auto radioImage = readImage(radioElf);

    Desk desk;
    const std::string motherboard =
        desk.addBoard("motherboard", Chip::SOC1, 8U * 1024U * 1024U);
    const std::string terminal =
        desk.addBoard("terminal", Chip::SOC1, 4U * 1024U * 1024U);
    const std::string radio = desk.addBoard("radio", Chip::DSP1);
    desk.flash(motherboard, motherboardImage);
    desk.flash(terminal, terminalImage);
    desk.flash(radio, radioImage);

    const std::string terminalDisplay =
        desk.addPanel("terminal-display", BITLING_TERMINAL_TFT_WIDTH,
                      BITLING_TERMINAL_TFT_HEIGHT);
    const std::string radioTft =
        desk.addPanel("radio-tft", BITLING_RADIO_TFT_WIDTH,
                      BITLING_RADIO_TFT_HEIGHT);
    const std::string keyboard = desk.addKeyboardMatrix("keyboard-terminal");
    const std::string radioTune = desk.addPotentiometer("pot-radio-tune");
    const std::string radioVolume = desk.addPotentiometer("pot-radio-volume");
    const std::string speaker = desk.addPad("speaker-radio", radio);
    desk.setPotentiometer(radioTune, 1351.0F / 4095.0F);
    const std::string cardSlot =
        desk.addCardSlot("card-slot-motherboard", true);
    const std::string motherboardRadio =
        desk.addRfTrx1("rftrx-motherboard", {0.0, 0.0, 0.0});
    const std::string radioTrx =
        desk.addRfTrx1("rftrx-radio", {0.2, 0.0, 0.0});
    desk.attachRfTrx1(motherboard, motherboardRadio);
    desk.attachRfTrx1(radio, radioTrx);
    const std::string etherSense =
        desk.addEtherSense("ether-sense-live", {0.1, 0.0, 0.0});

    connect(desk, motherboard, Pin::Uart0Tx, terminal, Pin::Uart0Rx);
    connect(desk, terminal, Pin::Uart0Tx, motherboard, Pin::Uart0Rx);
    connect(desk, terminal, Pin::Spi0Sck, terminalDisplay, Pin::Sck);
    connect(desk, terminal, Pin::Spi0Mosi, terminalDisplay, Pin::Mosi);
    connect(desk, terminal, Pin::Spi0Cs, terminalDisplay, Pin::Cs);
    connect(desk, radio, Pin::Spi0Sck, radioTft, Pin::Sck);
    connect(desk, radio, Pin::Spi0Mosi, radioTft, Pin::Mosi);
    connect(desk, radio, Pin::Spi0Cs, radioTft, Pin::Cs);
    connect(desk, radioTune, Pin::A, radio, Pin::Gnd);
    connect(desk, radioTune, Pin::Wiper, radio, Pin::Adc0);
    connect(desk, radioTune, Pin::B, radio, Pin::Vcc);
    connect(desk, radioVolume, Pin::A, radio, Pin::Gnd);
    connect(desk, radioVolume, Pin::Wiper, radio, Pin::Adc1);
    connect(desk, radioVolume, Pin::B, radio, Pin::Vcc);
    connect(desk, radio, Pin::Dac0, speaker, Pin::A);
    for (unsigned row = 0; row < 4; ++row) {
        connect(desk, keyboard, static_cast<Pin>(
                                    static_cast<unsigned>(Pin::Row0) + row),
                terminal, static_cast<Pin>(
                              static_cast<unsigned>(Pin::Gpio0) + row));
    }
    for (unsigned column = 0; column < 10; ++column) {
        connect(desk, keyboard,
                static_cast<Pin>(static_cast<unsigned>(Pin::Column0) + column),
                terminal, static_cast<Pin>(
                             static_cast<unsigned>(Pin::Gpio4) + column));
    }
    connect(desk, cardSlot, Pin::Present, motherboard, Pin::BlockPresent);
    connect(desk, cardSlot, Pin::Vcc, motherboard, Pin::Vcc);

    // Restore the card image before the first electrical sample; the guest
    // must still see storage only after the actual Present/VCC nets resolve.
    std::vector<std::uint8_t> image(soc1::kBlockImageBytes, 0);
    require(desk.restoreBlockImage(motherboard, image),
            "could not restore SOC1 block image");
    require(!desk.blockDirty(motherboard),
            "restoring the card image unexpectedly marked it dirty");

    const std::string hostBridge =
        desk.addUartBridge("host-uart-motherboard");
    connect(desk, hostBridge, Pin::Tx, motherboard, Pin::Uart1Rx);
    connect(desk, motherboard, Pin::Uart1Tx, hostBridge, Pin::Rx);
    std::vector<std::uint8_t> hostSerial;
    desk.setUartBridgeRxCallback(hostBridge, [&hostSerial](std::uint8_t byte) {
        hostSerial.push_back(byte);
    });

    std::vector<RfAirFrame> transmitted;
    desk.setRfTxCallback([&transmitted](RfAirFrame frame) {
        transmitted.push_back(std::move(frame));
    });

    desk.step(180);
    require(desk.cardSlot(cardSlot).available,
            "wired, powered card slot was not detected");
    if (!contains(hostSerial, "BITLING SOC1 S-MODE HOME SHELL")) {
        const BoardSnapshot boot = desk.board(motherboard);
        const std::string captured(hostSerial.begin(), hostSerial.end());
        const std::string fault =
            boot.cpu_fault ? std::to_string(*boot.cpu_fault) : "none";
        const auto uartTx = desk.pinSamples({motherboard, Pin::Uart1Tx});
        const auto uart0Tx = desk.pinSamples({motherboard, Pin::Uart0Tx});
        const auto lowSamples =
            std::count_if(uartTx.begin(), uartTx.end(),
                          [](float voltage) { return voltage < 0.1F; });
        const auto uart0LowSamples =
            std::count_if(uart0Tx.begin(), uart0Tx.end(),
                          [](float voltage) { return voltage < 0.1F; });
        throw std::runtime_error(
            "SOC1 did not boot on UART1; cycles=" +
            std::to_string(boot.cycles) + " pc=" + std::to_string(boot.pc) +
            " fault=" + fault + " uart0-low=" +
            std::to_string(uart0LowSamples) + " uart1-low=" +
            std::to_string(lowSamples) + " block-dirty=" +
            (desk.blockDirty(motherboard) ? "true" : "false") + " serial=[" +
            captured + "]");
    }
    require(desk.blockDirty(motherboard),
            "guest sector write did not dirty the card image");
    const auto writtenImage = desk.blockImage(motherboard);
    require(writtenImage.size() == soc1::kBlockImageBytes &&
                writtenImage[0] == 1,
            "guest boot counter was not committed to sector zero");
    require(desk.panel(terminalDisplay).frame_count > 0,
            "terminal ELF did not commit a full SPI0 RGB565 frame");
    require(desk.panel(radioTft).frame_count > 0,
            "radio ELF did not commit a full SPI0 RGB565 frame");

    constexpr std::string_view statusCommand = "status\n";
    for (const unsigned char byte : statusCommand) {
        require(desk.enqueueUartBridgeTx(hostBridge, byte),
                "host UART transmit FIFO unexpectedly full");
    }
    desk.step(120);
    if (!contains(hostSerial, "BLOCK OK")) {
        const std::string captured(hostSerial.begin(), hostSerial.end());
        throw std::runtime_error("SOC1 shell status failed: [" + captured + "]");
    }

    constexpr std::string_view hostCommand = "help\n";
    for (const unsigned char byte : hostCommand) {
        require(desk.enqueueUartBridgeTx(hostBridge, byte),
                "host UART transmit FIFO unexpectedly full");
    }
    desk.step(120);
    require(contains(hostSerial, "HELP STATUS RF"),
            "UART1 host command did not reach the SOC1 shell over its net");

    const std::size_t keyboardOutputStart = hostSerial.size();
    const auto typeKey = [&desk, &keyboard](unsigned row, unsigned column) {
        desk.pressKey(keyboard, row, column);
        desk.step(120);
        desk.releaseKey(keyboard, row, column);
        desk.step(8);
    };
    // Type HELP and Enter through real matrix contacts into the UART0 terminal.
    typeKey(2, 5); // H
    typeKey(1, 2); // E
    typeKey(2, 8); // L
    typeKey(1, 9); // P
    typeKey(3, 9); // Enter
    desk.step(80);
    const std::vector<std::uint8_t> keyboardOutput(
        hostSerial.begin() +
            static_cast<std::ptrdiff_t>(keyboardOutputStart),
        hostSerial.end());
    require(contains(keyboardOutput, "HELP STATUS RF"),
            "physical keyboard matrix input did not reach the shell over UART0");

    // A missing or shorted presence net must disable guest storage even though
    // the restored backing bytes remain available to the daemon.
    desk.disconnect({cardSlot, Pin::Present},
                    {motherboard, Pin::BlockPresent});
    desk.step();
    require(!desk.cardSlot(cardSlot).available,
            "disconnected card-detect net still exposed guest storage");
    require(desk.blockImage(motherboard) == writtenImage,
            "disconnecting the card lost its persistent backing image");
    desk.connect({cardSlot, Pin::Present},
                 {motherboard, Pin::BlockPresent});
    desk.connect({motherboard, Pin::BlockPresent},
                 {motherboard, Pin::Vcc});
    desk.step();
    require(!desk.cardSlot(cardSlot).available,
            "shorted card-detect net still exposed guest storage");
    require(!desk.board(motherboard).powered,
            "SOC1 short was not electrically protected");
    desk.disconnect({motherboard, Pin::BlockPresent},
                    {motherboard, Pin::Vcc});
    desk.setPowered(motherboard, true);
    desk.step();
    require(desk.cardSlot(cardSlot).available,
            "valid card-detect/VCC path did not restore guest storage");

    // The SOC1 shell emits its first scheduled note after 0.5 simulated seconds.
    desk.step(800);
    require(std::any_of(transmitted.begin(), transmitted.end(),
                        isValidNoteFrame),
            "motherboard did not transmit a valid CRC-protected RF note");
    const auto senseSamples = desk.pinSamples({etherSense, Pin::A});
    require(std::any_of(senseSamples.begin(), senseSamples.end(),
                        [](float voltage) { return voltage > 0.1F; }),
            "ether_sense output was not driven by actual RF energy");
    const auto dacSamples = desk.pinSamples({speaker, Pin::A});
    const auto recent = std::min<std::size_t>(dacSamples.size(), 4096);
    const auto first = dacSamples.end() - static_cast<std::ptrdiff_t>(recent);
    const auto [minimum, maximum] = std::minmax_element(first, dacSamples.end());
    if (maximum == dacSamples.end() || *maximum - *minimum <= 0.05F) {
        throw std::runtime_error(
            "valid received RF note did not produce a DAC waveform; samples=" +
            std::to_string(dacSamples.size()) + " min=" +
            std::to_string(minimum == dacSamples.end() ? 0.0F : *minimum) +
            " max=" +
            std::to_string(maximum == dacSamples.end() ? 0.0F : *maximum));
    }
    require(desk.panel(radioTft).frame_count > 1,
            "radio TFT did not refresh from live firmware state");
}

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 4,
                "expected motherboard.elf terminal.elf radio.elf paths");
        testLivingDesk(argv[1], argv[2], argv[3]);
    } catch (const std::exception& error) {
        std::cerr << "M3 living desk test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
