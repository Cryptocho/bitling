#include "sim/circuit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace bitling;
using namespace bitling::sim;
namespace fs = std::filesystem;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::vector<std::uint8_t> readImage(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    require(input.good(), "cannot open firmware image " + path.string());
    const auto size = input.tellg();
    require(size > 0, "firmware image is empty: " + path.string());
    std::vector<std::uint8_t> image(static_cast<std::size_t>(size));
    input.seekg(0);
    require(static_cast<bool>(input.read(reinterpret_cast<char*>(image.data()), size)),
            "cannot read firmware image " + path.string());
    return image;
}

bool containsPin(const NetSnapshot& net, const PinRef& pin) {
    return std::find(net.pins.begin(), net.pins.end(), pin) != net.pins.end();
}

Pad partPinPad(const Circuit& circuit, std::string_view id, Pin pin) {
    for (const Pad& pad : circuit.padsForPart(id)) {
        const auto mapped = circuit.pinAt(pad);
        if (mapped && *mapped == PinRef{std::string(id), pin}) {
            return pad;
        }
    }
    throw std::runtime_error("part pin is not mapped: " + std::string(id));
}

bool hasPhysicalWire(const Circuit& circuit, const Pad& a, const Pad& b) {
    return std::any_of(circuit.connections().begin(), circuit.connections().end(),
                       [&](const Connection& connection) {
                           return connection.kind == ConnectionKind::Wire &&
                                  connection.a.pad && connection.b.pad &&
                                  ((*connection.a.pad == a && *connection.b.pad == b) ||
                                   (*connection.a.pad == b && *connection.b.pad == a));
                       });
}

