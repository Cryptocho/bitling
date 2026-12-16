#include "interaction.hpp"
#include "scene.hpp"
#include "workbench.hpp"

#include <wyrm/imgui.hpp>
#include <wyrm/platform/desktop.hpp>
#include <wyrm/render2d.hpp>
#include <wyrm/render3d.hpp>
#include <wyrm/ui.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#ifndef BITLING_COMPONENT_DIR
#define BITLING_COMPONENT_DIR "assets/components"
#endif
#ifndef BITLING_UART_FIRMWARE
#define BITLING_UART_FIRMWARE "firmware/uart.elf"
#endif
#ifndef BITLING_SCOPE_FIRMWARE
#define BITLING_SCOPE_FIRMWARE "firmware/scope.elf"
#endif

namespace {

using namespace bitling::workbench;

struct Options final {
    std::filesystem::path componentDir = BITLING_COMPONENT_DIR;
    std::filesystem::path uartFirmware = BITLING_UART_FIRMWARE;
    std::filesystem::path scopeFirmware = BITLING_SCOPE_FIRMWARE;
    std::optional<std::filesystem::path> font{};
};

void printUsage() {
    std::cout << "Bitling repair bench\n"
                 "用法 / Usage: bitling_workbench [--assets DIR] [--uart ELF] [--scope ELF] [--font TTF]\n"
                 "中键旋转、右键平移、滚轮缩放；1-6 选工具，双击聚焦并打开外壳，F 翻面。\n"
                 "Middle-drag orbits, right-drag pans, wheel zooms; 1-6 select tools, double-click focuses/opens the case, F flips.\n";
}

Options parseOptions(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage();
            std::exit(0);
        }
        if (i + 1 >= argc) {
            throw std::invalid_argument("missing value after " + std::string(arg));
        }
        const std::filesystem::path value(argv[++i]);
        if (arg == "--assets") {
            options.componentDir = value;
        } else if (arg == "--uart") {
            options.uartFirmware = value;
        } else if (arg == "--scope") {
            options.scopeFirmware = value;
        } else if (arg == "--font") {
            options.font = value;
        } else {
            throw std::invalid_argument("unknown option: " + std::string(arg));
        }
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

std::string boardSummary(const Circuit& circuit, std::uint8_t board, std::string_view name) {
    const auto snapshot = circuit.board(board);
    std::ostringstream text;
    text << name << (snapshot.powered ? " ON" : " OFF") << "  cycle " << snapshot.cycles
         << "  PC 0x" << std::hex << snapshot.pc << std::dec;
    if (snapshot.cpu_fault) text << "  trap " << *snapshot.cpu_fault;
    if (snapshot.electrical_fault) text << "  SHORT";
    return text.str();
}

std::string probeSummary(Circuit& circuit, const ViewState& state) {
    const auto selected = state.probe ? state.probe : state.hover;
    if (!selected) return "Probe: click a pad with tool 6";
    const auto value = circuit.inspect(*selected);
    if (!value) return "Probe: no electrical endpoint";
    std::ostringstream text;
    text << "Probe B" << static_cast<unsigned>(selected->board) << " ("
         << selected->x << ',' << selected->z << ")  " << value->voltage << " V";
    if (value->floating) text << "  floating";
    if (value->fault) text << "  short";
    if (const auto net = circuit.inspectNet(*selected)) {
        text << "  net " << net->pins.size() << " pins";
    }
    return text.str();
}

void buildControls(wyrm::ui::Context& ui, const wyrm::core::InputState& input,
                   wyrm::core::Extent2D extent, float dt, ViewState& state,
                   const wyrm::render2d::Font& font) {
    wyrm::ui::PanelStyle root;
    root.padding = {12.0f, 12.0f, 12.0f, 12.0f};
    root.gap = 8.0f;
    root.direction = wyrm::ui::Direction::Column;
    root.alignX = wyrm::ui::Align::End;
    root.alignY = wyrm::ui::Align::Start;

    ui.begin(input, {static_cast<float>(extent.width), static_cast<float>(extent.height)}, dt, root);
    if (state.focusedBoard) {
        ui.finish();
        return;
    }
    wyrm::ui::PanelStyle panel;
    panel.size = {wyrm::ui::Axis::fixed(360.0f), wyrm::ui::Axis::fit()};
    panel.padding = {10.0f, 8.0f, 10.0f, 8.0f};
    panel.gap = 5.0f;
    panel.background = {0.035f, 0.065f, 0.07f, 0.94f};
    panel.direction = wyrm::ui::Direction::Column;
    ui.panel("bench-controls", panel);

    wyrm::ui::TextStyle title;
    title.fontSize = 11.0f;
    ui.text("BENCH | I inspector | Double-click focus/open case", title);
    ui.text("1-6 tools | F flip | P power | C case | R overview", title);

    const auto style = [](float width, float height, float fontSize) {
        wyrm::ui::ButtonStyle button;
        button.size = {wyrm::ui::Axis::fixed(width), wyrm::ui::Axis::fixed(height)};
        button.padding = {4.0f, 3.0f, 4.0f, 3.0f};
        button.borderWidth = {1.0f, 1.0f, 1.0f, 1.0f};
        button.borderColor = {0.45f, 0.29f, 0.12f, 0.85f};
        button.background = {0.07f, 0.15f, 0.15f, 0.98f};
        button.hoverBackground = {0.15f, 0.29f, 0.27f, 1.0f};
        button.pressedBackground = {0.23f, 0.20f, 0.12f, 1.0f};
        button.fontSize = fontSize;
        return button;
    };
    const auto toolButton = style(100.0f, 28.0f, 13.0f);
    const auto actionButton = style(52.0f, 26.0f, 10.0f);
    const auto row = [&ui](std::string_view id,
                           std::initializer_list<std::pair<std::string_view, std::string_view>> entries,
                           const wyrm::ui::ButtonStyle& button) {
        wyrm::ui::PanelStyle rowStyle;
        rowStyle.size = {wyrm::ui::Axis::grow(), wyrm::ui::Axis::fit()};
        rowStyle.direction = wyrm::ui::Direction::Row;
        rowStyle.gap = 4.0f;
        ui.panel(id, rowStyle);
        for (const auto& [controlId, label] : entries) ui.button(controlId, label, button);
        ui.endPanel();
    };
    row("tool-row-one", {{"tool-hand", "Hand"}, {"tool-place", "Place"}, {"tool-iron", "Iron"}},
        toolButton);
    row("tool-row-two", {{"tool-wick", "Wick"}, {"tool-wire", "Wire"}, {"tool-probe", "Probe"}},
        toolButton);
    row("action-row", {{"action-flip", "Flip"}, {"action-power", "Pwr"}, {"action-case", "Case"},
                       {"part-cycle", "+"}, {"action-board", "Tab"}, {"action-inspector", "Info"}},
        actionButton);

    wyrm::ui::TextStyle status;
    status.fontSize = 11.0f;
    if (font.hasGlyph(U'中') && font.hasGlyph(U'具')) {
        ui.text(std::string("工具 ") + toolName(state.tool) + " | 板 " +
                    std::to_string(state.selectedBoard) + " | Part " + state.placeKind,
                status);
    } else {
        ui.text(std::string("Tool ") + toolName(state.tool) + " | Board " +
                    std::to_string(state.selectedBoard) + " | Part " + state.placeKind,
                status);
    }
    ui.endPanel();
    ui.finish();
}

void applyControlClicks(const wyrm::ui::Context& ui, WorkbenchInput& controls,
                        Circuit& circuit, ViewState& state) {
    if (state.boardTransitioning) {
        if (ui.clicked("action-inspector")) state.inspectorOpen = !state.inspectorOpen;
        return;
    }
    if (ui.clicked("tool-hand")) controls.selectTool(Tool::Hand, circuit, state);
    if (ui.clicked("tool-place")) controls.selectTool(Tool::Place, circuit, state);
    if (ui.clicked("tool-iron")) controls.selectTool(Tool::Iron, circuit, state);
    if (ui.clicked("tool-wick")) controls.selectTool(Tool::Wick, circuit, state);
    if (ui.clicked("tool-wire")) controls.selectTool(Tool::Wire, circuit, state);
    if (ui.clicked("tool-probe")) controls.selectTool(Tool::Probe, circuit, state);
    if (ui.clicked("part-cycle")) {
        if (state.placeKind == "led") controls.selectPlaceKind("resistor", state);
        else if (state.placeKind == "resistor") controls.selectPlaceKind("button", state);
        else controls.selectPlaceKind("led", state);
        controls.selectTool(Tool::Place, circuit, state);
    }
    if (ui.clicked("action-flip")) controls.flipSelectedBoard(circuit, state);
    if (ui.clicked("action-power")) controls.toggleSelectedPower(circuit, state);
    if (ui.clicked("action-case")) controls.toggleCaseMode(state);
    if (ui.clicked("action-board")) {
        state.selectedBoard = static_cast<std::uint8_t>(1U - state.selectedBoard);
    }
    if (ui.clicked("action-inspector")) state.inspectorOpen = !state.inspectorOpen;
    if (ui.clicked("action-reset")) controls.resetCamera(state);
}

void drawInspector(wyrm::imgui::Overlay& inspector, Circuit& circuit,
                   const ViewState& state, wyrm::core::Extent2D extent, float dt) {
    inspector.beginFrame(extent, std::max(dt, 1.0f / 60.0f));
    if (state.inspectorOpen) {
        (void)inspector.beginWindow("INSPECTOR  [I to hide]");
        inspector.text(boardSummary(circuit, kM0BoardIndex, "M0 UART"));
        inspector.text(boardSummary(circuit, kDsp1BoardIndex, "DSP1 Scope"));
        inspector.text(probeSummary(circuit, state));
        if (state.probe) {
            const auto samples = circuit.pinSamples(*state.probe, 128);
            inspector.text("Probe samples " + std::to_string(samples.size()));
        }
        const auto ledFor = [&circuit](std::string_view id) -> std::optional<bitling::LedSnapshot> {
            const auto part = std::find_if(circuit.components().begin(), circuit.components().end(),
                                           [id](const ComponentPlacement& component) {
                                               return component.id == id && component.kind == "led";
                                           });
            return part == circuit.components().end()
                       ? std::nullopt
                       : std::optional<bitling::LedSnapshot>(circuit.led(id));
        };
        const auto ledM0 = ledFor("led-m0");
        const auto ledScope = ledFor("led-dsp1");
        std::ostringstream lamps;
        lamps << "RUN M0 ";
        if (ledM0) lamps << (ledM0->lit ? "ON " : "off ") << ledM0->current_ma << "mA";
        else lamps << "removed";
        lamps << " | DSP1 ";
        if (ledScope) lamps << (ledScope->lit ? "ON " : "off ") << ledScope->current_ma << "mA";
        else lamps << "removed";
        inspector.text(lamps.str());
        inspector.text("OLED frames " + std::to_string(circuit.oled("oled-dsp1").frame_count));
        if (!state.notice.empty()) inspector.text(state.notice);
        inspector.endWindow();
    }
    inspector.render();
}

} // namespace

