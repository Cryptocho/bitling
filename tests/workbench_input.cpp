#include "workbench/interaction.hpp"
#include "workbench/session.hpp"
#include "workbench/workbench.hpp"
#include "daemon/workspace.hpp"

#include <wyrm/core/input.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace bitling;
using namespace bitling::workbench;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

Session makeSession(char** argv) {
    EmbeddedConfig config;
    config.firmwareByBoard = {
        {"m0", argv[1]}, {"dsp1", argv[2]}, {"synth", argv[3]}, {"pet", argv[4]}};
    return Session::embedded(std::move(config));
}

Session makeLivingSession(char** argv) {
    EmbeddedConfig config;
    config.presets = {sim::Preset::LivingDesk};
    config.firmwareByBoard = {
        {"dsp1", argv[2]}, {"synth", argv[3]}, {"pet", argv[4]},
        {"terminal", argv[5]}, {"radio", argv[6]}, {"motherboard", argv[7]}};
    return Session::embedded(std::move(config));
}

ViewState makeState(Session& session, float aspect = 16.0f / 9.0f) {
    ViewState state = makeDefaultViewState(aspect);
    syncViewState(session.poll(), state);
    return state;
}

daemon::Frame refresh(Session& session, ViewState& state) {
    daemon::Frame frame = session.poll(state.probe);
    syncViewState(frame, state);
    return frame;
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

void step(wyrm::core::InputState& input, WorkbenchInput& controls,
          wyrm::core::Extent2D extent, Session& session, ViewState& state,
          glm::vec2 pixel, float dt = 1.0f / 60.0f) {
    input.setMousePosition(pixel);
    input.beginStep();
    (void)controls.update(input, extent, dt, session, true, state);
}

void click(wyrm::core::InputState& input, WorkbenchInput& controls,
           wyrm::core::Extent2D extent, Session& session, ViewState& state,
           glm::vec2 pixel) {
    input.setMousePosition(pixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
}

void drag(wyrm::core::InputState& input, WorkbenchInput& controls,
          wyrm::core::Extent2D extent, Session& session, ViewState& state,
          glm::vec2 from, glm::vec2 to) {
    input.setMousePosition(from);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setMousePosition(to);
    input.addMouseDelta(to - from);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
}

void finishTransition(wyrm::core::InputState& input, WorkbenchInput& controls,
                      wyrm::core::Extent2D extent, Session& session,
                      ViewState& state) {
    for (int frame = 0; frame < 6; ++frame) {
        input.beginStep();
        (void)controls.update(input, extent, 0.1f, session, true, state);
    }
    (void)refresh(session, state);
}

const sim::Part* findPart(const sim::Layout& layout, std::string_view id) {
    const auto found = std::ranges::find(layout.parts, id, &sim::Part::id);
    return found == layout.parts.end() ? nullptr : &*found;
}

const sim::Board* findBoard(const sim::Layout& layout, std::string_view id) {
    const auto found = std::ranges::find(layout.boards, id, &sim::Board::id);
    return found == layout.boards.end() ? nullptr : &*found;
}

const daemon::PartFrame* findPart(const daemon::Frame& frame, std::string_view id) {
    const auto found = std::ranges::find(frame.parts, id, &daemon::PartFrame::id);
    return found == frame.parts.end() ? nullptr : &*found;
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const std::string pattern =
            (std::filesystem::temp_directory_path() / "bitling-workbench-input-XXXXXX")
                .string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        char* created = ::mkdtemp(name.data());
        require(created != nullptr, "could not create temporary workspace directory");
        path_ = created;
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

std::optional<sim::Pad> padForPin(const sim::Layout& layout, std::string_view board,
                                  Pin pin) {
    const auto found = std::ranges::find_if(layout.padBindings, [board, pin](const auto& binding) {
        return binding.pin.device == board && binding.pin.pin == pin;
    });
    return found == layout.padBindings.end() ? std::nullopt
                                              : std::optional<sim::Pad>(found->pad);
}

glm::vec3 controlWorld(const ViewState& state, const sim::Part& part, float localY) {
    return glm::vec3(state.boards.at(part.board).pose * worldPose(part.transform) *
                     glm::vec4(0, localY, 0, 1));
}

glm::vec3 controlWorldAt(const ViewState& state, const sim::Part& part,
                         float localX, float localY, float localZ) {
    return glm::vec3(state.boards.at(part.board).pose * worldPose(part.transform) *
                     glm::vec4(localX, localY, localZ, 1));
}

void testPickingCameraAndBoardControls(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeState(session, 16.0f / 10.0f);

    require(state.layout.boards.size() == 4 && state.selectedBoard == "m0",
            "default session must select the real four-board M2 bench");
    const sim::Pad expected{"m0", 8, 6};
    const glm::vec2 pixel = screenPoint(state.camera,
                                        WorkbenchInput::padWorld(state, expected), extent);
    const auto hit = WorkbenchInput::pickBoard(state.camera, state, extent, pixel);
    require(hit && hit->pad == expected, "camera ray missed its intended M0 perfboard pad");

    const glm::vec3 oldCamera = state.camera.position;
    input.setMouseButton(wyrm::core::MouseButton::Middle, true);
    input.addMouseDelta({40.0f, 8.0f});
    step(input, controls, extent, session, state, {720.0f, 450.0f});
    require(glm::distance(state.camera.position, oldCamera) > 0.05f,
            "middle drag did not orbit the camera");

    const float beforeZoom = glm::distance(state.camera.position, state.camera.target);
    input.setMouseButton(wyrm::core::MouseButton::Middle, false);
    input.addScroll({0.0f, 1.0f});
    step(input, controls, extent, session, state, {720.0f, 450.0f});
    require(glm::distance(state.camera.position, state.camera.target) < beforeZoom,
            "wheel-up did not zoom toward the bench");

    input.reset();
    controls.resetCamera(state);
    const glm::vec3 oldTarget = state.camera.target;
    input.setMouseButton(wyrm::core::MouseButton::Right, true);
    input.addMouseDelta({24.0f, -9.0f});
    step(input, controls, extent, session, state, {720.0f, 450.0f});
    require(glm::distance(state.camera.target, oldTarget) > 0.001f,
            "right drag did not pan the camera");

    controls.resetCamera(state);
    controls.toggleCaseMode(state);
    require(state.boards.at("m0").caseMode == CaseMode::XRay,
            "case mode did not change on the selected board");
    require(state.boards.at("dsp1").caseMode == CaseMode::On,
            "case mode leaked into another board's shell state");
    controls.nextBoard(state);
    require(state.selectedBoard == "dsp1", "Tab-equivalent selection did not advance to scope");
    controls.toggleCaseMode(state);
    require(state.boards.at("dsp1").caseMode == CaseMode::XRay &&
                state.boards.at("m0").caseMode == CaseMode::XRay,
            "each board retained its independent case mode");

    const bool powered = state.boards.at("synth").powered;
    state.selectedBoard = "synth";
    controls.toggleSelectedPower(session, true, state);
    const daemon::Frame powerFrame = refresh(session, state);
    const auto synth = std::ranges::find(powerFrame.boards, "synth",
                                         &bitling::BoardSnapshot::id);
    require(synth != powerFrame.boards.end() && synth->powered != powered,
            "power action did not update the actual DSP1 simulation board");
}

void testAnimatedBoardMoveFlipAndFocus(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeState(session, 16.0f / 10.0f);
    const sim::Board* original = findBoard(state.layout, "m0");
    require(original != nullptr, "M0 board missing from default layout");
    const float originalY = original->transform.positionMeters.y;

    controls.flipSelectedBoard(true, state);
    require(state.boardTransitioning && state.boards.at("m0").underside,
            "F did not start an underside flip");
    const auto linksBefore = state.layout.connections.size();
    controls.selectTool(Tool::Wire, state);
    require(state.tool == Tool::Hand, "tool selection was accepted during a flip");
    const glm::vec2 pixel = screenPoint(state.camera,
                                        WorkbenchInput::padWorld(state, {"m0", 8, 6}), extent);
    input.setMousePosition(pixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 0.1f, session, true, state);
    require(!state.start && state.layout.connections.size() == linksBefore,
            "mid-flip pointer input changed the circuit");
    const float midHeight = state.boards.at("m0").pose[3].y;
    const float midSweep = 0.205f * std::abs(state.boards.at("m0").pose[2].y);
    require(midHeight - midSweep > 0.02f,
            "rotating board intersected the cutting mat");
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    finishTransition(input, controls, extent, session, state);
    require(state.boards.at("m0").underside &&
                state.boards.at("m0").pose[3].y - 0.176f > 0.20f,
            "settled underside did not leave header/plug working clearance");

    const glm::vec3 beforeDrag = glm::vec3(state.boards.at("m0").pose[3]);
    const glm::vec2 dragFrom = screenPoint(state.camera,
        WorkbenchInput::padWorld(state, {"m0", 9, 6}), extent);
    drag(input, controls, extent, session, state, dragFrom, dragFrom + glm::vec2(56, 26));
    (void)refresh(session, state);
    const glm::vec3 afterDrag = glm::vec3(state.boards.at("m0").pose[3]);
    require(glm::distance(glm::vec2(beforeDrag.x, beforeDrag.z),
                          glm::vec2(afterDrag.x, afterDrag.z)) > 0.04f,
            "board drag did not issue MoveBoard");
    require(afterDrag.y > 0.37f,
            "dragging a flipped board reset its elevated working height");

    controls.flipSelectedBoard(true, state);
    finishTransition(input, controls, extent, session, state);
    require(!state.boards.at("m0").underside &&
                std::abs(state.boards.at("m0").pose[3].y - originalY * 10.0f) < 1e-4f,
            "flip-back drifted from the board's original mounting height");

    state.boards.at("m0").caseMode = CaseMode::On;
    const glm::vec2 focusPixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, {"m0", 9, 6}), extent);
    click(input, controls, extent, session, state, focusPixel);
    click(input, controls, extent, session, state, focusPixel);
    finishTransition(input, controls, extent, session, state);
    require(state.focusedBoard && state.selectedBoard == "m0" &&
                state.boards.at("m0").caseMode == CaseMode::Off &&
                !state.boards.at("m0").underside,
            "double-click did not focus the board, open its case, and leave it top-side up");
    require(std::abs(glm::distance(state.camera.position, state.camera.target) - 0.90f) < 0.02f,
            "double-click did not settle to the focused camera distance");
}

void testWirePlaceSolderWickAndProbeClip(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeState(session, 16.0f / 10.0f);

    controls.flipSelectedBoard(true, state);
    finishTransition(input, controls, extent, session, state);
    controls.selectTool(Tool::Wire, state);
    const sim::Pad wireA{"m0", 0, 0};
    const sim::Pad wireB{"m0", 1, 0};
    const glm::vec2 wireFrom = screenPoint(state.camera, WorkbenchInput::padWorld(state, wireA), extent);
    const glm::vec2 wireTo = screenPoint(state.camera, WorkbenchInput::padWorld(state, wireB), extent);
    drag(input, controls, extent, session, state, wireFrom, wireTo);
    daemon::Frame frame = refresh(session, state);
    const auto hasWire = [&state, &wireA, &wireB] {
        return std::ranges::any_of(state.layout.connections, [&wireA, &wireB](const auto& connection) {
            return connection.kind == ConnectionKind::Wire && connection.a.pad && connection.b.pad &&
                   ((*connection.a.pad == wireA && *connection.b.pad == wireB) ||
                    (*connection.a.pad == wireB && *connection.b.pad == wireA));
        });
    };
    require(hasWire(), "Wire drag did not add a real Desk connection (notice: " +
                           state.notice + ", assembly: " +
                           state.boards.at("m0").assembly + ")");
    drag(input, controls, extent, session, state, wireTo, wireFrom);
    frame = refresh(session, state);
    require(!hasWire(), "Wire drag did not remove the selected cable");

    controls.flipSelectedBoard(true, state);
    finishTransition(input, controls, extent, session, state);
    controls.selectTool(Tool::Place, state);
    state.placeKind = "led";
    const glm::vec2 placePixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, {"m0", 1, 2}), extent);
    click(input, controls, extent, session, state, placePixel);
    frame = refresh(session, state);
    const auto placed = std::ranges::find_if(state.layout.parts, [](const sim::Part& part) {
        return part.kind == "led" && part.board == "m0" && !part.fixed &&
               part.id != "led-m0";
    });
    require(placed != state.layout.parts.end(), "Place click did not create a real LED component");
    const std::string placedId = placed->id;
    const auto lead = std::ranges::find_if(state.layout.padBindings, [&placedId](const auto& binding) {
        return binding.ownerId == placedId;
    });
    require(lead != state.layout.padBindings.end(), "placed component leads were not bound to Desk");
    const sim::Pad componentPad = lead->pad;

    controls.flipSelectedBoard(true, state);
    finishTransition(input, controls, extent, session, state);
    controls.selectTool(Tool::Iron, state);
    const glm::vec2 solderPixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, componentPad), extent);
    click(input, controls, extent, session, state, solderPixel);
    frame = refresh(session, state);
    require(std::ranges::any_of(state.layout.solderPads, [&componentPad](const auto& solder) {
                return solder.pad == componentPad;
            }),
            "Iron click did not create a solder joint for the placed lead");
    controls.selectTool(Tool::Wick, state);
    click(input, controls, extent, session, state, solderPixel);
    frame = refresh(session, state);
    require(std::ranges::none_of(state.layout.solderPads, [&componentPad](const auto& solder) {
                return solder.pad == componentPad;
            }),
            "Wick click did not remove the solder joint");

    controls.selectTool(Tool::Iron, state);
    const sim::Pad traceA{"m0", 0, 1};
    const sim::Pad traceB{"m0", 1, 1};
    const glm::vec2 traceFrom = screenPoint(state.camera, WorkbenchInput::padWorld(state, traceA), extent);
    const glm::vec2 traceTo = screenPoint(state.camera, WorkbenchInput::padWorld(state, traceB), extent);
    drag(input, controls, extent, session, state, traceFrom, traceTo);
    frame = refresh(session, state);
    const auto hasTrace = [&state, &traceA, &traceB] {
        return std::ranges::any_of(state.layout.connections, [&traceA, &traceB](const auto& connection) {
            return connection.kind == ConnectionKind::Solder && connection.a.pad && connection.b.pad &&
                   ((*connection.a.pad == traceA && *connection.b.pad == traceB) ||
                    (*connection.a.pad == traceB && *connection.b.pad == traceA));
        });
    };
    require(hasTrace(), "Iron drag did not create a real solder trace");
    controls.selectTool(Tool::Wick, state);
    click(input, controls, extent, session, state, traceFrom);
    (void)refresh(session, state);
    require(!hasTrace(), "Wick click did not remove the selected solder trace");

    controls.setRemoveArmed(true, state);
    click(input, controls, extent, session, state, solderPixel);
    frame = refresh(session, state);
    require(!controls.removeArmed() &&
                findPart(state.layout, placedId) == nullptr &&
                std::ranges::none_of(state.layout.padBindings,
                    [&placedId](const sim::PadBinding& binding) {
                        return binding.ownerId == placedId;
                    }),
            "one-shot Remove did not delete the selected placed component and its leads");

    controls.flipSelectedBoard(true, state);
    finishTransition(input, controls, extent, session, state);
    controls.selectTool(Tool::Place, state);
    state.placeKind = "led";
    const glm::vec2 replacementPixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, {"m0", 5, 3}), extent);
    click(input, controls, extent, session, state, replacementPixel);
    frame = refresh(session, state);
    require(std::ranges::any_of(state.layout.parts, [&placedId](const sim::Part& part) {
                return part.id != placedId && part.kind == "led" &&
                       part.board == "m0" && !part.fixed;
            }),
            "replacing a removed component did not create a new simulated part");

    const auto adc = WorkbenchInput::scopeAdcPad(state.layout);
    const auto gpio0 = padForPin(state.layout, "m0", Pin::Gpio0);
    require(adc && adc->board == "dsp1" && gpio0,
            "scope ADC0 and M0 GPIO0 physical pads are both mapped");
    controls.selectTool(Tool::Probe, state);
    const glm::vec2 adcPixel = screenPoint(state.camera, WorkbenchInput::padWorld(state, *adc), extent);
    const glm::vec2 gpioPixel = screenPoint(state.camera, WorkbenchInput::padWorld(state, *gpio0), extent);
    drag(input, controls, extent, session, state, adcPixel, gpioPixel);
    frame = refresh(session, state);
    require(state.probe == gpio0 && std::ranges::any_of(
                state.layout.connections, [&adc, &gpio0](const auto& connection) {
                    return connection.kind == ConnectionKind::Wire && connection.a.pad &&
                           connection.b.pad &&
                           ((*connection.a.pad == *adc && *connection.b.pad == *gpio0) ||
                            (*connection.b.pad == *adc && *connection.a.pad == *gpio0));
                }),
            "Probe drag did not physically clip scope ADC0 onto the M0 GPIO0 net");
    session.advance(400, {.elapsedSeconds = 1, .unixEpochSeconds = 1'700'000'000});
    frame = refresh(session, state);
    require(frame.probe && frame.probe->pad == *gpio0 && frame.probe->pin &&
                !frame.probe->pin->floating,
            "clipped probe did not report the real target net voltage");
}

void testRaisedPetButtonAndAnalogPot(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeState(session, 16.0f / 10.0f);

    const sim::Part* button = findPart(state.layout, "button-feed");
    require(button != nullptr, "pet preset did not install its feed button");
    controls.selectTool(Tool::Hand, state);
    const glm::vec2 buttonPixel = screenPoint(state.camera, controlWorld(state, *button, 0.142f), extent);
    input.setMousePosition(buttonPixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    daemon::Frame frame = refresh(session, state);
    const daemon::PartFrame* pressed = findPart(frame, "button-feed");
    require(pressed && pressed->button && pressed->button->pressed,
            "raised 3D pet button cap did not press its real Desk input");
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    const daemon::PartFrame* released = findPart(frame, "button-feed");
    require(released && released->button && !released->button->pressed,
            "pet button release did not reach Desk");

    const sim::Part* pot = findPart(state.layout, "pot-pitch");
    require(pot != nullptr, "synth preset did not install its analog pitch pot");
    const float start = pot->normalizedValue;
    const glm::vec2 potPixel = screenPoint(state.camera, controlWorld(state, *pot, 0.186f), extent);
    drag(input, controls, extent, session, state, potPixel, potPixel + glm::vec2(-72.0f, 0.0f));
    frame = refresh(session, state);
    const sim::Part* changedPot = findPart(state.layout, "pot-pitch");
    const daemon::PartFrame* potFrame = findPart(frame, "pot-pitch");
    require(changedPot && changedPot->normalizedValue > start + 0.1f &&
                potFrame && potFrame->knob && potFrame->knob->position > start + 0.1f,
            "dragging the 3D pot changed the real analog value and visible knob snapshot");
}

void testLivingKeyboardAndRadioPots(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeLivingSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 10.0f, true);
    daemon::Frame frame = session.poll();
    syncViewState(frame, state);
    state.selectedBoard = "terminal";
    require(state.layout.boards.size() == 6,
            "LivingDesk interaction test must use its six-board preset");

    const sim::Part* keyboard = findPart(state.layout, "keyboard-terminal");
    require(keyboard && keyboard->board == "terminal",
            "terminal keyboard part missing from LivingDesk");
    const unsigned row = 1;
    const unsigned column = 0; // Q
    const float keyX = (static_cast<float>(column) - 4.5f) * 0.0455f;
    const float keyZ = (static_cast<float>(row) - 1.5f) * 0.035f;
    const glm::vec3 keyWorld = glm::vec3(
        state.boards.at("terminal").pose * worldPose(keyboard->transform) *
        glm::vec4(keyX, 0.133f, keyZ, 1.0f));
    const glm::vec2 keyPixel = screenPoint(state.camera, keyWorld, extent);
    controls.selectTool(Tool::Hand, state);
    input.setMousePosition(keyPixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    const daemon::PartFrame* keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && keyFrame->keyboard->keys[10],
            "3D ray click did not hold the physical row-major Q key");
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && keyFrame->keyboard->keys[10],
            "a one-frame key-cap tap was released before the guest could scan it");
    for (int tick = 0; tick < 3; ++tick) {
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    }
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && !keyFrame->keyboard->keys[10],
            "deferred 3D key-cap release did not reach the terminal");

    controls.setKeyboardFocus(true, session, true, state);
    require(controls.keyboardFocused(), "F1-equivalent keyboard focus was not enabled");
    const glm::mat4 terminalPose = state.boards.at("terminal").pose;
    input.setKey(wyrm::core::Key::H, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && keyFrame->keyboard->keys[25],
            "host H key did not reach the focused terminal matrix");
    require(state.tool == Tool::Hand &&
                glm::distance(glm::vec3(terminalPose[1]), glm::vec3(state.boards.at("terminal").pose[1])) < 1e-5f,
            "focused host typing triggered bench tool/flip shortcuts");
    input.setKey(wyrm::core::Key::H, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && keyFrame->keyboard->keys[25],
            "a one-frame host key tap was released before the guest could scan it");
    for (int tick = 0; tick < 3; ++tick) {
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    }
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && !keyFrame->keyboard->keys[25],
            "deferred host H key release did not reach the keyboard matrix");

    input.setKey(wyrm::core::Key::Enter, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && keyFrame->keyboard->keys[39],
            "host Enter did not reach the terminal return key");
    input.setKey(wyrm::core::Key::Enter, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && keyFrame->keyboard->keys[39],
            "a one-frame host Enter tap was released before the guest could scan it");
    for (int tick = 0; tick < 3; ++tick) {
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    }
    frame = refresh(session, state);
    keyFrame = findPart(frame, keyboard->id);
    require(keyFrame && keyFrame->keyboard && !keyFrame->keyboard->keys[39],
            "deferred host Enter release did not reach the terminal matrix");

    input.setKey(wyrm::core::Key::F, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    require(!state.boards.at("terminal").underside,
            "focused terminal typing invoked the F board-flip shortcut");
    input.setKey(wyrm::core::Key::F, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setKey(wyrm::core::Key::Escape, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    require(!controls.keyboardFocused(),
            "Escape did not exit terminal typing focus");

    for (const std::string_view id : {"pot-radio-volume", "pot-radio-tune"}) {
        const sim::Part* pot = findPart(state.layout, id);
        require(pot && pot->board == "radio", "radio analog pot is missing");
        const float start = pot->normalizedValue;
        const glm::vec2 potPixel =
            screenPoint(state.camera, controlWorld(state, *pot, 0.186f), extent);
        drag(input, controls, extent, session, state, potPixel,
             potPixel + glm::vec2(-45.0f, 0.0f));
        frame = refresh(session, state);
        const sim::Part* moved = findPart(state.layout, id);
        const daemon::PartFrame* knob = findPart(frame, id);
        require(moved && moved->normalizedValue > start + 0.1f &&
                    knob && knob->knob && knob->knob->position > start + 0.1f,
                std::string(id) + " drag did not change its real analog input");
    }
}

void testCatalogControlsWideBoardAndChannels(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeLivingSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;

    sim::Board wideBoard;
    wideBoard.id = "workbench-36x24";
    wideBoard.chip = Chip::M0;
    wideBoard.substrateAsset = "perfboard_36x24";
    wideBoard.gridWidth = 36;
    wideBoard.gridHeight = 24;
    wideBoard.transform.positionMeters = {0.82F, 0.0075F, 0.10F};
    require(session.apply(daemon::AddBoard{wideBoard}).applied,
            "could not add the supported 36x24 perfboard");

    ViewState state = makeDefaultViewState(16.0f / 10.0f, true);
    daemon::Frame frame = session.poll();
    syncViewState(frame, state);
    state.selectedBoard = wideBoard.id;
    const sim::Board* board = findBoard(state.layout, wideBoard.id);
    require(board && board->gridWidth == 36 && board->gridHeight == 24,
            "36x24 layout dimensions were not retained");
    const std::string initialPart = state.placeKind;
    input.setKey(wyrm::core::Key::LeftControl, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setKey(wyrm::core::Key::N, true, wyrm::core::Modifier::Control);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    require(state.placeKind == initialPart,
            "Ctrl+N unexpectedly triggered the unmodified next-part shortcut");
    input.setKey(wyrm::core::Key::N, false);
    input.setKey(wyrm::core::Key::LeftControl, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    const sim::Pad farPad{wideBoard.id, 35, 23};
    const glm::vec2 farPixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, farPad), extent);
    const auto farHit = WorkbenchInput::pickBoard(state.camera, state, extent, farPixel);
    require(farHit && farHit->pad == farPad,
            "grid ray picking did not reach the far edge of a 36x24 board");

    const auto greenLeads = Session::partLeadOffsets("led_green");
    require(!greenLeads.empty() &&
                (std::abs(greenLeads.front().xHoles -
                          std::round(greenLeads.front().xHoles)) > 1e-3F ||
                 std::abs(greenLeads.front().zHoles -
                          std::round(greenLeads.front().zHoles)) > 1e-3F),
            "catalog LED fixture must include a half-grid physical lead");
    controls.selectTool(Tool::Place, state);
    controls.selectPart("led_green", state);
    const sim::Pad ledPad{wideBoard.id, 8, 20};
    const glm::vec2 ledPixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, ledPad), extent);
    step(input, controls, extent, session, state, ledPixel);
    require(state.previewComponent.has_value(),
            "selected catalog part did not show a placement preview");
    const sim::Transform previewTransform = state.previewComponent->transform;
    click(input, controls, extent, session, state, ledPixel);
    frame = refresh(session, state);
    const auto placedLed = std::ranges::find_if(state.layout.parts, [&wideBoard](const sim::Part& part) {
        return part.kind == "led_green" && part.board == wideBoard.id && !part.fixed;
    });
    require(placedLed != state.layout.parts.end(),
            "catalog selection did not place the green LED on the wide board");
    require(glm::distance(glm::vec3(placedLed->transform.positionMeters.x,
                                    placedLed->transform.positionMeters.y,
                                    placedLed->transform.positionMeters.z),
                          glm::vec3(previewTransform.positionMeters.x,
                                    previewTransform.positionMeters.y,
                                    previewTransform.positionMeters.z)) < 1e-6F &&
                placedLed->transform.rotationRadians == previewTransform.rotationRadians,
            "preview and committed placement did not share the same footprint snap");
    const auto snappedLead = std::ranges::find_if(
        state.layout.padBindings, [&placedLed](const sim::PadBinding& binding) {
            return binding.ownerId == placedLed->id &&
                   binding.pin.pin == Session::partLeadOffsets("led_green").front().pin;
        });
    require(snappedLead != state.layout.padBindings.end() &&
                snappedLead->pad == ledPad,
            "fractional-footprint first lead did not snap to the clicked grid hole");

    const auto mcuLeads = Session::partLeadOffsets("BL-M0");
    require(mcuLeads.size() == 20 &&
                std::ranges::all_of(mcuLeads, [](const sim::PartLeadOffset& lead) {
                    return lead.boardSignal && lead.deviceSuffix.empty();
                }),
            "BL-M0 catalog offsets must map its 20 physical leads to this Board CPU");
    const sim::Pad mcuPinPad{wideBoard.id, 18, 12};
    controls.selectPart("BL-M0", state);
    const glm::vec2 mcuPixel = screenPoint(
        state.camera, WorkbenchInput::padWorld(state, mcuPinPad), extent);
    click(input, controls, extent, session, state, mcuPixel);
    frame = refresh(session, state);
    const auto placedMcu = std::ranges::find_if(
        state.layout.parts, [&wideBoard](const sim::Part& part) {
            return part.kind == "BL-M0" && part.board == wideBoard.id;
        });
    require(placedMcu != state.layout.parts.end(),
            "matching physical M0 package did not install on a blank M0 board");
    const auto firstMcuLead = std::ranges::find_if(
        state.layout.padBindings,
        [&placedMcu, &mcuLeads, &wideBoard](const sim::PadBinding& binding) {
            return binding.ownerId == placedMcu->id &&
                   binding.pin.device == wideBoard.id &&
                   binding.pin.pin == mcuLeads.front().pin;
        });
    const auto mcuLeadCount = std::ranges::count_if(
        state.layout.padBindings, [&placedMcu](const sim::PadBinding& binding) {
            return binding.ownerId == placedMcu->id;
        });
    require(firstMcuLead != state.layout.padBindings.end() &&
                firstMcuLead->pad == mcuPinPad && mcuLeadCount == 20,
            "MCU package pins did not bind through the same grid-snapped catalog offsets");

    const auto place = [&](std::string_view kind, sim::Pad pad) {
        controls.selectPart(kind, state);
        const glm::vec2 pixel = screenPoint(
            state.camera, WorkbenchInput::padWorld(state, pad), extent);
        click(input, controls, extent, session, state, pixel);
        (void)refresh(session, state);
        const auto found = std::ranges::find_if(
            state.layout.parts, [kind, &wideBoard](const sim::Part& part) {
                return part.kind == kind && part.board == wideBoard.id && !part.fixed;
            });
        require(found != state.layout.parts.end(),
                std::string("catalog placement failed for ") + std::string(kind));
        return found->id;
    };
    const std::string toggleId = place("toggle", {wideBoard.id, 4, 5});
    const std::string regulatorId = place("regulator", {wideBoard.id, 25, 5});
    const std::string encoderId = place("encoder", {wideBoard.id, 25, 18});
    (void)place("pot", {wideBoard.id, 4, 18});

    controls.selectTool(Tool::Hand, state);
    const sim::Part* toggle = findPart(state.layout, toggleId);
    require(toggle != nullptr, "placed toggle disappeared from the layout");
    const bool toggleOn = toggle->normalizedValue >= 0.5F;
    glm::vec2 switchPixel = screenPoint(
        state.camera, controlWorldAt(state, *toggle, toggleOn ? 0.019F : -0.019F,
                                     0.164F, 0.0F), extent);
    click(input, controls, extent, session, state, switchPixel);
    frame = refresh(session, state);
    toggle = findPart(state.layout, toggleId);
    require(toggle && (toggle->normalizedValue >= 0.5F) != toggleOn,
            "projected toggle cap did not change the real switch state (notice: " +
                state.notice + ", value: " +
                (toggle ? std::to_string(toggle->normalizedValue) : "missing") + ")");
    switchPixel = screenPoint(
        state.camera, controlWorldAt(state, *toggle,
                                     toggleOn ? -0.019F : 0.019F,
                                     0.164F, 0.0F), extent);
    click(input, controls, extent, session, state, switchPixel);
    frame = refresh(session, state);
    toggle = findPart(state.layout, toggleId);
    require(toggle && (toggle->normalizedValue >= 0.5F) == toggleOn,
            "projected toggle cap could not restore its original switch state");

    require(session.apply(daemon::SetSwitch{regulatorId, true}).applied,
            "could not initialize the physical regulator in its enabled state");
    session.advance(64, {.elapsedSeconds = 0, .unixEpochSeconds = 1'700'000'000});
    frame = refresh(session, state);
    const sim::Part* regulator = findPart(state.layout, regulatorId);
    const daemon::PartFrame* regulatorFrame = findPart(frame, regulatorId);
    require(regulator && regulator->normalizedValue >= 0.5F &&
                regulatorFrame && regulatorFrame->regulator &&
                !regulatorFrame->regulator->five_volt.floating &&
                !regulatorFrame->regulator->three_volt3.floating,
            "enabled regulator did not expose both real output rails");
    const glm::vec2 regulatorPixel = screenPoint(
        state.camera, controlWorldAt(state, *regulator,
                                     0.0122F,
                                     0.0743F, 0.0298F), extent);
    click(input, controls, extent, session, state, regulatorPixel);
    session.advance(64, {.elapsedSeconds = 0, .unixEpochSeconds = 1'700'000'000});
    frame = refresh(session, state);
    regulatorFrame = findPart(frame, regulatorId);
    regulator = findPart(state.layout, regulatorId);
    require(regulator && regulator->normalizedValue < 0.5F &&
                regulatorFrame && regulatorFrame->regulator &&
                regulatorFrame->regulator->five_volt.floating &&
                regulatorFrame->regulator->three_volt3.floating,
            "real regulator switch did not disable both outputs to Hi-Z");
    const glm::vec2 regulatorOffPixel = screenPoint(
        state.camera, controlWorldAt(state, *regulator, -0.0122F,
                                     0.0743F, 0.0298F), extent);
    click(input, controls, extent, session, state, regulatorOffPixel);
    session.advance(64, {.elapsedSeconds = 0, .unixEpochSeconds = 1'700'000'000});
    frame = refresh(session, state);
    regulatorFrame = findPart(frame, regulatorId);
    regulator = findPart(state.layout, regulatorId);
    require(regulator && regulator->normalizedValue >= 0.5F &&
                regulatorFrame && regulatorFrame->regulator &&
                !regulatorFrame->regulator->five_volt.floating &&
                !regulatorFrame->regulator->three_volt3.floating &&
                std::abs(regulatorFrame->regulator->five_volt.voltage - 5.0F) < 0.05F &&
                std::abs(regulatorFrame->regulator->three_volt3.voltage - 3.3F) < 0.05F,
            "enabled regulator did not produce real 5 V and 3.3 V snapshots");

    const sim::Part* encoder = findPart(state.layout, encoderId);
    require(encoder != nullptr, "placed encoder disappeared from the layout");
    const float encoderStart = encoder->normalizedValue;
    const glm::vec2 encoderPixel = screenPoint(
        state.camera, controlWorld(state, *encoder, 0.1565F), extent);
    drag(input, controls, extent, session, state, encoderPixel,
         encoderPixel + glm::vec2(24.0F, 0.0F));
    frame = refresh(session, state);
    encoder = findPart(state.layout, encoderId);
    require(encoder && std::abs(encoder->normalizedValue - encoderStart) > 0.01F,
            "dragging the 3D encoder did not rotate the real device by detents");

    require(Session::validChannelName("测试 Pair A") &&
                !Session::validChannelName("   "),
            "channel validator did not accept UTF-8 names and reject whitespace-only names");
    controls.selectEntangledChannel("测试 Pair A", state);
    const std::string entangledId = place("entangled_pin", {wideBoard.id, 16, 6});
    frame = refresh(session, state);
    const sim::Part* entangled = findPart(state.layout, entangledId);
    require(entangled && entangled->channelId == "测试 Pair A" &&
                std::ranges::find(frame.namedChannels, std::string{"测试 Pair A"}) !=
                    frame.namedChannels.end(),
            "selected UTF-8 channel was not persisted on the entangled pin");
    require(controls.entangledChannel() == "测试 Pair A",
            "channel selection did not remain available for paired placement");
}

void testFocusResetAndGracefulRelease(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    Session session = makeLivingSession(argv);
    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 10.0f, true);
    daemon::Frame frame = session.poll();
    syncViewState(frame, state);
    state.selectedBoard = "terminal";

    controls.setKeyboardFocus(true, session, true, state);
    input.setKey(wyrm::core::Key::H, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    const daemon::PartFrame* keyboard = findPart(frame, "keyboard-terminal");
    require(keyboard && keyboard->keyboard && keyboard->keyboard->keys[25],
            "focused terminal H key was not held before focus loss");

    const sim::Part* button = findPart(state.layout, "button-feed");
    require(button != nullptr, "LivingDesk pet feed button is missing");
    const glm::vec2 buttonPixel =
        screenPoint(state.camera, controlWorld(state, *button, 0.142f), extent);
    input.setMousePosition(buttonPixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    const daemon::PartFrame* buttonFrame = findPart(frame, "button-feed");
    require(buttonFrame && buttonFrame->button && buttonFrame->button->pressed,
            "pet button was not held before focus loss");

    // Wyrm reports focus loss through cancellation, without ordinary release edges.
    input.cancel();
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyboard = findPart(frame, "keyboard-terminal");
    buttonFrame = findPart(frame, "button-feed");
    require(keyboard && keyboard->keyboard && !keyboard->keyboard->keys[25] &&
                buttonFrame && buttonFrame->button && !buttonFrame->button->pressed &&
                controls.keyboardFocused(),
            "Wyrm input cancellation did not release controls while preserving terminal focus");

    input.setKey(wyrm::core::Key::H, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setKey(wyrm::core::Key::H, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    keyboard = findPart(frame, "keyboard-terminal");
    require(keyboard && keyboard->keyboard && keyboard->keyboard->keys[25],
            "a short host tap was not held pending the minimum guest scan interval");
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    controls.releaseHeldInputs(session, state);
    frame = refresh(session, state);
    keyboard = findPart(frame, "keyboard-terminal");
    buttonFrame = findPart(frame, "button-feed");
    require(keyboard && keyboard->keyboard && !keyboard->keyboard->keys[25] &&
                buttonFrame && buttonFrame->button && !buttonFrame->button->pressed &&
                !controls.keyboardFocused(),
            "graceful close release did not clear live terminal key/button state");

    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    input.setMousePosition(buttonPixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    buttonFrame = findPart(frame, "button-feed");
    require(buttonFrame && buttonFrame->button && buttonFrame->button->pressed,
            "could not press the button before InputState cancellation");
    input.cancel();
    input.beginStep();
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
    frame = refresh(session, state);
    buttonFrame = findPart(frame, "button-feed");
    require(buttonFrame && buttonFrame->button && !buttonFrame->button->pressed,
            "InputState cancellation left a physical button stuck down");
}

void testSocketFocusResetAndGracefulRelease(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    TemporaryDirectory temporary;
    daemon::Workspace workspace(temporary.path() / "workspace");
    daemon::WorkspaceOptions options;
    options.living = true;
    options.firmwareDirectory = std::filesystem::path(argv[1]).parent_path();
    workspace.load(std::move(options));
    daemon::IpcServer server(workspace, temporary.path() / "workbench.sock");
    server.start();

    {
        Session session = Session::socket(server.socketPath());
        WorkbenchInput controls;
        wyrm::core::InputState input;
        ViewState state = makeDefaultViewState(16.0f / 10.0f, true);
        daemon::Frame frame = session.poll();
        syncViewState(frame, state);
        state.selectedBoard = "terminal";

        controls.setKeyboardFocus(true, session, true, state);
        input.setKey(wyrm::core::Key::H, true);
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
        frame = session.poll();
        const daemon::PartFrame* keyboard = findPart(frame, "keyboard-terminal");
        require(keyboard && keyboard->keyboard && keyboard->keyboard->keys[25],
                "socket Session did not relay terminal H key-down");

        const sim::Part* button = findPart(state.layout, "button-feed");
        require(button != nullptr, "LivingDesk socket workspace lacks the pet button");
        const glm::vec2 buttonPixel =
            screenPoint(state.camera, controlWorld(state, *button, 0.142f), extent);
        input.setMousePosition(buttonPixel);
        input.setMouseButton(wyrm::core::MouseButton::Left, true);
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
        frame = session.poll();
        const daemon::PartFrame* buttonFrame = findPart(frame, "button-feed");
        require(buttonFrame && buttonFrame->button && buttonFrame->button->pressed,
                "socket Session did not relay the pet button-down");

        input.cancel();
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
        frame = session.poll();
        keyboard = findPart(frame, "keyboard-terminal");
        buttonFrame = findPart(frame, "button-feed");
        require(keyboard && keyboard->keyboard && !keyboard->keyboard->keys[25] &&
                    buttonFrame && buttonFrame->button && !buttonFrame->button->pressed &&
                    controls.keyboardFocused(),
                "focus-loss cancellation did not release socket inputs or preserve terminal focus");

        input.setKey(wyrm::core::Key::H, true);
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
        input.setKey(wyrm::core::Key::H, false);
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
        frame = session.poll();
        keyboard = findPart(frame, "keyboard-terminal");
        require(keyboard && keyboard->keyboard && keyboard->keyboard->keys[25],
                "socket tap was not held pending the minimum guest scan interval");
        input.setMouseButton(wyrm::core::MouseButton::Left, true);
        input.beginStep();
        (void)controls.update(input, extent, 1.0f / 60.0f, session, true, state);
        controls.releaseHeldInputs(session, state);
        frame = session.poll();
        keyboard = findPart(frame, "keyboard-terminal");
        buttonFrame = findPart(frame, "button-feed");
        require(keyboard && keyboard->keyboard && !keyboard->keyboard->keys[25] &&
                    buttonFrame && buttonFrame->button && !buttonFrame->button->pressed,
                "graceful socket-client shutdown did not release live key/button inputs");
    }
    server.stop();
}

void testLivingHostKeyboardHelpSequence(char** argv) {
    constexpr wyrm::core::Extent2D extent{1440, 900};
    constexpr TimeInput time{
        .elapsedSeconds = 12, .unixEpochSeconds = 1'700'000'000};
    Session session = makeLivingSession(argv);
    session.advance(450, time);

    WorkbenchInput controls;
    wyrm::core::InputState input;
    ViewState state = makeDefaultViewState(16.0f / 10.0f, true);
    daemon::Frame frame = session.poll();
    syncViewState(frame, state);
    state.selectedBoard = "terminal";
    controls.setKeyboardFocus(true, session, true, state);

    const daemon::PartFrame* terminalDisplay = findPart(frame, "terminal-display");
    require(terminalDisplay && terminalDisplay->panel,
            "terminal guest panel did not boot before host typing");
    const auto bootScreen = terminalDisplay->panel->framebuffer;
    const auto bootFrames = terminalDisplay->panel->frame_count;

    constexpr std::array<std::pair<wyrm::core::Key, unsigned>, 5> helpKeys{{
        {wyrm::core::Key::H, 25},
        {wyrm::core::Key::E, 12},
        {wyrm::core::Key::L, 28},
        {wyrm::core::Key::P, 19},
        {wyrm::core::Key::Enter, 39},
    }};
    for (const auto& [key, index] : helpKeys) {
        input.setKey(key, true);
        input.beginStep();
        (void)controls.update(input, extent, 0.10f, session, true, state);
        require(controls.keyboardFocused(),
                "host typing unexpectedly exited terminal focus");
        session.advance(225, time); // 150 ms held: let the guest scan the matrix.

        input.setKey(key, false);
        input.beginStep();
        (void)controls.update(input, extent, 0.05f, session, true, state);
        require(controls.keyboardFocused(),
                "host key release triggered a Workbench shortcut");
        session.advance(75, time); // 50 ms gap, matching the guest's 5-key/s cadence.

        frame = refresh(session, state);
        const daemon::PartFrame* keyboard = findPart(frame, "keyboard-terminal");
        require(keyboard && keyboard->keyboard &&
                    !keyboard->keyboard->keys[index],
                "a consecutive host key remained held after its release");
    }

    frame = refresh(session, state);
    terminalDisplay = findPart(frame, "terminal-display");
    require(terminalDisplay && terminalDisplay->panel &&
                terminalDisplay->panel->frame_count > bootFrames &&
                terminalDisplay->panel->framebuffer != bootScreen,
            "realistic host HELP+Enter sequence did not update the guest terminal panel");
}

} // namespace

int main(int argc, char** argv) try {
    require(argc == 8,
            "expected uart.elf scope.elf synth.elf pet.elf terminal.elf radio.elf motherboard.elf");
    testPickingCameraAndBoardControls(argv);
    testAnimatedBoardMoveFlipAndFocus(argv);
    testWirePlaceSolderWickAndProbeClip(argv);
    testRaisedPetButtonAndAnalogPot(argv);
    testLivingKeyboardAndRadioPots(argv);
    testCatalogControlsWideBoardAndChannels(argv);
    testFocusResetAndGracefulRelease(argv);
    testSocketFocusResetAndGracefulRelease(argv);
    testLivingHostKeyboardHelpSequence(argv);
    std::cout << "workbench M3 input/session interactions passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench input test: " << error.what() << '\n';
    return 1;
}
