#include "workbench/interaction.hpp"
#include "workbench/workbench.hpp"

#include <wyrm/core/input.hpp>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using namespace bitling::workbench;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

glm::vec2 screenPoint(const wyrm::render3d::Camera& camera, glm::vec3 world,
                      wyrm::core::Extent2D extent) {
    const float aspect = static_cast<float>(extent.width) / static_cast<float>(extent.height);
    const glm::vec4 clip = camera.projection(aspect) * camera.view() * glm::vec4(world, 1.0f);
    require(clip.w > 0.0f, "test point is behind the camera");
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    return {(ndc.x + 1.0f) * 0.5f * static_cast<float>(extent.width),
            (ndc.y + 1.0f) * 0.5f * static_cast<float>(extent.height)};
}

void stepInput(wyrm::core::InputState& input, WorkbenchInput& controls, Circuit& circuit,
               ViewState& state, wyrm::core::Extent2D extent, glm::vec2 pixel,
               float dt = 1.0f / 60.0f) {
    input.setMousePosition(pixel);
    input.beginStep();
    controls.update(input, extent, dt, circuit, state);
}

void click(wyrm::core::InputState& input, WorkbenchInput& controls, Circuit& circuit,
           ViewState& state, wyrm::core::Extent2D extent, glm::vec2 pixel) {
    input.setMousePosition(pixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
}

void drag(wyrm::core::InputState& input, WorkbenchInput& controls, Circuit& circuit,
          ViewState& state, wyrm::core::Extent2D extent, glm::vec2 from, glm::vec2 to) {
    input.setMousePosition(from);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    input.setMousePosition(to);
    input.addMouseDelta(to - from);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
}

void testPickingAndCamera() {
    constexpr wyrm::core::Extent2D extent{960, 540};
    Circuit circuit;
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 9.0f);

    const Pad expected{0, 8, 6};
    const glm::vec2 pixel = screenPoint(state.camera, WorkbenchInput::padWorld(state, expected), extent);
    const auto hit = WorkbenchInput::pickBoard(state.camera, state.boards, state.underside, extent, pixel);
    require(hit && hit->pad == expected, "camera ray did not resolve the expected perfboard hole");

    const glm::vec3 oldCamera = state.camera.position;
    input.setMouseButton(wyrm::core::MouseButton::Middle, true);
    input.addMouseDelta({40.0f, 8.0f});
    stepInput(input, controls, circuit, state, extent, {480.0f, 270.0f});
    require(glm::distance(state.camera.position, oldCamera) > 0.05f, "middle drag did not orbit camera");

    const float beforeZoom = glm::distance(state.camera.position, state.camera.target);
    input.setMouseButton(wyrm::core::MouseButton::Middle, false);
    input.addScroll({0.0f, 1.0f});
    stepInput(input, controls, circuit, state, extent, {480.0f, 270.0f});
    require(glm::distance(state.camera.position, state.camera.target) < beforeZoom,
            "wheel-up did not zoom toward the bench");

    input.reset();
    controls.resetCamera(state);
    const glm::vec3 oldTarget = state.camera.target;
    input.setMouseButton(wyrm::core::MouseButton::Right, true);
    input.addMouseDelta({24.0f, -9.0f});
    stepInput(input, controls, circuit, state, extent, {480.0f, 270.0f});
    require(glm::distance(state.camera.target, oldTarget) > 0.001f, "right drag did not pan camera");
}