void checkLivingDeskLayout(Circuit& circuit, Desk& desk) {
    constexpr std::array<std::string_view, 6> boardIds = {
        "dsp1", "synth", "pet", "motherboard", "terminal", "radio"};
    require(circuit.boards().size() == boardIds.size(),
            "LivingDesk must contain exactly six boards");
    for (std::string_view id : boardIds) {
        require(std::any_of(circuit.boards().begin(), circuit.boards().end(),
                            [id](const Board& board) { return board.id == id; }),
                "missing LivingDesk board " + std::string(id));
    }
    require(std::none_of(circuit.boards().begin(), circuit.boards().end(),
                         [](const Board& board) { return board.id == "m0"; }),
            "LivingDesk must not install the M1 M0 board");
    require(std::all_of(circuit.boards().begin(), circuit.boards().end(),
                        [](const Board& board) {
                            return board.shellTransform == Transform{} &&
                                   board.pitchMeters == kPadPitchMeters;
                        }),
            "LivingDesk systems must use whole-board poses and 2.54 mm grid pitch");

    const auto boardFor = [&](std::string_view id) -> const Board& {
        const auto found = std::find_if(circuit.boards().begin(), circuit.boards().end(),
                                        [id](const Board& board) {
                                            return board.id == id;
                                        });
        require(found != circuit.boards().end(), "missing board " + std::string(id));
        return *found;
    };
    const float tilt = 9.0F * 0.017453292519943295F;
    require(boardFor("synth").shellAsset == "synth_case" &&
                boardFor("synth").transform.positionMeters ==
                    Vec3{0.0F, 0.0115F, 0.0F} &&
                std::abs(boardFor("synth").transform.rotationRadians.x - tilt) < 1e-6F,
            "synth system pose does not match its measured case transform");
    require(boardFor("pet").transform.positionMeters == Vec3{0.076F, 0.0075F, 0.0F} &&
                boardFor("motherboard").transform.positionMeters ==
                    Vec3{-0.076F, 0.0075F, -0.064F} &&
                boardFor("terminal").transform.positionMeters ==
                    Vec3{0.0F, 0.0075F, -0.064F} &&
                boardFor("radio").transform.positionMeters ==
                    Vec3{0.076F, 0.0075F, -0.064F},
            "LivingDesk board poses do not form the requested two-row overview");
    require(boardFor("motherboard").chip == Chip::SOC1 &&
                boardFor("terminal").chip == Chip::DSP1 &&
                boardFor("radio").chip == Chip::DSP1,
            "LivingDesk M3 board chip assignments changed");
    for (const auto& [id, shell] :
         std::array<std::pair<std::string_view, std::string_view>, 6>{{
             {"dsp1", "scope_case"},
             {"synth", "synth_case"},
             {"pet", "pet_case"},
             {"motherboard", "motherboard_tray"},
             {"terminal", "terminal_case"},
             {"radio", "radio_case"},
         }}) {
        require(boardFor(id).shellAsset == shell &&
                    boardFor(id).substrateAsset == "perfboard",
                "LivingDesk board asset IDs changed for " + std::string(id));
    }

    const auto partFor = [&](std::string_view id) -> const Part& {
        const auto found = std::find_if(circuit.parts().begin(), circuit.parts().end(),
                                        [id](const Part& part) { return part.id == id; });
        require(found != circuit.parts().end(), "missing LivingDesk part " + std::string(id));
        return *found;
    };
    require(partFor("terminal-display").kind == "terminal_display" &&
                partFor("keyboard-terminal").kind == "keyboard" &&
                partFor("radio-tft").kind == "tft",
            "M3 asset IDs are not mapped to the matching Desk device kinds");
    require(partFor("pot-radio-tune").normalizedValue == 0.33F &&
                std::abs(circuit.potentiometer("pot-radio-tune")->position - 0.33F) <
                    1e-6F,
            "radio tune pot's .33 initial position was not applied to Desk");
    require(partFor("pot-radio-volume").normalizedValue == 0.5F &&
                std::abs(circuit.potentiometer("pot-radio-volume")->position -
                         0.5F) < 1e-6F,
            "radio volume pot's .5 initial position was not applied to Desk");
    require(circuit.padsForPart("keyboard-terminal").size() == 14 &&
                circuit.padsForPart("terminal-display").size() == 7 &&
                circuit.padsForPart("radio-tft").size() == 7,
            "M3 panel or keyboard physical contacts are incomplete");

    require(circuit.pinAt({"dsp1", 2, 11}) ==
                    std::optional<PinRef>{PinRef{"dsp1", Pin::Adc0}} &&
                circuit.pinAt({"motherboard", 14, 0}) ==
                    std::optional<PinRef>{PinRef{"motherboard", Pin::Uart0Tx}} &&
                hasPhysicalWire(circuit, {"motherboard", 14, 0},
                                {"dsp1", 2, 11}),
            "scope ADC0 flylead is not connected to motherboard UART0 TX");
    require(hasPhysicalWire(circuit, {"motherboard", 14, 0}, {"terminal", 18, 0}) &&
                hasPhysicalWire(circuit, {"motherboard", 15, 0}, {"terminal", 17, 0}) &&
                hasPhysicalWire(circuit, {"motherboard", 16, 0}, {"terminal", 19, 0}),
            "terminal UART0 TX/RX/GND patch is incomplete");
    require(circuit.pinAt({"motherboard", 17, 0}) ==
                    std::optional<PinRef>{PinRef{"motherboard", Pin::Uart1Tx}} &&
                circuit.pinAt({"motherboard", 18, 0}) ==
                    std::optional<PinRef>{PinRef{"motherboard", Pin::Uart1Rx}},
            "host UART1 header does not expose both directions");
    require(std::none_of(circuit.parts().begin(), circuit.parts().end(),
                         [](const Part& part) { return part.kind == "host_uart"; }),
            "the default preset must not create an unauthorized PTY bridge");

    const auto slotPresent = circuit.inspectNet({"motherboard", 14, 9});
    const auto slotSupply = circuit.inspectNet({"motherboard", 15, 9});
    require(slotPresent &&
                containsPin(*slotPresent,
                            {"card-slot-motherboard", Pin::Present}) &&
                containsPin(*slotPresent, {"motherboard", Pin::BlockPresent}) &&
                slotSupply &&
                containsPin(*slotSupply, {"card-slot-motherboard", Pin::Vcc}) &&
                containsPin(*slotSupply, {"motherboard", Pin::Vcc}),
            "card-slot Present/VCC contacts are not soldered to the SOC1 terminals");
    require(circuit.solderPads().size() >= 2,
            "card-slot solder joints are not retained in Layout");
    const auto volumeWiper =
        circuit.inspectNet(partPinPad(circuit, "pot-radio-volume", Pin::Wiper));
    std::optional<Pad> speakerLeadPad;
    for (const Pad& pad : circuit.padsForPart("speaker-radio")) {
        if (circuit.pinAt(pad) == circuit.audioPin("speaker-radio")) {
            speakerLeadPad = pad;
            break;
        }
    }
    require(speakerLeadPad.has_value(),
            "radio speaker audio lead has no physical perfboard pad");
    const auto speakerSignal = circuit.inspectNet(*speakerLeadPad);
    require(volumeWiper &&
                containsPin(*volumeWiper, {"radio", Pin::Adc1}) &&
                speakerSignal &&
                containsPin(*speakerSignal, {"radio", Pin::Dac0}) &&
                !containsPin(*speakerSignal, {"radio", Pin::Dac3}),
            "radio volume ADC1 or DAC0 speaker route is wired to the wrong signal");
    const auto audioPin = circuit.audioPin("speaker-radio");
    require(audioPin &&
                *audioPin == PinRef{"speaker-radio-pin0", Pin::A},
            "radio speaker audio sampler does not follow its physical signal lead");
    const auto originalRadioPosition =
        desk.rfEther().trx1("rftrx-radio").position;
    const auto originalSpeakerPosition = circuit.audioPositionMeters("speaker-radio");
    require(originalSpeakerPosition.has_value(),
            "radio speaker audio has no world-space position");
    Transform movedRadio = boardFor("radio").transform;
    movedRadio.positionMeters.x += 0.01F;
    require(circuit.moveBoard("radio", movedRadio),
            "radio board could not be moved");
    const auto movedRfPosition = desk.rfEther().trx1("rftrx-radio").position;
    const auto movedSpeakerPosition = circuit.audioPositionMeters("speaker-radio");
    require(std::abs(movedRfPosition.x - originalRadioPosition.x - 0.01F) <
                    1e-5F &&
                movedSpeakerPosition &&
                std::abs(movedSpeakerPosition->x -
                         originalSpeakerPosition->x - 0.01F) < 1e-5F,
            "moving the radio board did not move its antenna and speaker");
    require(circuit.moveBoard("radio", boardFor("radio").transform),
            "radio board could not be restored to its authored pose");

    for (std::string_view id : boardIds) {
        require(!circuit.board(id).electrical_fault,
                "LivingDesk board reported a short: " + std::string(id));
    }
}

