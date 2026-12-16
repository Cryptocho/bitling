#include "workbench/interaction.hpp"
#include "workbench/session.hpp"
#include "workbench/workbench.hpp"

#include <wyrm/core/input.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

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
    require(hasWire(), "Wire drag did not add a real Desk connection");
    drag(input, controls, extent, session, state, wireTo, wireFrom);
    frame = refresh(session, state);
    require(!hasWire(), "Wire drag did not remove the selected cable");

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
    testLivingHostKeyboardHelpSequence(argv);
    std::cout << "workbench M2 input/session interactions passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench input test: " << error.what() << '\n';
    return 1;
}
