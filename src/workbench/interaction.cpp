#include "interaction.hpp"

#include <wyrm/core/geometry.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace bitling::workbench {
namespace {

constexpr float kGridPitch = 0.0254f;
constexpr float kBoardWidth = 0.56f;
constexpr float kBoardDepth = 0.41f;
constexpr float kBoardTopY = 0.0f;
constexpr float kBoardBottomY = -0.016f;
constexpr float kBoardSweepHalfDepth = kBoardDepth * 0.5f;
constexpr float kFlippedPlugClearance = 0.32f;
constexpr float kPointerDragPixels = 4.0f;
constexpr float kDoubleClickSeconds = 0.32f;
constexpr float kDoubleClickPixels = 7.0f;

glm::vec3 matrixPosition(const glm::mat4& transform) {
    return glm::vec3(transform[3]);
}

glm::mat4 boardTransform(glm::vec3 position, float angle) {
    glm::mat4 transform = glm::translate(glm::mat4(1.0f), position);
    return glm::rotate(transform, angle, glm::vec3(1, 0, 0));
}

float easeInOut(float t) {
    return t * t * (3.0f - 2.0f * t);
}

float boardBaseHeight(std::uint8_t board) {
    return board == kM0BoardIndex ? 0.06f : 0.075f;
}

float boardFlipLift(float angle) {
    const float progress = std::clamp(angle / glm::pi<float>(), 0.0f, 1.0f);
    return kBoardSweepHalfDepth * std::abs(std::sin(angle)) +
           kFlippedPlugClearance * progress;
}

float gridX(const BoardHit& hit) {
    return hit.localPoint.x / kGridPitch + 9.5f;
}

float gridZ(const BoardHit& hit) {
    return hit.localPoint.z / kGridPitch + 6.5f;
}

glm::vec3 cameraForward(const wyrm::render3d::Camera& camera) {
    return glm::normalize(camera.target - camera.position);
}

void updateComponentPreview(const BoardHit& hit, ViewState& state, std::uint8_t rotation) {
    GridPoint center{};
    const bool oddRotation = rotation % 2U != 0U;
    if (state.placeKind == "led") {
        if (oddRotation) {
            center.x = std::round(gridX(hit));
            center.z = std::round(gridZ(hit) - 0.5f) + 0.5f;
        } else {
            center.x = std::round(gridX(hit) - 0.5f) + 0.5f;
            center.z = std::round(gridZ(hit));
        }
    } else {
        center.x = std::round(gridX(hit));
        center.z = std::round(gridZ(hit));
    }
    state.previewComponent = ComponentPlacement{
        "preview", state.placeKind, hit.pad.board, center, rotation, false, false};
}

} // namespace

std::optional<BoardHit> WorkbenchInput::pickBoard(
    const wyrm::render3d::Camera& camera,
    const std::array<glm::mat4, kBoardCount>& boards,
    const std::array<bool, kBoardCount>& underside,
    wyrm::core::Extent2D viewport, glm::vec2 pixel) {
    if (viewport.empty()) {
        return std::nullopt;
    }
    const auto ray = camera.screenPointToRay(pixel, viewport);
    std::optional<BoardHit> closest;
    for (std::uint8_t board = 0; board < kBoardCount; ++board) {
        const glm::mat4 inverse = glm::inverse(boards[board]);
        const glm::vec3 localOrigin = glm::vec3(inverse * glm::vec4(ray.origin, 1.0f));
        const glm::vec3 localDirection = glm::vec3(inverse * glm::vec4(ray.direction, 0.0f));
        if (std::abs(localDirection.y) < 1e-6f) {
            continue;
        }
        const float surfaceY = underside[board] ? kBoardBottomY : kBoardTopY;
        const float distance = (surfaceY - localOrigin.y) / localDirection.y;
        if (distance < 0.0f || (closest && distance >= closest->distance)) {
            continue;
        }
        const glm::vec3 localPoint = localOrigin + distance * localDirection;
        if (std::abs(localPoint.x) > kBoardWidth * 0.5f ||
            std::abs(localPoint.z) > kBoardDepth * 0.5f) {
            continue;
        }
        const int x = std::clamp(static_cast<int>(std::lround(localPoint.x / kGridPitch + 9.5f)),
                                 0, 19);
        const int z = std::clamp(static_cast<int>(std::lround(localPoint.z / kGridPitch + 6.5f)),
                                 0, 13);
        const glm::vec3 worldPoint = glm::vec3(boards[board] * glm::vec4(localPoint, 1.0f));
        closest = BoardHit{{board, x, z}, localPoint, worldPoint, distance};
    }
    return closest;
}

