#include "sim/circuit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <tuple>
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

bool hasPadConnection(const Circuit& circuit, ConnectionKind kind,
                      const Pad& a, const Pad& b) {
    return std::any_of(circuit.connections().begin(), circuit.connections().end(),
                       [&](const Connection& connection) {
                           return connection.kind == kind && connection.a.pad &&
                                  connection.b.pad &&
                                  ((*connection.a.pad == a && *connection.b.pad == b) ||
                                   (*connection.a.pad == b && *connection.b.pad == a));
                       });
}

const Connection* findPadConnection(const Circuit& circuit, ConnectionKind kind,
                                    const Pad& a, const Pad& b) {
    const auto found = std::find_if(
        circuit.connections().begin(), circuit.connections().end(),
        [&](const Connection& connection) {
            return connection.kind == kind && connection.a.pad && connection.b.pad &&
                   ((*connection.a.pad == a && *connection.b.pad == b) ||
                    (*connection.a.pad == b && *connection.b.pad == a));
        });
    return found == circuit.connections().end() ? nullptr : &*found;
}

void checkMetricGridAndEmptyInspection() {
    Desk desk;
    Circuit circuit(desk);
    require(circuit.boards().empty() && circuit.parts().empty(),
            "Circuit constructor installed a default preset");
    const Pad empty{"not-installed", 4, 4};
    require(!circuit.pinAt(empty) && !circuit.inspect(empty) && !circuit.inspectNet(empty),
            "empty inspection created or returned an unbound pad");
    require(circuit.layout().padBindings.empty(),
            "empty inspection allocated a pad binding");

    Board board;
    board.id = "metric";
    require(circuit.addBoard(board), "could not add metric test board");
    const Vec3 origin = gridToBoardMeters(board, 9.5F, 6.5F);
    const Vec3 next = gridToBoardMeters(board, 10.5F, 6.5F);
    require(std::abs(origin.x) < 1e-7F && std::abs(origin.z) < 1e-7F,
            "hole-grid origin is not the board center");
    require(std::abs((next.x - origin.x) - 0.00254F) < 1e-7F,
            "2.54 mm physical pitch was confused with Wyrm scene units");
    require(std::abs(board.pitchMeters - kPadPitchMeters) < 1e-8F,
            "board pitch is not exactly 2.54 mm");
    Desk wrongPitchDesk;
    Circuit wrongPitchCircuit(wrongPitchDesk);
    Board wrongPitch;
    wrongPitch.id = "bad-pitch";
    wrongPitch.pitchMeters = 0.0254F;
    require(!wrongPitchCircuit.addBoard(wrongPitch),
            "Wyrm scene-unit pitch was accepted as metres");
}

