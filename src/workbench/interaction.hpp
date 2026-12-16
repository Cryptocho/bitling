#pragma once

#include "workbench.hpp"

#include <wyrm/core/extent.hpp>
#include <wyrm/core/input.hpp>

#include <map>
#include <optional>
#include <string>
#include <utility>

namespace bitling::workbench {

class Session;

struct BoardHit final {
    sim::Pad pad{};
    glm::vec3 localPoint{};
    glm::vec3 worldPoint{};
    float distance = 0.0f;
};

struct InteractionFeedback final {
    std::optional<glm::vec3> sizzlePosition;
};

class WorkbenchInput final {
public:
    // Pointer coordinates and viewport use Wyrm's framebuffer-pixel convention.
    [[nodiscard]] InteractionFeedback update(
        const wyrm::core::InputState& input, wyrm::core::Extent2D viewport,
        float deltaSeconds, Session& session, bool connected, ViewState& state);

    [[nodiscard]] static std::optional<BoardHit> pickBoard(
        const wyrm::render3d::Camera& camera, const ViewState& state,
        wyrm::core::Extent2D viewport, glm::vec2 pixel);
    [[nodiscard]] static glm::vec3 padWorld(const ViewState& state,
                                            const sim::Pad& pad);
    [[nodiscard]] static std::optional<sim::Pad> scopeAdcPad(
        const sim::Layout& layout);

    void selectTool(Tool tool, ViewState& state);
    void nextPart(ViewState& state);
    void nextBoard(ViewState& state);
    void toggleCaseMode(ViewState& state);
    void setRemoveArmed(bool armed, ViewState& state);
    [[nodiscard]] bool removeArmed() const noexcept;
    void selectPart(std::string_view kind, ViewState& state);
    void selectEntangledChannel(std::string_view channelId, ViewState& state);
    [[nodiscard]] std::string_view entangledChannel() const noexcept;
    [[nodiscard]] bool removePart(Session& session, bool connected,
                                  ViewState& state, std::string_view id);
    void flipSelectedBoard(bool connected, ViewState& state);
    void toggleSelectedPower(Session& session, bool connected, ViewState& state);
    void setKeyboardFocus(bool focused, Session& session, bool connected,
                          ViewState& state);
    [[nodiscard]] bool keyboardFocused() const noexcept;
    void releaseHeldInputs(Session& session, ViewState& state,
                           bool clearKeyboardFocus = true);
    void resetCamera(ViewState& state);
    void focusBoard(ViewState& state, std::string_view board);

    void setUiPointerCaptured(bool captured) noexcept;
    void setUiKeyboardCaptured(bool captured, Session& session, ViewState& state);

private:
    enum class Gesture : std::uint8_t {
        None,
        DragBoard,
        Place,
        Iron,
        Wire,
        Probe,
        Button,
        KeyboardKey,
        Pot,
        Encoder,
    };

    struct ControlHit final {
        sim::Part part;
        glm::vec3 worldPoint{};
        float distance = 0.0f;
    };

    struct KeyboardHit final {
        sim::Part part;
        unsigned row = 0;
        unsigned column = 0;
        glm::vec3 worldPoint{};
        float distance = 0.0f;
    };

    struct FlipAnimation final {
        std::string board;
        sim::Transform baseTransform{};
        float fromAngle = 0.0f;
        float toAngle = 0.0f;
        float elapsed = 0.0f;
        bool fromUnderside = false;
        bool toUnderside = false;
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

    struct HostKeyState final {
        std::string part;
        unsigned row = 0;
        unsigned column = 0;
        double pressedAt = 0.0;
        bool releasePending = false;
    };

    void initCamera(const wyrm::render3d::Camera& camera);
    void updateCameraFromOrbit(ViewState& state);
    void updateAnimations(float dt, Session& session, bool connected,
                          ViewState& state);
    void beginFlip(ViewState& state, std::string_view board, bool underside);
    void beginFocus(ViewState& state, std::string_view board);
    void handleKeys(const wyrm::core::InputState& input, Session& session,
                    bool connected, ViewState& state);
    void releasePendingKeyboard(Session& session, bool connected,
                                ViewState& state);
    [[nodiscard]] std::optional<ControlHit> controlAtScreen(
        const ViewState& state, wyrm::core::Extent2D viewport, glm::vec2 pixel,
        std::string_view kind, float capHeight, float radius,
        float centerX = 0.0f, float centerZ = 0.0f) const;
    [[nodiscard]] std::optional<ControlHit> switchAtScreen(
        const ViewState& state, wyrm::core::Extent2D viewport, glm::vec2 pixel,
        std::string_view kind, float capHeight, float centerZ,
        float halfTravelX, float radius) const;
    [[nodiscard]] std::optional<KeyboardHit> keyboardAtScreen(
        const ViewState& state, wyrm::core::Extent2D viewport,
        glm::vec2 pixel) const;
    [[nodiscard]] std::optional<glm::vec3> floorPoint(
        const wyrm::render3d::Camera& camera, wyrm::core::Extent2D viewport,
        glm::vec2 pixel) const;
    [[nodiscard]] bool apply(Session& session, ViewState& state,
                             const daemon::Command& command,
                             std::string_view accepted,
                             std::string_view rejected) const;
    void cancelGesture(Session& session, bool connected, ViewState& state);

    bool cameraInitialized_ = false;
    bool uiPointerCaptured_ = false;
    bool removeArmed_ = false;
    bool uiKeyboardCaptured_ = false;
    bool gestureMoved_ = false;
    float yaw_ = 0.0f;
    float elevation_ = glm::radians(53.0f);
    float distance_ = 2.4f;
    float aspect_ = 16.0f / 9.0f;
    std::uint8_t placeRotation_ = 0;
    glm::vec3 target_{-0.02f, 0.105f, -0.26f};
    glm::vec2 pressPosition_{};
    glm::vec2 lastClickPosition_{};
    glm::vec3 dragOffset_{};
    double elapsed_ = 0.0;
    double lastClickTime_ = -1.0;
    std::string lastClickBoard_;
    std::string draggedBoard_;
    sim::Transform dragBoardTransform_{};
    std::string draggedPot_;
    std::string draggedEncoder_;
    float encoderDragPixels_ = 0.0f;
    float potStartValue_ = 0.5f;
    float potLastSentValue_ = 0.5f;
    std::optional<sim::Pad> activePad_;
    std::string heldButton_;
    std::string heldKeyboardPart_;
    unsigned heldKeyboardRow_ = 0;
    unsigned heldKeyboardColumn_ = 0;
    double heldKeyboardPressedAt_ = 0.0;
    bool heldKeyboardReleasePending_ = false;
    bool keyboardFocused_ = false;
    std::string keyboardFocusPart_;
    std::map<wyrm::core::Key, HostKeyState> hostKeysDown_;
    std::string entangledChannel_;
    Gesture gesture_ = Gesture::None;
    std::optional<FlipAnimation> flipAnimation_;
    std::optional<CameraAnimation> cameraAnimation_;
};

} // namespace bitling::workbench