glm::vec3 WorkbenchInput::padWorld(const ViewState& state, Pad pad) {
    if (pad.board >= kBoardCount) {
        return glm::vec3(0.0f);
    }
    const float y = state.underside[pad.board] ? kBoardBottomY : kBoardTopY;
    const glm::vec3 local{(static_cast<float>(pad.x) - 9.5f) * kGridPitch,
                          y,
                          (static_cast<float>(pad.z) - 6.5f) * kGridPitch};
    return glm::vec3(state.boards[pad.board] * glm::vec4(local, 1.0f));
}

void WorkbenchInput::initCamera(const wyrm::render3d::Camera& camera) {
    target_ = camera.target;
    const glm::vec3 offset = camera.position - camera.target;
    distance_ = std::max(glm::length(offset), 0.25f);
    const glm::vec3 direction = glm::normalize(offset);
    yaw_ = std::atan2(direction.x, direction.z);
    elevation_ = std::asin(std::clamp(direction.y, -1.0f, 1.0f));
    cameraInitialized_ = true;
}

void WorkbenchInput::updateCameraFromOrbit(ViewState& state) {
    elevation_ = std::clamp(elevation_, glm::radians(5.0f), glm::radians(86.0f));
    const float horizontal = distance_ * std::cos(elevation_);
    const glm::vec3 direction{horizontal * std::sin(yaw_),
                              distance_ * std::sin(elevation_),
                              horizontal * std::cos(yaw_)};
    state.camera.target = target_;
    state.camera.position = target_ + direction;
}

void WorkbenchInput::updateBoardTransform(ViewState& state, std::uint8_t board,
                                          glm::vec3 position) {
    initializeBoardAngles(state);
    position.y = boardBaseHeight(board) + boardFlipLift(boardAngles_[board]);
    state.boards[board] = boardTransform(position, boardAngles_[board]);
}

void WorkbenchInput::initializeBoardAngles(const ViewState& state) {
    if (boardAnglesInitialized_) {
        return;
    }
    for (std::uint8_t board = 0; board < kBoardCount; ++board) {
        boardAngles_[board] = state.underside[board] ? glm::pi<float>() : 0.0f;
    }
    boardAnglesInitialized_ = true;
}

void WorkbenchInput::beginFlip(ViewState& state, std::uint8_t board, bool underside) {
    if (board >= kBoardCount || flipAnimation_) {
        return;
    }
    initializeBoardAngles(state);
    const float targetAngle = underside ? glm::pi<float>() : 0.0f;
    state.underside[board] = underside;
    state.caseMode = CaseMode::Off;
    const float fromAngle = boardAngles_[board];
    if (std::abs(targetAngle - fromAngle) < 1e-4f) {
        updateBoardTransform(state, board, matrixPosition(state.boards[board]));
    } else {
        flipAnimation_ = FlipAnimation{board, 0.0f, fromAngle, targetAngle,
                                       matrixPosition(state.boards[board])};
    }
    state.boardTransitioning = flipAnimation_.has_value() || cameraAnimation_.has_value();
}

void WorkbenchInput::beginFocus(ViewState& state, std::uint8_t board) {
    if (board >= kBoardCount || state.boardTransitioning) {
        return;
    }
    state.selectedBoard = board;
    state.focusedBoard = true;
    state.caseMode = CaseMode::Off;
    state.tool = Tool::Hand;
    if (state.underside[board]) {
        beginFlip(state, board, false);
    }
    const glm::vec3 position = matrixPosition(state.boards[board]);
    cameraAnimation_ = CameraAnimation{0.0f, target_, position + glm::vec3(0, 0.012f, 0),
                                      distance_, 0.90f, yaw_, yaw_, elevation_,
                                      glm::radians(78.0f)};
    state.boardTransitioning = true;
}