void checkPresetsAndMapping(const fs::path& synthElf, const fs::path& petElf) {
    Desk desk;
    Circuit circuit(desk);
    circuit.installPreset(Preset::Starter);
    circuit.installPreset(Preset::GuestSynth);
    circuit.installPreset(Preset::Pet);
    require(circuit.boards().size() == 4, "combined preset did not create four boards");
    for (const std::string id : {"m0", "dsp1", "synth", "pet"}) {
        require(std::any_of(circuit.boards().begin(), circuit.boards().end(),
                            [&](const Board& board) { return board.id == id; }),
                "missing stable board ID " + id);
    }
    require(circuit.parts().size() == 25, "combined preset omitted physical components");
    const auto boardFor = [&](std::string_view id) -> const Board& {
        const auto found = std::find_if(circuit.boards().begin(), circuit.boards().end(),
                                        [id](const Board& board) {
                                            return board.id == id;
                                        });
        require(found != circuit.boards().end(), "missing board " + std::string(id));
        return *found;
    };
    require(boardFor("m0").transform.positionMeters == Vec3{-0.035F, 0.006F, 0.0045F} &&
                boardFor("dsp1").transform.positionMeters ==
                    Vec3{0.031F, 0.0075F, -0.0035F},
            "starter board world positions changed");
    require(boardFor("synth").transform.positionMeters ==
                Vec3{0.037F, 0.0115F, -0.066F} &&
                boardFor("pet").transform.positionMeters ==
                    Vec3{-0.039F, 0.0075F, -0.066F},
            "M2 boards are not placed in the second overview row");
    require(boardFor("synth").shellAsset == "synth_case" &&
                std::abs(boardFor("synth").transform.rotationRadians.x -
                         9.0F * 0.017453292519943295F) < 1e-6F &&
                boardFor("synth").shellTransform == Transform{},
            "synth system angle/height must be on the board with an identity shell offset");
    require(boardFor("pet").shellAsset == "pet_case" &&
                boardFor("pet").shellTransform == Transform{},
            "pet system height must be on the board with an identity shell offset");

    const auto m0Tx = circuit.pinAt({"m0", 7, 3});
    const auto m0HeaderTx = circuit.pinAt({"m0", 16, 10});
    require(m0Tx && m0HeaderTx && *m0Tx == *m0HeaderTx &&
                *m0Tx == PinRef{"m0", Pin::Uart0Tx},
            "starter loom did not preserve M0 UART TX trunk mapping");
    require(circuit.pinAt({"m0", 6, 3}) == std::optional<PinRef>{{"m0", Pin::Uart0Rx}} &&
                circuit.pinAt({"m0", 5, 3}) == std::optional<PinRef>{{"m0", Pin::Gnd}},
            "starter loom RX/GND mappings changed");
    require(circuit.padsForPart("m0-loom").size() == 6,
            "starter layout omitted one or more fixed loom anchors");

    const auto speakerPads = circuit.padsForPart("speaker-synth");
    require(speakerPads == std::vector<Pad>{{"synth", 2, 0}, {"synth", 4, 0}},
            "guest synth speaker pads do not match the physical asset");
    const auto echoPads = circuit.padsForPart("echo-synth");
    require(echoPads == std::vector<Pad>{{"synth", 14, 0}, {"synth", 15, 0},
                                         {"synth", 16, 0}, {"synth", 17, 0}},
            "guest synth echo pads do not match the physical asset");
    for (const auto& [id, x] :
         std::array<std::pair<std::string_view, int>, 3>{{
             {"pot-pitch", 3}, {"pot-echo", 9}, {"pot-mix", 15}}}) {
        const auto pads = circuit.padsForPart(id);
        require(pads == std::vector<Pad>{{"synth", x - 1, 11},
                                         {"synth", x, 11},
                                         {"synth", x + 1, 11}},
                "guest synth potentiometer pads do not match the physical asset");
    }
    require(circuit.padsForPart("oled-pet").size() == 7,
            "pet OLED's seven physical pads were not mapped");
    const auto piezoPads = circuit.padsForPart("piezo-pet");
    const auto chronoPads = circuit.padsForPart("chrono-pet");
    const std::vector<Pad> expectedPiezoPads = {{"pet", 1, 11}, {"pet", 3, 11}};
    const std::vector<Pad> expectedChronoPads = {
        {"pet", 17, 11}, {"pet", 18, 11}, {"pet", 19, 11}};
    require(piezoPads == expectedPiezoPads && chronoPads == expectedChronoPads,
            "pet sound/chrono physical pads do not match the device anchors");
    require(circuit.pulls().size() >= 5, "starter/pet pull-up configuration was lost");
    require(circuit.audioPositionMeters("speaker-synth").has_value() &&
                circuit.audioPositionMeters("piezo-pet").has_value(),
            "speaker and piezo are missing spatial sound anchors");

    const auto synthImage = readImage(synthElf);
    const auto petImage = readImage(petElf);
    desk.flash("synth", synthImage);
    desk.flash("pet", petImage);
    desk.step(450);
    for (const std::string_view id : {"m0", "dsp1", "synth", "pet"}) {
        require(!circuit.board(id).electrical_fault,
                "preset board reported an electrical short: " + std::string(id));
        require(std::abs(desk.inspect({std::string(id), Pin::Vcc}).voltage - 3.3F) <
                        0.02F &&
                    std::abs(desk.inspect({std::string(id), Pin::Gnd}).voltage) < 0.02F,
                "preset board rails are not at 3.3V/GND: " + std::string(id));
    }

    const auto dac0Net = circuit.inspectNet({"synth", 14, 1});
    require(dac0Net &&
                containsPin(*dac0Net, {"synth", Pin::Dac0}) &&
                containsPin(*dac0Net, {"echo-synth", Pin::In}),
            "guest dry DAC0 is not wired to echo.IN");
    const auto dac1Net = circuit.inspectNet({"synth", 5, 1});
    require(dac1Net && containsPin(*dac1Net, {"synth", Pin::Dac1}) &&
                containsPin(*dac1Net, {"echo-synth", Pin::DelayCv}),
            "guest DAC1 is not wired to DELAY_CV");
    const auto dac2Net = circuit.inspectNet({"synth", 4, 1});
    require(dac2Net && containsPin(*dac2Net, {"synth", Pin::Dac2}) &&
                containsPin(*dac2Net, {"echo-synth", Pin::FeedbackCv}),
            "guest DAC2 is not wired to FEEDBACK_CV");
    const auto adc3Net = circuit.inspectNet({"synth", 17, 0});
    require(adc3Net && containsPin(*adc3Net, {"synth", Pin::Adc3}) &&
                containsPin(*adc3Net, {"echo-synth", Pin::Out}),
            "echo.OUT is not wired to ADC3");
    const auto speakerNet = circuit.inspectNet({"synth", 3, 1});
    require(speakerNet &&
                containsPin(*speakerNet, {"speaker-synth-pin0", Pin::A}) &&
                containsPin(*speakerNet, {"synth", Pin::Dac3}),
            "guest DAC3 is not wired to the speaker");
    for (const auto& [id, adc] :
         std::array<std::pair<std::string_view, Pin>, 3>{{
             {"pot-pitch", Pin::Adc0}, {"pot-echo", Pin::Adc1},
             {"pot-mix", Pin::Adc2}}}) {
        const auto snapshot = circuit.potentiometer(id);
        require(snapshot && std::abs(snapshot->position - 0.5F) < 1e-5F,
                "guest knob's persisted value is not active in Desk");
        const auto pads = circuit.padsForPart(id);
        const auto wiperPad =
            std::find_if(pads.begin(), pads.end(), [&](const Pad& pad) {
                const auto pin = circuit.pinAt(pad);
                return pin && pin->pin == Pin::Wiper;
            });
        require(wiperPad != pads.end(), "potentiometer has no mapped wiper");
        const auto wiper = circuit.inspectNet(*wiperPad);
        require(wiper && containsPin(*wiper, {"synth", adc}),
                "PITCH/ECHO/MIX wiper is not connected to its ADC channel");
    }

    const auto speakerSamples = circuit.audioSamples("speaker-synth", 512);
    require(speakerSamples.size() >= 64, "synth emitted no speaker sample history");
    const auto [speakerMin, speakerMax] =
        std::minmax_element(speakerSamples.begin(), speakerSamples.end());
    require(*speakerMax - *speakerMin > 0.1F,
            "actual synth firmware did not drive an audible DAC3 signal");
    const auto synthVcc = desk.inspect({"synth", Pin::Vcc});
    const auto synthGnd = desk.inspect({"synth", Pin::Gnd});
    require(std::abs(synthVcc.voltage - 3.3F) < 0.02F &&
                std::abs(synthGnd.voltage) < 0.02F,
            "synth board power rails are not at expected voltages");
    require(!circuit.board("synth").electrical_fault,
            "guest synth has an electrical short");

    Layout missingWire = circuit.layout();
    const auto missing = std::find_if(
        missingWire.connections.begin(), missingWire.connections.end(),
        [](const Connection& connection) {
            return connection.kind == ConnectionKind::Wire && connection.a.pad &&
                   connection.b.pad &&
                   ((*connection.a.pad == Pad{"synth", 3, 1} &&
                     *connection.b.pad == Pad{"synth", 2, 0}) ||
                    (*connection.a.pad == Pad{"synth", 2, 0} &&
                     *connection.b.pad == Pad{"synth", 3, 1}));
        });
    require(missing != missingWire.connections.end(),
            "saved synth layout has no speaker wire to remove");
    const Connection originalWire = *missing;
    missingWire.connections.erase(missing);
    Desk restoredSynthDesk;
    Circuit restoredSynth(restoredSynthDesk);
    restoredSynth.restore(missingWire);
    require(!hasPadConnection(restoredSynth, ConnectionKind::Wire,
                              {"synth", 3, 1}, {"synth", 2, 0}),
            "restore invented a wire absent from the saved layout");
    require(restoredSynth.connect(*originalWire.a.pad, *originalWire.b.pad),
            "restored physical wire could not be reconnected");
    const Connection* reconnected =
        findPadConnection(restoredSynth, ConnectionKind::Wire,
                          {"synth", 3, 1}, {"synth", 2, 0});
    require(reconnected && reconnected->a.pin == originalWire.a.pin &&
                reconnected->b.pin == originalWire.b.pin,
            "reconnect did not preserve original physical/electrical endpoints");
    require(restoredSynth.setPartValue("pot-pitch", 0.33F),
            "restored knob position could not be edited");
    const auto editedLayout = restoredSynth.layout();
    const auto editedPot = std::find_if(
        editedLayout.parts.begin(), editedLayout.parts.end(),
        [](const Part& part) { return part.id == "pot-pitch"; });
    require(editedPot != editedLayout.parts.end() &&
                std::abs(editedPot->normalizedValue - 0.33F) < 1e-6F,
            "normalized knob edits did not round-trip in Layout");

    // PinRef-only CLI edges retain their kind and have no invented physical pads.
    const PinRef cliA{"synth", Pin::Gpio20};
    const PinRef cliB{"synth", Pin::Gpio21};
    require(restoredSynth.connect(cliA, cliB) && restoredSynth.solder(cliA, {"synth", Pin::Gpio22}),
            "electrical-only wire/solder edits were rejected");
    const Layout cliLayout = restoredSynth.layout();
    require(std::any_of(cliLayout.connections.begin(), cliLayout.connections.end(),
                        [&](const Connection& connection) {
                            return connection.kind == ConnectionKind::Wire &&
                                   connection.a.pin == cliA && connection.b.pin == cliB &&
                                   !connection.a.pad && !connection.b.pad;
                        }) &&
                std::any_of(cliLayout.connections.begin(), cliLayout.connections.end(),
                            [](const Connection& connection) {
                                return connection.kind == ConnectionKind::Solder &&
                                       !connection.a.pad && !connection.b.pad;
                            }),
            "electrical-only CLI connections were not represented in Layout");
    Desk cliRestoreDesk;
    Circuit cliRestored(cliRestoreDesk);
    cliRestored.restore(cliLayout);
    const auto restoredCliWire = std::find_if(
        cliRestored.connections().begin(), cliRestored.connections().end(),
        [&](const Connection& connection) {
            return connection.kind == ConnectionKind::Wire &&
                   connection.a.pin == cliA && connection.b.pin == cliB &&
                   !connection.a.pad && !connection.b.pad;
        });
    require(restoredCliWire != cliRestored.connections().end() &&
                cliRestored.disconnect(cliA, cliB) &&
                cliRestored.desolder(cliA, {"synth", Pin::Gpio22}),
            "electrical-only CLI wire/solder did not restore with original kinds");
}

