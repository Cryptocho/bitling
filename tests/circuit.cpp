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

void checkBoardProfilesAndChannels() {
    Desk desk;
    Circuit circuit(desk);

    Board scope;
    scope.id = "dsp1";
    scope.chip = Chip::DSP1;
    scope.shellAsset = "scope_case";
    require(circuit.addBoard(scope), "could not add shelled DSP1 board");
    const auto shells = circuit.compatibleShells("dsp1");
    require(shells.size() == 7 && shells[0].empty() &&
                std::find(shells.begin(), shells.end(), "scope_case") != shells.end() &&
                std::find(shells.begin(), shells.end(), "radio_case") != shells.end(),
            "compatible shell list ignored common board mounting geometry");
    require(!circuit.setBoardShell("dsp1", "scope_case") &&
                !circuit.setBoardShell("dsp1", "unknown_case") &&
                circuit.setBoardShell("dsp1", "radio_case"),
            "same, unknown, or geometrically compatible shell semantics are incorrect");
    require(circuit.setBoardShell("dsp1", ""),
            "removing a shell did not persist as a board edit");
    require(circuit.setBoardShell("dsp1", "scope_case") &&
                !circuit.setBoardShell("dsp1", "scope_case"),
            "shell reassignment/no-op change semantics are incorrect");

    Board customShell;
    customShell.id = "custom-shell-board";
    customShell.shellAsset = "pet_case";
    require(circuit.addBoard(customShell) &&
                circuit.compatibleShells(customShell.id).size() == 7,
            "compatible shell selection was tied to a preset board ID");

    Board wide;
    wide.id = "wide";
    wide.gridWidth = 36;
    wide.gridHeight = 24;
    wide.substrateAsset = "perfboard_36x24";
    require(circuit.addBoard(wide),
            "36x24 substrate with 2.54 mm pitch was rejected");
    const Vec3 wideOrigin = gridToBoardMeters(wide, 17.5F, 11.5F);
    require(std::abs(wideOrigin.x) < 1e-7F &&
                std::abs(wideOrigin.z) < 1e-7F,
            "36x24 board origin is not its center hole");
    require(circuit.compatibleShells("wide").size() == 1 &&
                !circuit.setBoardShell("wide", "scope_case"),
            "36x24 substrate incorrectly accepted a smaller shell");
    Board mismatched = wide;
    mismatched.id = "wide-wrong-substrate";
    mismatched.substrateAsset = "perfboard";
    require(!circuit.addBoard(mismatched),
            "36x24 geometry accepted the 20x14 substrate asset");

    Board soc;
    soc.id = "soc-default";
    soc.chip = Chip::SOC1;
    require(circuit.addBoard(soc),
            "default SOC1 board was not added with Desk's default RAM");
    std::array<std::uint8_t, 1> byte{};
    constexpr std::uint32_t kRamBase = 0x20000000U;
    constexpr std::uint32_t kEightMiB = 8U * 1024U * 1024U;
    require(desk.readPhysical("soc-default", kRamBase + kEightMiB - 1U, byte) &&
                !desk.readPhysical("soc-default", kRamBase + kEightMiB, byte),
            "SOC1 zero/default ramBytes did not select exactly 8 MiB");

    Board smallSoc;
    smallSoc.id = "soc-4m";
    smallSoc.chip = Chip::SOC1;
    smallSoc.ramBytes = 4U * 1024U * 1024U;
    require(circuit.addBoard(smallSoc) &&
                desk.readPhysical("soc-4m",
                                  kRamBase + 4U * 1024U * 1024U - 1U, byte) &&
                !desk.readPhysical("soc-4m",
                                   kRamBase + 4U * 1024U * 1024U, byte),
            "Circuit did not forward the explicit SOC1 RAM size to Desk");
    require(circuit.layout().boards.back().ramBytes == smallSoc.ramBytes,
            "SOC1 RAM size did not persist in Layout");

    Board channelBoard;
    channelBoard.id = "channels";
    require(circuit.addBoard(channelBoard),
            "could not add board for channel placement test");
    const Transform channelPosition{
        gridToBoardMeters(channelBoard, 9.0F, 6.0F), {}};
    const auto noChannel =
        circuit.place("entangled_pin", "channels", channelPosition);
    require(!noChannel && circuit.parts().empty(),
            "invalid entangled placement left behind a Part");
    require(validChannelName("space and 中文") &&
                !validChannelName("") && !validChannelName(" \t　") &&
                !validChannelName("bad\nname") &&
                !validChannelName(std::string_view{"\xf0\x28\x8c\x28", 4}),
            "UTF-8 channel name validation is incorrect");
    const auto placed = circuit.place("entangled_pin", "channels",
                                      channelPosition, "space and 中文");
    require(placed.has_value(), "valid UTF-8 channel name was rejected");
    require(circuit.parts().back().channelId == "space and 中文" &&
                desk.entangledPin(*placed).channel_id == "space and 中文",
            "channel placement did not update Layout and Desk together");
    require(circuit.setEntangledChannel(*placed, "second channel") &&
                circuit.parts().back().channelId == "second channel" &&
                desk.entangledPin(*placed).channel_id == "second channel" &&
                !circuit.setEntangledChannel(*placed, " \t　") &&
                circuit.parts().back().channelId == "second channel",
            "entangled channel edit failed or partially mutated invalid input");

    const Layout saved = circuit.layout();
    Desk restoredDesk;
    Circuit restored(restoredDesk);
    restored.restore(saved);
    const auto restoredSoc4m = std::find_if(
        restored.boards().begin(), restored.boards().end(),
        [](const Board& board) { return board.id == "soc-4m"; });
    require(restored.parts().back().channelId == "second channel" &&
                restoredDesk.entangledPin(*placed).channel_id == "second channel" &&
                restoredSoc4m != restored.boards().end() &&
                restoredSoc4m->ramBytes == 4U * 1024U * 1024U,
            "channel or SOC1 RAM configuration did not restore from Layout");
}

