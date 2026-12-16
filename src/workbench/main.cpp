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
#include <iomanip>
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
    case Tool::Hand: return "移动";
    case Tool::Place: return "放置";
    case Tool::Iron: return "烙铁";
    case Tool::Wick: return "吸锡";
    case Tool::Wire: return "跳线";
    case Tool::Probe: return "探针";
    }
    return "移动";
}

const sim::Board* findBoard(const sim::Layout& layout, std::string_view id) {
    const auto found = std::ranges::find(layout.boards, id, &sim::Board::id);
    return found == layout.boards.end() ? nullptr : &*found;
}

sim::Board makeExpansionBoard(const sim::Layout& layout) {
    sim::Board board;
    board.id = "perfboard36x24";
    for (unsigned suffix = 2; findBoard(layout, board.id) != nullptr; ++suffix) {
        board.id = "perfboard36x24-" + std::to_string(suffix);
    }
    board.chip = bitling::Chip::M0;
    board.substrateAsset = "perfboard_36x24";
    board.gridWidth = 36;
    board.gridHeight = 24;

    constexpr float gapMeters = 0.02F;
    const float halfWidth = board.gridWidth * board.pitchMeters * 0.5F;
    float rightEdge = -halfWidth;
    float height = 0.0075F;
    float averageZ = 0.0F;
    if (!layout.boards.empty()) {
        height = 0.0F;
        averageZ = 0.0F;
        for (const sim::Board& existing : layout.boards) {
            const float halfExistingWidth =
                existing.gridWidth * existing.pitchMeters * 0.5F;
            const float halfExistingDepth =
                existing.gridHeight * existing.pitchMeters * 0.5F;
            const float yaw = existing.transform.rotationRadians.y;
            const float extentX = std::abs(std::cos(yaw)) * halfExistingWidth +
                                  std::abs(std::sin(yaw)) * halfExistingDepth;
            rightEdge = std::max(rightEdge,
                                 existing.transform.positionMeters.x + extentX);
            height += existing.transform.positionMeters.y;
            averageZ += existing.transform.positionMeters.z;
        }
        height /= static_cast<float>(layout.boards.size());
        averageZ /= static_cast<float>(layout.boards.size());
    }
    board.transform.positionMeters = {
        rightEdge + halfWidth + gapMeters, height, averageZ};
    return board;
}

const sim::Part* findPart(const sim::Layout& layout, std::string_view id) {
    const auto found = std::ranges::find(layout.parts, id, &sim::Part::id);
    return found == layout.parts.end() ? nullptr : &*found;
}

std::string boardDisplayName(const sim::Layout& layout, std::string_view id,
                             bool chinese = false) {
    if (const sim::Board* board = findBoard(layout, id)) {
        if (board->substrateAsset == "perfboard_36x24") {
            const char* chip = board->chip == bitling::Chip::M0 ? "M0"
                               : board->chip == bitling::Chip::DSP1 ? "DSP1" : "SOC1";
            return std::string("36×24 洞洞板 · ") + chip;
        }
        if (board->id == "m0") return "M0";
        if (board->id == "dsp1") return chinese ? "便携示波器" : "Portable scope";
        if (board->id == "synth") return chinese ? "合成器" : "Synth";
        if (board->id == "pet") return chinese ? "电子宠物" : "Pet";
        if (board->id == "radio") return chinese ? "收音机" : "Radio";
        if (board->id == "terminal") return chinese ? "终端" : "Terminal";
        if (board->id == "motherboard") return chinese ? "主板" : "Motherboard";
        return board->id;
    }
    return std::string(id);
}

std::string audioDisplayName(const sim::Layout& layout, std::string_view sourceId) {
    const sim::Part* part = findPart(layout, sourceId);
    if (!part) return {};
    if (part->kind == "host_audio_out") return "Audio tap";
    if (part->kind == "speaker") return "Speaker";
    if (part->kind == "piezo") return "Piezo";
    // Audio IDs remain private to routing; the toolbar shows the owning instrument.
    return boardDisplayName(layout, part->board);
}

