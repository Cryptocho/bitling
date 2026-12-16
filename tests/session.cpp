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
#include <stdexcept>
#include <string>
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
    layout.boards.push_back(soc);

    const auto addPin = [&layout](bitling::Pin pin) {
        layout.pulls.push_back({{"motherboard", pin}, bitling::Pull::Up});
    };
    for (unsigned value = static_cast<unsigned>(bitling::Pin::Gpio32);
         value <= static_cast<unsigned>(bitling::Pin::Gpio47); ++value) {
        addPin(static_cast<bitling::Pin>(value));
    }
    constexpr std::array<bitling::Pin, 26> m3Pins{
        bitling::Pin::Uart1Tx, bitling::Pin::Uart1Rx,
        bitling::Pin::Column0, bitling::Pin::Column1, bitling::Pin::Column2,
        bitling::Pin::Column3, bitling::Pin::Column4, bitling::Pin::Column5,
        bitling::Pin::Column6, bitling::Pin::Column7, bitling::Pin::Column8,
        bitling::Pin::Column9, bitling::Pin::Row0, bitling::Pin::Row1,
        bitling::Pin::Row2, bitling::Pin::Row3, bitling::Pin::BlockPresent,
        bitling::Pin::Present, bitling::Pin::Contact2, bitling::Pin::Contact3,
        bitling::Pin::Contact4, bitling::Pin::Contact5, bitling::Pin::I2c0Scl,
        bitling::Pin::I2c0Sda, bitling::Pin::Scl, bitling::Pin::Sda,
    };
    for (const auto pin : m3Pins) addPin(pin);

    const auto encoded = bitling::daemon::layoutToJson(layout);
    require(bitling::daemon::layoutToJson(
                bitling::daemon::layoutFromJson(encoded)) == encoded,
            "all M3 GPIO/UART/keypad/SOC pins round-trip through Layout JSON");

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
        require(bitling::daemon::frameToJson(normalizeFrameForParity(a)) ==
                    bitling::daemon::frameToJson(normalizeFrameForParity(b)),
                context);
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

    const TimeInput time{0, epoch};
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
