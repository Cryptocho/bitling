#include "circuit.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bitling::sim {
namespace {

std::vector<Pad> soc1Positions(std::string_view boardId) {
    std::vector<Pad> positions;
    positions.reserve(52);
    for (int x = 0; x < 13; ++x) {
        positions.push_back({std::string(boardId), x, 13});
    }
    for (int z = 13; z >= 1; --z) {
        positions.push_back({std::string(boardId), 13, z});
    }
    for (int x = 13; x >= 1; --x) {
        positions.push_back({std::string(boardId), x, 0});
    }
    for (int z = 0; z <= 12; ++z) {
        positions.push_back({std::string(boardId), 0, z});
    }
    return positions;
}

Pin soc1Pin(std::size_t index) {
    if (index < 48) {
        const unsigned value = static_cast<unsigned>(index);
        return value < 32
                   ? static_cast<Pin>(static_cast<unsigned>(Pin::Gpio0) + value)
                   : static_cast<Pin>(static_cast<unsigned>(Pin::Gpio32) + value - 32);
    }
    constexpr std::array<Pin, 4> serial = {
        Pin::Uart0Tx, Pin::Uart0Rx, Pin::Uart1Tx, Pin::Uart1Rx,
    };
    return serial[index - 48];
}

void bindSoc1Pins(Circuit& circuit, std::string_view boardId) {
    const auto positions = soc1Positions(boardId);
    for (std::size_t i = 0; i < positions.size(); ++i) {
        if (!circuit.bindPad(positions[i],
                             {std::string(boardId), soc1Pin(i)},
                             std::string(boardId))) {
            throw std::logic_error("failed to bind SOC1 physical pins");
        }
    }
}

Pad dsp1Pad(Circuit& circuit, std::string_view boardId, Pin signal) {
    for (int z = 0; z < 14; ++z) {
        for (int x = 0; x < 20; ++x) {
            const Pad pad{std::string(boardId), x, z};
            const auto pin = circuit.pinAt(pad);
            if (pin && *pin == PinRef{std::string(boardId), signal}) {
                return pad;
            }
        }
    }
    throw std::logic_error("DSP1 signal has no mapped perfboard hole");
}

Pad partPad(Circuit& circuit, std::string_view partId, Pin signal) {
    for (const Pad& pad : circuit.padsForPart(partId)) {
        const auto pin = circuit.pinAt(pad);
        if (pin && *pin == PinRef{std::string(partId), signal}) {
            return pad;
        }
    }
    throw std::logic_error("physical part pin has no mapped hole: " +
                           std::string(partId));
}

void addPart(Circuit& circuit, std::string id, std::string kind,
             std::string boardId, float gridX, float gridZ, bool fixed = true,
             float normalizedValue = 0.5F, float resistanceOhms = 0.0F) {
    const auto board = std::find_if(circuit.boards().begin(), circuit.boards().end(),
                                    [&](const Board& value) {
                                        return value.id == boardId;
                                    });
    if (board == circuit.boards().end()) {
        throw std::logic_error("part refers to an uninstalled board");
    }
    Part part;
    part.id = std::move(id);
    part.kind = std::move(kind);
    part.board = std::move(boardId);
    part.transform.positionMeters = gridToBoardMeters(*board, gridX, gridZ);
    part.fixed = fixed;
    part.normalizedValue = normalizedValue;
    part.resistanceOhms = resistanceOhms;
    if (!circuit.addPart(std::move(part))) {
        throw std::logic_error("failed to install a LivingDesk part");
    }
}

Board makeBoard(std::string id, Chip chip, std::string shell,
                Vec3 positionMeters, Vec3 rotationRadians = {}) {
    Board board;
    board.id = std::move(id);
    board.chip = chip;
    board.shellAsset = std::move(shell);
    board.transform.positionMeters = positionMeters;
    board.transform.rotationRadians = rotationRadians;
    return board;
}

void requireBoard(Circuit& circuit, Board board) {
    if (!circuit.addBoard(std::move(board))) {
        throw std::logic_error("failed to install a LivingDesk board");
    }
}

void wire(Circuit& circuit, Pad a, Pad b) {
    if (!circuit.connect(std::move(a), std::move(b))) {
        throw std::logic_error("failed to install a LivingDesk jumper");
    }
}

void wirePartPin(Circuit& circuit, std::string_view partId, Pin partPin,
                 Pad boardPad) {
    wire(circuit, partPad(circuit, partId, partPin), std::move(boardPad));
}

void bindHeader(Circuit& circuit, std::string_view boardId, int centerX,
                Pin tx, Pin rx) {
    const std::array<Pin, 3> pins = {tx, rx, Pin::Gnd};
    for (int i = 0; i < 3; ++i) {
        const Pad pad{std::string(boardId), centerX - 1 + i, 0};
        if (!circuit.bindPad(pad, {std::string(boardId), pins[i]},
                             std::string(boardId))) {
            throw std::logic_error("failed to bind a serial header pad");
        }
    }
}

void connectSpiPanel(Circuit& circuit, std::string_view boardId,
                     std::string_view panelId) {
    constexpr std::array<std::pair<Pin, Pin>, 3> spiPins = {{
        {Pin::Sck, Pin::Spi0Sck},
        {Pin::Mosi, Pin::Spi0Mosi},
        {Pin::Cs, Pin::Spi0Cs},
    }};
    for (const auto& [panelPin, boardPin] : spiPins) {
        wirePartPin(circuit, panelId, panelPin,
                    dsp1Pad(circuit, boardId, boardPin));
    }
}

}  // namespace

