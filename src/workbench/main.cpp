#include "interaction.hpp"
#include "scene.hpp"
#include "session.hpp"
#include "soundscape.hpp"
#include "toolbar.hpp"
#include "workbench.hpp"

#include <wyrm/imgui.hpp>
#include <wyrm/platform/desktop.hpp>
#include <wyrm/render2d.hpp>
#include <wyrm/render3d.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef BITLING_COMPONENT_DIR
#define BITLING_COMPONENT_DIR "assets/components"
#endif
#ifndef BITLING_UART_FIRMWARE
#define BITLING_UART_FIRMWARE "firmware/uart.elf"
#endif
#ifndef BITLING_SCOPE_FIRMWARE
#define BITLING_SCOPE_FIRMWARE "firmware/scope.elf"
#endif
#ifndef BITLING_SYNTH_FIRMWARE
#define BITLING_SYNTH_FIRMWARE "firmware/synth.elf"
#endif
#ifndef BITLING_PET_FIRMWARE
#define BITLING_PET_FIRMWARE "firmware/pet.elf"
#endif
#ifndef BITLING_TERMINAL_FIRMWARE
#define BITLING_TERMINAL_FIRMWARE "firmware/terminal.elf"
#endif
#ifndef BITLING_RADIO_FIRMWARE
#define BITLING_RADIO_FIRMWARE "firmware/radio.elf"
#endif
#ifndef BITLING_MOTHERBOARD_FIRMWARE
#define BITLING_MOTHERBOARD_FIRMWARE "firmware/motherboard.elf"
#endif

namespace {

namespace daemon = bitling::daemon;
namespace sim = bitling::sim;

using namespace bitling::workbench;

struct Options final {
    std::filesystem::path componentDir = BITLING_COMPONENT_DIR;
    std::filesystem::path uartFirmware = BITLING_UART_FIRMWARE;
    std::filesystem::path scopeFirmware = BITLING_SCOPE_FIRMWARE;
    std::filesystem::path synthFirmware = BITLING_SYNTH_FIRMWARE;
    std::filesystem::path petFirmware = BITLING_PET_FIRMWARE;
    std::filesystem::path terminalFirmware = BITLING_TERMINAL_FIRMWARE;
    std::filesystem::path radioFirmware = BITLING_RADIO_FIRMWARE;
    std::filesystem::path motherboardFirmware = BITLING_MOTHERBOARD_FIRMWARE;
    std::optional<std::filesystem::path> socketPath;
    std::optional<std::filesystem::path> font;
    bool starter = false;
    bool living = false;
    bool audio = false;
};

void printUsage() {
    std::cout << "Bitling repair bench\n"
                 "Usage: bitling_workbench [--starter | --living] [--socket PATH] [--audio] [--assets DIR] "
                 "[--uart ELF] [--scope ELF] [--synth ELF] [--pet ELF] [--terminal ELF] "
                 "[--radio ELF] [--motherboard ELF] [--font TTF]\n"
                 "默认运行 M0、DSP1、合成器与电子宠物；--starter 仅运行 M0/DSP1，--living 运行六板桌面。\n"
                 "Default runs M0, DSP1, Synth and Pet; --starter selects M0/DSP1; --living runs the six-board desk.\n"
                 "中键旋转，右键平移，滚轮缩放；双击聚焦并开壳，F 翻板，Tab 切板，C 切壳。\n"
                 "Middle-drag orbits, right-drag pans, wheel zooms; double-click focuses/opens, F flips, Tab changes boards, C cycles shells.\n"
                 "--socket uses only the daemon; --audio explicitly opens host audio output.\n";
}

Options parseOptions(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage();
            std::exit(0);
        }
        if (arg == "--starter") {
            options.starter = true;
            continue;
        }
        if (arg == "--living") {
            options.living = true;
            continue;
        }
        if (arg == "--audio") {
            options.audio = true;
            continue;
        }
        if (i + 1 >= argc) throw std::invalid_argument("missing value after " + std::string(arg));
        const std::filesystem::path value(argv[++i]);
        if (arg == "--assets") options.componentDir = value;
        else if (arg == "--uart") options.uartFirmware = value;
        else if (arg == "--scope") options.scopeFirmware = value;
        else if (arg == "--synth") options.synthFirmware = value;
        else if (arg == "--pet") options.petFirmware = value;
        else if (arg == "--terminal") options.terminalFirmware = value;
        else if (arg == "--radio") options.radioFirmware = value;
        else if (arg == "--motherboard") options.motherboardFirmware = value;
        else if (arg == "--font") options.font = value;
        else if (arg == "--socket") options.socketPath = value;
        else throw std::invalid_argument("unknown option: " + std::string(arg));
    }
    if (options.starter && options.living) {
        throw std::invalid_argument("--starter and --living are mutually exclusive");
    }
    if (options.socketPath && options.starter) {
        throw std::invalid_argument("--starter cannot be combined with --socket");
    }
    return options;
}