void checkCatalogAndFootprints() {
    const auto catalog = Circuit::supportedPartCatalog();
    require(catalog.size() == 40,
            "supported catalog does not include the 33 kit items, legacy I/O, taps, and MCU packages");
    const std::array<std::string_view, 7> expectedGroups = {
        "leds", "passives", "controls", "logic", "io", "fantasy", "mcu"};
    std::size_t groupIndex = 0;
    std::string_view previousGroup;
    for (const PartCatalogItem& item : catalog) {
        require(!item.kind.empty() && !item.nameEn.empty() && !item.nameZh.empty(),
                "supported catalog row is missing a kind or bilingual label");
        if (item.groupId != previousGroup) {
            require(groupIndex < expectedGroups.size() &&
                        item.groupId == expectedGroups[groupIndex],
                    "catalog rows are not grouped in the agreed stable order");
            previousGroup = item.groupId;
            ++groupIndex;
        }
        const auto offsets = Circuit::partLeadOffsets(item.kind);
        require(!offsets.empty(),
                "supported placeable kind has no physical leads: " +
                    std::string(item.kind));
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            require(offsets[i].assetPinIndex == i &&
                        !offsets[i].terminalName.empty(),
                    "footprint lead order or Asset terminal name is incomplete");
        }
    }
    require(groupIndex == expectedGroups.size(),
            "catalog omitted an agreed component group");

    const auto resistor = Circuit::partLeadOffsets("resistor_1k");
    require(resistor.size() == 2 && resistor[0].terminalName == "A" &&
                resistor[1].terminalName == "B" &&
                resistor[0].pin == Pin::A && resistor[1].pin == Pin::B &&
                resistor[0].xHoles == -2.0F && resistor[1].xHoles == 2.0F,
            "1 kΩ resistor anchors/pads differ from the Asset");
    const auto m0 = Circuit::partLeadOffsets("BL-M0");
    require(m0.size() == 20 && m0[0].pin == Pin::Gpio0 &&
                m0[0].xHoles == -4.5F && m0[0].zHoles == 2.0F &&
                m0[0].boardSignal && m0[0].deviceSuffix.empty() &&
                m0[18].pin == Pin::Gnd && m0[19].pin == Pin::Vcc,
            "BL-M0 package anchors/signals differ from its real footprint");
    const auto dsp1 = Circuit::partLeadOffsets("BL-DSP1");
    require(dsp1.size() == 36 && dsp1[0].pin == Pin::Gpio2 &&
                dsp1[0].xHoles == -8.5F && dsp1[0].zHoles == 3.0F &&
                dsp1[0].boardSignal && dsp1[18].pin == Pin::Gnd,
            "BL-DSP1 package anchors/signals differ from its real footprint");
    const auto soc1 = Circuit::partLeadOffsets("BL-SOC1");
    require(soc1.size() == 52 && soc1[0].pin == Pin::Gpio0 &&
                soc1[0].xHoles == -6.5F && soc1[0].zHoles == 6.5F &&
                soc1[0].boardSignal && soc1[48].pin == Pin::Uart0Tx &&
                soc1[51].pin == Pin::Uart1Rx,
            "BL-SOC1 package anchors/signals differ from its real footprint");
    const auto capacitor = Circuit::partLeadOffsets("capacitor");
    require(capacitor.size() == 2 && capacitor[0].terminalName == "+" &&
                capacitor[1].terminalName == "-" &&
                capacitor[0].pin == Pin::Plus &&
                capacitor[1].pin == Pin::Minus &&
                capacitor[0].xHoles == -0.5F &&
                capacitor[1].xHoles == 0.5F,
            "capacitor polarity/anchors differ from the Asset");
    const auto oled = Circuit::partLeadOffsets("oled");
    require(oled.size() == 7 && oled[0].pin == Pin::Scl &&
                oled[1].pin == Pin::Sda && oled[2].pin == Pin::Sck &&
                oled[3].pin == Pin::Mosi && oled[4].pin == Pin::Cs,
            "OLED optional I2C and default SPI pin mapping is incorrect");
    const auto panel = Circuit::partLeadOffsets("terminal_display");
    require(panel.size() == 7 && panel[0].pin == Pin::D1 &&
                panel[1].pin == Pin::D2 && panel[2].pin == Pin::Sck &&
                panel[3].pin == Pin::Mosi && panel[4].pin == Pin::Cs &&
                panel[5].pin == Pin::D3 && panel[6].pin == Pin::Dc,
            "panel alternate GPIO pin mapping differs from the Asset contract");
    const auto shiftRegister = Circuit::partLeadOffsets("74HC595");
    require(shiftRegister.size() == 16 &&
                shiftRegister[0].pin == Pin::Contact0 &&
                shiftRegister[7].pin == Pin::Contact7 &&
                shiftRegister[8].pin == Pin::Contact8 &&
                shiftRegister[15].pin == Pin::Contact15 &&
                shiftRegister[8].terminalName == "QH'",
            "74HC595 pin order does not preserve Asset ContactN semantics");
    const auto audio = Circuit::partLeadOffsets("host_audio_out");
    require(audio.size() == 1 && audio[0].terminalName == "IN" &&
                audio[0].pin == Pin::A && audio[0].deviceSuffix == "-pin0" &&
                audio[0].xHoles == 0.0F && audio[0].zHoles == 0.0F,
            "host_audio_out physical tap differs from its Asset contract");
    const auto rgb = Circuit::partLeadOffsets("led_rgb");
    require(rgb.size() == 4 && rgb[0].terminalName == "R" &&
                rgb[0].pin == Pin::R && rgb[1].pin == Pin::K &&
                rgb[2].pin == Pin::G && rgb[3].pin == Pin::B &&
                rgb[0].xHoles == -1.5F && rgb[3].xHoles == 1.5F,
            "RGB LED contact names/pad anchors differ from the Asset");
    require(Circuit::partLeadOffsets("BL-DSP1").size() == 36,
            "user-placeable DSP1 package has no physical footprint");

    Desk audioDesk;
    Circuit audioCircuit(audioDesk);
    Board audioBoard;
    audioBoard.id = "audio-board";
    audioBoard.transform.positionMeters = {0.1F, 0.2F, -0.3F};
    require(audioCircuit.addBoard(audioBoard),
            "could not add host audio test board");
    Part tap;
    tap.id = "audio-tap";
    tap.kind = "host_audio_out";
    tap.board = audioBoard.id;
    tap.transform.positionMeters =
        gridToBoardMeters(audioBoard, 9.0F, 6.0F);
    require(audioCircuit.addPart(tap),
            "host audio tap did not install its real Desk terminal");
    const auto tapPads = audioCircuit.padsForPart("audio-tap");
    require(tapPads.size() == 1 &&
                audioCircuit.pinAt(tapPads[0]) ==
                    std::optional<PinRef>{PinRef{"audio-tap-pin0", Pin::A}} &&
                audioCircuit.audioPin("audio-tap") ==
                    std::optional<PinRef>{PinRef{"audio-tap-pin0", Pin::A}},
            "host audio source id is not bound to its single IN contact");
    const auto soundPosition = audioCircuit.audioPositionMeters("audio-tap");
    require(soundPosition &&
                std::abs(soundPosition->x - 0.09873F) < 1e-6F &&
                std::abs(soundPosition->y - 0.2146F) < 1e-6F &&
                std::abs(soundPosition->z + 0.30127F) < 1e-6F,
            "host audio source did not use the sound_0 anchor in metres");
    constexpr std::array<float, 3> samples = {0.2F, 1.1F, 2.4F};
    audioDesk.queueAnalogSamples(*audioCircuit.audioPin("audio-tap"), samples);
    audioDesk.step(1);
    const auto captured = audioCircuit.audioSamples("audio-tap", 64);
    require(captured.size() >= samples.size() &&
                *std::max_element(captured.begin(), captured.end()) -
                        *std::min_element(captured.begin(), captured.end()) >
                    1.0F,
            "host audio tap did not sample its real single-ended Desk pin");
}