void testDoubleClickFlipAndBoardDrag() {
    constexpr wyrm::core::Extent2D extent{960, 540};
    Circuit circuit;
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 9.0f);

    // Double-click is focus/open-shell, not an implicit underside flip.
    state.underside[0] = true;
    state.boards[0] = glm::translate(glm::mat4(1.0f), {-0.35f, 0.38f, 0.045f}) *
                       glm::rotate(glm::mat4(1.0f), glm::pi<float>(), glm::vec3(1, 0, 0));
    const Pad target{0, 9, 6};
    const glm::vec2 pixel = screenPoint(state.camera, WorkbenchInput::padWorld(state, target), extent);
    require(WorkbenchInput::pickBoard(state.camera, state.boards, state.underside, extent, pixel)
                .has_value(),
            "test double-click point did not resolve to the flipped board");
    click(input, controls, circuit, state, extent, pixel);
    click(input, controls, circuit, state, extent, pixel);
    for (int frame = 0; frame < 5; ++frame) {
        input.beginStep();
        controls.update(input, extent, 0.1f, circuit, state);
    }
    require(state.selectedBoard == 0 && !state.underside[0],
            "double-click did not focus the selected board upright (selected=" +
                std::to_string(state.selectedBoard) + ", underside=" +
                std::to_string(state.underside[0]) + ")");
    require(state.caseMode == CaseMode::Off, "double-click did not open the case");
    require(state.focusedBoard && !state.boardTransitioning,
            "double-click did not settle the focus camera animation");
    require(glm::distance(state.camera.target,
                          glm::vec3(state.boards[0][3]) + glm::vec3(0, 0.012f, 0)) < 0.01f,
            "double-click did not focus the camera on the board");

    input.setKey(wyrm::core::Key::F, true);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    require(state.underside[0], "F key did not flip the selected board to its solder side");
    require(state.boardTransitioning, "F flip did not animate the board turn");
    const std::size_t wireCount = circuit.wires().size();
    controls.selectTool(Tool::Wire, circuit, state);
    require(state.tool == Tool::Hand, "tool selection was accepted mid-flip");
    input.setMousePosition(pixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.setKey(wyrm::core::Key::F, false);
    input.beginStep();
    controls.update(input, extent, 0.1f, circuit, state);
    require(!state.start && circuit.wires().size() == wireCount,
            "mid-flip pointer input modified the circuit");
    const float midHeight = state.boards[0][3].y;
    const float midSweep = 0.205f * std::abs(state.boards[0][2].y);
    require(midHeight - midSweep > 0.02f, "flipping board passed through the cutting mat");
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    for (int frame = 0; frame < 4; ++frame) {
        input.setKey(wyrm::core::Key::F, false);
        input.beginStep();
        controls.update(input, extent, 0.1f, circuit, state);
    }
    require(!state.boardTransitioning, "board remained locked after the flip animation settled");
    require(state.boards[0][3].y > 0.37f &&
                state.boards[0][3].y - 0.176f > 0.20f,
            "flipped header/plug did not maintain underside clearance");

    // Board drag moves its world translation without altering its fixed workbench height.
    controls.resetCamera(state);
    const glm::vec2 dragStart = screenPoint(state.camera, WorkbenchInput::padWorld(state, {0, 0, 0}), extent);
    const glm::vec3 oldPosition(state.boards[0][3]);
    drag(input, controls, circuit, state, extent, dragStart, dragStart + glm::vec2(45, 10));
    const glm::vec3 newPosition(state.boards[0][3]);
    require(glm::distance(glm::vec2(newPosition.x, newPosition.z),
                          glm::vec2(oldPosition.x, oldPosition.z)) > 0.04f,
            "dragging a board did not change its desk position");
    require(newPosition.y > 0.37f, "small drag reset elevated flipped board into the mat");

    input.setKey(wyrm::core::Key::F, true);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    input.setKey(wyrm::core::Key::F, false);
    for (int frame = 0; frame < 5; ++frame) {
        input.beginStep();
        controls.update(input, extent, 0.1f, circuit, state);
    }
    require(!state.underside[0] && std::abs(state.boards[0][3].y - 0.06f) < 1e-5f,
            "flipping back drifted away from original top-side height");
}