void runActualFirmware(const std::array<fs::path, 6>& firmware) {
    Desk desk;
    Circuit circuit(desk);
    circuit.installPreset(Preset::LivingDesk);
    checkLivingDeskLayout(circuit, desk);

    constexpr std::array<std::string_view, 6> boardIds = {
        "dsp1", "synth", "pet", "motherboard", "terminal", "radio"};
    for (std::size_t i = 0; i < boardIds.size(); ++i) {
        desk.flash(boardIds[i], readImage(firmware[i]));
    }

    std::uint32_t rfFrames = 0;
    desk.setRfTxCallback([&](RfAirFrame frame) {
        if (frame.transmitter == "rftrx-motherboard") {
            ++rfFrames;
        }
    });
    bool radioHeardRf = false;
    for (unsigned i = 0; i < 1'200; ++i) {
        desk.step();
        const auto signal = desk.rfEther().signal("rftrx-radio");
        if (signal.power_mw >
            desk.rfEther().trx1("rftrx-radio").noise_floor_mw) {
            radioHeardRf = true;
        }
    }
    for (std::string_view id : boardIds) {
        require(!circuit.board(id).electrical_fault,
                "running firmware shorted board " + std::string(id));
        require(std::abs(desk.inspect({std::string(id), Pin::Vcc}).voltage - 3.3F) <
                        0.02F &&
                    std::abs(desk.inspect({std::string(id), Pin::Gnd}).voltage) <
                        0.02F,
                "LivingDesk board power rails are incorrect: " + std::string(id));
    }

    const auto scopeOled = desk.oled("oled-dsp1");
    const auto terminalPanel = desk.panel("terminal-display");
    const auto radioPanel = desk.panel("radio-tft");
    require(scopeOled.frame_count > 0,
            "actual scope firmware did not update its OLED");
    require(terminalPanel.width == 320 && terminalPanel.height == 240 &&
                terminalPanel.framebuffer.size() == 320U * 240U * 2U &&
                terminalPanel.frame_count > 0,
            "actual terminal firmware did not write its 320x240 panel");
    require(radioPanel.width == 160 && radioPanel.height == 128 &&
                radioPanel.framebuffer.size() == 160U * 128U * 2U &&
                radioPanel.frame_count > 0,
            "actual radio firmware did not write its 160x128 panel");
    for (unsigned gpio = 4; gpio <= 13; ++gpio) {
        const auto column = desk.inspect(
            {"terminal", static_cast<Pin>(static_cast<unsigned>(Pin::Gpio0) + gpio)});
        require(column.voltage > 3.0F,
                "keyboard column lacks its weak pull-up on GPIO" +
                    std::to_string(gpio));
    }

    const auto keyboardIdle = desk.keyboardMatrix("keyboard-terminal");
    require(std::none_of(keyboardIdle.keys.begin(), keyboardIdle.keys.end(),
                         [](bool pressed) { return pressed; }),
            "terminal keyboard unexpectedly began with a pressed key");
    const auto terminalFrameBeforeKey = terminalPanel.frame_count;
    const auto terminalImageBeforeKey = terminalPanel.framebuffer;
    desk.pressKey("keyboard-terminal", 0, 0);
    for (unsigned i = 0; i < 128; ++i) {
        desk.step();
    }
    require(desk.keyboardMatrix("keyboard-terminal").keys[0],
            "physical keyboard matrix did not close key 1");
    desk.releaseKey("keyboard-terminal", 0, 0);
    for (unsigned i = 0; i < 128; ++i) {
        desk.step();
    }
    require(!desk.keyboardMatrix("keyboard-terminal").keys[0],
            "physical keyboard matrix did not release key 1");
    require(desk.panel("terminal-display").frame_count > terminalFrameBeforeKey,
            "terminal firmware did not redraw after the real keypress");
    require(desk.panel("terminal-display").framebuffer != terminalImageBeforeKey,
            "terminal screen did not show the echoed keypress");

    require(rfFrames > 0, "motherboard firmware did not transmit an RF frame");
    require(radioHeardRf, "radio antenna never received motherboard RF energy");
    const auto radioConfig = desk.rfEther().trx1("rftrx-radio");
    require(std::abs(static_cast<std::int64_t>(radioConfig.frequency_hz) -
                     INT64_C(432991420)) < INT64_C(30'000),
            "radio firmware did not tune near 433 MHz from ADC0=.33");
    require(desk.blockDirty("motherboard"),
            "SOC1 firmware could not read/write the physically connected card slot");
    const auto blockImage = desk.blockImage("motherboard");
    require(blockImage.size() == 1024U * 1024U,
            "SOC1 block slot has no fixed-size media image");
    require(std::abs(desk.inspect({"dsp1", Pin::Adc0}).voltage -
                     desk.inspect({"motherboard", Pin::Uart0Tx}).voltage) <
                0.15F,
            "scope ADC0 flylead did not observe motherboard UART0 TX");
    const auto radioAudio = circuit.audioSamples("speaker-radio", 512);
    require(radioAudio.size() >= 64,
            "radio speaker has no DAC0 sample history");
    const auto [audioMin, audioMax] =
        std::minmax_element(radioAudio.begin(), radioAudio.end());
    require(*audioMax - *audioMin > 0.1F,
            "actual radio firmware produced no varying speaker signal");

    Desk emptyDesk;
    Circuit emptyCircuit(emptyDesk);
    emptyCircuit.restore(circuit.layout());
    emptyDesk.setCardInserted("card-slot-motherboard", false);
    emptyDesk.flash("motherboard", readImage(firmware[3]));
    emptyDesk.step(600);
    require(emptyDesk.inspect({"motherboard", Pin::BlockPresent}).voltage > 3.0F,
            "removed card did not return SOC1 BlockPresent to its weak pull-up");
    require(!emptyDesk.blockDirty("motherboard"),
            "SOC1 accessed block media after the physical card was removed");

    for (std::string_view id : boardIds) {
        require(!circuit.board(id).electrical_fault,
                "real firmware produced an electrical short on " +
                    std::string(id));
    }
}

}  // namespace

int main(int argc, char** argv) try {
    require(argc == 7,
            "expected scope.elf synth.elf pet.elf motherboard.elf terminal.elf radio.elf");
    std::array<fs::path, 6> firmware;
    for (int i = 1; i < argc; ++i) {
        firmware[static_cast<std::size_t>(i - 1)] = argv[i];
    }
    runActualFirmware(firmware);
    std::cout << "living desk tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "living desk: " << error.what() << '\n';
    return 1;
}