std::string boardSummary(const daemon::Frame& frame, const sim::Layout& layout,
                         std::string_view id) {
    const auto board = std::ranges::find(frame.boards, id, &bitling::BoardSnapshot::id);
    if (board == frame.boards.end()) return boardDisplayName(layout, id, true) + " — 暂无快照";
    std::ostringstream text;
    text << boardDisplayName(layout, id, true)
         << (board->powered ? " 通电" : " 断电")
         << (board->halted ? " 已暂停" : "") << "  周期 " << board->cycles
         << "  程序计数器 0x" << std::hex << board->pc << std::dec;
    if (board->cpu_fault) text << "  故障码 0x" << std::hex << *board->cpu_fault << std::dec;
    if (board->electrical_fault) text << "  短路";
    return text.str();
}

std::string probeSummary(const daemon::Frame& frame, const ViewState& state) {
    if (!state.probe) return "探针：选择探针工具点击焊盘测量；从示波器 ADC0 拖到焊盘可连接探头。";
    if (!frame.probe || frame.probe->pad != *state.probe) {
        return "探针 " + state.probe->board + " (" + std::to_string(state.probe->x) + "," +
               std::to_string(state.probe->z) + ") — 等待采样";
    }
    std::ostringstream text;
    text << "探针 " << frame.probe->pad.board << " (" << frame.probe->pad.x << ','
         << frame.probe->pad.z << ')';
    if (frame.probe->pin) {
        text << "  " << frame.probe->pin->voltage << " V";
        if (frame.probe->pin->floating) text << "  高阻";
        if (frame.probe->pin->fault) text << "  短路";
    } else {
        text << "  无器件引脚";
    }
    if (frame.probe->net) text << "  网络 " << frame.probe->net->pins.size() << " 引脚";
    return text.str();
}

