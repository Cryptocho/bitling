#include "interaction.hpp"

#include "session.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

namespace bitling::workbench {
namespace {

constexpr float kBoardThicknessWyrm = 0.016f;
constexpr float kBoardHalfDepthWyrm = 0.205f;
constexpr float kFlippedPlugClearanceWyrm = 0.32f;
constexpr float kPointerDragPixels = 4.0f;
constexpr float kDoubleClickPixels = 5.0f;
constexpr double kDoubleClickSeconds = 0.32;
constexpr double kMinimumKeyboardHoldSeconds = 0.05;
constexpr float kFocusDistance = 0.90f;
constexpr float kPotPixelsPerTurn = 180.0f;
constexpr float kPotSendStep = 0.01f;
constexpr float kEncoderPixelsPerDetent = 8.0f;

[[nodiscard]] const sim::Board* findBoard(const sim::Layout& layout,
                                           std::string_view id) {
    const auto found = std::ranges::find(layout.boards, id, &sim::Board::id);
    return found == layout.boards.end() ? nullptr : &*found;
}

[[nodiscard]] const sim::Part* findPart(const sim::Layout& layout,
                                        std::string_view id) {
    const auto found = std::ranges::find(layout.parts, id, &sim::Part::id);
    return found == layout.parts.end() ? nullptr : &*found;
}

[[nodiscard]] const sim::Part* partAtPad(const sim::Layout& layout,
                                         const sim::Pad& pad) {
    const sim::Part* fixedPart = nullptr;
    for (const sim::PadBinding& binding : layout.padBindings) {
        if (binding.pad != pad) continue;
        const sim::Part* part = findPart(layout, binding.ownerId);
        if (!part) continue;
        if (!part->fixed) return part;
        fixedPart = part;
    }
    return fixedPart;
}

[[nodiscard]] glm::vec3 matrixPosition(const glm::mat4& pose) {
    return glm::vec3(pose[3]);
}

[[nodiscard]] float normalizedControlValue(const ViewState& state,
                                           const sim::Part& part) {
    const auto frame = state.parts.find(part.id);
    return frame != state.parts.end() && frame->second.normalizedValue
               ? *frame->second.normalizedValue : part.normalizedValue;
}

[[nodiscard]] std::string partDisplayName(std::string_view kind) {
    const auto catalog = Session::supportedPartCatalog();
    const auto item = std::ranges::find(
        catalog, kind, &sim::PartCatalogItem::kind);
    return item == catalog.end() ? std::string(kind) : std::string(item->nameZh);
}

[[nodiscard]] glm::vec3 cameraForward(const wyrm::render3d::Camera& camera) {
    const glm::vec3 direction = camera.target - camera.position;
    return glm::dot(direction, direction) > 1e-8f ? glm::normalize(direction)
                                                   : glm::vec3(0, 0, -1);
}

[[nodiscard]] float easeInOut(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

[[nodiscard]] float boardFlipLift(float angle, float uprightRotationX) {
    const float progress = std::clamp(angle / glm::pi<float>(), 0.0f, 1.0f);
    const float uprightSweep = std::abs(std::sin(uprightRotationX));
    const float currentSweep = std::abs(std::sin(uprightRotationX + angle));
    const float sweep = kBoardHalfDepthWyrm * std::max(0.0f, currentSweep - uprightSweep);
    return sweep + kFlippedPlugClearanceWyrm * progress;
}

[[nodiscard]] sim::Transform transformAtAngle(sim::Transform upright, float angle) {
    upright.rotationRadians.x += angle;
    upright.positionMeters.y += boardFlipLift(angle, upright.rotationRadians.x - angle) * 0.1f;
    return upright;
}

[[nodiscard]] sim::Transform placementTransform(
    const Session& session, const sim::Board& board, const sim::Pad& target,
    std::string_view kind, std::uint8_t quarterTurns) {
    sim::Transform transform;
    const float yaw = sim::yawForQuarterTurns(quarterTurns);
    transform.rotationRadians.y = yaw;

    const auto leads = session.partLeadOffsets(kind);
    if (leads.empty()) {
        transform.positionMeters = sim::gridToBoardMeters(
            board, static_cast<float>(target.x), static_cast<float>(target.z));
        return transform;
}

    // Align the first semantic lead with the clicked hole. Rotating the
    // fractional offsets before translating preserves even/odd half-grid
    // footprints on boards of any supported size.
    const float cosine = std::cos(yaw);
    const float sine = std::sin(yaw);
    const float leadX = cosine * leads.front().xHoles + sine * leads.front().zHoles;
    const float leadZ = -sine * leads.front().xHoles + cosine * leads.front().zHoles;
    transform.positionMeters = sim::gridToBoardMeters(
        board, static_cast<float>(target.x) - leadX,
        static_cast<float>(target.z) - leadZ);
    return transform;
}

[[nodiscard]] std::optional<sim::Pad> padOnPart(const sim::Layout& layout,
                                                 std::string_view partId) {
    const auto found = std::ranges::find_if(layout.padBindings, [partId](const sim::PadBinding& b) {
        return b.ownerId == partId;
    });
    return found == layout.padBindings.end() ? std::nullopt
                                              : std::optional<sim::Pad>(found->pad);
}

[[nodiscard]] std::string describePad(const sim::Pad& pad) {
    return pad.board + " (" + std::to_string(pad.x) + "," +
           std::to_string(pad.z) + ")";
}

[[nodiscard]] std::optional<std::pair<unsigned, unsigned>> terminalKeyPosition(
    wyrm::core::Key key) {
    using wyrm::core::Key;
    switch (key) {
    case Key::Num1: return {{0, 0}};
    case Key::Num2: return {{0, 1}};
    case Key::Num3: return {{0, 2}};
    case Key::Num4: return {{0, 3}};
    case Key::Num5: return {{0, 4}};
    case Key::Num6: return {{0, 5}};
    case Key::Num7: return {{0, 6}};
    case Key::Num8: return {{0, 7}};
    case Key::Num9: return {{0, 8}};
    case Key::Num0: return {{0, 9}};
    case Key::Q: return {{1, 0}};
    case Key::W: return {{1, 1}};
    case Key::E: return {{1, 2}};
    case Key::R: return {{1, 3}};
    case Key::T: return {{1, 4}};
    case Key::Y: return {{1, 5}};
    case Key::U: return {{1, 6}};
    case Key::I: return {{1, 7}};
    case Key::O: return {{1, 8}};
    case Key::P: return {{1, 9}};
    case Key::A: return {{2, 0}};
    case Key::S: return {{2, 1}};
    case Key::D: return {{2, 2}};
    case Key::F: return {{2, 3}};
    case Key::G: return {{2, 4}};
    case Key::H: return {{2, 5}};
    case Key::J: return {{2, 6}};
    case Key::K: return {{2, 7}};
    case Key::L: return {{2, 8}};
    case Key::Backspace: return {{2, 9}};
    case Key::Z: return {{3, 0}};
    case Key::X: return {{3, 1}};
    case Key::C: return {{3, 2}};
    case Key::V: return {{3, 3}};
    case Key::B: return {{3, 4}};
    case Key::N: return {{3, 5}};
    case Key::M: return {{3, 6}};
    case Key::Period: return {{3, 7}};
    case Key::Space: return {{3, 8}};
    case Key::Enter:
    case Key::KeypadEnter: return {{3, 9}};
    default: return std::nullopt;
    }
}

} // namespace

std::optional<BoardHit> WorkbenchInput::pickBoard(
    const wyrm::render3d::Camera& camera, const ViewState& state,
    wyrm::core::Extent2D viewport, glm::vec2 pixel) {
    if (viewport.empty()) return std::nullopt;
    const auto ray = camera.screenPointToRay(pixel, viewport);
    std::optional<BoardHit> closest;
    for (const sim::Board& board : state.layout.boards) {
        const auto view = state.boards.find(board.id);
        if (view == state.boards.end()) continue;
        const glm::mat4 inverse = glm::inverse(view->second.pose);
        const glm::vec3 localOrigin = glm::vec3(inverse * glm::vec4(ray.origin, 1.0f));
        const glm::vec3 localDirection = glm::vec3(inverse * glm::vec4(ray.direction, 0.0f));
        if (std::abs(localDirection.y) < 1e-6f) continue;
        const float surfaceY = view->second.underside ? -kBoardThicknessWyrm : 0.0f;
        const float distance = (surfaceY - localOrigin.y) / localDirection.y;
        if (distance < 0.0f || (closest && distance >= closest->distance)) continue;
        const glm::vec3 localPoint = localOrigin + distance * localDirection;
        const float halfWidth = board.gridWidth * board.pitchMeters * 10.0f * 0.5f;
        const float halfDepth = board.gridHeight * board.pitchMeters * 10.0f * 0.5f;
        if (std::abs(localPoint.x) > halfWidth || std::abs(localPoint.z) > halfDepth) continue;
        const int x = std::clamp(static_cast<int>(std::lround(
                                     localPoint.x / (board.pitchMeters * 10.0f) +
                                     (static_cast<float>(board.gridWidth) - 1.0f) * 0.5f)),
                                 0, board.gridWidth - 1);
        const int z = std::clamp(static_cast<int>(std::lround(
                                     localPoint.z / (board.pitchMeters * 10.0f) +
                                     (static_cast<float>(board.gridHeight) - 1.0f) * 0.5f)),
                                 0, board.gridHeight - 1);
        const glm::vec3 worldPoint = glm::vec3(view->second.pose * glm::vec4(localPoint, 1.0f));
        closest = BoardHit{{board.id, x, z}, localPoint, worldPoint, distance};
    }
    return closest;
}

glm::vec3 WorkbenchInput::padWorld(const ViewState& state, const sim::Pad& pad) {
    const sim::Board* board = findBoard(state.layout, pad.board);
    const auto view = state.boards.find(pad.board);
    if (!board || view == state.boards.end()) return glm::vec3(0.0f);
    const float localY = view->second.underside ? -kBoardThicknessWyrm * 0.1f : 0.0f;
    const sim::Vec3 localMeters = sim::gridToBoardMeters(
        *board, static_cast<float>(pad.x), static_cast<float>(pad.z), localY);
    return glm::vec3(view->second.pose * glm::vec4(worldUnits(localMeters), 1.0f));
}

std::optional<sim::Pad> WorkbenchInput::scopeAdcPad(const sim::Layout& layout) {
    const auto scope = std::ranges::find(layout.boards, Chip::DSP1, &sim::Board::chip);
    if (scope == layout.boards.end()) return std::nullopt;
    const auto found = std::ranges::find_if(layout.padBindings, [&scope](const sim::PadBinding& binding) {
        return binding.pin.device == scope->id && binding.pin.pin == Pin::Adc0;
    });
    return found == layout.padBindings.end() ? std::nullopt
                                              : std::optional<sim::Pad>(found->pad);
}

std::optional<WorkbenchInput::ControlHit> WorkbenchInput::controlAtScreen(
    const ViewState& state, wyrm::core::Extent2D viewport, glm::vec2 pixel,
    std::string_view kind, float capHeight, float radius,
    float centerX, float centerZ) const {
    if (viewport.empty()) return std::nullopt;
    const auto ray = state.camera.screenPointToRay(pixel, viewport);
    std::optional<ControlHit> closest;
    for (const sim::Part& part : state.layout.parts) {
        if (part.kind != kind) continue;
        const auto boardView = state.boards.find(part.board);
        if (boardView == state.boards.end() || boardView->second.underside) continue;
        const glm::mat4 partPose = boardView->second.pose * worldPose(part.transform);
        const glm::mat4 inverse = glm::inverse(partPose);
        const glm::vec3 origin = glm::vec3(inverse * glm::vec4(ray.origin, 1.0f));
        const glm::vec3 direction = glm::vec3(inverse * glm::vec4(ray.direction, 0.0f));
        if (std::abs(direction.y) < 1e-6f) continue;
        const float distance = (capHeight - origin.y) / direction.y;
        if (distance < 0.0f || (closest && distance >= closest->distance)) continue;
        const glm::vec3 local = origin + distance * direction;
        const float x = local.x - centerX;
        const float z = local.z - centerZ;
        if (x * x + z * z > radius * radius) continue;
        const glm::vec3 world = glm::vec3(
            partPose * glm::vec4(centerX, capHeight, centerZ, 1));
        closest = ControlHit{part, world, distance};
    }
    return closest;
}

std::optional<WorkbenchInput::ControlHit> WorkbenchInput::switchAtScreen(
    const ViewState& state, wyrm::core::Extent2D viewport, glm::vec2 pixel,
    std::string_view kind, float capHeight, float centerZ,
    float halfTravelX, float radius) const {
    if (viewport.empty()) return std::nullopt;
    const auto ray = state.camera.screenPointToRay(pixel, viewport);
    std::optional<ControlHit> closest;
    for (const sim::Part& part : state.layout.parts) {
        if (part.kind != kind) continue;
        const auto boardView = state.boards.find(part.board);
        if (boardView == state.boards.end() || boardView->second.underside) continue;
        const float centerX = normalizedControlValue(state, part) >= 0.5f
                                  ? halfTravelX : -halfTravelX;
        const glm::mat4 partPose = boardView->second.pose * worldPose(part.transform);
        const glm::mat4 inverse = glm::inverse(partPose);
        const glm::vec3 origin = glm::vec3(inverse * glm::vec4(ray.origin, 1.0f));
        const glm::vec3 direction = glm::vec3(inverse * glm::vec4(ray.direction, 0.0f));
        if (std::abs(direction.y) < 1e-6f) continue;
        const float distance = (capHeight - origin.y) / direction.y;
        if (distance < 0.0f || (closest && distance >= closest->distance)) continue;
        const glm::vec3 local = origin + distance * direction;
        const float x = local.x - centerX;
        const float z = local.z - centerZ;
        if (x * x + z * z > radius * radius) continue;
        const glm::vec3 world = glm::vec3(
            partPose * glm::vec4(centerX, capHeight, centerZ, 1.0f));
        closest = ControlHit{part, world, distance};
    }
    return closest;
}

std::optional<WorkbenchInput::KeyboardHit> WorkbenchInput::keyboardAtScreen(
    const ViewState& state, wyrm::core::Extent2D viewport, glm::vec2 pixel) const {
    if (viewport.empty()) return std::nullopt;
    const auto ray = state.camera.screenPointToRay(pixel, viewport);
    std::optional<KeyboardHit> closest;
    for (const sim::Part& part : state.layout.parts) {
        if (part.kind != "keyboard") continue;
        const auto board = state.boards.find(part.board);
        if (board == state.boards.end() || board->second.underside) continue;
        const glm::mat4 partPose = board->second.pose * worldPose(part.transform);
        const glm::mat4 inverse = glm::inverse(partPose);
        const glm::vec3 origin = glm::vec3(inverse * glm::vec4(ray.origin, 1.0f));
        const glm::vec3 direction = glm::vec3(inverse * glm::vec4(ray.direction, 0.0f));
        if (std::abs(direction.y) < 1e-6f) continue;
        const float distance = (0.133f - origin.y) / direction.y;
        if (distance < 0.0f || (closest && distance >= closest->distance)) continue;
        const glm::vec3 local = origin + distance * direction;
        for (unsigned row = 0; row < 4; ++row) {
            for (unsigned column = 0; column < 10; ++column) {
                const float centerX = (static_cast<float>(column) - 4.5f) * 0.0455f;
                const float centerZ = (static_cast<float>(row) - 1.5f) * 0.035f;
                if (std::abs(local.x - centerX) > 0.0419f * 0.5f ||
                    std::abs(local.z - centerZ) > 0.0317f * 0.5f) continue;
                const glm::vec3 world = glm::vec3(
                    partPose * glm::vec4(centerX, 0.133f, centerZ, 1.0f));
                closest = KeyboardHit{part, row, column, world, distance};
            }
        }
    }
    return closest;
}

std::optional<glm::vec3> WorkbenchInput::floorPoint(
    const wyrm::render3d::Camera& camera, wyrm::core::Extent2D viewport,
    glm::vec2 pixel) const {
    if (viewport.empty()) return std::nullopt;
    const auto ray = camera.screenPointToRay(pixel, viewport);
    const auto distance = wyrm::core::rayIntersectPlane(
        ray, glm::vec3(0), glm::vec3(0, 1, 0));
    if (!distance) return std::nullopt;
    return ray.origin + *distance * ray.direction;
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

bool WorkbenchInput::apply(Session& session, ViewState& state,
                           const daemon::Command& command,
                           std::string_view accepted,
                           std::string_view rejected) const {
    const daemon::ApplyResult result = session.apply(command);
    state.notice = result.applied ? accepted : rejected;
    return result.applied;
}

void WorkbenchInput::selectTool(Tool tool, ViewState& state) {
    if (state.boardTransitioning) return;
    removeArmed_ = false;
    state.tool = tool;
    state.previewComponent.reset();
    if (tool == Tool::Wire) {
        state.notice = "On cased boards, internal traces are on the underside; external leads stay on top.";
    }
}

void WorkbenchInput::nextPart(ViewState& state) {
    removeArmed_ = false;
    const auto catalog = Session::supportedPartCatalog();
    if (catalog.empty()) return;
    const auto current = std::ranges::find(
        catalog, state.placeKind, &sim::PartCatalogItem::kind);
    const std::size_t index = current == catalog.end()
        ? 0
        : (static_cast<std::size_t>(current - catalog.begin()) + 1) % catalog.size();
    state.placeKind = std::string(catalog[index].kind);
    state.tool = Tool::Place;
    state.notice = state.placeKind == "host_uart"
                       ? "已选择主机串口桥；PTY 桥接须由守护进程单独授权。"
                       : "已选择 " + partDisplayName(state.placeKind) +
                             "，点击器件面放置。";
}

void WorkbenchInput::nextBoard(ViewState& state) {
    if (state.layout.boards.empty()) return;
    removeArmed_ = false;
    const auto current = std::ranges::find(state.layout.boards, state.selectedBoard,
                                           &sim::Board::id);
    if (current == state.layout.boards.end() || std::next(current) == state.layout.boards.end()) {
        state.selectedBoard = state.layout.boards.front().id;
    } else {
        state.selectedBoard = std::next(current)->id;
    }
}

void WorkbenchInput::toggleCaseMode(ViewState& state) {
    const auto board = state.boards.find(state.selectedBoard);
    if (board == state.boards.end()) return;
    removeArmed_ = false;
    switch (board->second.caseMode) {
    case CaseMode::On: board->second.caseMode = CaseMode::XRay; break;
    case CaseMode::XRay: board->second.caseMode = CaseMode::Off; break;
    case CaseMode::Off: board->second.caseMode = CaseMode::On; break;
    }
}

void WorkbenchInput::setRemoveArmed(bool armed, ViewState& state) {
    if (state.boardTransitioning) return;
    removeArmed_ = armed;
    if (armed) {
        state.tool = Tool::Hand;
        state.previewComponent.reset();
        state.notice = "点击器件焊盘拆除；Esc 取消。";
    } else {
        state.notice = "已取消拆件。";
    }
}

bool WorkbenchInput::removeArmed() const noexcept {
    return removeArmed_;
}

void WorkbenchInput::selectPart(std::string_view kind, ViewState& state) {
    if (state.boardTransitioning || kind.empty()) return;
    const auto catalog = Session::supportedPartCatalog();
    if (std::ranges::find(catalog, kind, &sim::PartCatalogItem::kind) == catalog.end()) {
        state.notice = "不支持放置此器件。";
        return;
    }
    removeArmed_ = false;
    state.placeKind = std::string(kind);
    state.tool = Tool::Place;
    state.previewComponent.reset();
    state.notice = state.placeKind == "host_uart"
                       ? "已选择主机串口桥；PTY 桥接须由守护进程单独授权。"
                       : "已选择 " + partDisplayName(state.placeKind) +
                             "，点击器件面放置。";
}

void WorkbenchInput::selectEntangledChannel(std::string_view channelId,
                                            ViewState& state) {
    if (!Session::validChannelName(channelId)) {
        state.notice = "频道名称无效。";
        return;
    }
    entangledChannel_ = std::string(channelId);
    state.notice = "已选择频道 " + entangledChannel_ + "。";
}

std::string_view WorkbenchInput::entangledChannel() const noexcept {
    return entangledChannel_;
}

bool WorkbenchInput::removePart(Session& session, bool connected,
                                ViewState& state, std::string_view id) {
    if (!connected) {
        state.notice = "连接断开，无法拆除器件。";
        return false;
    }
    const sim::Part* part = findPart(state.layout, id);
    if (!part) {
        state.notice = "未找到可拆除器件。";
        return false;
    }
    if (part->fixed) {
        state.notice = "固定器件不可拆除。";
        return false;
    }
    const daemon::ApplyResult result = session.apply(daemon::RemovePart{part->id});
    state.notice = result.applied ? "已拆除器件 " + part->id + "。"
                                  : "器件拆除被拒绝。";
    if (result.applied) {
        removeArmed_ = false;
        state.previewComponent.reset();
    }
    return result.applied;
}

void WorkbenchInput::flipSelectedBoard(bool connected, ViewState& state) {
    removeArmed_ = false;
    if (!connected) {
        state.notice = "Disconnected: board edits are unavailable.";
        return;
    }
    const auto board = state.boards.find(state.selectedBoard);
    if (board == state.boards.end()) return;
    beginFlip(state, state.selectedBoard, !board->second.underside);
}

void WorkbenchInput::toggleSelectedPower(Session& session, bool connected,
                                         ViewState& state) {
    removeArmed_ = false;
    if (!connected) {
        state.notice = "Disconnected: board power is unavailable.";
        return;
    }
    const auto board = state.boards.find(state.selectedBoard);
    if (board == state.boards.end()) return;
    (void)apply(session, state, daemon::SetPower{state.selectedBoard, !board->second.powered},
                "Board power changed.", "Power command was rejected.");
}

bool WorkbenchInput::keyboardFocused() const noexcept {
    return keyboardFocused_;
}

void WorkbenchInput::setKeyboardFocus(bool focused, Session& session, bool connected,
                                     ViewState& state) {
    if (!focused) {
        for (auto& [key, held] : hostKeysDown_) {
            (void)key;
            held.releasePending = true;
        }
        if (!heldKeyboardPart_.empty()) heldKeyboardReleasePending_ = true;
        releasePendingKeyboard(session, connected, state);
        keyboardFocusPart_.clear();
        if (gesture_ == Gesture::KeyboardKey) {
            gesture_ = Gesture::None;
            state.start.reset();
            state.cursor.reset();
        }
        keyboardFocused_ = false;
        state.notice = connected ? "Terminal keyboard focus released."
                                 : "Disconnected: keyboard release is pending.";
        return;
    }
    if (!connected) {
        state.notice = "Disconnected: terminal keyboard is unavailable.";
        return;
    }
    if (!hostKeysDown_.empty()) {
        for (auto& [key, held] : hostKeysDown_) {
            (void)key;
            held.releasePending = true;
        }
        releasePendingKeyboard(session, connected, state);
    }
    const auto keyboard = std::ranges::find_if(
        state.layout.parts, [&state](const sim::Part& part) {
            return part.kind == "keyboard" && part.board == state.selectedBoard;
        });
    if (keyboard == state.layout.parts.end()) {
        state.notice = "Select the terminal board to type into its keyboard.";
        return;
    }
    keyboardFocused_ = true;
    keyboardFocusPart_ = keyboard->id;
    state.notice = "Terminal keyboard focused — type to the guest; Esc or F1 exits.";
}

void WorkbenchInput::releaseHeldInputs(Session& session, ViewState& state,
                                       bool clearKeyboardFocus) {
    const auto bestEffort = [&session](const daemon::Command& command) {
        try {
            (void)session.apply(command);
        } catch (...) {
            // A closing or unfocused socket may already be unavailable.
        }
    };
    if (!heldButton_.empty()) {
        bestEffort(daemon::SetButton{heldButton_, false});
        heldButton_.clear();
    }
    if (!heldKeyboardPart_.empty()) {
        bestEffort(daemon::SetKey{heldKeyboardPart_, heldKeyboardRow_,
                                  heldKeyboardColumn_, false});
        heldKeyboardPart_.clear();
    }
    for (const auto& [key, held] : hostKeysDown_) {
        (void)key;
        bestEffort(daemon::SetKey{held.part, held.row, held.column, false});
    }
    hostKeysDown_.clear();
    heldKeyboardReleasePending_ = false;
    if (clearKeyboardFocus) {
        keyboardFocused_ = false;
        keyboardFocusPart_.clear();
    }
    if (!draggedBoard_.empty()) {
        if (const sim::Board* board = findBoard(state.layout, draggedBoard_)) {
            const auto view = state.boards.find(draggedBoard_);
            if (view != state.boards.end()) view->second.pose = worldPose(board->transform);
        }
    }
    activePad_.reset();
    draggedBoard_.clear();
    draggedPot_.clear();
    draggedEncoder_.clear();
    encoderDragPixels_ = 0.0f;
    gesture_ = Gesture::None;
    state.start.reset();
    state.cursor.reset();
    state.previewComponent.reset();
}

void WorkbenchInput::resetCamera(ViewState& state) {
    removeArmed_ = false;
    if (state.boardTransitioning) return;
    const bool living = findBoard(state.layout, "terminal") != nullptr;
    const wyrm::render3d::Camera camera = makeDefaultViewState(aspect_, living).camera;
    state.camera = camera;
    initCamera(camera);
    state.focusedBoard = false;
    target_ = camera.target;
    cameraAnimation_.reset();
    flipAnimation_.reset();
}

void WorkbenchInput::focusBoard(ViewState& state, std::string_view boardId) {
    if (state.boardTransitioning) return;
    const sim::Board* board = findBoard(state.layout, boardId);
    if (!board || !state.boards.contains(std::string(boardId))) return;
    beginFocus(state, boardId);
    if (cameraAnimation_) {
        const float width = static_cast<float>(board->gridWidth) *
                            board->pitchMeters * 10.0f;
        const float depth = static_cast<float>(board->gridHeight) *
                            board->pitchMeters * 10.0f;
        cameraAnimation_->toDistance =
            std::max(kFocusDistance, std::max(width, depth) * 0.6f);
    }
}

void WorkbenchInput::beginFlip(ViewState& state, std::string_view boardId,
                               bool underside) {
    if (state.boardTransitioning) return;
    const sim::Board* layoutBoard = findBoard(state.layout, boardId);
    const auto view = state.boards.find(std::string(boardId));
    if (!layoutBoard || view == state.boards.end()) return;

    sim::Transform upright = layoutBoard->transform;
    const bool wasUnderside = view->second.underside;
    const float fromAngle = wasUnderside ? glm::pi<float>() : 0.0f;
    if (wasUnderside) {
        upright.rotationRadians.x -= glm::pi<float>();
        upright.positionMeters.y -= kFlippedPlugClearanceWyrm * 0.1f;
    }
    const float toAngle = underside ? glm::pi<float>() : 0.0f;
    view->second.underside = underside;
    flipAnimation_ = FlipAnimation{std::string(boardId), upright, fromAngle,
                                   toAngle, 0.0f, wasUnderside, underside};
    state.boardTransitioning = true;
}

void WorkbenchInput::beginFocus(ViewState& state, std::string_view boardId) {
    if (state.boardTransitioning || !state.boards.contains(std::string(boardId))) return;
    state.selectedBoard = std::string(boardId);
    state.focusedBoard = true;
    state.tool = Tool::Hand;
    state.previewComponent.reset();
    state.boards.at(state.selectedBoard).caseMode = CaseMode::Off;
    if (state.boards.at(state.selectedBoard).underside) {
        beginFlip(state, state.selectedBoard, false);
    }
    const glm::vec3 position = matrixPosition(state.boards.at(state.selectedBoard).pose);
    cameraAnimation_ = CameraAnimation{0.0f, target_, position + glm::vec3(0, 0.012f, 0),
                                      distance_, kFocusDistance, yaw_, yaw_, elevation_,
                                      glm::radians(78.0f)};
    state.boardTransitioning = true;
}

void WorkbenchInput::updateAnimations(float dt, Session& session, bool connected,
                                     ViewState& state) {
    constexpr float duration = 0.42f;
    if (flipAnimation_) {
        auto& animation = *flipAnimation_;
        animation.elapsed = std::min(duration, animation.elapsed + dt);
        const float t = easeInOut(animation.elapsed / duration);
        const float angle = animation.fromAngle +
                            (animation.toAngle - animation.fromAngle) * t;
        const sim::Transform pose = transformAtAngle(animation.baseTransform, angle);
        state.boards.at(animation.board).pose = worldPose(pose);
        if (state.focusedBoard && state.selectedBoard == animation.board) {
            const float focusedHeight = matrixPosition(state.boards.at(animation.board).pose).y + 0.012f;
            if (cameraAnimation_) cameraAnimation_->toTarget.y = focusedHeight;
            else {
                target_.y = focusedHeight;
                updateCameraFromOrbit(state);
            }
        }
        if (animation.elapsed >= duration) {
            const sim::Transform finalPose = transformAtAngle(animation.baseTransform,
                                                               animation.toAngle);
            if (connected) {
                try {
                    const auto result = session.apply(daemon::MoveBoard{animation.board, finalPose});
                    if (result.applied) {
                        state.boards.at(animation.board).pose = worldPose(finalPose);
                        state.notice = animation.toUnderside ? "Board flipped to its solder side."
                                                             : "Board returned component-side up.";
                    } else {
                        const sim::Board* original = findBoard(state.layout, animation.board);
                        if (original) state.boards.at(animation.board).pose = worldPose(original->transform);
                        state.boards.at(animation.board).underside = animation.fromUnderside;
                        state.notice = "Board flip was rejected.";
                    }
                } catch (...) {
                    const sim::Board* original = findBoard(state.layout, animation.board);
                    if (original) state.boards.at(animation.board).pose = worldPose(original->transform);
                    state.boards.at(animation.board).underside = animation.fromUnderside;
                    flipAnimation_.reset();
                    state.boardTransitioning = cameraAnimation_.has_value();
                    throw;
                }
            } else {
                const sim::Board* original = findBoard(state.layout, animation.board);
                if (original) state.boards.at(animation.board).pose = worldPose(original->transform);
                state.boards.at(animation.board).underside = animation.fromUnderside;
                state.notice = "Disconnected: board flip was not saved.";
            }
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
        elevation_ = animation.fromElevation +
                    (animation.toElevation - animation.fromElevation) * t;
        updateCameraFromOrbit(state);
        if (animation.elapsed >= duration) cameraAnimation_.reset();
    }
    state.boardTransitioning = flipAnimation_.has_value() || cameraAnimation_.has_value();
}

void WorkbenchInput::handleKeys(const wyrm::core::InputState& input, Session& session,
                                bool connected, ViewState& state) {
    const auto pressed = [&input](wyrm::core::Key key) { return input.keyPressed(key); };
    releasePendingKeyboard(session, connected, state);
    if (uiKeyboardCaptured_) return;
    if (!keyboardFocused_ && connected && !hostKeysDown_.empty()) {
        for (auto& [key, held] : hostKeysDown_) {
            (void)key;
            held.releasePending = true;
        }
        releasePendingKeyboard(session, connected, state);
    }
    if (keyboardFocused_) {
        if (pressed(wyrm::core::Key::Escape) || pressed(wyrm::core::Key::F1)) {
            setKeyboardFocus(false, session, connected, state);
            return;
        }
        if (!connected) {
            state.notice = "Disconnected: terminal keyboard input is paused.";
            return;
        }
        for (unsigned raw = 0; raw < static_cast<unsigned>(wyrm::core::Key::Count); ++raw) {
            const auto key = static_cast<wyrm::core::Key>(raw);
            const auto position = terminalKeyPosition(key);
            if (!position) continue;
            if (input.keyPressed(key) && !hostKeysDown_.contains(key)) {
                if (session.apply(daemon::SetKey{keyboardFocusPart_, position->first,
                                                 position->second, true}).applied) {
                    hostKeysDown_.emplace(key, HostKeyState{
                        keyboardFocusPart_, position->first, position->second,
                        elapsed_, false});
                }
            }
            if (input.keyReleased(key)) {
                const auto held = hostKeysDown_.find(key);
                if (held != hostKeysDown_.end()) held->second.releasePending = true;
            }
        }
        return;
    }
    if (pressed(wyrm::core::Key::Escape) && removeArmed_) {
        setRemoveArmed(false, state);
        return;
    }
    if (pressed(wyrm::core::Key::F1)) {
        setKeyboardFocus(true, session, connected, state);
        return;
    }
    if (pressed(wyrm::core::Key::I)) state.inspectorOpen = !state.inspectorOpen;
    if (state.boardTransitioning) return;
    if (pressed(wyrm::core::Key::Num1)) selectTool(Tool::Hand, state);
    if (pressed(wyrm::core::Key::Num2)) selectTool(Tool::Place, state);
    if (pressed(wyrm::core::Key::Num3)) selectTool(Tool::Iron, state);
    if (pressed(wyrm::core::Key::Num4)) selectTool(Tool::Wick, state);
    if (pressed(wyrm::core::Key::Num5)) selectTool(Tool::Wire, state);
    if (pressed(wyrm::core::Key::Num6)) selectTool(Tool::Probe, state);
    if (pressed(wyrm::core::Key::C)) toggleCaseMode(state);
    if (pressed(wyrm::core::Key::P)) toggleSelectedPower(session, connected, state);
    if (pressed(wyrm::core::Key::F)) flipSelectedBoard(connected, state);
    if (pressed(wyrm::core::Key::Tab)) nextBoard(state);
    if (pressed(wyrm::core::Key::R)) resetCamera(state);
    if (pressed(wyrm::core::Key::N)) nextPart(state);
    if (pressed(wyrm::core::Key::L)) { state.placeKind = "led"; selectTool(Tool::Place, state); }
    if (pressed(wyrm::core::Key::G)) { state.placeKind = "resistor"; selectTool(Tool::Place, state); }
    if (pressed(wyrm::core::Key::B)) { state.placeKind = "button"; selectTool(Tool::Place, state); }
    if (pressed(wyrm::core::Key::E)) placeRotation_ = static_cast<std::uint8_t>((placeRotation_ + 1U) % 4U);
    if (pressed(wyrm::core::Key::Q)) placeRotation_ = static_cast<std::uint8_t>((placeRotation_ + 3U) % 4U);
}

void WorkbenchInput::releasePendingKeyboard(Session& session, bool connected,
                                             ViewState& state) {
    if (!connected) return;
    for (auto it = hostKeysDown_.begin(); it != hostKeysDown_.end();) {
        const HostKeyState& held = it->second;
        if (!held.releasePending ||
            elapsed_ - held.pressedAt < kMinimumKeyboardHoldSeconds) {
            ++it;
            continue;
        }
        const auto result = session.apply(
            daemon::SetKey{held.part, held.row, held.column, false});
        if (result.applied) state.notice = "Key released.";
        it = hostKeysDown_.erase(it);
    }
    if (!heldKeyboardPart_.empty() && heldKeyboardReleasePending_ &&
        elapsed_ - heldKeyboardPressedAt_ >= kMinimumKeyboardHoldSeconds) {
        const auto result = session.apply(
            daemon::SetKey{heldKeyboardPart_, heldKeyboardRow_, heldKeyboardColumn_, false});
        if (result.applied) state.notice = "Key released.";
        heldKeyboardPart_.clear();
        heldKeyboardReleasePending_ = false;
    }
}

void WorkbenchInput::cancelGesture(Session& session, bool connected, ViewState& state) {
    if (!heldButton_.empty() && connected) {
        (void)session.apply(daemon::SetButton{heldButton_, false});
        heldButton_.clear();
    }
    if (!heldKeyboardPart_.empty()) {
        heldKeyboardReleasePending_ = true;
        releasePendingKeyboard(session, connected, state);
    }
    if (!draggedBoard_.empty()) {
        if (const sim::Board* board = findBoard(state.layout, draggedBoard_)) {
            state.boards.at(draggedBoard_).pose = worldPose(board->transform);
        }
    }
    activePad_.reset();
    draggedPot_.clear();
    draggedEncoder_.clear();
    encoderDragPixels_ = 0.0f;
    draggedBoard_.clear();
    gesture_ = Gesture::None;
    state.start.reset();
    state.cursor.reset();
    state.previewComponent.reset();
}

InteractionFeedback WorkbenchInput::update(
    const wyrm::core::InputState& input, wyrm::core::Extent2D viewport,
    float deltaSeconds, Session& session, bool connected, ViewState& state) {
    InteractionFeedback feedback;
    const float dt = std::clamp(deltaSeconds, 0.0f, 0.1f);
    elapsed_ += dt;
    aspect_ = viewport.height == 0 ? 16.0f / 9.0f
                                   : static_cast<float>(viewport.width) /
                                         static_cast<float>(viewport.height);
    if (!cameraInitialized_) initCamera(state.camera);
    state.heat = std::max(0.0f, state.heat - dt / 0.45f);
    if (state.heat <= 0.0f) state.hotPad.reset();

    const bool leftButtonReset =
        !input.mouseDown(wyrm::core::MouseButton::Left) &&
        !input.mousePressed(wyrm::core::MouseButton::Left) &&
        !input.mouseReleased(wyrm::core::MouseButton::Left);
    const bool mouseInputReset = leftButtonReset &&
        (!heldButton_.empty() ||
         (!heldKeyboardPart_.empty() && !heldKeyboardReleasePending_) ||
         (gesture_ != Gesture::None && gesture_ != Gesture::Button &&
          gesture_ != Gesture::KeyboardKey));
    const bool hostKeyReset = std::ranges::any_of(
        hostKeysDown_, [&input](const auto& entry) {
            const auto& [key, held] = entry;
            return !held.releasePending && !input.keyDown(key) &&
                   !input.keyPressed(key) && !input.keyReleased(key);
        });
    if (mouseInputReset || hostKeyReset) {
        releaseHeldInputs(session, state, false);
        state.notice = "窗口焦点已切换，已释放按键和按钮。";
    }

    if (!connected && gesture_ != Gesture::None && gesture_ != Gesture::Button) {
        cancelGesture(session, false, state);
    }
    handleKeys(input, session, connected, state);
    updateAnimations(dt, session, connected, state);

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
            distance_ = std::clamp(distance_ * std::exp(-scroll.y * 0.12f), 0.28f, 7.0f);
            updateCameraFromOrbit(state);
        }
    }

    std::optional<BoardHit> hit;
    std::optional<ControlHit> buttonHit;
    std::optional<ControlHit> potHit;
    std::optional<ControlHit> encoderHit;
    std::optional<ControlHit> toggleHit;
    std::optional<ControlHit> regulatorHit;
    std::optional<KeyboardHit> keyboardHit;
    if (!uiPointerCaptured_) {
        hit = pickBoard(state.camera, state, viewport, pointer);
        if (state.tool == Tool::Hand) {
            keyboardHit = keyboardAtScreen(state, viewport, pointer);
            buttonHit = controlAtScreen(state, viewport, pointer, "button", 0.145f, 0.039f);
            if (!buttonHit) buttonHit = controlAtScreen(state, viewport, pointer,
                                                        "pet_button", 0.142f, 0.039f);
            potHit = controlAtScreen(state, viewport, pointer, "pot", 0.186f, 0.056f);
            encoderHit = controlAtScreen(state, viewport, pointer,
                                         "encoder", 0.1565f, 0.053f);
            toggleHit = switchAtScreen(state, viewport, pointer,
                                       "toggle", 0.164f, 0.0f, 0.019f, 0.04f);
            regulatorHit = switchAtScreen(state, viewport, pointer,
                                          "regulator", 0.0743f, 0.0298f,
                                          0.0122f, 0.038f);
        }
    }
    state.hover = hit ? std::optional<sim::Pad>(hit->pad) : std::nullopt;
    if (keyboardHit || buttonHit || potHit || encoderHit ||
        toggleHit || regulatorHit) {
        const sim::Part& part = keyboardHit ? keyboardHit->part
                                    : buttonHit ? buttonHit->part
                                    : toggleHit ? toggleHit->part
                                    : regulatorHit ? regulatorHit->part
                                    : potHit ? potHit->part : encoderHit->part;
        state.hover = padOnPart(state.layout, part.id);
    }

    if (state.boardTransitioning) {
        if (input.mouseReleased(wyrm::core::MouseButton::Left)) {
            cancelGesture(session, connected, state);
        }
        return feedback;
    }

    if (state.tool == Tool::Place && hit && !uiPointerCaptured_ &&
        !state.boards.at(hit->pad.board).underside) {
        state.previewComponent = sim::Part{};
        state.previewComponent->kind = state.placeKind;
        state.previewComponent->board = hit->pad.board;
        const sim::Board* board = findBoard(state.layout, hit->pad.board);
        if (board) {
            state.previewComponent->transform =
                placementTransform(session, *board, hit->pad,
                                   state.placeKind, placeRotation_);
        }
    } else {
        state.previewComponent.reset();
    }

    if (input.mousePressed(wyrm::core::MouseButton::Left) && !uiPointerCaptured_) {
        if (removeArmed_) {
            const sim::Part* target = keyboardHit ? &keyboardHit->part
                                      : buttonHit ? &buttonHit->part
                                      : toggleHit ? &toggleHit->part
                                      : regulatorHit ? &regulatorHit->part
                                      : encoderHit ? &encoderHit->part
                                      : potHit ? &potHit->part
                                      : hit ? partAtPad(state.layout, hit->pad)
                                            : nullptr;
            if (target) {
                state.selectedBoard = target->board;
                (void)removePart(session, connected, state, target->id);
            } else {
                state.notice = "点击器件焊盘以拆除元件。";
            }
        } else if (state.tool == Tool::Hand && keyboardHit) {
            state.selectedBoard = keyboardHit->part.board;
            if (connected && apply(session, state,
                                   daemon::SetKey{keyboardHit->part.id, keyboardHit->row,
                                                  keyboardHit->column, true},
                                   "Key pressed.", "Keyboard key was rejected.")) {
                heldKeyboardPart_ = keyboardHit->part.id;
                heldKeyboardRow_ = keyboardHit->row;
                heldKeyboardColumn_ = keyboardHit->column;
                heldKeyboardPressedAt_ = elapsed_;
                heldKeyboardReleasePending_ = false;
                gesture_ = Gesture::KeyboardKey;
            }
        } else if (state.tool == Tool::Hand && buttonHit) {
            state.selectedBoard = buttonHit->part.board;
            if (connected && apply(session, state,
                                   daemon::SetButton{buttonHit->part.id, true},
                                   "Button pressed.", "Button press was rejected.")) {
                heldButton_ = buttonHit->part.id;
                gesture_ = Gesture::Button;
            }
        } else if (state.tool == Tool::Hand && toggleHit) {
            state.selectedBoard = toggleHit->part.board;
            const bool enabled = normalizedControlValue(state, toggleHit->part) >= 0.5f;
            (void)apply(session, state,
                        daemon::SetSwitch{toggleHit->part.id, !enabled},
                        enabled ? "已关闭拨动开关。" : "已开启拨动开关。",
                        "拨动开关命令被拒绝。");
        } else if (state.tool == Tool::Hand && regulatorHit) {
            state.selectedBoard = regulatorHit->part.board;
            const bool enabled = normalizedControlValue(state, regulatorHit->part) >= 0.5f;
            (void)apply(session, state,
                        daemon::SetSwitch{regulatorHit->part.id, !enabled},
                        enabled ? "已关闭稳压器输出。" : "已开启稳压器输出。",
                        "稳压器命令被拒绝。");
        } else if (state.tool == Tool::Hand && potHit) {
            state.selectedBoard = potHit->part.board;
            const auto partFrame = state.parts.find(potHit->part.id);
            potStartValue_ = partFrame != state.parts.end() && partFrame->second.knob
                                 ? partFrame->second.knob->position
                                 : potHit->part.normalizedValue;
            potLastSentValue_ = potStartValue_;
            draggedPot_ = potHit->part.id;
            pressPosition_ = pointer;
            gestureMoved_ = false;
            gesture_ = Gesture::Pot;
        } else if (state.tool == Tool::Hand && encoderHit) {
            state.selectedBoard = encoderHit->part.board;
            draggedEncoder_ = encoderHit->part.id;
            encoderDragPixels_ = 0.0f;
            pressPosition_ = pointer;
            gestureMoved_ = false;
            gesture_ = Gesture::Encoder;
        } else if (hit) {
            state.selectedBoard = hit->pad.board;
            pressPosition_ = pointer;
            gestureMoved_ = false;
            switch (state.tool) {
            case Tool::Hand: {
                const auto floor = floorPoint(state.camera, viewport, pointer);
                const sim::Board* board = findBoard(state.layout, hit->pad.board);
                if (floor && board) {
                    draggedBoard_ = hit->pad.board;
                    dragBoardTransform_ = board->transform;
                    const glm::vec3 boardPosition = matrixPosition(
                        state.boards.at(hit->pad.board).pose);
                    dragOffset_ = boardPosition - *floor;
                    gesture_ = Gesture::DragBoard;
                }
                break;
            }
            case Tool::Place:
                gesture_ = Gesture::Place;
                activePad_ = hit->pad;
                break;
            case Tool::Iron:
                if (!state.boards.at(hit->pad.board).underside) {
                    state.notice = "Flip the board to its solder side before using Iron.";
                    break;
                }
                activePad_ = hit->pad;
                state.start = hit->pad;
                state.cursor = hit->worldPoint;
                gesture_ = Gesture::Iron;
                break;
            case Tool::Wick: {
                if (!connected) {
                    state.notice = "Disconnected: board edits are unavailable.";
                    break;
                }
                if (!state.boards.at(hit->pad.board).underside) {
                    state.notice = "Flip the board to its solder side before using Wick.";
                    break;
                }
                bool removed = false;
                const bool hasPadJoint = std::ranges::any_of(
                    state.layout.solderPads, [&hit](const sim::SolderPad& solder) {
                        return solder.pad == hit->pad;
                    });
                if (hasPadJoint) {
                    removed = apply(session, state, daemon::WickPad{hit->pad},
                                    "Clean joint removed.", "No solder joint at this pad.");
                } else {
                    const auto trace = std::ranges::find_if(state.layout.connections,
                        [&hit](const sim::Connection& connection) {
                            if (connection.kind != ConnectionKind::Solder ||
                                !connection.a.pad || !connection.b.pad) return false;
                            return *connection.a.pad == hit->pad || *connection.b.pad == hit->pad;
                        });
                    if (trace != state.layout.connections.end()) {
                        removed = apply(session, state,
                                        daemon::WickPads{*trace->a.pad, *trace->b.pad},
                                        "Clean joint removed.", "No solder trace at this pad.");
                    } else {
                        state.notice = "No solder joint at this pad.";
                    }
                }
                if (removed) {
                    state.hotPad = hit->pad;
                    state.heat = 1.0f;
                    feedback.sizzlePosition = hit->worldPoint;
                }
                break;
            }
            case Tool::Wire:
            case Tool::Probe:
                activePad_ = hit->pad;
                state.start = hit->pad;
                state.cursor = hit->worldPoint;
                gesture_ = state.tool == Tool::Wire ? Gesture::Wire : Gesture::Probe;
                break;
            }
        }
    }

    if (gesture_ == Gesture::DragBoard && !draggedBoard_.empty() &&
        input.mouseDown(wyrm::core::MouseButton::Left) && !uiPointerCaptured_) {
        if (glm::length(pointer - pressPosition_) > kPointerDragPixels) {
            gestureMoved_ = true;
            state.focusedBoard = false;
        }
        if (const auto floor = floorPoint(state.camera, viewport, pointer)) {
            const sim::Board* board = findBoard(state.layout, draggedBoard_);
            if (board) {
                dragBoardTransform_.positionMeters.x = (floor->x + dragOffset_.x) * 0.1f;
                dragBoardTransform_.positionMeters.z = (floor->z + dragOffset_.z) * 0.1f;
                state.boards.at(draggedBoard_).pose = worldPose(dragBoardTransform_);
            }
        }
    }

    if (gesture_ == Gesture::Pot && !draggedPot_.empty() &&
        input.mouseDown(wyrm::core::MouseButton::Left)) {
        if (glm::length(pointer - pressPosition_) > kPointerDragPixels) gestureMoved_ = true;
        const float value = std::clamp(potStartValue_ +
                                           (pressPosition_.x - pointer.x) / kPotPixelsPerTurn,
                                       0.0f, 1.0f);
        if (connected && std::abs(value - potLastSentValue_) >= kPotSendStep) {
            if (apply(session, state, daemon::SetKnob{draggedPot_, value},
                      "Pot position changed.", "Pot command was rejected.")) {
                potLastSentValue_ = value;
            }
        }
    }

    if (gesture_ == Gesture::Encoder && !draggedEncoder_.empty() &&
        input.mouseDown(wyrm::core::MouseButton::Left) && !uiPointerCaptured_) {
        encoderDragPixels_ += input.mouseDelta().x;
        if (glm::length(pointer - pressPosition_) > kPointerDragPixels) gestureMoved_ = true;
        const int steps = static_cast<int>(encoderDragPixels_ /
                                           kEncoderPixelsPerDetent);
        if (steps != 0 && connected &&
            apply(session, state, daemon::RotateEncoder{draggedEncoder_, steps},
                  "编码器已转动。", "编码器命令被拒绝。")) {
            encoderDragPixels_ -= steps * kEncoderPixelsPerDetent;
        }
    }

    if ((gesture_ == Gesture::Iron || gesture_ == Gesture::Wire ||
         gesture_ == Gesture::Probe) && activePad_ &&
        input.mouseDown(wyrm::core::MouseButton::Left) && !uiPointerCaptured_) {
        if (glm::length(pointer - pressPosition_) > kPointerDragPixels) gestureMoved_ = true;
        if (hit) {
            const float y = state.boards.at(hit->pad.board).underside
                                ? -kBoardThicknessWyrm : 0.0f;
            const sim::Board* board = findBoard(state.layout, hit->pad.board);
            if (board) {
                const sim::Vec3 localMeters = sim::gridToBoardMeters(
                    *board, static_cast<float>(hit->pad.x), static_cast<float>(hit->pad.z), y * 0.1f);
                state.cursor = glm::vec3(state.boards.at(hit->pad.board).pose *
                                         glm::vec4(worldUnits(localMeters), 1.0f));
            }
        } else if (gesture_ == Gesture::Wire) {
            state.cursor = floorPoint(state.camera, viewport, pointer);
        }
    }

    if (input.mouseReleased(wyrm::core::MouseButton::Left)) {
        if (gesture_ == Gesture::Button && !heldButton_.empty()) {
            if (connected) {
                (void)apply(session, state, daemon::SetButton{heldButton_, false},
                            "Button released.", "Button release was rejected.");
                heldButton_.clear();
            } else {
                state.notice = "Disconnected: button release is pending.";
            }
        } else if (gesture_ == Gesture::KeyboardKey && !heldKeyboardPart_.empty()) {
            heldKeyboardReleasePending_ = true;
            if (connected) {
                releasePendingKeyboard(session, connected, state);
            } else {
                state.notice = "Disconnected: keyboard release is pending.";
            }
        } else if (gesture_ == Gesture::DragBoard && !draggedBoard_.empty()) {
            if (!gestureMoved_) {
                const glm::vec2 clickDistance = pointer - lastClickPosition_;
                if (lastClickBoard_ == draggedBoard_ && lastClickTime_ >= 0.0 &&
                    elapsed_ - lastClickTime_ <= kDoubleClickSeconds &&
                    glm::length(clickDistance) <= kDoubleClickPixels) {
                    beginFocus(state, draggedBoard_);
                    lastClickTime_ = -1.0;
                    lastClickBoard_.clear();
                } else {
                    lastClickTime_ = elapsed_;
                    lastClickPosition_ = pointer;
                    lastClickBoard_ = draggedBoard_;
                }
            } else {
                lastClickTime_ = -1.0;
                lastClickBoard_.clear();
                if (connected) {
                    const daemon::ApplyResult result = session.apply(
                        daemon::MoveBoard{draggedBoard_, dragBoardTransform_});
                    state.notice = result.applied ? "Board moved." : "Board move was rejected.";
                    if (!result.applied) {
                        if (const sim::Board* original = findBoard(state.layout, draggedBoard_))
                            state.boards.at(draggedBoard_).pose = worldPose(original->transform);
                    }
                } else {
                    if (const sim::Board* original = findBoard(state.layout, draggedBoard_))
                        state.boards.at(draggedBoard_).pose = worldPose(original->transform);
                    state.notice = "Disconnected: board move was not saved.";
                }
            }
            draggedBoard_.clear();
        } else if (gesture_ == Gesture::Place && activePad_ && hit) {
            const sim::Board* board = findBoard(state.layout, hit->pad.board);
            const auto boardView = state.boards.find(hit->pad.board);
            if (!connected) {
                state.notice = "Disconnected: board edits are unavailable.";
            } else if (!board || boardView == state.boards.end()) {
                state.notice = "No board is selected.";
            } else if (boardView->second.underside) {
                state.notice = "Flip the board to its component side before placing parts.";
            } else if (!board->shellAsset.empty() && boardView->second.caseMode != CaseMode::Off) {
                state.notice = "Open the board case before placing components.";
            } else {
                const std::string channel =
                    state.placeKind == "entangled_pin" ? entangledChannel_ : "";
                if (state.placeKind == "entangled_pin" &&
                    !Session::validChannelName(channel)) {
                    state.notice = "请先在工具栏选择或输入纠缠频道。";
                } else {
                    const sim::Transform transform =
                        placementTransform(session, *board, hit->pad,
                                           state.placeKind, placeRotation_);
                    const auto result = session.apply(daemon::PlacePart{
                        state.placeKind, hit->pad.board, transform, channel});
                    if (result.applied && result.createdId) {
                        state.notice = state.placeKind == "host_uart"
                            ? "已放置主机串口桥；PTY 桥接须由守护进程单独授权。"
                            : "已放置 " + partDisplayName(state.placeKind) + "。";
                    } else {
                        state.notice = "此位置无法放置该器件。";
                    }
                }
            }
        } else if (gesture_ == Gesture::Iron && activePad_) {
            if (!connected) {
                state.notice = "Disconnected: board edits are unavailable.";
            } else if (hit && hit->pad.board == activePad_->board) {
                const bool changed = hit->pad == *activePad_
                    ? apply(session, state, daemon::SolderPad{hit->pad},
                            "Clean solder joint flowed.", "No new joint at this pad.")
                    : apply(session, state, daemon::SolderPads{*activePad_, hit->pad},
                            "Clean solder trace flowed.", "Those pads could not be soldered.");
                if (changed) {
                    state.hotPad = hit->pad;
                    state.heat = 1.0f;
                    feedback.sizzlePosition = hit->worldPoint;
                }
            } else {
                state.notice = "Solder traces must stay on one board.";
            }
        } else if (gesture_ == Gesture::Wire && activePad_ && hit) {
            if (!connected) {
                state.notice = "Disconnected: board edits are unavailable.";
            } else if (hit->pad != *activePad_) {
                const bool internal = hit->pad.board == activePad_->board;
                const sim::Board* board = findBoard(state.layout, hit->pad.board);
                const auto boardView = state.boards.find(hit->pad.board);
                if (internal && board && boardView != state.boards.end() &&
                    !boardView->second.assembly.empty() &&
                    !boardView->second.underside) {
                    state.notice = "Flip this cased board to its underside for internal wires.";
                } else {
                    const auto existing = std::ranges::find_if(
                        state.layout.connections, [this, &hit](const sim::Connection& connection) {
                            return connection.kind == ConnectionKind::Wire &&
                                   connection.a.pad && connection.b.pad &&
                                   ((*connection.a.pad == *activePad_ && *connection.b.pad == hit->pad) ||
                                    (*connection.b.pad == *activePad_ && *connection.a.pad == hit->pad));
                        });
                    if (existing != state.layout.connections.end()) {
                        (void)apply(session, state,
                                    daemon::DisconnectPads{*activePad_, hit->pad},
                                    "Cable removed.", "Cable removal was rejected.");
                    } else {
                        (void)apply(session, state,
                                    daemon::ConnectPads{*activePad_, hit->pad},
                                    "Cable connected.", "Those pads could not be connected.");
                    }
                }
            }
        } else if (gesture_ == Gesture::Probe && activePad_) {
            if (hit) {
                state.probe = hit->pad;
                if (gestureMoved_ && scopeAdcPad(state.layout) == activePad_ &&
                    hit->pad != *activePad_) {
                    if (!connected) {
                        state.notice = "Disconnected: probe cable was not moved.";
                    } else {
                        const sim::Pad adcPad = *activePad_;
                        std::vector<sim::Pad> oldTargets;
                        for (const sim::Connection& connection : state.layout.connections) {
                            if (connection.kind != ConnectionKind::Wire ||
                                !connection.a.pad || !connection.b.pad) continue;
                            if (*connection.a.pad == adcPad) oldTargets.push_back(*connection.b.pad);
                            else if (*connection.b.pad == adcPad) oldTargets.push_back(*connection.a.pad);
                        }
                        const bool alreadyConnected = std::ranges::find(oldTargets, hit->pad) !=
                                                      oldTargets.end();
                        bool disconnected = true;
                        for (const sim::Pad& oldTarget : oldTargets) {
                            if (oldTarget == hit->pad) continue;
                            if (!session.apply(daemon::DisconnectPads{adcPad, oldTarget}).applied) {
                                disconnected = false;
                                break;
                            }
                        }
                        const bool connectedNew = alreadyConnected ||
                            (disconnected && session.apply(
                                daemon::ConnectPads{adcPad, hit->pad}).applied);
                        if (connectedNew) {
                            state.probe = hit->pad;
                            state.notice = "Scope ADC0 clipped to " + describePad(hit->pad) + ".";
                        } else {
                            for (const sim::Pad& oldTarget : oldTargets)
                                (void)session.apply(daemon::ConnectPads{adcPad, oldTarget});
                            state.probe = adcPad;
                            state.notice = "Scope ADC0 could not connect to that net.";
                        }
                    }
                } else {
                    state.notice = "Probe set to " + describePad(hit->pad) + ".";
                }
            } else {
                state.probe = activePad_;
                state.notice = "Probe set to " + describePad(*activePad_) + ".";
            }
        }

        if (gesture_ == Gesture::Pot && !draggedPot_.empty() &&
            connected && gestureMoved_) {
            const float finalValue = std::clamp(
                potStartValue_ + (pressPosition_.x - pointer.x) / kPotPixelsPerTurn,
                0.0f, 1.0f);
            if (std::abs(finalValue - potLastSentValue_) >= 1e-4f) {
                (void)apply(session, state, daemon::SetKnob{draggedPot_, finalValue},
                            "Pot position changed.", "Pot command was rejected.");
            }
        }

        gesture_ = Gesture::None;
        activePad_.reset();
        draggedPot_.clear();
        draggedEncoder_.clear();
        encoderDragPixels_ = 0.0f;
        draggedBoard_.clear();
        state.start.reset();
        state.cursor.reset();
        if (state.tool != Tool::Place) state.previewComponent.reset();
    }

    if (!heldButton_.empty() && input.mouseReleased(wyrm::core::MouseButton::Left) &&
        connected && gesture_ != Gesture::Button) {
        (void)session.apply(daemon::SetButton{heldButton_, false});
        heldButton_.clear();
    } else if (!heldButton_.empty() &&
               !input.mouseDown(wyrm::core::MouseButton::Left) &&
               !input.mouseReleased(wyrm::core::MouseButton::Left) && connected &&
               gesture_ != Gesture::Button) {
        (void)session.apply(daemon::SetButton{heldButton_, false});
        heldButton_.clear();
    }
    if (!heldKeyboardPart_.empty() &&
        (input.mouseReleased(wyrm::core::MouseButton::Left) ||
         !input.mouseDown(wyrm::core::MouseButton::Left)) &&
        gesture_ != Gesture::KeyboardKey) {
        heldKeyboardReleasePending_ = true;
    }
    releasePendingKeyboard(session, connected, state);
    return feedback;
}

void WorkbenchInput::setUiPointerCaptured(bool captured) noexcept {
    uiPointerCaptured_ = captured;
}

void WorkbenchInput::setUiKeyboardCaptured(bool captured) noexcept {
    uiKeyboardCaptured_ = captured;
}

} // namespace bitling::workbench