void testCircuitToolsAndControls() {
    constexpr wyrm::core::Extent2D extent{960, 540};
    Circuit circuit;
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 9.0f);

    require(circuit.wires().size() == 3, "starter circuit must have three removable header cables");
    const Link cable = circuit.wires().front();
    require(circuit.disconnect(cable.from, cable.to), "wire tool could not remove an existing cable");
    require(circuit.connect(cable.from, cable.to), "wire tool could not reconnect a removed cable");
    require(circuit.wires().size() == 3, "wire toggle changed the starter cable count");
    controls.selectTool(Tool::Wire, circuit, state);
    const Pad wireA{0, 1, 1};
    const Pad wireB{0, 2, 1};
    const glm::vec2 wireFrom =
        screenPoint(state.camera, WorkbenchInput::padWorld(state, wireA), extent);
    const glm::vec2 wireTo =
        screenPoint(state.camera, WorkbenchInput::padWorld(state, wireB), extent);
    drag(input, controls, circuit, state, extent, wireFrom, wireTo);
    require(circuit.wires().size() == 4,
            "Wire drag did not connect two real electrical pads");
    drag(input, controls, circuit, state, extent, wireTo, wireFrom);
    require(circuit.wires().size() == 3,
            "Wire drag did not remove the selected cable");

    (void)circuit.inspect({0, 5, 7});
    circuit.step(1);
    const auto released = circuit.inspect({0, 5, 7});
    require(released && released->voltage > 3.0f, "M0 HOLD GPIO1 is not pulled high while released");
    require(circuit.pressButton("button-m0"), "M0 button command was rejected");
    circuit.step(1);
    const auto held = circuit.inspect({0, 5, 7});
    require(held && held->voltage < 0.2f, "M0 HOLD button did not ground GPIO1");
    require(circuit.releaseButton("button-m0"), "M0 button release was rejected");
    circuit.step(1);
    require(circuit.inspect({0, 5, 7})->voltage > 3.0f, "M0 HOLD input did not recover after release");

    controls.selectTool(Tool::Place, circuit, state);
    const glm::vec2 placePixel =
        screenPoint(state.camera, WorkbenchInput::padWorld(state, {0, 2, 2}), extent);
    click(input, controls, circuit, state, extent, placePixel);
    require(circuit.components().size() == makeDefaultComponents().size() + 1,
            "Place click did not create a real component");
    const std::string placedId = circuit.components().back().id;
    require(circuit.pinAt({0, 2, 2})->device == placedId, "placed LED lead was not mapped to Desk");

    state.underside[0] = true;
    state.boards[0] = glm::translate(glm::mat4(1.0f), {-0.35f, 0.06f, 0.045f}) *
                       glm::rotate(glm::mat4(1.0f), glm::pi<float>(), glm::vec3(1, 0, 0));
    controls.selectTool(Tool::Iron, circuit, state);
    const glm::vec2 solderPixel =
        screenPoint(state.camera, WorkbenchInput::padWorld(state, {0, 2, 2}), extent);
    click(input, controls, circuit, state, extent, solderPixel);
    require(std::find(circuit.solderPads().begin(), circuit.solderPads().end(), Pad{0, 2, 2}) !=
                circuit.solderPads().end(),
            "Iron click did not flow a single clean solder joint");
    controls.selectTool(Tool::Wick, circuit, state);
    click(input, controls, circuit, state, extent, solderPixel);
    require(std::find(circuit.solderPads().begin(), circuit.solderPads().end(), Pad{0, 2, 2}) ==
                circuit.solderPads().end(),
            "Wick click could not remove a single-pad joint");
    require(circuit.removeComponent(placedId), "component removal did not update the Desk and layout");

    controls.selectTool(Tool::Iron, circuit, state);
    const Pad a{0, 0, 0};
    const Pad b{0, 1, 0};
    const auto before = circuit.traces().size();
    const glm::vec2 from = screenPoint(state.camera, WorkbenchInput::padWorld(state, a), extent);
    const glm::vec2 to = screenPoint(state.camera, WorkbenchInput::padWorld(state, b), extent);
    drag(input, controls, circuit, state, extent, from, to);
    require(circuit.traces().size() == before + 1, "Iron drag did not solder a real Desk net");
    require(state.hotPad && state.heat > 0.9f, "successful solder did not emit hot-pad feedback");
    require(circuit.inspectNet(a)->pins.size() >= 2, "soldered pads did not share an electrical net");

    controls.selectTool(Tool::Wick, circuit, state);
    click(input, controls, circuit, state, extent, to);
    require(circuit.traces().size() == before, "Wick failed to remove a clean trace");

    controls.setUiPointerCaptured(true);
    const auto oldPosition = glm::vec3(state.boards[0][3]);
    click(input, controls, circuit, state, extent, from);
    require(glm::distance(oldPosition, glm::vec3(state.boards[0][3])) < 1e-5f,
            "pointer over UI was also delivered to board picking");
    controls.setUiPointerCaptured(false);

    state.selectedBoard = 1;
    const bool initiallyPowered = circuit.board(1).powered;
    controls.toggleSelectedPower(circuit, state);
    require(circuit.board(1).powered != initiallyPowered, "Power control did not update Desk state");
}

void testMouseButtonPickup() {
    constexpr wyrm::core::Extent2D extent{960, 540};
    Circuit circuit;
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 9.0f);
    const glm::vec3 local{(15.0f - 9.5f) * 0.0254f, 0.145f,
                          (11.0f - 6.5f) * 0.0254f};
    const glm::vec3 cap = glm::vec3(state.boards[1] * glm::vec4(local, 1.0f));
    const glm::vec2 pixel = screenPoint(state.camera, cap, extent);

    input.setMousePosition(pixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    require(circuit.button("button-dsp1").pressed,
            "mouse pick did not hold the physical DSP1 button");

    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    controls.update(input, extent, 1.0f / 60.0f, circuit, state);
    require(!circuit.button("button-dsp1").pressed,
            "mouse release did not release the physical DSP1 button");
}

void testCaseToggleWithM0Selected() {
    Circuit circuit;
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState();
    require(state.selectedBoard == kM0BoardIndex && state.caseMode == CaseMode::On,
            "case-toggle test did not start on the expected M0 overview");
    input.setKey(wyrm::core::Key::C, true);
    input.beginStep();
    controls.update(input, {960, 540}, 1.0f / 60.0f, circuit, state);
    require(state.caseMode == CaseMode::XRay,
            "C did not expose the scope case while M0 was selected");
}

} // namespace

int main() try {
    testPickingAndCamera();
    testDoubleClickFlipAndBoardDrag();
    testCircuitToolsAndControls();
    testMouseButtonPickup();
    testCaseToggleWithM0Selected();
    std::cout << "workbench input/circuit interactions passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench input test: " << error.what() << '\n';
    return 1;
}