void WorkbenchInput::updateAnimations(float dt, ViewState& state) {
    constexpr float duration = 0.42f;
    if (flipAnimation_) {
        auto& animation = *flipAnimation_;
        animation.elapsed = std::min(duration, animation.elapsed + dt);
        const float t = easeInOut(animation.elapsed / duration);
        boardAngles_[animation.board] =
            animation.fromAngle + (animation.toAngle - animation.fromAngle) * t;
        updateBoardTransform(state, animation.board, animation.position);
        if (state.focusedBoard && state.selectedBoard == animation.board) {
            const float focusedHeight = matrixPosition(state.boards[animation.board]).y + 0.012f;
            if (cameraAnimation_) {
                cameraAnimation_->toTarget.y = focusedHeight;
            } else {
                target_.y = focusedHeight;
                updateCameraFromOrbit(state);
            }
        }
        if (animation.elapsed >= duration) {
            boardAngles_[animation.board] = animation.toAngle;
            updateBoardTransform(state, animation.board, animation.position);
            flipAnimation_.reset();
        }
    }
    if (cameraAnimation_) {
        auto& animation = *cameraAnimation_;
        animation.elapsed = std::min(duration, animation.elapsed + dt);
        const float t = easeInOut(animation.elapsed / duration);
        target_ = glm::mix(animation.fromTarget, animation.toTarget, t);
        distance_ = animation.fromDistance + (animation.toDistance - animation.fromDistance) * t;
        yaw_ = animation.fromYaw + (animation.toYaw - animation.fromYaw) * t;
        elevation_ =
            animation.fromElevation + (animation.toElevation - animation.fromElevation) * t;
        updateCameraFromOrbit(state);
        if (animation.elapsed >= duration) {
            cameraAnimation_.reset();
        }
    }
    state.boardTransitioning = flipAnimation_.has_value() || cameraAnimation_.has_value();
}

void WorkbenchInput::selectTool(Tool tool, Circuit& circuit, ViewState& state) {
    if (state.boardTransitioning) {
        return;
    }
    cancelGesture(circuit, state);
    state.tool = tool;
    state.notice.clear();
    if (tool == Tool::Place || tool == Tool::Iron || tool == Tool::Wick) {
        state.caseMode = CaseMode::Off;
    }
}

void WorkbenchInput::selectPlaceKind(std::string kind, ViewState& state) {
    if (state.boardTransitioning) {
        return;
    }
    if (kind == "led" || kind == "resistor" || kind == "button") {
        state.placeKind = std::move(kind);
    }
}

void WorkbenchInput::toggleCaseMode(ViewState& state) {
    switch (state.caseMode) {
    case CaseMode::On: state.caseMode = CaseMode::XRay; break;
    case CaseMode::XRay: state.caseMode = CaseMode::Off; break;
    case CaseMode::Off: state.caseMode = CaseMode::On; break;
    }
}

void WorkbenchInput::flipSelectedBoard(Circuit& circuit, ViewState& state) {
    const std::uint8_t board = state.selectedBoard;
    if (board >= kBoardCount || state.boardTransitioning) {
        return;
    }
    cancelGesture(circuit, state);
    beginFlip(state, board, !state.underside[board]);
}

void WorkbenchInput::toggleSelectedPower(Circuit& circuit, ViewState& state) {
    if (state.boardTransitioning) {
        return;
    }
    const std::uint8_t board = state.selectedBoard;
    if (board < kBoardCount) {
        (void)circuit.setPowered(board, !circuit.board(board).powered);
    }
}