void checkEveryCatalogKindInstallsRealDeskParts() {
    Desk desk;
    Circuit circuit(desk);
    const auto catalog = Circuit::supportedPartCatalog();
    std::size_t index = 0;
    for (const PartCatalogItem& item : catalog) {
        Board board;
        board.id = "catalog-" + std::to_string(index);
        if (item.kind == "BL-DSP1") board.chip = Chip::DSP1;
        if (item.kind == "BL-SOC1") board.chip = Chip::SOC1;
        board.gridWidth = 36;
        board.gridHeight = 24;
        board.substrateAsset = "perfboard_36x24";
        require(circuit.addBoard(board),
                "could not add isolated board for " + std::string(item.kind));
        const auto offsets = Circuit::partLeadOffsets(item.kind);
        const float centerX =
            std::abs(offsets.front().xHoles -
                     std::round(offsets.front().xHoles)) > 1e-5F
                ? 18.5F
                : 18.0F;
        const float centerZ =
            std::abs(offsets.front().zHoles -
                     std::round(offsets.front().zHoles)) > 1e-5F
                ? 12.5F
                : 12.0F;
        const Transform placement{
            gridToBoardMeters(board, centerX, centerZ), {}};
        const std::string channel =
            item.kind == "entangled_pin" ? "catalog channel" : "";
        const auto id = circuit.place(item.kind, board.id, placement, channel);
        require(id.has_value(),
                "catalog kind could not create its Desk device: " +
                    std::string(item.kind));
        require(circuit.padsForPart(*id).size() ==
                    Circuit::partLeadOffsets(item.kind).size(),
                "catalog Part pads do not match the shared footprint for " +
                    std::string(item.kind));
        ++index;
    }
    require(circuit.parts().size() == catalog.size(),
            "not every supported catalog row installed exactly one Part");
}