const char* toolName(Tool tool) {
    switch (tool) {
    case Tool::Hand: return "Hand";
    case Tool::Place: return "Place";
    case Tool::Iron: return "Iron";
    case Tool::Wick: return "Wick";
    case Tool::Wire: return "Wire";
    case Tool::Probe: return "Probe";
    }
    return "Hand";
}

const sim::Board* findBoard(const sim::Layout& layout, std::string_view id) {
    const auto found = std::ranges::find(layout.boards, id, &sim::Board::id);
    return found == layout.boards.end() ? nullptr : &*found;
}

const sim::Part* findPart(const sim::Layout& layout, std::string_view id) {
    const auto found = std::ranges::find(layout.parts, id, &sim::Part::id);
    return found == layout.parts.end() ? nullptr : &*found;
}

std::string boardDisplayName(const sim::Layout& layout, std::string_view id) {
    if (const sim::Board* board = findBoard(layout, id)) {
        if (board->id == "m0") return "M0";
        if (board->id == "dsp1") return "Portable scope";
        if (board->id == "synth") return "Synth";
        if (board->id == "pet") return "Pet";
        if (board->id == "radio") return "Radio";
        if (board->id == "terminal") return "Terminal";
        if (board->id == "motherboard") return "Motherboard";
        return board->id;
    }
    return std::string(id);
}

std::string audioDisplayName(const sim::Layout& layout, std::string_view sourceId) {
    const sim::Part* part = findPart(layout, sourceId);
    if (!part) return {};
    // Audio IDs remain private to routing; the toolbar shows the owning instrument.
    const std::string board = boardDisplayName(layout, part->board);
    if (!board.empty()) return board;
    if (part->kind == "speaker") return "Speaker";
    if (part->kind == "piezo") return "Piezo";
    return "Audio";
}

std::string boardSummary(const daemon::Frame& frame, const sim::Layout& layout,
                         std::string_view id) {
    const auto board = std::ranges::find(frame.boards, id, &bitling::BoardSnapshot::id);
    if (board == frame.boards.end()) return boardDisplayName(layout, id) + " — no snapshot";
    std::ostringstream text;
    text << boardDisplayName(layout, id) << (board->powered ? " ON" : " OFF")
         << (board->halted ? " HALTED" : "") << "  cycle " << board->cycles
         << "  PC 0x" << std::hex << board->pc << std::dec;
    if (board->cpu_fault) text << "  trap 0x" << std::hex << *board->cpu_fault << std::dec;
    if (board->electrical_fault) text << "  SHORT";
    return text.str();
}

std::string probeSummary(const daemon::Frame& frame, const ViewState& state) {
    if (!state.probe) return "Probe: click a pad with tool 6; drag from scope ADC0 to clip a lead.";
    if (!frame.probe || frame.probe->pad != *state.probe) {
        return "Probe: " + state.probe->board + " (" + std::to_string(state.probe->x) + "," +
               std::to_string(state.probe->z) + ") — waiting for frame";
    }
    std::ostringstream text;
    text << "Probe " << frame.probe->pad.board << " (" << frame.probe->pad.x << ','
         << frame.probe->pad.z << ')';
    if (frame.probe->pin) {
        text << "  " << frame.probe->pin->voltage << " V";
        if (frame.probe->pin->floating) text << "  floating";
        if (frame.probe->pin->fault) text << "  short";
    } else {
        text << "  no pin binding";
    }
    if (frame.probe->net) text << "  net " << frame.probe->net->pins.size() << " pins";
    return text.str();
}