void WorkbenchInput::resetCamera(ViewState& state) {
    if (state.boardTransitioning) {
        return;
    }
    cameraAnimation_.reset();
    flipAnimation_.reset();
    state.boardTransitioning = false;
    state.focusedBoard = false;
    const ViewState defaults = makeDefaultViewState(aspect_);
    state.camera = defaults.camera;
    initCamera(state.camera);
}

void WorkbenchInput::setUiPointerCaptured(bool captured) noexcept {
    uiPointerCaptured_ = captured;
}

std::optional<ComponentPlacement> WorkbenchInput::buttonAtScreen(
    const Circuit& circuit, const ViewState& state, wyrm::core::Extent2D viewport,
    glm::vec2 pixel) const {
    if (viewport.empty()) {
        return std::nullopt;
    }
    const auto ray = state.camera.screenPointToRay(pixel, viewport);
    std::optional<ComponentPlacement> closest;
    float bestDistance = std::numeric_limits<float>::max();
    for (const auto& component : circuit.components()) {
        if (component.board >= kBoardCount || component.kind != "button" ||
            state.underside[component.board]) {
            continue;
        }
        const glm::mat4 componentTransform =
            state.boards[component.board] *
            glm::translate(glm::mat4(1.0f),
                           {(component.center.x - 9.5f) * kGridPitch, 0.0f,
                            (component.center.z - 6.5f) * kGridPitch});
        const glm::mat4 inverse = glm::inverse(componentTransform);
        const glm::vec3 localOrigin = glm::vec3(inverse * glm::vec4(ray.origin, 1.0f));
        const glm::vec3 localDirection = glm::vec3(inverse * glm::vec4(ray.direction, 0.0f));
        if (std::abs(localDirection.y) < 1e-6f) {
            continue;
        }
        const float distance = (0.145f - localOrigin.y) / localDirection.y;
        if (distance < 0.0f || distance >= bestDistance) {
            continue;
        }
        const glm::vec3 localPoint = localOrigin + distance * localDirection;
        constexpr float capRadius = 0.039f;
        if (localPoint.x * localPoint.x + localPoint.z * localPoint.z <=
            capRadius * capRadius) {
            bestDistance = distance;
            closest = component;
        }
    }
    return closest;
}

std::optional<glm::vec3> WorkbenchInput::floorPoint(
    const wyrm::render3d::Camera& camera, wyrm::core::Extent2D viewport,
    glm::vec2 pixel) const {
    if (viewport.empty()) {
        return std::nullopt;
    }
    const auto ray = camera.screenPointToRay(pixel, viewport);
    const auto distance = wyrm::core::rayIntersectPlane(ray, glm::vec3(0, 0, 0),
                                                        glm::vec3(0, 1, 0));
    if (!distance) {
        return std::nullopt;
    }
    return ray.origin + *distance * ray.direction;
}

void WorkbenchInput::cancelGesture(Circuit& circuit, ViewState& state) {
    if (heldButton_) {
        (void)circuit.releaseButton(*heldButton_);
    }
    heldButton_.reset();
    activePad_.reset();
    draggedBoard_.reset();
    gesture_ = Gesture::None;
    state.start.reset();
    state.cursor.reset();
    state.previewComponent.reset();
}