void checkMcuPackagePlacementAndRestore() {
    Desk desk;
    Circuit circuit(desk);
    Board board;
    board.id = "user-m0";
    board.gridWidth = 36;
    board.gridHeight = 24;
    board.substrateAsset = "perfboard_36x24";
    require(circuit.addBoard(board), "could not add the blank user M0 board");
    const Transform center{gridToBoardMeters(board, 18.5F, 12.0F), {}};
    require(!circuit.place("BL-DSP1", board.id, center) &&
                !circuit.place("BL-SOC1", board.id, center) &&
                circuit.parts().empty() && circuit.layout().padBindings.empty(),
            "mismatched CPU packages left a Part or physical pad mapping behind");

    const auto package = circuit.place("BL-M0", board.id, center);
    require(package && circuit.parts().size() == 1 &&
                circuit.padsForPart(*package).size() == 20,
            "matching BL-M0 did not place a single physical package");
    const Pad gpio0{board.id, 14, 14};
    const Pad ground{board.id, 15, 10};
    require(circuit.pinAt(gpio0) == std::optional<PinRef>{PinRef{board.id, Pin::Gpio0}} &&
                circuit.pinAt(ground) == std::optional<PinRef>{PinRef{board.id, Pin::Gnd}},
            "M0 package pads do not bind to its existing GPIO0/GND signals");
    require(!circuit.place("BL-M0", board.id, center) &&
                circuit.parts().size() == 1,
            "a Board accepted a second physical CPU package");

    const Pad userPad{board.id, 1, 1};
    require(circuit.connect(gpio0, userPad) &&
                !circuit.movePart(*package,
                                  Transform{gridToBoardMeters(board, 17.5F, 12.0F), {}}),
            "package movement ignored an attached physical wire");
    const Layout saved = circuit.layout();
    Desk restoredDesk;
    Circuit restored(restoredDesk);
    restored.restore(saved);
    require(restored.boards().size() == 1 && restored.parts().size() == 1 &&
                restored.padsForPart(*package).size() == 20 &&
                restored.pinAt(gpio0) ==
                    std::optional<PinRef>{PinRef{board.id, Pin::Gpio0}} &&
                restored.pinAt(ground) ==
                    std::optional<PinRef>{PinRef{board.id, Pin::Gnd}} &&
                restored.connections().size() == 1 &&
                hasPadConnection(restored, ConnectionKind::Wire, gpio0,
                                 userPad),
            "CPU package, GPIO0/GND pads, or wiring did not survive layout restore");
    require(restored.removePart(*package) &&
                restored.parts().empty() && restored.connections().empty() &&
                restored.pinAt(gpio0) == std::nullopt &&
                restored.boards().size() == 1,
            "removing the physical package left a phantom CPU pad or wire");

    Desk offboardDesk;
    Circuit offboard(offboardDesk);
    Board small;
    small.id = "offboard-m0";
    require(offboard.addBoard(small), "could not add offboard test Board");
    require(!offboard.place(
                "BL-M0", small.id,
                Transform{gridToBoardMeters(small, 1.5F, 5.0F), {}}) &&
                offboard.parts().empty() &&
                offboard.layout().padBindings.empty(),
            "off-board package placement left a Part or pad mapping behind");

    Desk occupiedDesk;
    Circuit occupied(occupiedDesk);
    Board occupiedBoard;
    occupiedBoard.id = "occupied-m0";
    occupiedBoard.gridWidth = 36;
    occupiedBoard.gridHeight = 24;
    occupiedBoard.substrateAsset = "perfboard_36x24";
    require(occupied.addBoard(occupiedBoard) &&
                occupied.bindPad({"occupied-m0", 14, 14},
                                 {"occupied-m0", Pin::Gpio1}, "occupied-m0"),
            "could not occupy the test package's GPIO0 hole");
    require(!occupied.place(
                "BL-M0", occupiedBoard.id,
                Transform{gridToBoardMeters(occupiedBoard, 18.5F, 12.0F), {}}) &&
                occupied.parts().empty() &&
                occupied.layout().padBindings.size() == 1,
            "package placement overwrote an occupied signal hole");

    for (const auto& [kind, chip, x, z, pin, pad] :
         std::array<std::tuple<std::string_view, Chip, float, float, Pin, Pad>, 2>{
             std::tuple{"BL-DSP1", Chip::DSP1, 18.5F, 12.0F, Pin::Gpio2,
                        Pad{"user-dsp1", 10, 15}},
             std::tuple{"BL-SOC1", Chip::SOC1, 18.5F, 12.5F, Pin::Gpio0,
                        Pad{"user-soc1", 12, 19}}}) {
        Desk packageDesk;
        Circuit packageCircuit(packageDesk);
        Board packageBoard;
        packageBoard.id = pad.board;
        packageBoard.chip = chip;
        packageBoard.gridWidth = 36;
        packageBoard.gridHeight = 24;
        packageBoard.substrateAsset = "perfboard_36x24";
        require(packageCircuit.addBoard(packageBoard),
                "could not add a matching non-M0 package board");
        const auto placed = packageCircuit.place(
            kind, packageBoard.id,
            Transform{gridToBoardMeters(packageBoard, x, z), {}});
        require(placed && packageCircuit.pinAt(pad) ==
                              std::optional<PinRef>{PinRef{packageBoard.id, pin}},
                "matching DSP1/SOC1 package did not bind the expected real CPU pin");
    }
}