void drawInspector(wyrm::imgui::Overlay& inspector, const daemon::Frame& frame,
                   const ViewState& state, wyrm::core::Extent2D extent, float dt,
                   bool connected, bool audioEnabled) {
    inspector.beginFrame(extent, std::max(dt, 1.0f / 60.0f));
    if (state.inspectorOpen) {
        (void)inspector.beginWindow("INSPECTOR  [I to hide]");
        inspector.text(connected ? "Session: connected" : "SESSION DISCONNECTED — showing last frame only");
        inspector.text(std::string("Tool ") + toolName(state.tool) + " | Board " +
                       boardDisplayName(state.layout, state.selectedBoard));
        for (const auto& board : frame.boards) {
            inspector.text(boardSummary(frame, state.layout, board.id));
        }
        inspector.text(probeSummary(frame, state));
        for (const auto& part : frame.parts) {
            if (part.led) {
                std::ostringstream row;
                row << part.id << (part.led->lit ? " ON " : " off ")
                    << part.led->current_ma << " mA";
                inspector.text(row.str());
            }
            if (part.display) {
                inspector.text(part.id + " frames " + std::to_string(part.display->frame_count));
            }
            if (part.panel) {
                inspector.text(part.id + " " + std::to_string(part.panel->width) + "x" +
                               std::to_string(part.panel->height) + " frames " +
                               std::to_string(part.panel->frame_count));
            }
            if (part.knob) {
                inspector.text(part.id + " knob " + std::to_string(part.knob->position) +
                               "  " + std::to_string(part.knob->voltage) + " V");
            }
            if (part.button) {
                inspector.text(part.id + (part.button->pressed ? " held" : " released"));
            }
        }
        inspector.text("Layout revision " + std::to_string(frame.layoutRevision) +
                       " | connections " + std::to_string(state.layout.connections.size()));
        inspector.text(audioEnabled ? "Audio output enabled" : "Audio output disabled");
        if (!state.notice.empty()) inspector.text(state.notice);
        inspector.endWindow();
    }
    inspector.render();
}

std::string currentAudioSource(const daemon::Frame& frame,
                               const std::string& previous) {
    if (frame.audioSources.empty()) return {};
    const auto found = std::ranges::find(frame.audioSources, previous,
                                         &daemon::AudioSourceFrame::id);
    return found == frame.audioSources.end() ? frame.audioSources.front().id : found->id;
}

void recreateSoundscape(std::unique_ptr<Soundscape>& soundscape,
                        const std::map<std::string, bool, std::less<>>& directMonitor) {
    if (soundscape) soundscape->stopDevice();
    soundscape = std::make_unique<Soundscape>();
    for (const auto& [id, enabled] : directMonitor) soundscape->setDirectMonitor(id, enabled);
}