void WorkbenchInput::handleKeys(const wyrm::core::InputState& input, Circuit& circuit,
                                ViewState& state) {
    const auto toolKey = [&input](wyrm::core::Key key) { return input.keyPressed(key); };
    if (toolKey(wyrm::core::Key::I)) state.inspectorOpen = !state.inspectorOpen;
    if (state.boardTransitioning) {
        return;
    }
    if (toolKey(wyrm::core::Key::Num1)) selectTool(Tool::Hand, circuit, state);
    if (toolKey(wyrm::core::Key::Num2)) selectTool(Tool::Place, circuit, state);
    if (toolKey(wyrm::core::Key::Num3)) selectTool(Tool::Iron, circuit, state);
    if (toolKey(wyrm::core::Key::Num4)) selectTool(Tool::Wick, circuit, state);
    if (toolKey(wyrm::core::Key::Num5)) selectTool(Tool::Wire, circuit, state);
    if (toolKey(wyrm::core::Key::Num6)) selectTool(Tool::Probe, circuit, state);
    if (toolKey(wyrm::core::Key::C)) toggleCaseMode(state);
    if (toolKey(wyrm::core::Key::P)) toggleSelectedPower(circuit, state);
    if (toolKey(wyrm::core::Key::F)) flipSelectedBoard(circuit, state);
    if (toolKey(wyrm::core::Key::Tab)) {
        state.selectedBoard = static_cast<std::uint8_t>(1U - state.selectedBoard);
    }
    if (toolKey(wyrm::core::Key::R)) resetCamera(state);
    if (toolKey(wyrm::core::Key::L)) selectPlaceKind("led", state);
    if (toolKey(wyrm::core::Key::G)) selectPlaceKind("resistor", state);
    if (toolKey(wyrm::core::Key::B)) selectPlaceKind("button", state);
    if (toolKey(wyrm::core::Key::E)) placeRotation_ = static_cast<std::uint8_t>((placeRotation_ + 1U) % 4U);
    if (toolKey(wyrm::core::Key::Q)) placeRotation_ = static_cast<std::uint8_t>((placeRotation_ + 3U) % 4U);
}