void checkResistorAndColoredLedElectricalPath() {
    Desk desk;
    Circuit circuit(desk);
    Board board;
    board.id = "parts";
    require(circuit.addBoard(board), "could not add test perfboard");
    require(circuit.bindPad({"parts", 0, 0}, {"parts", Pin::Vcc}, "parts") &&
                circuit.bindPad({"parts", 0, 1}, {"parts", Pin::Gnd}, "parts"),
            "could not bind test supply rails");

    Part resistor;
    resistor.id = "r1";
    resistor.kind = "resistor_1k";
    resistor.board = "parts";
    resistor.transform.positionMeters = gridToBoardMeters(board, 5.0F, 5.0F);
    require(circuit.addPart(resistor) &&
                std::abs(circuit.parts().back().resistanceOhms - 1'000.0F) < 1e-5F,
            "resistor_1k did not instantiate a real 1 kΩ Desk resistor");
    Part led;
    led.id = "green";
    led.kind = "led_green";
    led.board = "parts";
    led.transform.positionMeters = gridToBoardMeters(board, 8.5F, 5.0F);
    require(circuit.addPart(led),
            "led_green did not instantiate a real LED Desk component");

    const auto resistorPads = circuit.padsForPart("r1");
    const auto ledPads = circuit.padsForPart("green");
    require(resistorPads.size() == 2 && ledPads.size() == 2,
            "resistor/LED physical lead count is incorrect");
    const auto padFor = [&](const std::vector<Pad>& pads,
                            std::string_view id, Pin pin) {
        const auto found = std::find_if(pads.begin(), pads.end(),
                                        [&](const Pad& pad) {
                                            return circuit.pinAt(pad) ==
                                                   std::optional<PinRef>{
                                                       PinRef{std::string(id), pin}};
                                        });
        require(found != pads.end(), "component signal terminal has no pad");
        return *found;
    };
    require(circuit.connect({"parts", 0, 0},
                            padFor(resistorPads, "r1", Pin::A)) &&
                circuit.connect(padFor(resistorPads, "r1", Pin::B),
                                padFor(ledPads, "green", Pin::A)) &&
                circuit.connect(padFor(ledPads, "green", Pin::B),
                                {"parts", 0, 1}),
            "could not wire the 1 kΩ + green LED series circuit");
    desk.step(8);
    const auto snapshot = circuit.led("green");
    require(snapshot && snapshot->current_ma > 0.5F && snapshot->lit &&
                !circuit.board("parts").electrical_fault,
            "real 1 kΩ/green LED path did not light without a short");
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
    require(circuit.padsForPart("dsp1-synth").empty() &&
                circuit.padsForPart("m0-pet").empty(),
            "fixed preset CPU packages added duplicate Part-owned pin tables");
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
    checkBoardProfilesAndChannels();
    checkCatalogAndFootprints();
    checkEveryCatalogKindInstallsRealDeskParts();
    checkMcuPackagePlacementAndRestore();
    checkResistorAndColoredLedElectricalPath();
    checkPresetsAndMapping(argv[1], argv[2]);
    checkRestoredPetButtonAndChirp(argv[2]);
    checkIndependentSolderPadsAndUARTPart();
    std::cout << "circuit tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "circuit: " << error.what() << '\n';
    return 1;
}