void applyToolbarAction(ToolbarAction action, WorkbenchInput& controls,
                        Session& session, bool connected, ViewState& state,
                        bool& audioEnabled, std::unique_ptr<Soundscape>& soundscape,
                        const daemon::Frame& frame,
                        std::map<std::string, bool, std::less<>>& directMonitor,
                        std::string& selectedAudioSource) {
    if (controls.keyboardFocused() && action != ToolbarAction::FocusKeyboard &&
        action != ToolbarAction::Audio && action != ToolbarAction::NextDevice &&
        action != ToolbarAction::DirectMonitor && action != ToolbarAction::Inspector &&
        action != ToolbarAction::None) {
        controls.setKeyboardFocus(false, session, connected, state);
    }
    switch (action) {
    case ToolbarAction::None: break;
    case ToolbarAction::Hand: controls.selectTool(Tool::Hand, state); break;
    case ToolbarAction::Place: controls.selectTool(Tool::Place, state); break;
    case ToolbarAction::Iron: controls.selectTool(Tool::Iron, state); break;
    case ToolbarAction::Wick: controls.selectTool(Tool::Wick, state); break;
    case ToolbarAction::Wire: controls.selectTool(Tool::Wire, state); break;
    case ToolbarAction::Probe: controls.selectTool(Tool::Probe, state); break;
    case ToolbarAction::NextPart: controls.nextPart(state); break;
    case ToolbarAction::NextBoard: controls.nextBoard(state); break;
    case ToolbarAction::Case: controls.toggleCaseMode(state); break;
    case ToolbarAction::Flip: controls.flipSelectedBoard(connected, state); break;
    case ToolbarAction::Power: controls.toggleSelectedPower(session, connected, state); break;
    case ToolbarAction::Inspector: state.inspectorOpen = !state.inspectorOpen; break;
    case ToolbarAction::Reset: controls.resetCamera(state); break;
    case ToolbarAction::FocusKeyboard:
        controls.setKeyboardFocus(!controls.keyboardFocused(), session, connected, state);
        break;
    case ToolbarAction::NextDevice: {
        if (frame.audioSources.empty()) {
            selectedAudioSource.clear();
            break;
        }
        const auto current = std::ranges::find(frame.audioSources, selectedAudioSource,
                                               &daemon::AudioSourceFrame::id);
        selectedAudioSource = current == frame.audioSources.end() ||
                                      std::next(current) == frame.audioSources.end()
                                  ? frame.audioSources.front().id
                                  : std::next(current)->id;
        break;
    }
    case ToolbarAction::DirectMonitor:
        if (!selectedAudioSource.empty()) {
            bool& enabled = directMonitor[selectedAudioSource];
            enabled = !enabled;
            soundscape->setDirectMonitor(selectedAudioSource, enabled);
        }
        break;
    case ToolbarAction::Audio:
        if (audioEnabled) {
            recreateSoundscape(soundscape, directMonitor);
            audioEnabled = false;
            state.notice = "Audio output stopped.";
        } else if (connected) {
            try {
                soundscape->update(frame, state.camera.position,
                                   glm::normalize(state.camera.target - state.camera.position),
                                   state.camera.up);
                soundscape->startDevice();
                audioEnabled = true;
                state.notice = "Audio output enabled.";
            } catch (const std::exception& error) {
                recreateSoundscape(soundscape, directMonitor);
                audioEnabled = false;
                state.notice = std::string("Audio unavailable: ") + error.what();
            }
        } else {
            state.notice = "Disconnected: audio output is unavailable.";
        }
        break;
    }
}

} // namespace