void WorkbenchInput::update(const wyrm::core::InputState& input,
                            wyrm::core::Extent2D viewport, float deltaSeconds,
                            Circuit& circuit, ViewState& state) {
    const float dt = std::clamp(deltaSeconds, 0.0f, 0.1f);
    elapsed_ += dt;
    aspect_ = viewport.height == 0 ? 16.0f / 9.0f
                                   : static_cast<float>(viewport.width) /
                                         static_cast<float>(viewport.height);
    if (!cameraInitialized_) {
        initCamera(state.camera);
    }
    initializeBoardAngles(state);
    state.heat = std::max(0.0f, state.heat - dt / 0.45f);
    if (state.heat <= 0.0f) {
        state.hotPad.reset();
    }
    handleKeys(input, circuit, state);
    updateAnimations(dt, state);

    const glm::vec2 pointer = input.mousePosition();
    const glm::vec2 mouseDelta = input.mouseDelta();
    const bool shift = input.keyDown(wyrm::core::Key::LeftShift) ||
                       input.keyDown(wyrm::core::Key::RightShift);
    if (!uiPointerCaptured_ && !state.boardTransitioning) {
        if (input.mouseDown(wyrm::core::MouseButton::Middle)) {
            if (shift) {
                const glm::vec3 forward = cameraForward(state.camera);
                const glm::vec3 right = glm::normalize(glm::cross(forward, state.camera.up));
                const glm::vec3 up = glm::normalize(glm::cross(right, forward));
                const float scale = 2.0f * distance_ *
                                    std::tan(state.camera.verticalFovRadians * 0.5f) /
                                    std::max(1.0f, static_cast<float>(viewport.height));
                target_ += -right * mouseDelta.x * scale + up * mouseDelta.y * scale;
                updateCameraFromOrbit(state);
            } else {
                yaw_ -= mouseDelta.x * 0.006f;
                elevation_ += mouseDelta.y * 0.006f;
                updateCameraFromOrbit(state);
            }
        } else if (input.mouseDown(wyrm::core::MouseButton::Right)) {
            const glm::vec3 forward = cameraForward(state.camera);
            const glm::vec3 right = glm::normalize(glm::cross(forward, state.camera.up));
            const glm::vec3 up = glm::normalize(glm::cross(right, forward));
            const float scale = 2.0f * distance_ *
                                std::tan(state.camera.verticalFovRadians * 0.5f) /
                                std::max(1.0f, static_cast<float>(viewport.height));
            target_ += -right * mouseDelta.x * scale + up * mouseDelta.y * scale;
            updateCameraFromOrbit(state);
        }
        const glm::vec2 scroll = input.scrollDelta();
        if (scroll.y != 0.0f) {
            distance_ = std::clamp(distance_ * std::exp(-scroll.y * 0.12f), 0.24f, 6.0f);
            updateCameraFromOrbit(state);
        }
    }

    std::optional<BoardHit> hit;
    if (!uiPointerCaptured_) {
        hit = pickBoard(state.camera, state.boards, state.underside, viewport, pointer);
    }
    const auto buttonCap = !uiPointerCaptured_ && state.tool == Tool::Hand
                               ? buttonAtScreen(circuit, state, viewport, pointer)
                               : std::nullopt;
    state.hover = hit ? std::optional<Pad>(hit->pad) : std::nullopt;
    if (buttonCap) {
        state.hover = Pad{buttonCap->board, static_cast<int>(std::lround(buttonCap->center.x)),
                          static_cast<int>(std::lround(buttonCap->center.z))};
    }

    if (state.boardTransitioning) {
        if (input.mouseReleased(wyrm::core::MouseButton::Left)) {
            cancelGesture(circuit, state);
        }
        return;
    }

    if (state.tool == Tool::Place && hit && !uiPointerCaptured_ && !state.underside[hit->pad.board]) {
        updateComponentPreview(*hit, state, placeRotation_);
    } else if (state.tool != Tool::Place) {
        state.previewComponent.reset();
    }

    if (input.mousePressed(wyrm::core::MouseButton::Left) && !uiPointerCaptured_ &&
        (hit || buttonCap)) {
        if (buttonCap) {
            state.selectedBoard = buttonCap->board;
            if (circuit.pressButton(buttonCap->id)) {
                heldButton_ = buttonCap->id;
                gesture_ = Gesture::Button;
            }
        } else if (hit) {
            state.selectedBoard = hit->pad.board;
            switch (state.tool) {
            case Tool::Hand: {
                const auto floor = floorPoint(state.camera, viewport, pointer);
                if (floor) {
                    const glm::vec3 boardPosition = matrixPosition(state.boards[hit->pad.board]);
                    dragOffset_ = boardPosition - *floor;
                    dragOffset_.y = 0.0f;
                    draggedBoard_ = hit->pad.board;
                    pressPosition_ = pointer;
                    dragMoved_ = false;
                    gesture_ = Gesture::DragBoard;
                }
                break;
            }
            case Tool::Place:
                break;
            case Tool::Iron:
                if (!state.underside[hit->pad.board]) {
                    state.notice = "Flip the board to its solder side before using Iron.";
                    break;
                }
                activePad_ = hit->pad;
                state.start = hit->pad;
                state.cursor = hit->worldPoint;
                gesture_ = Gesture::Iron;
                break;
            case Tool::Wick: {
                if (!state.underside[hit->pad.board]) {
                    state.notice = "Flip the board to its solder side before using Wick.";
                    break;
                }
                const auto trace = std::find_if(circuit.traces().begin(), circuit.traces().end(),
                                                [&hit](const Link& link) {
                                                    return link.from == hit->pad || link.to == hit->pad;
                                                });
                bool removed = false;
                if (trace != circuit.traces().end()) {
                    removed = circuit.desolder(trace->from, trace->to);
                } else {
                    removed = circuit.desolderPad(hit->pad);
                }
                state.notice = removed ? "Clean joint removed." : "No joint at this pad.";
                if (removed) {
                    state.hotPad = hit->pad;
                    state.heat = 1.0f;
                }
                break;
            }
            case Tool::Wire:
                activePad_ = hit->pad;
                state.start = hit->pad;
                state.cursor = hit->worldPoint;
                gesture_ = Gesture::Wire;
                break;
            case Tool::Probe:
                state.probe = hit->pad;
                state.notice.clear();
                break;
            }
        }
    }

    if (!state.boardTransitioning && gesture_ == Gesture::DragBoard &&
        input.mouseDown(wyrm::core::MouseButton::Left) &&
        draggedBoard_ && !uiPointerCaptured_) {
        if (glm::length(pointer - pressPosition_) > kPointerDragPixels) {
            dragMoved_ = true;
            state.focusedBoard = false;
        }
        if (const auto floor = floorPoint(state.camera, viewport, pointer)) {
            glm::vec3 position = *floor + dragOffset_;
            updateBoardTransform(state, *draggedBoard_, position);
        }
    }

    if (!state.boardTransitioning &&
        (gesture_ == Gesture::Iron || gesture_ == Gesture::Wire) &&
        input.mouseDown(wyrm::core::MouseButton::Left)) {
        if (hit) {
            const float y = state.underside[hit->pad.board] ? kBoardBottomY : kBoardTopY;
            const glm::vec3 local{hit->localPoint.x, y, hit->localPoint.z};
            state.cursor = glm::vec3(state.boards[hit->pad.board] * glm::vec4(local, 1.0f));
        } else if (gesture_ == Gesture::Wire) {
            state.cursor = floorPoint(state.camera, viewport, pointer);
        }
    }

    if (state.tool == Tool::Place && input.mouseReleased(wyrm::core::MouseButton::Left) &&
        !uiPointerCaptured_ && hit) {
        if (state.underside[hit->pad.board]) {
            state.notice = "Flip the board to its component side before placing parts.";
        } else {
            GridPoint center{};
            const bool oddRotation = placeRotation_ % 2U != 0U;
            if (state.placeKind == "led") {
                center.x = oddRotation ? std::round(gridX(*hit))
                                       : std::round(gridX(*hit) - 0.5f) + 0.5f;
                center.z = oddRotation ? std::round(gridZ(*hit) - 0.5f) + 0.5f
                                       : std::round(gridZ(*hit));
            } else {
                center.x = std::round(gridX(*hit));
                center.z = std::round(gridZ(*hit));
            }
            state.notice = circuit.place(state.placeKind, hit->pad.board, center, placeRotation_)
                               ? "Component placed. Select Iron to solder its leads."
                               : "No room for that component at this position.";
        }
    }

    if (input.mouseReleased(wyrm::core::MouseButton::Left)) {
        if (gesture_ == Gesture::Button && heldButton_) {
            (void)circuit.releaseButton(*heldButton_);
            heldButton_.reset();
        } else if (gesture_ == Gesture::DragBoard && draggedBoard_) {
            if (!dragMoved_) {
                const glm::vec2 clickDistance = pointer - lastClickPosition_;
                if (lastClickTime_ >= 0.0 && elapsed_ - lastClickTime_ <= kDoubleClickSeconds &&
                    glm::length(clickDistance) <= kDoubleClickPixels) {
                    beginFocus(state, *draggedBoard_);
                    lastClickTime_ = -1.0;
                } else {
                    lastClickTime_ = elapsed_;
                    lastClickPosition_ = pointer;
                }
            } else {
                lastClickTime_ = -1.0;
            }
            draggedBoard_.reset();
        } else if (gesture_ == Gesture::Iron && activePad_) {
            if (hit && hit->pad.board == activePad_->board) {
                const bool changed = hit->pad == *activePad_
                                         ? circuit.solderPad(hit->pad)
                                         : circuit.solder(*activePad_, hit->pad);
                if (changed) {
                    state.hotPad = hit->pad;
                    state.heat = 1.0f;
                    state.notice = "Clean solder joint flowed.";
                } else {
                    state.notice = "No new joint at this location.";
                }
            }
        } else if (gesture_ == Gesture::Wire && activePad_ && hit) {
            if (hit->pad != *activePad_) {
                const auto existing = std::find_if(circuit.wires().begin(), circuit.wires().end(),
                                                   [this, &hit](const Link& link) {
                                                       return (link.from == *activePad_ && link.to == hit->pad) ||
                                                              (link.to == *activePad_ && link.from == hit->pad);
                                                   });
                if (existing != circuit.wires().end()) {
                    (void)circuit.disconnect(existing->from, existing->to);
                    state.notice = "Cable removed.";
                } else {
                    state.notice = circuit.connect(*activePad_, hit->pad)
                                       ? "Cable connected."
                                       : "Those endpoints are already connected.";
                }
            }
        }
        gesture_ = Gesture::None;
        activePad_.reset();
        draggedBoard_.reset();
        state.start.reset();
        state.cursor.reset();
    }
}

} // namespace bitling::workbench
