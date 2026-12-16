#include "daemon/frame.hpp"
#include "daemon/layout_json.hpp"
#include "daemon/workspace.hpp"
#include "workbench/session.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>

namespace {

using bitling::daemon::Frame;
using bitling::daemon::SetButton;
using bitling::daemon::SetKnob;
using bitling::daemon::SetPower;
using bitling::daemon::ConnectPads;
using bitling::daemon::ConnectPins;
using bitling::daemon::DisconnectPads;
using bitling::sim::Pad;
using bitling::workbench::EmbeddedConfig;
using bitling::workbench::Session;
using bitling::workbench::TimeInput;

class ScopedTemporaryDirectory final {
public:
    ScopedTemporaryDirectory() {
        const auto token = std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count();
        path_ = std::filesystem::temp_directory_path() /
                ("bitling-session-" + std::to_string(token));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

Frame normalizeFrameForParity(Frame frame) {
    for (auto& part : frame.parts) {
        part.chrono.reset();
        part.panelPixelsChanged = true;
    }
    if (frame.layout) {
        std::sort(frame.layout->padBindings.begin(),
                  frame.layout->padBindings.end(),
                  [](const bitling::sim::PadBinding& a,
                     const bitling::sim::PadBinding& b) {
                      return std::tie(a.pad.board, a.pad.x, a.pad.z,
                                      a.pin.device, a.pin.pin, a.ownerId) <
                             std::tie(b.pad.board, b.pad.x, b.pad.z,
                                      b.pin.device, b.pin.pin, b.ownerId);
                  });
        for (auto& part : frame.layout->parts) {
            if (part.kind == "chrono_cell") {
                part.chronoElapsedSeconds = 0;
                part.chronoUnixEpochSeconds = 0;
            }
        }
    }
    return frame;
}

std::string firstJsonDifference(const nlohmann::json& left,
                                const nlohmann::json& right,
                                const std::string& path = "$") {
    if (left.type() != right.type()) return path;
    if (left.is_object()) {
        for (const auto& [key, value] : left.items()) {
            const std::string child = path + "." + key;
            if (!right.contains(key)) return child + " (missing on right)";
            const std::string difference =
                firstJsonDifference(value, right.at(key), child);
            if (!difference.empty()) return difference;
        }
        for (const auto& [key, value] : right.items()) {
            (void)value;
            if (!left.contains(key)) return path + "." + key + " (missing on left)";
        }
        return {};
    }
    if (left.is_array()) {
        if (left.size() != right.size()) return path + ".size";
        for (std::size_t i = 0; i < left.size(); ++i) {
            const std::string difference = firstJsonDifference(
                left.at(i), right.at(i), path + "[" + std::to_string(i) + "]");
            if (!difference.empty()) return difference;
        }
        return {};
    }
    return left == right ? std::string{} : path;
}

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template<class Predicate>
const bitling::daemon::PartFrame* findPart(const Frame& frame, Predicate predicate) {
    const auto found = std::find_if(frame.parts.begin(), frame.parts.end(),
                                    predicate);
    return found == frame.parts.end() ? nullptr : &*found;
}

bool hasSignal(const std::vector<bitling::daemon::AudioBlock>& blocks) {
    return std::any_of(blocks.begin(), blocks.end(), [](const auto& block) {
        if (block.voltages.empty()) return false;
        const auto [low, high] = std::minmax_element(block.voltages.begin(),
                                                     block.voltages.end());
        return *high - *low > 0.1F;
    });
}

struct PlacementAnchor final {
    bitling::sim::Transform transform;
    float x = 0.0F;
    float z = 0.0F;
};

std::optional<PlacementAnchor> fitFootprint(
    const bitling::sim::Board& board,
    const std::vector<bitling::sim::PartLeadOffset>& leads) {
    for (int zHalf = 0; zHalf <= 2 * (board.gridHeight - 1); ++zHalf) {
        const float z = static_cast<float>(zHalf) * 0.5F;
        for (int xHalf = 0; xHalf <= 2 * (board.gridWidth - 1); ++xHalf) {
            const float x = static_cast<float>(xHalf) * 0.5F;
            const bool fits = std::all_of(
                leads.begin(), leads.end(),
                [board, x, z](const bitling::sim::PartLeadOffset& lead) {
                    const float padX = x + lead.xHoles;
                    const float padZ = z + lead.zHoles;
                    const int ix = static_cast<int>(std::lround(padX));
                    const int iz = static_cast<int>(std::lround(padZ));
                    return std::abs(padX - ix) < 1.0e-4F &&
                           std::abs(padZ - iz) < 1.0e-4F && ix >= 0 &&
                           ix < board.gridWidth && iz >= 0 &&
                           iz < board.gridHeight;
                });
            if (fits) {
                PlacementAnchor result;
                result.x = x;
                result.z = z;
                result.transform.positionMeters =
                    bitling::sim::gridToBoardMeters(board, x, z);
                return result;
            }
        }
    }
    return std::nullopt;
}

void checkHostUartLayoutRoundTrip() {
    bitling::sim::Layout layout;
    bitling::sim::Part uart;
    uart.id = "host-uart";
    uart.kind = "host_uart";
    uart.board = "m0";
    uart.baudHz = 115'200;
    layout.parts.push_back(uart);

    const auto saved = bitling::daemon::layoutToJson(layout);
    require(saved.at("parts").at(0).at("baud_hz") == 115'200,
            "host UART baud rate is persisted");
    const auto restored = bitling::daemon::layoutFromJson(saved);
    require(restored.parts.at(0).baudHz == 115'200,
            "non-default host UART baud rate round-trips");

    auto legacy = saved;
    legacy["parts"][0].erase("baud_hz");
    require(bitling::daemon::layoutFromJson(legacy).parts.at(0).baudHz == 9'600,
            "older layouts default host UART baud rate to 9600");

    Frame frame;
    frame.layout = restored;
    const auto decodedFrame =
        bitling::daemon::frameFromJson(bitling::daemon::frameToJson(frame));
    require(decodedFrame.layout && decodedFrame.layout->parts.at(0).baudHz == 115'200,
            "frame layout preserves host UART baud settings");

    Frame panelFrame;
    bitling::daemon::PartFrame panelPart;
    panelPart.id = "terminal-panel";
    panelPart.kind = "tft";
    panelPart.panel = bitling::PanelSnapshot{
        "terminal-panel", 2, 1, {0xf8, 0x00, 0x07, 0xe0}, 17};
    panelFrame.parts.push_back(panelPart);
    bitling::daemon::PartFrame keyboardPart;
    keyboardPart.id = "terminal-keyboard";
    keyboardPart.kind = "keyboard";
    keyboardPart.keyboard = bitling::KeyboardMatrixSnapshot{
        "terminal-keyboard", {}};
    keyboardPart.keyboard->keys[0] = true;
    keyboardPart.keyboard->keys[39] = true;
    panelFrame.parts.push_back(keyboardPart);
    bitling::daemon::PartFrame entangledPart;
    entangledPart.id = "entangled-pair";
    entangledPart.kind = "entangled_pin";
    entangledPart.entangledPin = bitling::EntangledPinSnapshot{
        "entangled-pair", "channel-1", 1.25F};
    panelFrame.parts.push_back(entangledPart);
    const auto panelJson = bitling::daemon::frameToJson(panelFrame);
    require(panelJson.at("parts").at(0).at("panel").at("framebuffer_base64").is_string(),
            "RGB565 frames use compact base64 rather than per-byte JSON numbers");
    const auto decodedPanelFrame = bitling::daemon::frameFromJson(
        panelJson);
    const auto& panel = decodedPanelFrame.parts.at(0).panel;
    require(panel && panel->width == 2 && panel->height == 1 &&
                panel->frame_count == 17 &&
                panel->framebuffer == std::vector<std::uint8_t>{0xf8, 0x00, 0x07, 0xe0},
            "panel RGB565 framebuffer bytes and sequence marker round-trip");
    Frame unchangedPanelFrame;
    panelPart.panel->framebuffer.clear();
    panelPart.panelPixelsChanged = false;
    unchangedPanelFrame.parts.push_back(panelPart);
    const auto unchangedPanelJson =
        bitling::daemon::frameToJson(unchangedPanelFrame);
    require(!unchangedPanelJson.at("parts").at(0).at("panel")
                 .contains("framebuffer_base64") &&
                !unchangedPanelJson.at("parts").at(0).at("panel")
                     .at("framebuffer_changed").get<bool>(),
            "unchanged panel marker omits its repeated RGB565 bytes");
    const auto decodedUnchanged =
        bitling::daemon::frameFromJson(unchangedPanelJson);
    require(decodedUnchanged.parts.at(0).panel &&
                !decodedUnchanged.parts.at(0).panelPixelsChanged &&
                decodedUnchanged.parts.at(0).panel->framebuffer.empty(),
            "socket frame decoder preserves metadata-only panel deltas");
    const auto decodedKeyboard = std::find_if(
        decodedPanelFrame.parts.begin(), decodedPanelFrame.parts.end(),
        [](const auto& part) { return part.kind == "keyboard"; });
    require(decodedKeyboard != decodedPanelFrame.parts.end() &&
                decodedKeyboard->keyboard && decodedKeyboard->keyboard->keys[0] &&
                decodedKeyboard->keyboard->keys[39],
            "keyboard matrix snapshot retains row-major key state");
    const auto decodedEntangled = std::find_if(
        decodedPanelFrame.parts.begin(), decodedPanelFrame.parts.end(),
        [](const auto& part) { return part.entangledPin.has_value(); });
    require(decodedEntangled != decodedPanelFrame.parts.end() &&
                std::abs(decodedEntangled->entangledPin->voltage - 1.25F) < 0.001F,
            "entangled pin frame carries its real voltage snapshot");
    const auto keyCommand = bitling::daemon::commandToJson(
        bitling::daemon::SetKey{"terminal-keyboard", 3, 9, true});
    require(bitling::daemon::commandToJson(
                bitling::daemon::commandFromJson(keyCommand)) == keyCommand,
            "typed matrix key command round-trips through socket JSON");
    auto legacyFrame = bitling::daemon::frameToJson(panelFrame);
    legacyFrame["parts"][0].erase("panel");
    require(!bitling::daemon::frameFromJson(legacyFrame).parts.at(0).panel,
            "older frames without optional panel snapshots remain readable");
}

void checkM3PinAndChipSerialization() {
    bitling::sim::Layout layout;
    bitling::sim::Board soc;
    soc.id = "motherboard";
    soc.chip = bitling::Chip::SOC1;
    soc.ramBytes = 4U * 1024U * 1024U;
    layout.boards.push_back(soc);

    const auto addPin = [&layout](bitling::Pin pin) {
        layout.pulls.push_back({{"motherboard", pin}, bitling::Pull::Up});
    };
    for (unsigned value = static_cast<unsigned>(bitling::Pin::Gpio32);
         value <= static_cast<unsigned>(bitling::Pin::Gpio47); ++value) {
        addPin(static_cast<bitling::Pin>(value));
    }
    constexpr std::array<bitling::Pin, 55> m3Pins{
        bitling::Pin::Uart1Tx, bitling::Pin::Uart1Rx,
        bitling::Pin::Column0, bitling::Pin::Column1, bitling::Pin::Column2,
        bitling::Pin::Column3, bitling::Pin::Column4, bitling::Pin::Column5,
        bitling::Pin::Column6, bitling::Pin::Column7, bitling::Pin::Column8,
        bitling::Pin::Column9, bitling::Pin::Row0, bitling::Pin::Row1,
        bitling::Pin::Row2, bitling::Pin::Row3, bitling::Pin::BlockPresent,
        bitling::Pin::Present, bitling::Pin::Contact2, bitling::Pin::Contact3,
        bitling::Pin::Contact4, bitling::Pin::Contact5, bitling::Pin::I2c0Scl,
        bitling::Pin::I2c0Sda, bitling::Pin::Scl, bitling::Pin::Sda,
        bitling::Pin::Spi1Sck, bitling::Pin::Spi1Mosi, bitling::Pin::Spi1Cs,
        bitling::Pin::D1, bitling::Pin::D2, bitling::Pin::D3, bitling::Pin::Dc,
        bitling::Pin::Contact0, bitling::Pin::Contact1, bitling::Pin::Contact6,
        bitling::Pin::Contact7, bitling::Pin::Contact8, bitling::Pin::Contact9,
        bitling::Pin::Contact10, bitling::Pin::Contact11,
        bitling::Pin::Contact12, bitling::Pin::Contact13,
        bitling::Pin::Contact14, bitling::Pin::Contact15,
        bitling::Pin::Plus, bitling::Pin::Minus, bitling::Pin::K,
        bitling::Pin::Common, bitling::Pin::V5, bitling::Pin::Y,
        bitling::Pin::R, bitling::Pin::G,
        bitling::Pin::Mosi, bitling::Pin::Spi0Mosi,
    };
    for (const auto pin : m3Pins) addPin(pin);
    bitling::sim::Part capacitor;
    capacitor.id = "cap-test";
    capacitor.kind = "capacitor";
    capacitor.board = "motherboard";
    capacitor.capacitanceFarads = 4.7e-6;
    layout.parts.push_back(capacitor);

    const auto encoded = bitling::daemon::layoutToJson(layout);
    const auto pinTokenExists = [&encoded](std::string_view token) {
        return std::any_of(encoded.at("pulls").begin(),
                           encoded.at("pulls").end(),
                           [token](const auto& pull) {
                               return pull.at("pin").at("pin") == token;
                           });
    };
    require(pinTokenExists("MOSI") && pinTokenExists("SPI0_MOSI") &&
                pinTokenExists("SPI1_MOSI"),
            "legacy MOSI and distinct SPI bus pin tokens remain stable");
    const auto restoredLayout = bitling::daemon::layoutFromJson(encoded);
    require(bitling::daemon::layoutToJson(restoredLayout) == encoded &&
                restoredLayout.boards.front().ramBytes == 4U * 1024U * 1024U &&
                std::abs(restoredLayout.parts.front().capacitanceFarads -
                         4.7e-6) < 1e-12,
            "all M3 GPIO/UART/keypad/SOC pins round-trip through Layout JSON");
    auto legacy = encoded;
    legacy["boards"][0].erase("ram_bytes");
    legacy["parts"][0].erase("capacitance_farads");
    const auto legacyLayout = bitling::daemon::layoutFromJson(legacy);
    require(legacyLayout.boards.front().ramBytes == 0 &&
                std::abs(legacyLayout.parts.front().capacitanceFarads -
                         1.0e-6) < 1e-12,
            "older layouts keep default SOC1 RAM and capacitor value");

    Frame frame;
    bitling::BoardSnapshot board;
    board.id = "motherboard";
    board.chip = bitling::Chip::SOC1;
    frame.boards.push_back(board);
    const Frame decoded = bitling::daemon::frameFromJson(
        bitling::daemon::frameToJson(frame));
    require(decoded.boards.size() == 1 &&
                decoded.boards.front().chip == bitling::Chip::SOC1,
            "SOC1 chip identity survives a remote Frame");
}

void checkEmptyBoardAndPhysicalSizeRoundTrip() {
    bitling::sim::Layout empty;
    const auto emptyJson = bitling::daemon::layoutToJson(empty);
    require(bitling::daemon::layoutFromJson(emptyJson).boards.empty(),
            "empty Layout board list round-trips");
    EmbeddedConfig emptyConfig;
    emptyConfig.presets.clear();
    Session emptySession = Session::embedded(std::move(emptyConfig));
    const Frame emptyFrame = emptySession.poll();
    require(emptyFrame.layout && emptyFrame.layout->boards.empty() &&
                emptyFrame.boards.empty() && emptyFrame.parts.empty(),
            "embedded Session captures an empty Desk/Circuit without a dummy board");

    bitling::sim::Layout layout;
    bitling::sim::Board board;
    board.id = "motherboard";
    board.chip = bitling::Chip::SOC1;
    board.substrateAsset = "perfboard_36x24";
    board.shellAsset = "";
    board.gridWidth = 36;
    board.gridHeight = 24;
    board.shellTransform.positionMeters = {0.001F, 0.002F, 0.003F};
    board.ramBytes = 0;
    layout.boards.push_back(board);
    const auto serialized = bitling::daemon::layoutToJson(layout);
    const auto decoded = bitling::daemon::layoutFromJson(serialized);
    require(decoded.boards.size() == 1 && decoded.parts.empty() &&
                decoded.boards.front().gridWidth == 36 &&
                decoded.boards.front().gridHeight == 24 &&
                decoded.boards.front().ramBytes == 0 &&
                decoded.boards.front().substrateAsset == "perfboard_36x24" &&
                decoded.boards.front().shellAsset.empty() &&
                decoded.boards.front().shellTransform.positionMeters ==
                    board.shellTransform.positionMeters,
            "empty physical board size and persistent shell transform round-trip");

    bitling::Desk desk;
    bitling::sim::Circuit circuit(desk);
    circuit.restore(decoded);
    bitling::daemon::CaptureRequest request;
    request.layoutRevision = 1;
    const Frame frame = bitling::daemon::capture(desk, circuit, request);
    require(frame.boards.size() == 1 && frame.layout &&
                frame.layout->parts.empty() &&
                frame.layout->boards.front().gridWidth == 36,
            "an empty restored board remains visible in captured Frames");
}

void checkControlFrameAndTypedCommandRoundTrips() {
    Frame frame;
    frame.compatibleShells.emplace(
        "motherboard",
        std::vector<std::string>{"", "motherboard_tray"});
    frame.namedChannels = {"音频 左", "储物频道"};

    bitling::daemon::PartFrame rgb;
    rgb.id = "status-rgb";
    rgb.kind = "led_rgb";
    rgb.rgbLed = bitling::RgbLedSnapshot{
        "status-rgb", {1.0F, 2.0F, 3.0F}, {0.1F, 0.2F, 0.3F},
        {false, true, false}, 1.8F};
    frame.parts.push_back(rgb);

    bitling::daemon::PartFrame regulator;
    regulator.id = "power-reg";
    regulator.kind = "regulator";
    regulator.normalizedValue = 0.0F;
    regulator.regulator = bitling::RegulatorSnapshot{
        "power-reg",
        bitling::PinSnapshot{0.0F, true, std::nullopt},
        bitling::PinSnapshot{3.3F, false, std::nullopt}};
    frame.parts.push_back(regulator);

    bitling::daemon::PartFrame ether;
    ether.id = "sense-rf";
    ether.kind = "ether_sense";
    ether.etherSense = bitling::EtherSenseSnapshot{
        "sense-rf", {0.01, 0.02, 0.03}, 2.5, -42.0, 1.2F};
    frame.parts.push_back(ether);

    bitling::daemon::PartFrame control;
    control.id = "encoder-1";
    control.kind = "encoder";
    control.normalizedValue = 0.25F;
    frame.parts.push_back(control);

    const Frame decoded = bitling::daemon::frameFromJson(
        bitling::daemon::frameToJson(frame));
    require(decoded.compatibleShells == frame.compatibleShells &&
                decoded.namedChannels == frame.namedChannels,
            "shell picker options and UTF-8 channel IDs round-trip in Frames");
    require(decoded.parts.at(0).rgbLed &&
                decoded.parts.at(0).rgbLed->current_ma ==
                    std::array<float, 3>{1.0F, 2.0F, 3.0F} &&
                decoded.parts.at(0).rgbLed->faulted[1],
            "RGB LED channel currents and per-channel faults round-trip");
    require(decoded.parts.at(1).normalizedValue == 0.0F &&
                decoded.parts.at(1).regulator &&
                decoded.parts.at(1).regulator->five_volt.floating &&
                !decoded.parts.at(1).regulator->three_volt3.floating,
            "normalized regulator enable and resolved HiZ rails round-trip");
    require(decoded.parts.at(2).etherSense &&
                std::abs(decoded.parts.at(2).etherSense->position.z - 0.03) < 1e-9 &&
                std::abs(decoded.parts.at(2).etherSense->rssi_dbm + 42.0) < 1e-9,
            "EtherSense position and RF state round-trip");
    require(decoded.parts.at(3).normalizedValue == 0.25F,
            "encoder normalized control position round-trips");

    const auto commandRoundTrips = [](const bitling::daemon::Command& command) {
        const auto encoded = bitling::daemon::commandToJson(command);
        return bitling::daemon::commandToJson(
                   bitling::daemon::commandFromJson(encoded)) == encoded;
    };
    bitling::sim::Board emptyBoard;
    emptyBoard.id = "empty-board";
    emptyBoard.gridWidth = 36;
    emptyBoard.gridHeight = 24;
    emptyBoard.substrateAsset = "perfboard_36x24";
    const std::vector<bitling::daemon::Command> commands{
        bitling::daemon::AddBoard{emptyBoard},
        bitling::daemon::PlacePart{"entangled_pin", "empty-board", {},
                                   "音频 左"},
        bitling::daemon::SetBoardShell{"empty-board", ""},
        bitling::daemon::SetSwitch{"toggle-1", true},
        bitling::daemon::RotateEncoder{"encoder-1", -3},
        bitling::daemon::SetChannel{"entangled_pin-1", "音频 左"},
    };
    require(std::all_of(commands.begin(), commands.end(), commandRoundTrips),
            "typed empty-board, shell, control and UTF-8 channel commands round-trip");

    const auto catalog = Session::supportedPartCatalog();
    require(catalog.size() >= 30 &&
                std::any_of(catalog.begin(), catalog.end(), [](const auto& item) {
                    return item.kind == "led_rgb" && !item.groupId.empty();
                }),
            "Session exposes the shared immutable part catalog without IPC");
    constexpr std::array<std::string_view, 3> mcuKinds = {
        "BL-M0", "BL-DSP1", "BL-SOC1"};
    for (const std::string_view kind : mcuKinds) {
        const auto item = std::find_if(
            catalog.begin(), catalog.end(),
            [kind](const auto& candidate) { return candidate.kind == kind; });
        require(item != catalog.end() && item->groupId == "mcu" &&
                    !Session::partLeadOffsets(kind).empty(),
                "Session catalog exposes each real MCU package and lead footprint");
    }
    const auto rgbLeads = Session::partLeadOffsets("led_rgb");
    const auto audioTapLeads = Session::partLeadOffsets("host_audio_out");
    require(rgbLeads.size() == 4 && audioTapLeads.size() == 1 &&
                audioTapLeads.front().pin == bitling::Pin::A &&
                audioTapLeads.front().terminalName == "IN" &&
                Session::validChannelName("音频 左") &&
                !Session::validChannelName("  ") &&
                !Session::validChannelName("bad\nchannel") &&
                !Session::validChannelName(std::string(1, '\xff')),
            "Session exposes real lead offsets and the shared UTF-8 channel validator");
}

void checkPhysicalControlCommandsAndFrames() {
    bitling::Desk desk;
    bitling::sim::Circuit circuit(desk);
    bitling::sim::Board board;
    board.id = "kit-board";
    board.chip = bitling::Chip::M0;
    board.substrateAsset = "perfboard_36x24";
    board.gridWidth = 36;
    board.gridHeight = 24;
    const auto boardAdded = bitling::daemon::apply(
        desk, circuit, bitling::daemon::AddBoard{board});
    require(boardAdded.applied && boardAdded.layoutChanged &&
                boardAdded.createdId == "kit-board",
            "typed AddBoard creates an empty physical board in the shared Circuit");

    const auto place = [&](std::string kind, float x, float z,
                           std::string channel = {}) {
        const auto boardIt = std::find_if(
            circuit.boards().begin(), circuit.boards().end(),
            [](const auto& item) { return item.id == "kit-board"; });
        bitling::sim::Transform transform;
        transform.positionMeters =
            bitling::sim::gridToBoardMeters(*boardIt, x, z);
        return bitling::daemon::apply(
            desk, circuit,
            bitling::daemon::PlacePart{std::move(kind), "kit-board",
                                       transform, std::move(channel)});
    };
    const auto missingChannel = place("entangled_pin", 4, 4);
    require(!missingChannel.applied && circuit.parts().empty(),
            "invalid empty channel placement leaves no Desk part behind");
    const auto channelPlaced = place("entangled_pin", 4, 4, "音频 左");
    require(channelPlaced.applied && channelPlaced.createdId,
            "UTF-8 named entangled channel places atomically");
    const auto togglePlaced = place("toggle", 10, 4);
    const auto regulatorPlaced = place("regulator", 16, 4);
    const auto encoderPlaced = place("encoder", 22, 4);
    const auto rgbPlaced = place("led_rgb", 28.5F, 4);
    const auto sensePlaced = place("ether_sense", 4, 12);
    const auto audioTapPlaced = place("host_audio_out", 10, 12);
    require(togglePlaced.applied && regulatorPlaced.applied &&
                encoderPlaced.applied && rgbPlaced.applied &&
                sensePlaced.applied && audioTapPlaced.applied,
            "physical kit parts install through their real Desk device paths");

    const auto toggleOn = bitling::daemon::apply(
        desk, circuit, bitling::daemon::SetSwitch{*togglePlaced.createdId, true});
    const auto toggleOff = bitling::daemon::apply(
        desk, circuit, bitling::daemon::SetSwitch{*togglePlaced.createdId, false});
    const auto sameToggleOff = bitling::daemon::apply(
        desk, circuit, bitling::daemon::SetSwitch{*togglePlaced.createdId, false});
    const auto regulatorOn = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::SetSwitch{*regulatorPlaced.createdId, true});
    desk.step(1);
    bitling::daemon::CaptureRequest onRequest;
    onRequest.quanta = 1;
    onRequest.layoutRevision = 8;
    const Frame regulatorOnFrame =
        bitling::daemon::capture(desk, circuit, onRequest);
    const auto* poweredRegulator = findPart(
        regulatorOnFrame, [&](const auto& part) {
            return part.id == *regulatorPlaced.createdId;
        });
    require(poweredRegulator && poweredRegulator->regulator &&
                !poweredRegulator->regulator->five_volt.floating &&
                !poweredRegulator->regulator->three_volt3.floating &&
                std::abs(poweredRegulator->regulator->five_volt.voltage - 5.0F) <
                    0.001F &&
                std::abs(poweredRegulator->regulator->three_volt3.voltage - 3.3F) <
                    0.001F,
            "enabled regulator drives its resolved 5V and 3V3 rails");
    const auto regulatorOff = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::SetSwitch{*regulatorPlaced.createdId, false});
    const auto encoderBefore = std::find_if(
        circuit.parts().begin(), circuit.parts().end(),
        [&](const auto& part) { return part.id == *encoderPlaced.createdId; });
    const float expectedEncoderPosition =
        std::fmod(encoderBefore->normalizedValue + 0.05F, 1.0F);
    const auto rotated = bitling::daemon::apply(
        desk, circuit, bitling::daemon::RotateEncoder{*encoderPlaced.createdId, 1});
    require(toggleOn.applied && toggleOn.layoutChanged &&
                toggleOff.applied && toggleOff.layoutChanged &&
                sameToggleOff.applied && !sameToggleOff.layoutChanged &&
                regulatorOn.applied && regulatorOn.layoutChanged &&
                regulatorOff.applied && regulatorOff.layoutChanged &&
                rotated.applied && rotated.layoutChanged,
            "switch state and relative encoder step update persisted normalized values");
    desk.step(1);

