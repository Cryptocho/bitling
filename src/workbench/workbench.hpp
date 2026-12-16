#pragma once

#include "daemon/frame.hpp"

#include <wyrm/render3d.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace bitling::workbench {

using Pad = sim::Pad;

enum class CaseMode : std::uint8_t { On, XRay, Off };
enum class Tool : std::uint8_t { Hand, Place, Iron, Wick, Wire, Probe };

// Simulation and audio use metres. One Wyrm unit is 10 cm.
inline glm::vec3 worldUnits(sim::Vec3 meters) {
    return glm::vec3(meters.x, meters.y, meters.z) * 10.f;
}

inline glm::mat4 worldPose(const sim::Transform& transform) {
    const auto& r = transform.rotationRadians;
    auto pose = glm::translate(glm::mat4(1), worldUnits(transform.positionMeters));
    pose = glm::rotate(pose, r.z, {0, 0, 1});
    pose = glm::rotate(pose, r.y, {0, 1, 0});
    return glm::rotate(pose, r.x, {1, 0, 0});
}

struct BoardView final {
    glm::mat4 pose{1};
    CaseMode caseMode = CaseMode::On;
    bool underside = false;
    bool powered = true;
    // The assembly retains its internal cable routing and display style even
    // when its outer shell has been physically detached.
    std::string assembly{};
};

struct ViewState final {
    sim::Layout layout;
    std::map<std::string, BoardView> boards;
    std::map<std::string, daemon::PartFrame> parts;
    std::uint64_t sampleIndex = 0;
    wyrm::render3d::Camera camera{};
    Tool tool = Tool::Hand;
    bool inspectorOpen = false;
    bool focusedBoard = false;
    bool boardTransitioning = false;
    std::string placeKind = "led";
    std::string selectedBoard;
    std::string notice;
    std::optional<Pad> hover;
    std::optional<Pad> start;
    std::optional<glm::vec3> cursor;
    std::optional<Pad> probe;
    std::optional<Pad> hotPad;
    float heat = 0;
    std::optional<sim::Part> previewComponent;
};

[[nodiscard]] inline ViewState makeDefaultViewState(float aspectRatio = 16.f / 9, bool livingDesk = false) {
    ViewState state;
    auto& camera = state.camera;
    camera.target = livingDesk ? glm::vec3(-.045f, .115f, -.27f) : glm::vec3(-.02f, .105f, -.245f);
    const float aspect = std::isfinite(aspectRatio) && aspectRatio > 0 ? aspectRatio : 16.f / 9;
    const float distance = livingDesk ? 2.72f * std::max(1.f, 1.65f / aspect)
                                      : 2.40f * std::max(1.f, 1.25f / aspect);
    const float elevation = glm::radians(livingDesk ? 60.f : 53.f);
    const float azimuth = glm::radians(livingDesk ? 3.f : 6.f);
    const float horizontal = distance * std::cos(elevation);
    camera.position = camera.target + glm::vec3(horizontal * std::sin(azimuth),
                                                 distance * std::sin(elevation),
                                                 horizontal * std::cos(azimuth));
    camera.verticalFovRadians = glm::radians(32.f);
    camera.nearPlane = .02f;
    camera.farPlane = 12.f;
    return state;
}

// A frame can omit an unchanged layout. Keep the local drag/flip pose and
// enclosure choice across unrelated edits, but honor actual remote moves.
inline void syncViewState(const daemon::Frame& frame, ViewState& state) {
    state.sampleIndex = frame.sampleIndex;
    if (frame.layout) {
        std::map<std::string, BoardView> next;
        for (const auto& board : frame.layout->boards) {
            auto& view = next[board.id];
            const auto old = std::ranges::find(state.layout.boards, board.id, &sim::Board::id);
            if (old != state.layout.boards.end()) view = state.boards.at(board.id);
            view.assembly = board.shellAsset;
            if (const auto options = frame.compatibleShells.find(board.id);
                view.assembly.empty() && options != frame.compatibleShells.end()) {
                const auto& shells = options->second;
                const auto type = std::ranges::find_if_not(shells, &std::string::empty);
                if (type != shells.end()) view.assembly = *type;
            }
            if (old != state.layout.boards.end() && old->shellAsset != board.shellAsset)
                view.caseMode = CaseMode::On;
            if (old == state.layout.boards.end() || old->transform != board.transform) {
                view.pose = worldPose(board.transform);
                // Derive the side from the committed board normal. This also
                // handles reconnecting to a desk saved with a flipped board.
                view.underside = view.pose[1].y < 0.f;
            }
            view.powered = board.powered;
        }
        state.layout = *frame.layout;
        state.boards = std::move(next);
        if (!state.boards.contains(state.selectedBoard))
            state.selectedBoard = state.layout.boards.empty() ? "" : state.layout.boards.front().id;
        for (auto* pad : {&state.hover, &state.start, &state.probe, &state.hotPad})
            if (*pad && !state.boards.contains((*pad)->board)) pad->reset();
        if (state.previewComponent && !state.boards.contains(state.previewComponent->board))
            state.previewComponent.reset();
        state.parts.clear();
    }
    for (const auto& board : frame.boards) state.boards.at(board.id).powered = board.powered;
    for (const auto& part : frame.parts) state.parts.insert_or_assign(part.id, part);
}

} // namespace bitling::workbench
