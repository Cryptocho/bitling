#pragma once

#include "circuit.hpp"

#include <wyrm/render3d.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace bitling::workbench {

enum class CaseMode : std::uint8_t { On, XRay, Off };
enum class Tool : std::uint8_t { Hand, Place, Iron, Wick, Wire, Probe };

// Presentation-only state for SceneView. Simulation remains authoritative for electrical values.
struct ViewState final {
    std::array<glm::mat4, kBoardCount> boards{glm::mat4(1.0f), glm::mat4(1.0f)};
    wyrm::render3d::Camera camera{};
    CaseMode caseMode = CaseMode::On;
    Tool tool = Tool::Hand;
    bool inspectorOpen = false;
    bool focusedBoard = false;
    bool boardTransitioning = false;
    std::string placeKind = "led";
    std::uint8_t selectedBoard = kM0BoardIndex;
    std::string notice{};
    std::optional<Pad> hover{};
    // Active connection origin while drawing a trace/wire; cursor is its world-space preview end.
    std::optional<Pad> start{};
    std::optional<glm::vec3> cursor{};
    std::optional<Pad> probe{};
    std::optional<Pad> hotPad{};
    float heat = 0.0f;
    std::vector<Link> traces{};
    std::vector<Link> wires{};
    std::vector<Pad> solder{};
    std::vector<ComponentPlacement> components{};
    std::optional<ComponentPlacement> previewComponent{};
    std::array<bool, kBoardCount> underside{};
    std::array<bool, kBoardCount> powered{true, true};
    // Borrowed from Circuit's stable framebuffer snapshot until the next circuit step.
    std::span<const std::uint8_t> oled{};
};

// Three-quarter overview tuned to frame both boards in a 16:9 viewport.
[[nodiscard]] inline ViewState makeDefaultViewState(float aspectRatio = 16.0f / 9.0f) {
    ViewState state;
    state.boards[0] = glm::translate(glm::mat4(1.0f), {-0.35f, 0.06f, 0.045f});
    state.boards[1] = glm::translate(glm::mat4(1.0f), {0.31f, 0.075f, -0.035f});

    state.camera.target = {-0.02f, 0.0675f, 0.005f};
    const float safeAspect = std::isfinite(aspectRatio) && aspectRatio > 0.0f
                                 ? aspectRatio
                                 : 16.0f / 9.0f;
    const float distance = 1.56f * std::max(1.0f, (16.0f / 9.0f) / safeAspect);
    constexpr float elevation = glm::radians(54.0f);
    constexpr float azimuth = glm::radians(7.0f);
    const float horizontal = distance * std::cos(elevation);
    state.camera.position = state.camera.target +
                            glm::vec3(horizontal * std::sin(azimuth),
                                      distance * std::sin(elevation),
                                      horizontal * std::cos(azimuth));
    state.camera.verticalFovRadians = glm::radians(32.0f);
    state.camera.nearPlane = 0.02f;
    state.camera.farPlane = 12.0f;
    state.components = makeDefaultComponents();
    state.wires = makeDefaultWires();
    return state;
}

// Copies the live, value-only simulation view without exposing Wyrm to circuit.*.
inline void syncViewState(const Circuit& circuit, ViewState& state) {
    state.components = circuit.components();
    state.traces = circuit.traces();
    state.wires = circuit.wires();
    state.powered = {circuit.board(kM0BoardIndex).powered,
                     circuit.board(kDsp1BoardIndex).powered};
    state.oled = circuit.oledFramebuffer();
    state.solder = circuit.solderPads();
    for (const auto& trace : state.traces) {
        for (Pad pad : {trace.from, trace.to}) {
            if (std::find(state.solder.begin(), state.solder.end(), pad) ==
                state.solder.end()) {
                state.solder.push_back(pad);
            }
        }
    }
}

} // namespace bitling::workbench