    const auto rechannelled = bitling::daemon::apply(
        desk, circuit, bitling::daemon::SetChannel{*channelPlaced.createdId,
                                                   "采样 总线"});
    require(rechannelled.applied && rechannelled.layoutChanged,
            "SetChannel edits the real entangled Desk device and Layout value");

    bitling::daemon::CaptureRequest request;
    request.quanta = 2;
    request.layoutRevision = 9;
    const Frame frame = bitling::daemon::capture(desk, circuit, request);
    const auto* toggle = findPart(
        frame, [&](const auto& part) { return part.id == *togglePlaced.createdId; });
    const auto* regulator = findPart(
        frame, [&](const auto& part) { return part.id == *regulatorPlaced.createdId; });
    const auto* encoder = findPart(
        frame, [&](const auto& part) { return part.id == *encoderPlaced.createdId; });
    const auto* rgb = findPart(
        frame, [&](const auto& part) { return part.id == *rgbPlaced.createdId; });
    const auto* sense = findPart(
        frame, [&](const auto& part) { return part.id == *sensePlaced.createdId; });
    require(toggle && toggle->normalizedValue == 0.0F &&
                regulator && regulator->normalizedValue == 0.0F &&
                regulator->regulator && regulator->regulator->five_volt.floating &&
                regulator->regulator->three_volt3.floating,
            "Frame reports toggle/regulator controls and true open-circuit HiZ rails");
    require(encoder && encoder->normalizedValue &&
                std::abs(*encoder->normalizedValue - expectedEncoderPosition) < 0.001F,
            "Frame reports the 20-detent normalized encoder phase");
    require(rgb && rgb->rgbLed &&
                rgb->rgbLed->current_ma == std::array<float, 3>{} &&
                sense && sense->etherSense,
            "Frame reports actual RGB LED and EtherSense snapshots");
    require(frame.namedChannels == std::vector<std::string>{"采样 总线"} &&
                std::any_of(frame.audioSources.begin(), frame.audioSources.end(),
                            [&](const auto& source) {
                                return source.id == *audioTapPlaced.createdId;
                            }),
            "Frame reports the current UTF-8 channel and host audio tap source ID");
}

void checkShellSelectionPreservesWiring() {
    bitling::Desk desk;
    bitling::sim::Circuit circuit(desk);
    circuit.installPreset(bitling::sim::Preset::LivingDesk);
    const auto initial = circuit.layout();
    const auto board = std::find_if(
        initial.boards.begin(), initial.boards.end(),
        [](const auto& item) { return item.id == "motherboard"; });
    require(board != initial.boards.end() && !board->shellAsset.empty(),
            "LivingDesk has its compatible physical motherboard shell selected");
    const auto connections = initial.connections;

    bitling::daemon::CaptureRequest request;
    request.layoutRevision = 1;
    const Frame frame = bitling::daemon::capture(desk, circuit, request);
    const auto choices = frame.compatibleShells.find("motherboard");
    require(choices != frame.compatibleShells.end() &&
                std::find(choices->second.begin(), choices->second.end(), "") !=
                    choices->second.end() &&
                std::find(choices->second.begin(), choices->second.end(),
                          board->shellAsset) != choices->second.end(),
            "Frame exposes only physically compatible shell choices and no-shell");

    const auto removed = bitling::daemon::apply(
        desk, circuit, bitling::daemon::SetBoardShell{"motherboard", ""});
    const auto afterRemoval = circuit.layout();
    const auto unmountedBoard = std::find_if(
        afterRemoval.boards.begin(), afterRemoval.boards.end(),
        [](const auto& item) { return item.id == "motherboard"; });
    const auto savedUnmounted =
        bitling::daemon::layoutFromJson(
            bitling::daemon::layoutToJson(afterRemoval));
    const auto savedUnmountedBoard = std::find_if(
        savedUnmounted.boards.begin(), savedUnmounted.boards.end(),
        [](const auto& item) { return item.id == "motherboard"; });
    require(removed.applied && removed.layoutChanged &&
                unmountedBoard != afterRemoval.boards.end() &&
                unmountedBoard->shellAsset.empty() &&
                savedUnmountedBoard != savedUnmounted.boards.end() &&
                savedUnmountedBoard->shellAsset.empty() &&
                afterRemoval.connections == connections,
            "unmounting a shell is persistent but preserves all electrical wiring");
    const auto sameEmpty = bitling::daemon::apply(
        desk, circuit, bitling::daemon::SetBoardShell{"motherboard", ""});
    const auto invalid = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::SetBoardShell{"motherboard", "not_a_compatible_shell"});
    require(!sameEmpty.applied && !sameEmpty.layoutChanged &&
                !invalid.applied && !invalid.layoutChanged,
            "shell no-op and incompatible choices do not alter Layout revision");

