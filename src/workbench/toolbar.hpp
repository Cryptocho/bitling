#pragma once

#include <wyrm/ui.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bitling::workbench {

enum class Tool : std::uint8_t;
enum class CaseMode : std::uint8_t;

// The caller owns selection and device routing. Keep shell/channel options alive
// until the corresponding selection result has been consumed.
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
    std::string_view shell{};
    std::span<const std::string_view> shellOptions{}; // Empty ID means no shell.
    std::string_view channel{};
    std::span<const std::string_view> channelOptions{};
    bool removeArmed = false;
};

enum class ToolbarAction : std::uint8_t {
    None, Hand, Place, Iron, Wick, Wire, Probe, NextPart, NextBoard,
    Case, Flip, Power, Inspector, Reset, Audio, NextDevice, DirectMonitor, FocusKeyboard,
    SelectPart, Remove, SelectShell, RemoveShell, SelectChannel,
    AddBoard // Add a separate 36x24 perfboard, not a part on the selected board.
};

struct ToolbarResult final {
    ToolbarAction action = ToolbarAction::None;
    bool captured = false;
    std::string_view part{}; // Stable kind ID for SelectPart.
    std::string_view shell{}; // Borrowed from shellOptions for SelectShell.
    std::string_view channel{}; // For SelectChannel; copy before the next update().
    bool keyboardCaptured = false; // Do not route these keystrokes to the bench or guest.
};

class Toolbar final {
public:
    using ReadClipboard = const char* (*)();
    explicit Toolbar(wyrm::graphics::Device& device,
                     const std::optional<std::filesystem::path>& font = std::nullopt,
                     ReadClipboard readClipboard = nullptr);
    [[nodiscard]] ToolbarResult update(const wyrm::core::InputState& input,
                                       wyrm::core::Extent2D viewport, float dt,
                                       const ToolbarState& state);
    void render(wyrm::render2d::SpriteBatch& batch);

private:
    struct Choice;
    struct ExtraLabel {
        std::string id;
        std::string text;
        float offset;
        wyrm::render2d::Color color;
    };
    wyrm::render2d::Font& labelFont(std::string_view text);
    void button(std::string_view id, std::string_view label, wyrm::ui::ButtonStyle style, float scale);
    void pickerRows(float width, std::span<const Choice> choices, bool tabs);
    void editChannel(const wyrm::core::InputState& input);

    wyrm::render2d::Font font_;
    wyrm::ui::Context ui_;
    bool chinese_;
    std::optional<wyrm::render2d::Font> fallback_;
    std::vector<ExtraLabel> fallbackLabels_;
    bool dragging_ = false;
    bool showKeys_ = false;
    bool powered_ = false;
    bool notice_ = false;
    std::string_view tray_; // Empty, a part group, "shells", or "channels".
    ReadClipboard readClipboard_;
    std::string channelName_;
    std::string hint_;
    wyrm::render2d::Rect hintBox_;
};

} // namespace bitling::workbench