void drawInspector(wyrm::imgui::Overlay& inspector, const daemon::Frame& frame,
                   const ViewState& state, wyrm::core::Extent2D extent, float dt,
                   bool connected, bool audioEnabled) {
    inspector.beginFrame(extent, std::max(dt, 1.0f / 60.0f));
    if (state.inspectorOpen) {
        (void)inspector.beginWindow("检查器  [I 隐藏]");
        inspector.text(connected ? "仿真已连接" : "仿真断开 — 显示上一帧");
        inspector.text(std::string("工具 ") + toolName(state.tool) + " | 板 " +
                       boardDisplayName(state.layout, state.selectedBoard, true));
        for (const auto& board : frame.boards) {
            inspector.text(boardSummary(frame, state.layout, board.id));
        }
        inspector.text(probeSummary(frame, state));
        for (const auto& part : frame.parts) {
            if (part.led) {
                std::ostringstream row;
                row << part.id << (part.led->lit ? " 亮 " : " 灭 ")
                    << part.led->current_ma << " mA";
                inspector.text(row.str());
            }
            if (part.display) {
                inspector.text(part.id + " 显示帧数 " + std::to_string(part.display->frame_count));
            }
            if (part.panel) {
                inspector.text(part.id + " 面板 " + std::to_string(part.panel->width) + "×" +
                               std::to_string(part.panel->height) + " 像素，帧数 " +
                               std::to_string(part.panel->frame_count));
            }
            if (part.knob) {
                inspector.text(part.id + " 电位器 " + std::to_string(part.knob->position) +
                               "  " + std::to_string(part.knob->voltage) + " V");
            }
            if (part.normalizedValue &&
                (part.kind == "toggle" || part.kind == "regulator" ||
                 part.kind == "encoder")) {
                std::ostringstream row;
                row << part.id << " 位置 " << std::fixed << std::setprecision(2)
                    << *part.normalizedValue;
                inspector.text(row.str());
            }
            if (part.regulator) {
                const auto pin = [](std::string_view name,
                                    const bitling::PinSnapshot& value) {
                    std::ostringstream row;
                    row << name << ' ';
                    if (value.floating) row << "高阻";
                    else row << std::fixed << std::setprecision(2) << value.voltage << " V";
                    if (value.fault) row << " 故障";
                    return row.str();
                };
                inspector.text(part.id + " 稳压器输出  " +
                               pin("5V", part.regulator->five_volt) + " | " +
                               pin("3V3", part.regulator->three_volt3));
            }
            if (part.rgbLed) {
                std::ostringstream row;
                row << part.id << " RGB 电流 ";
                for (std::size_t channel = 0; channel < part.rgbLed->current_ma.size(); ++channel) {
                    if (channel != 0) row << " / ";
                    row << std::fixed << std::setprecision(2)
                        << part.rgbLed->current_ma[channel] << " mA";
                    if (part.rgbLed->faulted[channel]) row << " 故障";
                }
                inspector.text(row.str());
            }
            if (part.etherSense) {
                std::ostringstream row;
                row << part.id << " 射频 " << std::fixed << std::setprecision(1)
                    << part.etherSense->rssi_dbm << " dBm  "
                    << part.etherSense->power_mw << " mW  "
                    << part.etherSense->voltage << " V";
                inspector.text(row.str());
            }
            if (const sim::Part* layoutPart = findPart(state.layout, part.id);
                layoutPart && !layoutPart->channelId.empty()) {
                inspector.text(part.id + " 频道 " + layoutPart->channelId);
            }
            if (part.button) {
                inspector.text(part.id + (part.button->pressed ? " 已按下" : " 已松开"));
            }
        }
        inspector.text("布局版本 " + std::to_string(frame.layoutRevision) +
                       " | 连接 " + std::to_string(state.layout.connections.size()));
        inspector.text(audioEnabled ? "音频输出：已启用" : "音频输出：已关闭");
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

void applyToolbarAction(const ToolbarResult& result, WorkbenchInput& controls,
                        Session& session, bool connected, ViewState& state,
                        std::string& pendingFocusBoard,
                        bool& audioEnabled, std::unique_ptr<Soundscape>& soundscape,
                        const daemon::Frame& frame,
                        std::map<std::string, bool, std::less<>>& directMonitor,
                        std::string& selectedAudioSource) {
    const ToolbarAction action = result.action;
    if (controls.keyboardFocused() && action != ToolbarAction::FocusKeyboard &&
        action != ToolbarAction::Audio && action != ToolbarAction::NextDevice &&
        action != ToolbarAction::DirectMonitor && action != ToolbarAction::Inspector &&
        action != ToolbarAction::None) {
        controls.setKeyboardFocus(false, session, connected, state);
    }
    if (controls.removeArmed() && action != ToolbarAction::Remove &&
        action != ToolbarAction::Audio && action != ToolbarAction::NextDevice &&
        action != ToolbarAction::DirectMonitor && action != ToolbarAction::Inspector &&
        action != ToolbarAction::None) {
        controls.setRemoveArmed(false, state);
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
    case ToolbarAction::SelectPart: controls.selectPart(result.part, state); break;
    case ToolbarAction::Remove:
        controls.setRemoveArmed(!controls.removeArmed(), state);
        break;
    case ToolbarAction::SelectShell:
        if (!connected) {
            state.notice = "连接已断开，无法安装外壳。";
        } else {
            const auto applied = session.apply(daemon::SetBoardShell{
                state.selectedBoard, std::string(result.shell)});
            state.notice = applied.applied ? "已安装外壳。" : "该外壳无法安装在此板上。";
        }
        break;
    case ToolbarAction::RemoveShell:
        if (!connected) {
            state.notice = "连接已断开，无法卸下外壳。";
        } else {
            const auto applied = session.apply(
                daemon::SetBoardShell{state.selectedBoard, {}});
            state.notice = applied.applied ? "已卸下外壳，接线已保留。" : "外壳无法卸下。";
        }
        break;
    case ToolbarAction::AddBoard:
        if (!connected) {
            state.notice = "连接已断开，无法添加扩展洞洞板。";
        } else {
            sim::Board board = makeExpansionBoard(state.layout);
            const std::string id = board.id;
            const auto applied = session.apply(daemon::AddBoard{std::move(board)});
            if (applied.applied) {
                state.selectedBoard = id;
                pendingFocusBoard = id;
                state.notice = "已添加 36×24 扩展洞洞板。";
            } else {
                state.notice = "扩展洞洞板添加失败。";
            }
        }
        break;
    case ToolbarAction::SelectChannel:
        controls.selectEntangledChannel(result.channel, state);
        break;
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

    auto& window = desktop.window();
    Toolbar toolbar(desktop.device(), options.font,
                    [&window] { return window.clipboardText(); },
                    [&window](std::string_view text) { window.setClipboardText(text); });
    auto inspector = toolbar.chineseFontPath()
        ? std::make_unique<wyrm::imgui::Overlay>(desktop.device(), *toolbar.chineseFontPath())
        : std::make_unique<wyrm::imgui::Overlay>(desktop.device());
    wyrm::render2d::SpriteBatch sprites(desktop.device());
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
    const auto partCatalog = Session::supportedPartCatalog();
    if (!std::ranges::any_of(partCatalog, [&state](const sim::PartCatalogItem& item) {
            return item.kind == state.placeKind;
        })) {
        const auto greenLed = std::ranges::find(
            partCatalog, std::string_view{"led_green"}, &sim::PartCatalogItem::kind);
        if (greenLed != partCatalog.end()) state.placeKind = std::string(greenLed->kind);
        else if (!partCatalog.empty()) state.placeKind = std::string(partCatalog.front().kind);
    }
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
    std::string pendingFocusBoard;
    constexpr double kQuantaPerSecond = 96'000.0 / 64.0;
    std::string noticeBeingShown = state.notice;
    float noticeRemaining = state.notice.empty() ||
                                    state.notice.starts_with("DISCONNECTED:")
                                ? 0.0f : 3.5f;

    while (desktop.nextFrame(input)) {
        const auto extent = desktop.window().framebufferExtent();
        if (extent.empty()) continue;
        inspector->processInput(input);
        const bool inspectorPointerCaptured = inspector->capturesMouse();
        const bool inspectorKeyboardCaptured = inspector->capturesKeyboard();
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
        std::vector<std::string_view> shellOptions;
        if (const auto shells = frame.compatibleShells.find(state.selectedBoard);
            shells != frame.compatibleShells.end()) {
            for (const std::string& shell : shells->second) shellOptions.push_back(shell);
        }
        std::vector<std::string_view> channelOptions;
        channelOptions.reserve(frame.namedChannels.size());
        for (const std::string& channel : frame.namedChannels) {
            channelOptions.push_back(channel);
        }
        const sim::Board* selectedBoardLayout = findBoard(state.layout, state.selectedBoard);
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
            .shell = selectedBoardLayout ? std::string_view(selectedBoardLayout->shellAsset)
                                         : std::string_view{},
            .shellOptions = shellOptions,
            .channel = controls.entangledChannel(),
            .channelOptions = channelOptions,
            .removeArmed = controls.removeArmed(),
        };
        const ToolbarResult toolbarResult = toolbar.update(
            input, extent, std::max(dt, 1.0f / 60.0f), toolbarState);
        window.setTextInputArea(toolbarResult.textInputArea);
        const bool uiKeyboardCaptured =
            toolbarResult.keyboardCaptured || inspectorKeyboardCaptured;
        controls.setUiPointerCaptured(toolbarResult.captured || inspectorPointerCaptured);
        controls.setUiKeyboardCaptured(uiKeyboardCaptured, session, state);

        try {
            applyToolbarAction(toolbarResult, controls, session, connected,
                               state, pendingFocusBoard, audioEnabled, soundscape, frame,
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
                if (!pendingFocusBoard.empty() &&
                    state.boards.contains(pendingFocusBoard)) {
                    controls.focusBoard(state, pendingFocusBoard);
                    pendingFocusBoard.clear();
                }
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
            renderedFirstFrame = true;
            previousFrameStart = Clock::now();
            quantumRemainder = 0.0;
        }
        drawInspector(*inspector, frame, state, extent, dt, connected, audioEnabled);
        sprites.begin();
        toolbar.render(sprites);
        sprites.flush();
        (void)desktop.present();
        std::this_thread::sleep_until(frameStart + std::chrono::nanoseconds{16'666'667});
    }
    controls.releaseHeldInputs(session, state);
    window.setTextInputArea(std::nullopt);
    if (soundscape) soundscape->stopDevice();
    desktop.drain();
    return 0;
} catch (const std::exception& error) {
    std::cerr << "bitling_workbench: " << error.what() << '\n';
    return 1;
}