    const auto restored = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::SetBoardShell{"motherboard", board->shellAsset});
    require(restored.applied && restored.layoutChanged &&
                circuit.layout().connections == connections,
            "mounting a compatible shell restores only the visual Board selection");
}

void checkDynamicMcuPackagePlacement() {
    struct Package final {
        std::string kind;
        std::string boardId;
        bitling::Chip chip;
        bitling::sim::Board board;
        std::vector<bitling::sim::PartLeadOffset> leads;
        PlacementAnchor anchor;
        std::string partId;
    };
    std::array<Package, 3> packages{{
        {"BL-M0", "package-m0", bitling::Chip::M0, {}, {}, {}, {}},
        {"BL-DSP1", "package-dsp1", bitling::Chip::DSP1, {}, {}, {}, {}},
        {"BL-SOC1", "package-soc1", bitling::Chip::SOC1, {}, {}, {}, {}},
    }};

    bitling::Desk desk;
    bitling::sim::Circuit circuit(desk);
    for (auto& package : packages) {
        package.board.id = package.boardId;
        package.board.chip = package.chip;
        package.board.substrateAsset = "perfboard_36x24";
        package.board.gridWidth = 36;
        package.board.gridHeight = 24;
        require(bitling::daemon::apply(
                    desk, circuit, bitling::daemon::AddBoard{package.board})
                    .applied,
                "empty custom MCU board installs before its package");
        package.leads = Session::partLeadOffsets(package.kind);
        const auto anchor = fitFootprint(package.board, package.leads);
        require(!package.leads.empty() && anchor.has_value(),
                "MCU package lead footprint fits a real 36x24 grid");
        package.anchor = *anchor;
        const auto placed = bitling::daemon::apply(
            desk, circuit,
            bitling::daemon::PlacePart{package.kind, package.boardId,
                                       package.anchor.transform, {}});
        require(placed.applied && placed.createdId &&
                    circuit.padsForPart(*placed.createdId).size() ==
                        package.leads.size(),
                "typed MCU package placement binds every physical lead");
        package.partId = *placed.createdId;
    }
    require(circuit.boards().size() == 3 && circuit.parts().size() == 3,
            "MCU packages reuse the existing three Board CPUs");

    const auto catalog = Session::supportedPartCatalog();
    for (const auto& package : packages) {
        const auto item = std::find_if(
            catalog.begin(), catalog.end(),
            [&](const auto& value) { return value.kind == package.kind; });
        require(item != catalog.end() && item->groupId == "mcu",
                "MCU package appears in the shared grouped picker catalog");
    }

    const auto duplicate = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::PlacePart{"BL-M0", "package-m0",
                                   packages[0].anchor.transform, {}});
    require(!duplicate.applied && circuit.parts().size() == packages.size(),
            "a Board accepts at most one MCU package");

    bitling::sim::Board mismatchBoard;
    mismatchBoard.id = "package-wrong-chip";
    mismatchBoard.chip = bitling::Chip::M0;
    mismatchBoard.substrateAsset = "perfboard_36x24";
    mismatchBoard.gridWidth = 36;
    mismatchBoard.gridHeight = 24;
    require(circuit.addBoard(mismatchBoard),
            "board for chip mismatch regression is empty");
    const auto dspOffsets = Session::partLeadOffsets("BL-DSP1");
    const auto wrongAnchor = fitFootprint(mismatchBoard, dspOffsets);
    require(wrongAnchor.has_value(), "DSP1 package footprint fits custom board");
    const auto wrongChip = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::PlacePart{"BL-DSP1", mismatchBoard.id,
                                   wrongAnchor->transform, {}});
    require(!wrongChip.applied,
            "MCU package kind must match the existing Board CPU chip");
    bitling::sim::Transform outside;
    outside.positionMeters = {1.0F, 0.0F, 1.0F};
    const auto offBoard = bitling::daemon::apply(
        desk, circuit,
        bitling::daemon::PlacePart{"resistor", mismatchBoard.id, outside, {}});
    require(!offBoard.applied && circuit.parts().size() == packages.size(),
            "physical lead placement outside Board holes is rejected atomically");

    const auto m0Board = packages.front().board;
    const auto resistorLeads = Session::partLeadOffsets("resistor");
    bool testedOccupiedPad = false;
    const auto padFits = [&m0Board](float x, float z) {
        const int ix = static_cast<int>(std::lround(x));
        const int iz = static_cast<int>(std::lround(z));
        return std::abs(x - ix) < 1.0e-4F &&
               std::abs(z - iz) < 1.0e-4F && ix >= 0 &&
               ix < m0Board.gridWidth && iz >= 0 &&
               iz < m0Board.gridHeight;
    };
    for (const auto& packageLead : packages.front().leads) {
        for (const auto& resistorLead : resistorLeads) {
            const float anchorX = packages.front().anchor.x +
                                  packageLead.xHoles - resistorLead.xHoles;
            const float anchorZ = packages.front().anchor.z +
                                  packageLead.zHoles - resistorLead.zHoles;
            const bool allLeadsFit = std::all_of(
                resistorLeads.begin(), resistorLeads.end(),
                [&](const auto& lead) {
                    return padFits(anchorX + lead.xHoles,
                                   anchorZ + lead.zHoles);
                });
            if (!allLeadsFit) continue;
            bitling::sim::Transform transform;
            transform.positionMeters =
                bitling::sim::gridToBoardMeters(m0Board, anchorX, anchorZ);
            const auto overlap = bitling::daemon::apply(
                desk, circuit,
                bitling::daemon::PlacePart{"resistor", m0Board.id, transform, {}});
            require(!overlap.applied && circuit.parts().size() == packages.size(),
                    "an occupied MCU package pad rejects a second physical lead");
            testedOccupiedPad = true;
            break;
        }
        if (testedOccupiedPad) break;
    }
    require(testedOccupiedPad,
            "test finds a valid on-board resistor footprint overlapping an MCU pad");

    bitling::daemon::CaptureRequest request;
    request.layoutRevision = 1;
    const Frame frame = bitling::daemon::capture(desk, circuit, request);
    require(frame.boards.size() == 4 &&
                std::all_of(packages.begin(), packages.end(),
                            [&](const Package& package) {
                                const auto board = std::find_if(
                                    frame.boards.begin(), frame.boards.end(),
                                    [&](const auto& state) {
                                        return state.id == package.boardId;
                                    });
                                const auto part = findPart(
                                    frame, [&](const auto& value) {
                                        return value.id == package.partId;
                                    });
                                return board != frame.boards.end() &&
                                       board->chip == package.chip && part &&
                                       part->kind == package.kind;
                            }),
            "Frame reflects each dynamic package while Board snapshots retain one CPU");
}