int main(int argc, char** argv) try {
    const Options options = parseOptions(argc, argv);
    Session session = [&]() {
        if (options.socketPath) return Session::socket(*options.socketPath);
        EmbeddedConfig config;
        if (options.living) {
            config.presets = {sim::Preset::LivingDesk};
            config.firmwareByBoard.emplace("dsp1", options.scopeFirmware);
            config.firmwareByBoard.emplace("synth", options.synthFirmware);
            config.firmwareByBoard.emplace("pet", options.petFirmware);
            config.firmwareByBoard.emplace("terminal", options.terminalFirmware);
            config.firmwareByBoard.emplace("radio", options.radioFirmware);
            config.firmwareByBoard.emplace("motherboard", options.motherboardFirmware);
        } else if (options.starter) {
            config.presets = {sim::Preset::Starter};
            config.firmwareByBoard.emplace("m0", options.uartFirmware);
            config.firmwareByBoard.emplace("dsp1", options.scopeFirmware);
        } else {
            config.firmwareByBoard.emplace("m0", options.uartFirmware);
            config.firmwareByBoard.emplace("dsp1", options.scopeFirmware);
            config.firmwareByBoard.emplace("synth", options.synthFirmware);
            config.firmwareByBoard.emplace("pet", options.petFirmware);
        }
        return Session::embedded(std::move(config));
    }();

    wyrm::platform::DesktopConfig desktopConfig;
    desktopConfig.window.extent = {1440, 900};
    desktopConfig.window.title = options.socketPath
        ? "Bitling | Repair Bench — socket"
        : options.living ? "Bitling | Living Desk" : "Bitling | Repair Bench";
    wyrm::platform::Desktop desktop(desktopConfig);
    wyrm::render3d::Renderer renderer(desktop.device());

    wyrm::imgui::Overlay inspector(desktop.device());
    wyrm::render2d::SpriteBatch sprites(desktop.device());
    Toolbar toolbar(desktop.device(), options.font);
    SceneView scene(renderer, options.componentDir);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    auto soundscape = std::make_unique<Soundscape>();
    std::map<std::string, bool, std::less<>> directMonitor;
    std::string selectedAudioSource;
    bool audioEnabled = false;

    const auto initialExtent = desktop.window().framebufferExtent();
    const float aspect = initialExtent.height == 0
                             ? 16.0f / 9.0f
                             : static_cast<float>(initialExtent.width) /
                                   static_cast<float>(initialExtent.height);
    daemon::Frame frame;
    bool connected = false;
    std::string startupNotice;
    try {
        frame = session.poll();
        connected = true;
        selectedAudioSource = currentAudioSource(frame, {});
    } catch (const std::exception& error) {
        startupNotice = std::string("DISCONNECTED: ") + error.what();
        recreateSoundscape(soundscape, directMonitor);
    }
    const bool livingLayout = options.living ||
        (frame.layout && std::ranges::any_of(frame.layout->boards, [](const sim::Board& board) {
            return board.id == "terminal";
        }));
    ViewState state = makeDefaultViewState(aspect, livingLayout);
    if (frame.layout) syncViewState(frame, state);
    bool livingSelectionInitialized = false;
    if (livingLayout && state.boards.contains("terminal")) {
        state.selectedBoard = "terminal";
        livingSelectionInitialized = true;
    }
    state.notice = std::move(startupNotice);
    if (options.audio && connected) {
        try {
            soundscape->update(frame, state.camera.position,
                               glm::normalize(state.camera.target - state.camera.position),
                               state.camera.up);
            soundscape->startDevice();
            audioEnabled = true;
        } catch (const std::exception& error) {
            recreateSoundscape(soundscape, directMonitor);
            state.notice = std::string("Audio unavailable: ") + error.what();
        }
    }

    using Clock = std::chrono::steady_clock;
    auto previousFrameStart = Clock::now();
    auto nextReconnect = previousFrameStart;
    bool renderedFirstFrame = false;
    double quantumRemainder = 0.0;
    constexpr double kQuantaPerSecond = 96'000.0 / 64.0;
    std::string noticeBeingShown = state.notice;
    float noticeRemaining = state.notice.empty() ||
                                    state.notice.starts_with("DISCONNECTED:")
                                ? 0.0f : 3.5f;

    while (desktop.nextFrame(input)) {
        const auto extent = desktop.window().framebufferExtent();
        if (extent.empty()) continue;
        inspector.processInput(input);
        const auto frameStart = Clock::now();
        float dt = std::chrono::duration<float>(frameStart - previousFrameStart).count();
        previousFrameStart = frameStart;
        if (!renderedFirstFrame) dt = 0.0f;
        dt = std::clamp(dt, 0.0f, 0.1f);

        connected = connected || session.connected();
        selectedAudioSource = currentAudioSource(frame, selectedAudioSource);
        const auto selectedBoard = state.boards.find(state.selectedBoard);
        const CaseMode caseMode = selectedBoard == state.boards.end()
                                      ? CaseMode::On : selectedBoard->second.caseMode;
        const bool powered = selectedBoard != state.boards.end() && selectedBoard->second.powered;
        const std::string boardName = boardDisplayName(state.layout, state.selectedBoard);
        const std::string deviceName = audioDisplayName(state.layout, selectedAudioSource);
        const bool monitored = !selectedAudioSource.empty() && directMonitor[selectedAudioSource];
        const bool keyboardAvailable = std::ranges::any_of(
            state.layout.parts, [&state](const sim::Part& part) {
                return part.kind == "keyboard" && part.board == state.selectedBoard;
            });
        const ToolbarState toolbarState{
            .tool = state.tool,
            .caseMode = caseMode,
            .board = boardName,
            .powered = powered,
            .part = state.placeKind,
            .inspectorOpen = state.inspectorOpen,
            .notice = state.notice,
            .audioEnabled = audioEnabled,
            .device = deviceName,
            .directMonitor = monitored,
            .keyboardAvailable = keyboardAvailable,
            .keyboardFocused = controls.keyboardFocused(),
        };
        const ToolbarResult toolbarResult = toolbar.update(
            input, extent, std::max(dt, 1.0f / 60.0f), toolbarState);
        controls.setUiPointerCaptured(toolbarResult.captured);

        try {
            applyToolbarAction(toolbarResult.action, controls, session, connected,
                               state, audioEnabled, soundscape, frame,
                               directMonitor, selectedAudioSource);
            const InteractionFeedback feedback = controls.update(
                input, extent, dt, session, connected, state);
            if (feedback.sizzlePosition && audioEnabled) {
                soundscape->sizzleAtWyrmPosition(*feedback.sizzlePosition);
            }
        } catch (const std::exception& error) {
            connected = false;
            nextReconnect = frameStart + std::chrono::seconds(1);
            state.notice = std::string("DISCONNECTED: ") + error.what();
            audioEnabled = false;
            recreateSoundscape(soundscape, directMonitor);
        }

        if (connected && session.isEmbedded() && renderedFirstFrame) {
            quantumRemainder += static_cast<double>(dt) * kQuantaPerSecond;
            const auto quanta = static_cast<std::uint32_t>(quantumRemainder);
            if (quanta != 0) {
                const auto unixSeconds = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                try {
                    session.advance(quanta, {0,
                                             static_cast<std::uint64_t>(std::max<std::int64_t>(unixSeconds, 0))});
                    quantumRemainder -= quanta;
                } catch (const std::exception& error) {
                    connected = false;
                    state.notice = std::string("SESSION ERROR: ") + error.what();
                    audioEnabled = false;
                    recreateSoundscape(soundscape, directMonitor);
                }
            }
        }

        if (connected || frameStart >= nextReconnect) {
            try {
                frame = session.poll(state.probe);
                syncViewState(frame, state);
                if (!livingSelectionInitialized &&
                    findBoard(state.layout, "terminal") != nullptr) {
                    state.selectedBoard = "terminal";
                    controls.resetCamera(state);
                    livingSelectionInitialized = true;
                }
                connected = true;
                if (state.notice.starts_with("DISCONNECTED:") ||
                    state.notice.starts_with("SESSION ERROR:")) state.notice.clear();
                selectedAudioSource = currentAudioSource(frame, selectedAudioSource);
                if (audioEnabled) {
                    soundscape->update(frame, state.camera.position,
                                       glm::normalize(state.camera.target - state.camera.position),
                                       state.camera.up);
                }
            } catch (const std::exception& error) {
                connected = false;
                nextReconnect = frameStart + std::chrono::seconds(1);
                state.notice = std::string("DISCONNECTED: ") + error.what();
                audioEnabled = false;
                recreateSoundscape(soundscape, directMonitor);
            }
        }

        if (state.notice != noticeBeingShown) {
            noticeBeingShown = state.notice;
            noticeRemaining = state.notice.empty() ||
                                      state.notice.starts_with("DISCONNECTED:")
                                  ? 0.0f : 3.5f;
        } else if (!state.notice.empty() &&
                   !state.notice.starts_with("DISCONNECTED:") &&
                   noticeRemaining > 0.0f) {
            noticeRemaining = std::max(0.0f, noticeRemaining - dt);
            if (noticeRemaining == 0.0f) {
                state.notice.clear();
                noticeBeingShown.clear();
            }
        }

        if (!desktop.beginFrame()) continue;
        renderer.renderFrame(scene.update(state));
        if (!renderedFirstFrame) {
            // Exclude the one-time Wyrm IBL bake from simulation time and input damping.
            renderedFirstFrame = true;
            previousFrameStart = Clock::now();
            quantumRemainder = 0.0;
        }
        drawInspector(inspector, frame, state, extent, dt, connected, audioEnabled);
        sprites.begin();
        toolbar.render(sprites);
        sprites.flush();
        (void)desktop.present();
        std::this_thread::sleep_until(frameStart + std::chrono::nanoseconds{16'666'667});
    }
    if (soundscape) soundscape->stopDevice();
    desktop.drain();
    return 0;
} catch (const std::exception& error) {
    std::cerr << "bitling_workbench: " << error.what() << '\n';
    return 1;
}