void installLivingDesk(Circuit& circuit) {
    // Reuse the exact scope, synth, and pet builds rather than duplicating
    // their electrical circuits; the M1 Starter remains a separate preset.
    circuit.installPreset(Preset::Scope);
    circuit.installPreset(Preset::GuestSynth);
    circuit.installPreset(Preset::Pet);

    const float tilt9 = 9.0F * 0.017453292519943295F;
    if (!circuit.setBoardTransform(
            "dsp1", {{-0.076F, 0.0075F, 0.0F}, {}}) ||
        !circuit.setBoardTransform(
            "synth", {{0.0F, 0.0115F, 0.0F}, {tilt9, 0.0F, 0.0F}}) ||
        !circuit.setBoardTransform(
            "pet", {{0.076F, 0.0075F, 0.0F}, {}})) {
        throw std::logic_error("failed to place reused LivingDesk boards");
    }

    requireBoard(circuit,
                 makeBoard("motherboard", Chip::SOC1, "motherboard_tray",
                           {-0.076F, 0.0075F, -0.064F}));
    requireBoard(circuit,
                 makeBoard("terminal", Chip::DSP1, "terminal_case",
                           {0.0F, 0.0075F, -0.064F}));
    requireBoard(circuit,
                 makeBoard("radio", Chip::DSP1, "radio_case",
                           {0.076F, 0.0075F, -0.064F}));

    bindSoc1Pins(circuit, "motherboard");
    circuit.bindDsp1PhysicalPins("terminal", 7, 1);
    circuit.bindDsp1PhysicalPins("radio", 7, 1);

    // The SOC1 package's 48 signal contacts are followed by UART0 TX/RX and
    // UART1 TX/RX. These are real externally addressable header pads.
    bindHeader(circuit, "motherboard", 15, Pin::Uart0Tx, Pin::Uart0Rx);
    bindHeader(circuit, "motherboard", 18, Pin::Uart1Tx, Pin::Uart1Rx);
    bindHeader(circuit, "terminal", 18, Pin::Uart0Tx, Pin::Uart0Rx);

    addPart(circuit, "soc1-motherboard", "BL-SOC1", "motherboard",
            6.5F, 6.5F);
    addPart(circuit, "header-motherboard-uart0", "header", "motherboard",
            15.0F, 0.0F);
    addPart(circuit, "header-motherboard-uart1", "header", "motherboard",
            18.0F, 0.0F);
    addPart(circuit, "rfport-motherboard", "rf_port", "motherboard",
            19.0F, 4.0F);
    addPart(circuit, "rftrx-motherboard", "RF-TRX1", "motherboard",
            16.0F, 4.0F);
    addPart(circuit, "card-slot-motherboard", "card_slot", "motherboard",
            16.5F, 10.5F);
    addPart(circuit, "dsp1-terminal", "BL-DSP1", "terminal",
            9.5F, 4.0F);
    addPart(circuit, "header-terminal", "header", "terminal",
            18.0F, 0.0F);
    addPart(circuit, "terminal-display", "terminal_display", "terminal",
            8.5F, 2.5F);
    addPart(circuit, "keyboard-terminal", "keyboard", "terminal",
            9.5F, 11.0F);
    addPart(circuit, "dsp1-radio", "BL-DSP1", "radio",
            9.5F, 4.0F);
    addPart(circuit, "radio-tft", "tft", "radio",
            13.0F, 3.5F);
    addPart(circuit, "speaker-radio", "speaker", "radio",
            3.0F, 3.0F, false);
    addPart(circuit, "pot-radio-volume", "pot", "radio",
            3.0F, 11.0F, false, 0.5F, 10'000.0F);
    addPart(circuit, "pot-radio-tune", "pot", "radio",
            12.0F, 11.0F, false, 0.33F, 10'000.0F);
    addPart(circuit, "rfport-radio", "rf_port", "radio",
            18.0F, 11.0F);
    addPart(circuit, "rftrx-radio", "RF-TRX1", "radio",
            8.0F, 11.0F);

    // Board-presence and supply are physical joints at the two labeled card
    // contacts. The remaining contacts stay isolated/available for inspection.
    const Pad slotPresent{"motherboard", 14, 9};
    const Pad slotVcc{"motherboard", 15, 9};
    if (!circuit.bindPad(slotPresent,
                         {"motherboard", Pin::BlockPresent}, "motherboard") ||
        !circuit.bindPad(slotVcc, {"motherboard", Pin::Vcc}, "motherboard") ||
        !circuit.solderPad(slotPresent) || !circuit.solderPad(slotVcc)) {
        throw std::logic_error("failed to connect the SOC1 card-slot contacts");
    }

    // SPI displays use panel contacts pin_2/3/4 = SCK/MOSI/CS.
    connectSpiPanel(circuit, "terminal", "terminal-display");
    connectSpiPanel(circuit, "radio", "radio-tft");

    // The terminal's matrix has row pins 10..13 and column pins 0..9.
    for (unsigned i = 0; i < 10; ++i) {
        const Pin column = static_cast<Pin>(
            static_cast<unsigned>(Pin::Column0) + i);
        wirePartPin(circuit, "keyboard-terminal", column,
                    dsp1Pad(circuit, "terminal",
                            static_cast<Pin>(static_cast<unsigned>(Pin::Gpio4) + i)));
    }
    for (unsigned i = 0; i < 4; ++i) {
        const Pin row = static_cast<Pin>(static_cast<unsigned>(Pin::Row0) + i);
        wirePartPin(circuit, "keyboard-terminal", row,
                    dsp1Pad(circuit, "terminal",
                            static_cast<Pin>(static_cast<unsigned>(Pin::Gpio0) + i)));
    }

    // Radio volume and tuning pots use independent ADC lines. The tuning
    // value (.33) is the firmware's 433 MHz position; volume feeds ADC1.
    const Pad radioGround = dsp1Pad(circuit, "radio", Pin::Gnd);
    const Pad radioVcc = dsp1Pad(circuit, "radio", Pin::Vcc);
    for (const auto& [id, adc] :
         std::array<std::pair<std::string_view, Pin>, 2>{{
             {"pot-radio-volume", Pin::Adc1},
             {"pot-radio-tune", Pin::Adc0},
         }}) {
        wirePartPin(circuit, id, Pin::A, radioGround);
        wirePartPin(circuit, id, Pin::Wiper,
                    dsp1Pad(circuit, "radio", adc));
        wirePartPin(circuit, id, Pin::B, radioVcc);
    }

    const auto speakerPads = circuit.padsForPart("speaker-radio");
    if (speakerPads.size() != 2) {
        throw std::logic_error("radio speaker does not have two mapped leads");
    }
    wire(circuit, speakerPads[0], dsp1Pad(circuit, "radio", Pin::Dac0));
    wire(circuit, speakerPads[1], radioGround);

    // Scope ADC0 samples the motherboard UART0 TX line; the common ground is
    // another real flylead rather than a synthetic scope-side input.
    wire(circuit, {"motherboard", 14, 0}, {"dsp1", 2, 11});
    wire(circuit, {"motherboard", 16, 0}, {"dsp1", 3, 11});

    // The terminal UART is bidirectional with the motherboard UART0. The
    // host UART1 header is exposed but no live PTY bridge is installed here;
    // daemon authorization owns that optional connection.
    wire(circuit, {"motherboard", 14, 0}, {"terminal", 18, 0});
    wire(circuit, {"motherboard", 15, 0}, {"terminal", 17, 0});
    wire(circuit, {"motherboard", 16, 0}, {"terminal", 19, 0});
}

}  // namespace bitling::sim