void checkPanelCaptureDelta() {
    bitling::Desk desk;
    bitling::sim::Circuit circuit(desk);
    bitling::sim::Board board;
    board.id = "terminal";
    board.chip = bitling::Chip::DSP1;
    require(circuit.addBoard(board), "panel test board is added to the Circuit");
    bitling::sim::Part display;
    display.id = "terminal-display";
    display.kind = "terminal_display";
    display.board = board.id;
    require(circuit.addPart(display), "Circuit maps the display Part to Desk panel");

    bitling::daemon::CaptureRequest request;
    request.layoutRevision = 1;
    request.knownLayoutRevision = 1;
    Frame first = bitling::daemon::capture(desk, circuit, request);
    const auto displayFrame = std::find_if(first.parts.begin(), first.parts.end(),
                                           [](const auto& part) {
                                               return part.kind == "terminal_display";
                                           });
    require(displayFrame != first.parts.end() && displayFrame->panel &&
                displayFrame->panelPixelsChanged &&
                displayFrame->panel->framebuffer.size() == 320U * 240U * 2U,
            "first socket capture includes full RGB565 panel pixels");

    request.knownPanelFrames[display.id] = displayFrame->panel->frame_count;
    Frame unchanged = bitling::daemon::capture(desk, circuit, request);
    const auto unchangedFrame = std::find_if(
        unchanged.parts.begin(), unchanged.parts.end(), [](const auto& part) {
            return part.kind == "terminal_display";
        });
    require(unchangedFrame != unchanged.parts.end() && unchangedFrame->panel &&
                !unchangedFrame->panelPixelsChanged &&
                unchangedFrame->panel->framebuffer.empty(),
            "unchanged socket capture omits repeated panel pixels");

    request.knownLayoutRevision.reset();
    Frame replaced = bitling::daemon::capture(desk, circuit, request);
    const auto replacedFrame = std::find_if(
        replaced.parts.begin(), replaced.parts.end(), [](const auto& part) {
            return part.kind == "terminal_display";
        });
    require(replaced.layout && replacedFrame != replaced.parts.end() &&
                replacedFrame->panelPixelsChanged &&
                replacedFrame->panel->framebuffer.size() == 320U * 240U * 2U,
            "layout replacement invalidates panel frame-count cursors");
}

