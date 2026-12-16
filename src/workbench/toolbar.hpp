#pragma once

#include <wyrm/ui.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bitling::workbench {

enum class Tool : std::uint8_t;
enum class CaseMode : std::uint8_t;

// Labels are borrowed only for update(). The caller owns selection and device routing.
struct ToolbarState final {
    Tool tool{};
    CaseMode caseMode{};
    std::string_view board;
    bool powered = false;
    std::string_view part = "led";
    bool inspectorOpen = false;
    std::string_view notice;
    bool audioEnabled = false;
    std::string_view device; // Empty when there is no monitorable source.
    bool directMonitor = false;
    bool keyboardAvailable = false;
    bool keyboardFocused = false;
};

enum class ToolbarAction : std::uint8_t {
    None, Hand, Place, Iron, Wick, Wire, Probe, NextPart, NextBoard,
    Case, Flip, Power, Inspector, Reset, Audio, NextDevice, DirectMonitor, FocusKeyboard
};

struct ToolbarResult final {
    ToolbarAction action = ToolbarAction::None;
    bool captured = false;
};

class Toolbar final {
public:
    explicit Toolbar(wyrm::graphics::Device& device,
                     const std::optional<std::filesystem::path>& font = std::nullopt);
    [[nodiscard]] ToolbarResult update(const wyrm::core::InputState& input,
                                       wyrm::core::Extent2D viewport, float dt,
                                       const ToolbarState& state);
    void render(wyrm::render2d::SpriteBatch& batch);

private:
    wyrm::render2d::Font& labelFont(std::string_view text);

    wyrm::render2d::Font font_;
    wyrm::ui::Context ui_;
    bool chinese_;
    std::optional<wyrm::render2d::Font> fallback_;
    std::vector<std::pair<std::string_view, std::string>> fallbackLabels_;
    bool dragging_ = false;
    bool showKeys_ = false;
    bool powered_ = false;
    bool notice_ = false;
    std::string hint_;
    wyrm::render2d::Rect hintBox_;
};

} // namespace bitling::workbench
