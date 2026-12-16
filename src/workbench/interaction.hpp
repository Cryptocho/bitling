#pragma once

#include "workbench.hpp"

#include <wyrm/core/extent.hpp>
#include <wyrm/core/input.hpp>

#include <optional>
#include <string>

namespace bitling::workbench {

struct BoardHit final {
    Pad pad{};
    glm::vec3 localPoint{};
    glm::vec3 worldPoint{};
    float distance = 0.0f;
};

class WorkbenchInput final {
public:
    // Pointer coordinates and viewport use Wyrm's framebuffer-pixel convention.
    void update(const wyrm::core::InputState& input, wyrm::core::Extent2D viewport,
                float deltaSeconds, Circuit& circuit, ViewState& state);

    [[nodiscard]] static std::optional<BoardHit> pickBoard(
        const wyrm::render3d::Camera& camera, const std::array<glm::mat4, kBoardCount>& boards,
        const std::array<bool, kBoardCount>& underside, wyrm::core::Extent2D viewport,
        glm::vec2 pixel);
    [[nodiscard]] static glm::vec3 padWorld(const ViewState& state, Pad pad);

    void selectTool(Tool tool, Circuit& circuit, ViewState& state);
    void selectPlaceKind(std::string kind, ViewState& state);
    void toggleCaseMode(ViewState& state);
    void flipSelectedBoard(Circuit& circuit, ViewState& state);
    void toggleSelectedPower(Circuit& circuit, ViewState& state);
    void resetCamera(ViewState& state);

    // The small ImGui panel consumes pointer presses inside its reserved top-left area.
    void setUiPointerCaptured(bool captured) noexcept;

private:
    enum class Gesture : std::uint8_t { None, DragBoard, Iron, Wire, Button };

    void initCamera(const wyrm::render3d::Camera& camera);
    void updateCameraFromOrbit(ViewState& state);
    void updateBoardTransform(ViewState& state, std::uint8_t board, glm::vec3 position);
    void initializeBoardAngles(const ViewState& state);
    void beginFlip(ViewState& state, std::uint8_t board, bool underside);
    void beginFocus(ViewState& state, std::uint8_t board);
    void updateAnimations(float dt, ViewState& state);
    void handleKeys(const wyrm::core::InputState& input, Circuit& circuit, ViewState& state);
    [[nodiscard]] std::optional<ComponentPlacement> buttonAtScreen(
        const Circuit& circuit, const ViewState& state, wyrm::core::Extent2D viewport,
        glm::vec2 pixel) const;
    [[nodiscard]] std::optional<glm::vec3> floorPoint(
        const wyrm::render3d::Camera& camera, wyrm::core::Extent2D viewport,
        glm::vec2 pixel) const;
    void cancelGesture(Circuit& circuit, ViewState& state);

    bool cameraInitialized_ = false;
    bool uiPointerCaptured_ = false;
    bool dragMoved_ = false;
    float yaw_ = 0.0f;
    float elevation_ = glm::radians(54.0f);
    float distance_ = 1.56f;
    float aspect_ = 16.0f / 9.0f;
    std::uint8_t placeRotation_ = 0;
    bool boardAnglesInitialized_ = false;
    std::array<float, kBoardCount> boardAngles_{};
    glm::vec3 target_{-0.02f, 0.0675f, 0.005f};
    glm::vec2 pressPosition_{};
    glm::vec3 dragOffset_{};
    double elapsed_ = 0.0;
    double lastClickTime_ = -1.0;
    glm::vec2 lastClickPosition_{};
    std::optional<std::uint8_t> draggedBoard_{};
    std::optional<Pad> activePad_{};
    std::optional<std::string> heldButton_{};
    struct FlipAnimation final {
        std::uint8_t board = 0;
        float elapsed = 0.0f;
        float fromAngle = 0.0f;
        float toAngle = 0.0f;
        glm::vec3 position{};
    };
    struct CameraAnimation final {
        float elapsed = 0.0f;
        glm::vec3 fromTarget{};
        glm::vec3 toTarget{};
        float fromDistance = 0.0f;
        float toDistance = 0.0f;
        float fromYaw = 0.0f;
        float toYaw = 0.0f;
        float fromElevation = 0.0f;
        float toElevation = 0.0f;
    };
    std::optional<FlipAnimation> flipAnimation_{};
    std::optional<CameraAnimation> cameraAnimation_{};
    Gesture gesture_ = Gesture::None;
};

} // namespace bitling::workbench