void checkLivingDeskRestoreEdit() {
    bitling::Desk originalDesk;
    bitling::sim::Circuit original(originalDesk);
    original.installPreset(bitling::sim::Preset::LivingDesk);
    const auto savedJson = bitling::daemon::layoutToJson(original.layout());

    bitling::Desk restoredDesk;
    bitling::sim::Circuit restored(restoredDesk);
    restored.restore(bitling::daemon::layoutFromJson(savedJson));
    const auto canonicalLayoutJson = [](nlohmann::json value) {
        auto& bindings = value.at("pad_bindings");
        std::sort(bindings.begin(), bindings.end(),
                  [](const nlohmann::json& a, const nlohmann::json& b) {
                      return a.dump() < b.dump();
                  });
        return value;
    };
    require(canonicalLayoutJson(bitling::daemon::layoutToJson(restored.layout())) ==
                canonicalLayoutJson(savedJson),
            "full LivingDesk layout restores without view state");

    const auto edited = bitling::daemon::apply(
        restoredDesk, restored,
        bitling::daemon::SetKnob{"pot-radio-tune", 0.8F});
    require(edited.applied && edited.layoutChanged,
            "restored LivingDesk accepts a shared typed knob edit");
    const auto radioTune = std::find_if(
        restored.parts().begin(), restored.parts().end(),
        [](const auto& part) { return part.id == "pot-radio-tune"; });
    require(radioTune != restored.parts().end() &&
                std::abs(radioTune->normalizedValue - 0.8F) < 0.001F,
            "restored radio tuning persists through Circuit value state");

    bitling::daemon::CaptureRequest request;
    request.quanta = 0;
    request.layoutRevision = 2;
    request.knownLayoutRevision = 1;
    const Frame frame = bitling::daemon::capture(restoredDesk, restored, request);
    require(frame.layout.has_value() &&
                std::any_of(frame.parts.begin(), frame.parts.end(),
                            [](const auto& part) {
                                return part.kind == "terminal_display" && part.panel;
                            }) &&
                std::any_of(frame.parts.begin(), frame.parts.end(),
                            [](const auto& part) {
                                return part.kind == "keyboard" && part.keyboard;
                            }),
            "restored layout feeds the same panel and keyboard frame snapshots");
}