int main(int argc, char** argv) try {
    const Options options = parseOptions(argc, argv);
    const auto uartImage = loadFirmwareImage(options.uartFirmware);
    const auto scopeImage = loadFirmwareImage(options.scopeFirmware);
    Circuit circuit(uartImage, scopeImage);

    wyrm::platform::DesktopConfig desktopConfig;
    desktopConfig.window.extent = {1440, 900};
    desktopConfig.window.title = "Bitling | Repair Bench";
    wyrm::platform::Desktop desktop(desktopConfig);
    wyrm::render3d::Renderer renderer(desktop.device());
    auto renderSettings = renderer.settings();
    renderSettings.aoRadius = 0.055f;
    renderSettings.aoIntensity = 0.8f;
    renderSettings.pointGlow = true;
    renderer.setSettings(renderSettings);

    wyrm::imgui::Overlay inspector(desktop.device());
    wyrm::render2d::SpriteBatch sprites(desktop.device());
    std::unique_ptr<wyrm::render2d::Font> uiFont;
    if (options.font) {
        uiFont = std::make_unique<wyrm::render2d::Font>(
            wyrm::render2d::Font::load(desktop.device(), *options.font, 16.0f));
    } else {
        uiFont = std::make_unique<wyrm::render2d::Font>(
            wyrm::render2d::Font::builtin(desktop.device()));
    }
    wyrm::ui::Context controlPanel(*uiFont);
    SceneView scene(renderer, options.componentDir);
    WorkbenchInput controls;
    wyrm::core::InputState input;

    const auto initialExtent = desktop.window().framebufferExtent();
    const float aspect = initialExtent.height == 0
                             ? 16.0f / 9.0f
                             : static_cast<float>(initialExtent.width) /
                                   static_cast<float>(initialExtent.height);
    ViewState state = makeDefaultViewState(aspect);
    syncViewState(circuit, state);

    using Clock = std::chrono::steady_clock;
    auto previousFrameStart = Clock::now();
    bool renderedFirstFrame = false;
    double quantumRemainder = 0.0;
    while (desktop.nextFrame(input)) {
        const auto extent = desktop.window().framebufferExtent();
        if (extent.empty()) continue;

        inspector.processInput(input);
        const auto frameStart = Clock::now();
        float dt = std::chrono::duration<float>(frameStart - previousFrameStart).count();
        previousFrameStart = frameStart;
        if (!renderedFirstFrame) dt = 0.0f;
        dt = std::clamp(dt, 0.0f, 0.1f);

        buildControls(controlPanel, input, extent, std::max(dt, 1.0f / 60.0f), state, *uiFont);
        applyControlClicks(controlPanel, controls, circuit, state);
        controls.setUiPointerCaptured(controlPanel.hovered("bench-controls"));
        controls.update(input, extent, dt, circuit, state);

        if (renderedFirstFrame) {
            quantumRemainder += static_cast<double>(dt) * 96'000.0 / 64.0;
            const auto quanta = static_cast<std::uint32_t>(quantumRemainder);
            if (quanta != 0) {
                circuit.step(quanta);
                quantumRemainder -= quanta;
            }
        }
        syncViewState(circuit, state);
        if (!desktop.beginFrame()) continue;
        renderer.renderFrame(scene.update(state));
        if (!renderedFirstFrame) {
            // Exclude the one-time Wyrm IBL bake from simulation time and input damping.
            renderedFirstFrame = true;
            previousFrameStart = Clock::now();
            quantumRemainder = 0.0;
        }

        drawInspector(inspector, circuit, state, extent, dt);
        sprites.begin();
        controlPanel.render(sprites);
        sprites.flush();
        (void)desktop.present();
        std::this_thread::sleep_until(frameStart + std::chrono::nanoseconds{16'666'667});
    }
    desktop.drain();
    return 0;
} catch (const std::exception& error) {
    std::cerr << "bitling_workbench: " << error.what() << '\n';
    return 1;
}