void checkRestoredPetButtonAndChirp(const fs::path& petElf) {
    Desk seedDesk;
    Circuit seed(seedDesk);
    seed.installPreset(Preset::Pet);
    require(seed.setChrono("chrono-pet", 3'600, 1'700'000'000),
            "pet chrono could not be configured");
    const Layout saved = seed.layout();
    const auto chronoPart = std::find_if(saved.parts.begin(), saved.parts.end(),
                                         [](const Part& part) {
                                             return part.id == "chrono-pet";
                                         });
    require(chronoPart != saved.parts.end() &&
                chronoPart->chronoElapsedSeconds == 3'600 &&
                chronoPart->chronoUnixEpochSeconds == 1'700'000'000,
            "chrono configuration was not saved in the physical layout");

    Desk desk;
    Circuit circuit(desk);
    circuit.restore(saved);
    const auto oledPads = circuit.padsForPart("oled-pet");
    require(oledPads.size() == 7, "restored OLED lost physical pad bindings");
    for (const auto& [pad, partPin, boardPin] :
         std::array<std::tuple<Pad, Pin, Pin>, 3>{{
             {oledPads[2], Pin::Sck, Pin::Spi0Sck},
             {oledPads[3], Pin::Mosi, Pin::Spi0Mosi},
             {oledPads[4], Pin::Cs, Pin::Spi0Cs}}}) {
        const auto net = circuit.inspectNet(pad);
        require(net && containsPin(*net, {"oled-pet", partPin}) &&
                    containsPin(*net, {"pet", boardPin}),
                "restored pet OLED signal pad is not physically wired");
    }
    const std::array<std::string_view, 3> buttonIds = {
        "button-feed", "button-play", "button-rest"};
    for (std::size_t i = 0; i < buttonIds.size(); ++i) {
        const auto pads = circuit.padsForPart(buttonIds[i]);
        require(pads.size() == 2, "restored pet button lost a physical lead");
        const auto signalPad = std::min_element(
            pads.begin(), pads.end(), [](const Pad& a, const Pad& b) {
                return a.x < b.x;
            });
        const auto net = circuit.inspectNet(*signalPad);
        const auto gpio = static_cast<Pin>(static_cast<unsigned>(Pin::Gpio1) + i);
        require(net && containsPin(*net, {std::string("pet"), gpio}) &&
                    containsPin(*net, {std::string(buttonIds[i]), Pin::A}),
                "restored pet active-low control is not wired to its GPIO");
    }
    const auto piezoPads = circuit.padsForPart("piezo-pet");
    const auto piezoNet = circuit.inspectNet(piezoPads.front());
    require(piezoNet && containsPin(*piezoNet, {"pet", Pin::Gpio4}) &&
                circuit.audioPin("piezo-pet") ==
                    std::optional<PinRef>{PinRef{"piezo-pet-pin0", Pin::A}},
            "restored pet piezo is not wired to GPIO4");
    desk.flash("pet", readImage(petElf));
    desk.step(900);
    const auto oledBefore = circuit.oled("oled-pet");
    require(oledBefore && oledBefore->frame_count > 0 &&
                std::any_of(oledBefore->framebuffer.begin(),
                            oledBefore->framebuffer.end(),
                            [](std::uint8_t byte) { return byte != 0; }),
            "actual pet firmware did not write the restored OLED");
    const auto idle = circuit.inspect({"pet", 5, 7});
    require(idle && idle->voltage > 3.0F,
            "pet active-low button does not idle high through its pull-up");
    require(circuit.pressButton("button-feed"),
            "restored pet FEED button could not be pressed");
    desk.step(64);
    const auto pressed = circuit.button("button-feed");
    const auto gpio = circuit.inspect({"pet", 5, 7});
    require(pressed && pressed->pressed && gpio && gpio->voltage < 0.2F,
            "restored FEED button did not pull GPIO1 low");
    const auto chirp = circuit.audioSamples("piezo-pet", 2'048);
    require(chirp.size() >= 128, "pet firmware produced no piezo history");
    const auto [low, high] = std::minmax_element(chirp.begin(), chirp.end());
    require(*high - *low > 1.0F,
            "actual pet firmware did not chirp through GPIO4 after FEED");
    require(circuit.releaseButton("button-feed"),
            "restored pet FEED button could not be released");
    desk.step(32);
    const auto released = circuit.button("button-feed");
    require(released && !released->pressed,
            "restored pet FEED button did not return to idle");
    require(!circuit.board("pet").electrical_fault,
            "pet board has an electrical short");
    require(std::abs(desk.inspect({"pet", Pin::Vcc}).voltage - 3.3F) < 0.02F &&
                std::abs(desk.inspect({"pet", Pin::Gnd}).voltage) < 0.02F,
            "pet board power rails are not at expected voltages");
}

void checkIndependentSolderPadsAndUARTPart() {
    Desk desk;
    Circuit circuit(desk);
    Board board;
    board.id = "edit";
    require(circuit.addBoard(board), "could not add edit test board");
    require(circuit.bindPad({"edit", 4, 4}, {"edit", Pin::Gpio0}, "edit"),
            "could not bind test board pin");
    require(circuit.solderPad({"edit", 7, 5}), "could not solder a bare pad");
    const Layout saved = circuit.layout();
    require(saved.solderPads.size() == 1 && saved.connections.empty(),
            "independent solder-pad state was conflated with electrical links");

    Desk restoredDesk;
    Circuit restored(restoredDesk);
    restored.restore(saved);
    require(restored.solderPads().size() == 1 &&
                restored.desolderPad({"edit", 7, 5}) &&
                restored.solderPads().empty(),
            "independent solder-pad state did not restore/desolder");

    Part uart;
    uart.id = "host-uart-main";
    uart.kind = "host_uart";
    uart.board = "edit";
    uart.transform.positionMeters = gridToBoardMeters(board, 9.5F, 6.5F);
    uart.baudHz = 19'200;
    require(restored.addPart(uart), "host UART Part did not create Desk bridge endpoints");
    const auto uartPads = restored.padsForPart("host-uart-main");
    require(uartPads.size() == 2 &&
                restored.pinAt(uartPads[0]) ==
                    std::optional<PinRef>{PinRef{"host-uart-main", Pin::Tx}} &&
                restored.pinAt(uartPads[1]) ==
                    std::optional<PinRef>{PinRef{"host-uart-main", Pin::Rx}},
            "host UART physical pads are not mapped to Tx/Rx endpoints");
    require(restored.removePart("host-uart-main"),
            "host UART component removal did not clean up its Desk bridge");
}

}  // namespace

int main(int argc, char** argv) try {
    require(argc == 3, "expected synth.elf pet.elf");
    checkMetricGridAndEmptyInspection();
    checkPresetsAndMapping(argv[1], argv[2]);
    checkRestoredPetButtonAndChirp(argv[2]);
    checkIndependentSolderPadsAndUARTPart();
    std::cout << "circuit tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "circuit: " << error.what() << '\n';
    return 1;
}