void checkSocketSessionParity(const std::filesystem::path& scopeFirmware,
                              const std::filesystem::path& synthFirmware,
                              const std::filesystem::path& petFirmware) {
    ScopedTemporaryDirectory temporary;
    const auto workspaceDirectory = temporary.path() / "workspace";
    std::filesystem::create_directories(workspaceDirectory);

    bitling::Desk seedDesk;
    bitling::sim::Circuit seedCircuit(seedDesk);
    seedCircuit.installPreset(bitling::sim::Preset::LivingDesk);
    const auto layout = seedCircuit.layout();
    const auto epoch = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const nlohmann::json savedWorkspace{
        {"version", 2},
        {"quanta", 0},
        {"layout_revision", 1},
        {"last_checkpoint_epoch_seconds", epoch},
        {"layout", bitling::daemon::layoutToJson(layout)},
        {"host_sockets", nlohmann::json::object()},
    };
    {
        std::ofstream output(workspaceDirectory / "desk.json");
        output << savedWorkspace.dump(2);
        require(static_cast<bool>(output), "write remote parity workspace");
    }

    const std::map<std::string, std::filesystem::path, std::less<>> firmwareByBoard{
        {"dsp1", scopeFirmware}, {"synth", synthFirmware}, {"pet", petFirmware}};
    for (const auto& board : layout.boards) {
        const auto image = firmwareByBoard.find(board.id);
        if (image == firmwareByBoard.end()) continue;
        const std::string flashName =
            board.chip == bitling::Chip::M0
                ? "bl-m0.flash.bin"
                : (board.chip == bitling::Chip::DSP1 ? "bl-dsp1.flash.bin"
                                                     : "bl-soc1.flash.bin");
        const auto boardDirectory = workspaceDirectory / "boards" / board.id;
        std::filesystem::create_directories(boardDirectory);
        std::filesystem::copy_file(
            image->second, boardDirectory / flashName,
            std::filesystem::copy_options::overwrite_existing);
    }

    bitling::daemon::Workspace workspace(workspaceDirectory);
    workspace.load({});
    bitling::daemon::IpcServer server(workspace,
                                       temporary.path() / "bitling.sock");
    server.start();
    EmbeddedConfig config;
    config.presets = {bitling::sim::Preset::LivingDesk};
    config.firmwareByBoard = firmwareByBoard;
    Session local = Session::embedded(config);
    Session remote = Session::socket(server.socketPath());

    const auto sameFrame = [](const Frame& a, const Frame& b,
                              const std::string& context) {
        const auto left =
            bitling::daemon::frameToJson(normalizeFrameForParity(a));
        const auto right =
            bitling::daemon::frameToJson(normalizeFrameForParity(b));
        if (left != right) {
            throw std::runtime_error(
                context + " (first JSON difference: " +
                firstJsonDifference(left, right) + ")");
        }
    };
    const Frame localInitial = local.poll();
    const Frame remoteInitial = remote.poll();
    require(remote.connected() && localInitial.layout && remoteInitial.layout,
            "socket Session connects and captures the restored Layout");
    sameFrame(localInitial, remoteInitial,
              "embedded and socket initial LivingDesk frames match");

    const Frame localUnchanged = local.poll();
    const Frame remoteUnchanged = remote.poll();
    sameFrame(localUnchanged, remoteUnchanged,
              "socket framebuffer deltas rehydrate to embedded bytes");
    const auto* remotePanel = findPart(
        remoteUnchanged, [](const auto& part) { return part.id == "terminal-display"; });
    require(remotePanel && remotePanel->panel &&
                !remotePanel->panelPixelsChanged,
            "unchanged remote panel pixels use a metadata-only delta");

    const bitling::daemon::SetKey key{"keyboard-terminal", 1, 2, true};
    const auto localKey = local.apply(key);
    const auto remoteKey = remote.apply(key);
    require(localKey.applied && remoteKey.applied &&
                !localKey.layoutChanged && !remoteKey.layoutChanged,
            "embedded and socket paths apply the same live keyboard command");
    const Frame localKeyFrame = local.poll();
    const Frame remoteKeyFrame = remote.poll();
    sameFrame(localKeyFrame, remoteKeyFrame,
              "embedded and socket keyboard snapshots match");
    const auto* keyboard = findPart(
        remoteKeyFrame, [](const auto& part) { return part.id == "keyboard-terminal"; });
    require(keyboard && keyboard->keyboard && keyboard->keyboard->keys[12],
            "socket keyboard frame reports the pressed matrix cell");

    const auto localKnob = local.apply(SetKnob{"pot-radio-tune", 0.8F});
    const auto remoteKnob = remote.apply(SetKnob{"pot-radio-tune", 0.8F});
    require(localKnob.applied && remoteKnob.applied &&
                localKnob.layoutChanged && remoteKnob.layoutChanged,
            "embedded and socket paths apply the same persistent knob edit");

    bitling::sim::Board packageBoard;
    packageBoard.id = "mcu-empty";
    packageBoard.chip = bitling::Chip::M0;
    packageBoard.substrateAsset = "perfboard_36x24";
    packageBoard.gridWidth = 36;
    packageBoard.gridHeight = 24;
    const bitling::daemon::AddBoard addPackageBoard{packageBoard};
    const auto localBoard = local.apply(addPackageBoard);
    const auto remoteBoard = remote.apply(addPackageBoard);
    require(localBoard.applied && remoteBoard.applied &&
                localBoard.createdId == remoteBoard.createdId,
            "embedded and socket Sessions add the same empty MCU Board");
    const auto packageLeadOffsets = Session::partLeadOffsets("BL-M0");
    const auto packageAnchor = fitFootprint(packageBoard, packageLeadOffsets);
    require(packageAnchor.has_value(), "M0 footprint fits the empty custom board");
    const bitling::daemon::PlacePart package{"BL-M0", packageBoard.id,
                                              packageAnchor->transform, {}};
    const auto localPackage = local.apply(package);
    const auto remotePackage = remote.apply(package);
    require(localPackage.applied && remotePackage.applied &&
                localPackage.createdId == remotePackage.createdId,
            "embedded and socket Sessions place the same chip-matched MCU package");
    const Frame localPackageFrame = local.poll();
    const Frame remotePackageFrame = remote.poll();
    sameFrame(localPackageFrame, remotePackageFrame,
              "dynamic MCU package and one-CPU Board Frames match across transports");

    const auto boardOrigin = [&](float x, float z) {
        return bitling::sim::gridToBoardMeters(packageBoard, x, z);
    };
    const auto placeControl = [&](std::string kind, float x, float z,
                                  std::string channel = {}) {
        bitling::sim::Transform transform;
        transform.positionMeters = boardOrigin(x, z);
        const bitling::daemon::PlacePart command{
            std::move(kind), packageBoard.id, transform, std::move(channel)};
        const auto localResult = local.apply(command);
        const auto remoteResult = remote.apply(command);
        require(localResult.applied && remoteResult.applied &&
                    localResult.createdId == remoteResult.createdId,
                "embedded and socket sessions place matching physical controls");
        return *localResult.createdId;
    };
    const std::string toggleId = placeControl("toggle", 12, 8);
    const std::string regulatorId = placeControl("regulator", 18, 8);
    const std::string encoderId = placeControl("encoder", 24, 8);
    const std::string channelId =
        placeControl("entangled_pin", 30, 8, "音频 左");
    const auto localSwitch = local.apply(
        bitling::daemon::SetSwitch{toggleId, true});
    const auto remoteSwitch = remote.apply(
        bitling::daemon::SetSwitch{toggleId, true});
    const auto localRegulator = local.apply(
        bitling::daemon::SetSwitch{regulatorId, true});
    const auto remoteRegulator = remote.apply(
        bitling::daemon::SetSwitch{regulatorId, true});
    const auto localEncoder = local.apply(
        bitling::daemon::RotateEncoder{encoderId, 1});
    const auto remoteEncoder = remote.apply(
        bitling::daemon::RotateEncoder{encoderId, 1});
    const auto localChannel = local.apply(
        bitling::daemon::SetChannel{channelId, "采样 总线"});
    const auto remoteChannel = remote.apply(
        bitling::daemon::SetChannel{channelId, "采样 总线"});
    require(localSwitch.layoutChanged && remoteSwitch.layoutChanged &&
                localRegulator.layoutChanged && remoteRegulator.layoutChanged &&
                localEncoder.layoutChanged && remoteEncoder.layoutChanged &&
                localChannel.layoutChanged && remoteChannel.layoutChanged,
            "socket and embedded toggle/regulator/encoder/channel edits are persistent");
    const Frame localControls = local.poll();
    const Frame remoteControls = remote.poll();
    sameFrame(localControls, remoteControls,
              "socket and embedded new physical control snapshots match");
    require(localControls.namedChannels ==
                std::vector<std::string>{"采样 总线"} &&
                findPart(localControls, [&](const auto& part) {
                    return part.id == toggleId && part.normalizedValue == 1.0F;
                }) &&
                findPart(localControls, [&](const auto& part) {
                    return part.id == regulatorId && part.regulator.has_value();
                }),
            "new channel, switch value, and regulator outputs reach Session Frames");

    const Frame localBeforeStep = local.poll();
    const Frame remoteBeforeStep = remote.poll();
    sameFrame(localBeforeStep, remoteBeforeStep,
              "embedded and socket guest inputs agree before the next step");
    const auto remoteClock = findPart(
        remoteBeforeStep, [](const auto& part) {
            return part.id == "chrono-pet" && part.chrono.has_value();
        });
    require(remoteClock && remoteClock->chrono,
            "socket Frame exposes the daemon's actual frozen guest clock");
    const TimeInput time{remoteClock->chrono->elapsed_seconds,
                         remoteClock->chrono->unix_epoch_seconds};
    local.advance(75, time);
    workspace.step(75);
    const Frame localStepped = local.poll();
    const Frame remoteStepped = remote.poll();
    sameFrame(localStepped, remoteStepped,
              "embedded and socket live signals/audio match after simulation");
    const auto* localScope = findPart(
        localStepped, [](const auto& part) { return part.id == "oled-dsp1"; });
    const auto* remoteScope = findPart(
        remoteStepped, [](const auto& part) { return part.id == "oled-dsp1"; });
    require(localScope && localScope->display && remoteScope &&
                remoteScope->display &&
                localScope->display->framebuffer ==
                    remoteScope->display->framebuffer &&
                !localStepped.audio.empty() &&
                localStepped.audio.size() == remoteStepped.audio.size(),
            "restored M3 firmware produces matching display and sample-indexed audio");

    server.stop();
    bool disconnected = false;
    try {
        (void)remote.poll();
    } catch (const std::exception&) {
        disconnected = true;
    }
    require(disconnected && !remote.connected(),
            "socket failure is visible without falling back to local simulation");
    server.start();
    const Frame recovered = remote.poll();
    require(remote.connected() && recovered.layout &&
                !recovered.audio.empty() &&
                recovered.audio.front().firstSample == 0,
            "restarted daemon refreshes layout and audio cursors at the same revision");
    const auto* recoveredPanel = findPart(
        recovered, [](const auto& part) { return part.id == "terminal-display"; });
    require(recoveredPanel && recoveredPanel->panel &&
                recoveredPanel->panelPixelsChanged,
            "restarted daemon sends fresh panel pixels after transport reset");
    server.stop();
}

void checkFullEmbeddedDesk(const std::filesystem::path& uart,
                           const std::filesystem::path& scope,
                           const std::filesystem::path& synth,
                           const std::filesystem::path& pet) {
    EmbeddedConfig config;
    config.firmwareByBoard = {{"m0", uart}, {"dsp1", scope},
                              {"synth", synth}, {"pet", pet}};
    Session session = Session::embedded(std::move(config));
    require(session.isEmbedded() && session.connected(), "embedded session mode");

    session.advance(450, {.elapsedSeconds = 3, .unixEpochSeconds = 1'700'000'000});
    Frame frame = session.poll();
    require(frame.quanta == 450 && frame.sampleIndex == 450U * 64U,
            "explicit embedded time advances sample cursor");
    require(frame.layout && frame.layout->boards.size() == 4,
            "default embedded desk installs starter, synth, and pet together");
    require(findPart(frame, [](const auto& part) { return part.button.has_value(); }),
            "starter includes a physical button");
    const auto* led = findPart(frame, [](const auto& part) { return part.led.has_value(); });
    const auto* display = findPart(frame, [](const auto& part) {
        return part.display.has_value();
    });
    require(led && led->led && led->led->lit_samples > 0,
            "starter firmware drives its physical LED");
    require(display && display->display && display->display->frame_count > 0,
            "starter firmware updates its OLED framebuffer");

    const auto encodedLayout = bitling::daemon::layoutToJson(*frame.layout);
    const auto restoredLayout = bitling::daemon::layoutFromJson(encodedLayout);
    require(bitling::daemon::layoutToJson(restoredLayout) == encodedLayout,
            "all layout value fields round-trip through JSON");
    const auto encodedFrame = bitling::daemon::frameToJson(frame);
    require(bitling::daemon::frameToJson(bitling::daemon::frameFromJson(encodedFrame)) ==
                encodedFrame,
            "live frame, display bytes and markers round-trip through JSON");
    const auto solderCommand = bitling::daemon::commandToJson(
        ConnectPins{{"left", bitling::Pin::A}, {"right", bitling::Pin::B},
                    bitling::ConnectionKind::Solder});
    require(bitling::daemon::commandToJson(
                bitling::daemon::commandFromJson(solderCommand)) == solderCommand,
            "typed socket commands retain electrical-only solder endpoints");
    const Frame unchanged = session.poll();
    require(!unchanged.layout, "unchanged layout is not resent");
    require(unchanged.audio.empty(), "audio cursor does not replay prior voltage blocks");

    const auto button = std::find_if(frame.parts.begin(), frame.parts.end(),
                                     [](const auto& part) {
                                         return part.button.has_value();
                                     });
    require(button != frame.parts.end(), "button state is available");
    const auto pressed = session.apply(SetButton{button->id, true});
    require(pressed.applied && !pressed.layoutChanged,
            "button input is live state, not a layout mutation");
    Frame buttonFrame = session.poll();
    const auto pressedButton = std::find_if(buttonFrame.parts.begin(),
                                            buttonFrame.parts.end(),
                                            [&button](const auto& part) {
                                                return part.id == button->id;
                                            });
    require(pressedButton != buttonFrame.parts.end() && pressedButton->button &&
                pressedButton->button->pressed,
            "typed button edit is reflected in the next frame");

    require(session.apply(ConnectPads{{"m0", 0, 0}, {"dsp1", 19, 13}}).layoutChanged,
            "wire edit changes layout revision");
    Frame wired = session.poll();
    require(wired.layout && std::any_of(wired.layout->connections.begin(),
                                       wired.layout->connections.end(),
                                       [](const auto& connection) {
                                           return (connection.a.pad == Pad{"m0", 0, 0} &&
                                                   connection.b.pad == Pad{"dsp1", 19, 13}) ||
                                                  (connection.a.pad == Pad{"dsp1", 19, 13} &&
                                                   connection.b.pad == Pad{"m0", 0, 0});
                                       }),
            "wire edit is represented in the next layout delta");
    require(session.apply(DisconnectPads{{"m0", 0, 0}, {"dsp1", 19, 13}}).layoutChanged,
            "wire removal changes layout revision");
    require(session.apply(SetPower{"m0", false}).layoutChanged,
            "power command updates saved board layout");
    Frame unpowered = session.poll();
    const auto m0 = std::find_if(unpowered.boards.begin(), unpowered.boards.end(),
                                 [](const auto& board) { return board.id == "m0"; });
    require(m0 != unpowered.boards.end() && !m0->powered,
            "board power state is visible in frame");
    const auto samePower = session.apply(SetPower{"m0", false});
    require(samePower.applied && !samePower.layoutChanged,
            "idempotent board power command does not bump layout revision");
    const auto samePull = session.apply(
        bitling::daemon::SetPull{{"m0", bitling::Pin::Gpio1}, bitling::Pull::Up});
    require(samePull.applied && !samePull.layoutChanged,
            "idempotent pull command does not bump layout revision");
}

void checkSynth(const std::filesystem::path& firmware) {
    EmbeddedConfig config;
    config.presets = {bitling::sim::Preset::GuestSynth};
    config.firmwareByBoard = {{"synth", firmware}};
    Session session = Session::embedded(std::move(config));
    session.advance(1600, {.elapsedSeconds = 0, .unixEpochSeconds = 1'700'000'000});
    Frame frame = session.poll();
    require(frame.layout && !frame.audioSources.empty(),
            "synth preset exposes its physical audio source");
    require(hasSignal(frame.audio), "synth firmware produces sampled speaker voltage");
    const auto signal = std::find_if(frame.audio.begin(), frame.audio.end(),
                                     [](const auto& block) {
                                         if (block.voltages.empty()) return false;
                                         const auto [low, high] = std::minmax_element(
                                             block.voltages.begin(), block.voltages.end());
                                         return *high - *low > 0.1F;
                                     });
    require(signal != frame.audio.end() &&
                std::any_of(frame.audioSources.begin(), frame.audioSources.end(),
                            [&signal](const auto& source) {
                                return source.id == signal->source;
                            }),
            "sampled voltage source has a matching per-frame world anchor");
    require(signal->sampleRateHz == bitling::kSampleRateHz &&
                signal->firstSample + signal->voltages.size() == frame.sampleIndex &&
                signal->droppedSamples == signal->firstSample,
            "audio block carries an absolute sample range and reports truncated history");
    const auto pot = std::find_if(frame.layout->parts.begin(), frame.layout->parts.end(),
                                  [](const auto& part) {
                                      return part.kind == "pot" ||
                                             part.kind == "potentiometer";
                                  });
    require(pot != frame.layout->parts.end(), "synth preset has physical knobs");
    const auto changed = session.apply(SetKnob{pot->id, 0.75F});
    require(changed.applied && changed.layoutChanged,
            "typed knob edit updates persisted layout");
    Frame knobFrame = session.poll();
    require(knobFrame.layout.has_value(), "changed knob layout is sent once");
    const auto updatedPot = std::find_if(knobFrame.layout->parts.begin(),
                                         knobFrame.layout->parts.end(),
                                         [&pot](const auto& part) {
                                             return part.id == pot->id;
                                         });
    require(updatedPot != knobFrame.layout->parts.end() &&
                std::abs(updatedPot->normalizedValue - 0.75F) < 0.001F,
            "knob position is retained in layout");
    const auto sameKnob = session.apply(SetKnob{pot->id, 0.75F});
    require(sameKnob.applied && !sameKnob.layoutChanged,
            "idempotent knob command does not serialize the whole layout");
}

void checkPet(const std::filesystem::path& firmware) {
    EmbeddedConfig config;
    config.presets = {bitling::sim::Preset::Pet};
    config.firmwareByBoard = {{"pet", firmware}};
    Session session = Session::embedded(std::move(config));
    session.advance(120, {.elapsedSeconds = 12, .unixEpochSeconds = 1'700'000'000});
    Frame initial = session.poll();
    const auto* display = findPart(initial, [](const auto& part) {
        return part.display.has_value();
    });
    require(display && display->display && display->display->frame_count > 0,
            "pet guest updates its real OLED");
    require(std::any_of(initial.parts.begin(), initial.parts.end(),
                        [](const auto& part) { return part.chrono.has_value(); }),
            "pet chrono state is sampled into frame");
    const auto chrono = std::find_if(initial.parts.begin(), initial.parts.end(),
                                     [](const auto& part) {
                                         return part.chrono.has_value();
                                     });
    require(chrono->chrono->elapsed_seconds == 12 &&
                chrono->chrono->unix_epoch_seconds == 1'700'000'000,
            "explicit time input is reflected by the live chrono snapshot");

    const auto button = std::find_if(initial.parts.begin(), initial.parts.end(),
                                     [](const auto& part) {
                                         return part.button.has_value();
                                     });
    require(button != initial.parts.end(), "pet has physical controls");
    (void)session.apply(SetButton{button->id, true});
    session.advance(900, {.elapsedSeconds = 13, .unixEpochSeconds = 1'700'000'001});
    Frame chirp = session.poll();
    require(!chirp.layout, "live chrono progression does not resend persistent layout");
    const auto updatedChrono = std::find_if(chirp.parts.begin(), chirp.parts.end(),
                                            [](const auto& part) {
                                                return part.chrono.has_value();
                                            });
    require(updatedChrono != chirp.parts.end() &&
                updatedChrono->chrono->elapsed_seconds == 13,
            "chrono update remains visible without a layout delta");
    require(hasSignal(chirp.audio), "button interaction produces sampled piezo voltage");
}

void checkLivingDeskPanelsAndKeyboard() {
    EmbeddedConfig config;
    config.presets = {bitling::sim::Preset::LivingDesk};
    Session session = Session::embedded(std::move(config));
    Frame frame = session.poll();
    require(frame.layout && frame.layout->boards.size() == 6,
            "LivingDesk preset builds the six-board M3 layout");

    const auto terminal = std::find_if(frame.parts.begin(), frame.parts.end(),
                                       [](const auto& part) {
                                           return part.kind == "terminal_display";
                                       });
    const auto tft = std::find_if(frame.parts.begin(), frame.parts.end(),
                                  [](const auto& part) {
                                      return part.kind == "tft";
                                  });
    const auto keyboard = std::find_if(frame.parts.begin(), frame.parts.end(),
                                       [](const auto& part) {
                                           return part.kind == "keyboard";
                                       });
    require(terminal != frame.parts.end() && terminal->panel &&
                terminal->panel->width == 320 && terminal->panel->height == 240 &&
                terminal->panel->framebuffer.size() == 320U * 240U * 2U &&
                terminal->panelPixelsChanged,
            "terminal panel is captured as its raw RGB565 Desk frame");
    require(tft != frame.parts.end() && tft->panel &&
                tft->panel->width == 160 && tft->panel->height == 128 &&
                tft->panel->framebuffer.size() == 160U * 128U * 2U &&
                tft->panelPixelsChanged,
            "radio TFT is captured as its raw RGB565 Desk frame");
    require(keyboard != frame.parts.end() && keyboard->keyboard,
            "keyboard matrix snapshot is keyed by its Part ID");

    const auto pressed = session.apply(
        bitling::daemon::SetKey{keyboard->id, 2, 7, true});
    require(pressed.applied && !pressed.layoutChanged,
            "key press is a live Desk input, not a persistent layout edit");
    const Frame updated = session.poll();
    const auto updatedKeyboard = std::find_if(
        updated.parts.begin(), updated.parts.end(),
        [&keyboard](const auto& part) { return part.id == keyboard->id; });
    require(updatedKeyboard != updated.parts.end() && updatedKeyboard->keyboard &&
                updatedKeyboard->keyboard->keys[27],
            "typed key command updates the row-major keyboard matrix snapshot");
    require(!updated.layout,
            "keyboard input does not trigger a redundant layout delta");
    const auto updatedTerminal = std::find_if(
        updated.parts.begin(), updated.parts.end(),
        [](const auto& part) { return part.kind == "terminal_display"; });
    require(updatedTerminal != updated.parts.end() && updatedTerminal->panel &&
                updatedTerminal->panelPixelsChanged &&
                updatedTerminal->panel->framebuffer.size() == 320U * 240U * 2U,
            "embedded frames always expose full panel pixels independent of socket deltas");
}

} // namespace

int main(int argc, char** argv) try {
    require(argc == 5, "expected uart.elf scope.elf synth.elf pet.elf");
    checkHostUartLayoutRoundTrip();
    checkM3PinAndChipSerialization();
    checkEmptyBoardAndPhysicalSizeRoundTrip();
    checkControlFrameAndTypedCommandRoundTrips();
    checkPhysicalControlCommandsAndFrames();
    checkShellSelectionPreservesWiring();
    checkDynamicMcuPackagePlacement();
    checkPanelCaptureDelta();
    checkLivingDeskRestoreEdit();
    checkSocketSessionParity(argv[2], argv[3], argv[4]);
    checkFullEmbeddedDesk(argv[1], argv[2], argv[3], argv[4]);
    checkSynth(argv[3]);
    checkPet(argv[4]);
    checkLivingDeskPanelsAndKeyboard();
    std::cout << "embedded presets, live signals, edits and JSON frames passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "session test failed: " << error.what() << '\n';
    return 1;
}
