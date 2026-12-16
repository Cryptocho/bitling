#include "toolbar.hpp"
#include "workbench.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <stdexcept>

namespace bitling::workbench {
namespace {

using namespace wyrm::ui;
using wyrm::render2d::Color;
using wyrm::render2d::Font;
using Action = ToolbarAction;
using Text = std::string_view;

constexpr Color panel{0.045f, 0.070f, 0.082f, 0.96f};
constexpr Color ink{0.91f, 0.94f, 0.93f, 1};
constexpr Color mint{0.39f, 0.94f, 0.78f, 1};
constexpr Color amber{1.00f, 0.66f, 0.31f, 1};

Font loadFont(wyrm::graphics::Device& device, const std::optional<std::filesystem::path>& path) {
    if (path) return Font::load(device, *path, 16);
    // Prefer a CJK face; keep Latin text scalable even on a minimal desktop.
    for (const char* candidate : {
             "/usr/share/fonts/noto-cjk/NotoSansCJK-Medium.ttc",
             "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
             "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
             "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc",
             "/usr/share/fonts/google-noto-sans-cjk-vf-fonts/NotoSansCJK-VF.otf.ttc",
             "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
             "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
             "/usr/share/fonts/noto/NotoSans-Regular.ttf",
             "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"}) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(candidate, error)) continue;
        try {
            return Font::load(device, candidate, 16);
        } catch (const std::runtime_error&) {
            // An unreadable system font should not prevent launching the bench.
        }
    }
    return Font::builtin(device);
}

bool supportsChinese(const Font& font) {
    return font.hasGlyph(U'焊') && font.hasGlyph(U'板') && font.hasGlyph(U'针');
}

float hintScale(const Font& font) {
    return font.lineHeight() == 8 ? 1.5f : 0.9f;
}

// Keep arbitrary board/source names and notices to a single line without splitting UTF-8.
std::string fit(const Font& font, Text text, float scale, float width) {
    text = text.substr(0, text.find_first_of("\r\n"));
    if (font.measureText(text, scale).x <= width) return std::string(text);
    const Text dots = font.hasGlyph(U'…') ? "…" : "...";
    const float available = width - font.measureText(dots, scale).x;
    std::size_t lo = 0, hi = text.size();
    while (lo + 1 < hi) {
        auto cut = (lo + hi) / 2;
        while (cut > lo && (text[cut] & 0xc0) == 0x80) --cut;
        if (cut == lo) break;
        if (font.measureText(text.substr(0, cut), scale).x <= available) lo = cut;
        else hi = cut;
    }
    return std::string(text.substr(0, lo)).append(dots);
}

struct Button {
    Text id;
    Action action;
    Text label;
    Text help;
    float width;
    bool active = false;
};

constexpr std::array<Text, 6> keys{"1", "2", "3", "4", "5", "6"};

} // namespace

Toolbar::Toolbar(wyrm::graphics::Device& device, const std::optional<std::filesystem::path>& font)
    : font_(loadFont(device, font)), ui_(font_), chinese_(supportsChinese(font_)) {
    // Wyrm's UI takes a single face. A Latin --font should not turn user-supplied
    // Chinese names and notices into boxes when a CJK system font exists.
    if (font && !chinese_) {
        auto system = loadFont(device, std::nullopt);
        if (supportsChinese(system)) fallback_ = std::move(system);
    }
}

Font& Toolbar::labelFont(Text text) {
    if (fallback_ && std::ranges::any_of(text, [](unsigned char c) { return c >= 0x80; })) {
        return *fallback_;
    }
    return font_;
}

ToolbarResult Toolbar::update(const wyrm::core::InputState& input, wyrm::core::Extent2D viewport,
                              float dt, const ToolbarState& state) {
    const auto tr = [this](Text zh, Text en) { return chinese_ ? zh : en; };
    const Text part = state.part == "led" ? "LED" : state.part == "button" ? tr("按键", "Button")
                      : state.part == "resistor" ? tr("电阻", "Resistor") : state.part;
    const Text shell = state.caseMode == CaseMode::On ? tr("外壳", "Case")
                       : state.caseMode == CaseMode::XRay ? tr("透视", "X-ray") : tr("裸板", "PCB");
    const bool source = !state.device.empty();
    const bool typing = state.keyboardAvailable && state.keyboardFocused;
    const Text exitHint = tr("终端输入中，按 Esc 或 F1 退出", "Typing in terminal. Esc or F1 to exit.");
    const Button board[] = {
        {"board", Action::NextBoard, state.board, tr("Tab   切换电路板", "Tab   Next board"), 150},
        {"power", Action::Power, state.powered ? tr("通电", "On") : tr("断电", "Off"),
         tr("P   切换当前板的电源", "P   Toggle board power"), 94, state.powered},
        {"case", Action::Case, shell, tr("C   切换外壳、透视和裸板", "C   Cycle case, X-ray and PCB"), 84},
        {"flip", Action::Flip, tr("翻面", "Flip"), tr("F   翻转当前板", "F   Flip board"), 66},
        {"reset", Action::Reset, tr("全景", "Home"), tr("R   回到全景", "R   Reset camera"), 92},
        {"keyboard", Action::FocusKeyboard, typing ? tr("退出  Esc", "Exit  Esc") : tr("输入  F1", "Type  F1"),
         typing ? exitHint : tr("F1   用键盘向终端输入", "F1   Type in the terminal"), 108, typing},
    };
    const auto boardControls = std::span(board).first(std::size(board) - (state.keyboardAvailable ? 0 : 1));
    const Button audio[] = {
        {"audio", Action::Audio, state.audioEnabled ? tr("声音：开", "Audio on") : tr("声音：关", "Audio off"),
         tr("开启或关闭音频输出", "Toggle audio output"), 106, state.audioEnabled},
        {"source", Action::NextDevice, state.device, tr("切换监听音源", "Next monitor source"), 166},
        {"monitor", Action::DirectMonitor, state.directMonitor ? tr("直通监听", "Direct") : tr("3D 空间声", "3D sound"),
         tr("切换当前音源的空间声与耳机直通监听", "Toggle Direct Monitor for this source"), 116, state.directMonitor},
        {"inspector", Action::Inspector, tr("检查器", "Inspector"),
         tr("I   显示或隐藏检查器", "I   Toggle inspector"), 104, state.inspectorOpen},
    };
    const Button tools[] = {
        {keys[0], Action::Hand, tr("移动", "Hand"),
         tr("拖动电路板，双击聚焦", "Drag to move a board. Double-click to focus."), 94, state.tool == Tool::Hand},
        {keys[1], Action::Place, tr("放置", "Place"),
         tr("点击元件面放置，Q / E 旋转", "Click to place a part. Q / E to rotate."), 94, state.tool == Tool::Place},
        {keys[2], Action::Iron, tr("烙铁", "Iron"),
         tr("在背面点击焊盘上锡，拖动走线", "Click a rear pad to solder. Drag to lay a trace."), 94, state.tool == Tool::Iron},
        {keys[3], Action::Wick, tr("吸锡", "Wick"),
         tr("点击背面的焊点移除焊锡", "Click a joint on the back to desolder."), 94, state.tool == Tool::Wick},
        {keys[4], Action::Wire, tr("跳线", "Wire"),
         tr("拖动连接或拆除跳线。有壳板的内部走线在背面，外接线在正面。",
            "Drag between pads to add or remove a wire. Cased boards: internal wiring on back, external cables on front."),
         94, state.tool == Tool::Wire},
        {keys[5], Action::Probe, tr("探针", "Probe"),
         tr("点击焊盘测量电压，按 I 查看读数", "Click a pad to probe. Press I for readings."), 94, state.tool == Tool::Probe},
        {"part", Action::NextPart, part, tr("切换元件并进入放置模式", "Cycle part and select Place"), 122},
    };

    const float width = static_cast<float>(viewport.width);
    const float height = static_cast<float>(viewport.height);
    const bool stacked = width < (state.keyboardAvailable ? 1170 : 1060);
    const float inset = stacked ? 6 : 18;
    const float available = width - 2 * inset;
    showKeys_ = available >= 660 && !typing;
    powered_ = state.powered;
    fallbackLabels_.clear();
    PanelStyle root;
    root.alignX = Align::Center;
    root.padding = {inset, inset, inset, 6};
    ui_.begin(input, {width, height}, dt, root);

    auto group = [&](Text id, std::span<const Button> buttons) {
        float preferredWidth = 0;
        for (const auto& button : buttons) preferredWidth += button.width;
        const float ratio = std::min(1.0f, (available - 8 - 2 * (buttons.size() - 1)) / preferredWidth);
        const float rowHeight = stacked ? 32 : (id == "tools" ? 40 : 36);
        PanelStyle rail;
        rail.direction = Direction::Row;
        rail.padding = {4, 4, 4, 4};
        rail.gap = 2;
        rail.background = panel;
        rail.borderColor = {0.29f, 0.35f, 0.37f, 0.85f};
        rail.borderWidth = {1, 1, 1, 1};
        ui_.panel(id, rail);
        for (const auto& button : buttons) {
            if (!source && (button.action == Action::NextDevice || button.action == Action::DirectMonitor)) continue;
            const bool tool = button.action >= Action::Hand && button.action <= Action::Probe;
            const bool cycle = button.action == Action::NextBoard || button.action == Action::NextDevice ||
                               button.action == Action::NextPart || button.action == Action::Case;
            const float w = std::max(32.0f, std::floor(button.width * ratio));
            ButtonStyle style;
            style.size = {Axis::fixed(w), Axis::fixed(rowHeight)};
            style.padding = {tool && showKeys_ ? 26.0f : button.action == Action::Power ? 18.0f : 2.0f,
                             0, cycle ? 16.0f : 2.0f, 0};
            if (tool && button.active) {
                style.background = amber;
                style.hoverBackground = {1, 0.78f, 0.46f, 1};
                style.pressedBackground = {0.91f, 0.53f, 0.22f, 1};
                style.textColor = panel;
            } else {
                style.background = button.active ? Color{0.08f, 0.23f, 0.22f, 1} : Color{0.12f, 0.16f, 0.18f, 1};
                style.hoverBackground = {0.20f, 0.31f, 0.34f, 1};
                style.pressedBackground = {0.06f, 0.11f, 0.12f, 1};
                style.textColor = button.active ? mint : ink;
            }
            const float labelWidth = w - style.padding.left - style.padding.right - 2;
            auto& face = labelFont(button.label);
            if (&face != &font_) {
                fallbackLabels_.emplace_back(button.id, fit(face, button.label, 1, labelWidth));
                ui_.button(button.id, "", style);
            } else {
                style.fontSize = std::round(font_.lineHeight() * (width < 480 ? 0.85f : 1.0f));
                if (font_.lineHeight() == 8 && !button.label.empty()) {
                    // Builtin ASCII has square cells, unlike a proportional desktop font.
                    style.fontSize = std::clamp(std::floor(labelWidth / button.label.size()), 8.0f, 12.0f);
                }
                ui_.button(button.id, fit(font_, button.label, style.fontSize / font_.lineHeight(), labelWidth), style);
            }
        }
        ui_.endPanel();
    };

    PanelStyle top;
    top.size.width = Axis::grow();
    top.direction = stacked ? Direction::Column : Direction::Row;
    top.alignX = Align::Center;
    top.gap = 4;
    ui_.panel("top", top);
    group("board-controls", boardControls);
    if (!stacked) {
        ui_.panel("gap", {.size = {Axis::grow(), Axis::fit()}});
        ui_.endPanel();
    }
    group("sound-controls", audio);
    ui_.endPanel();
    ui_.panel("scene", {.size = {Axis::grow(), Axis::grow()}});
    ui_.endPanel();
    group("tools", tools);
    ui_.panel("hint", {.size = {Axis::grow(), Axis::fixed(30)}});
    ui_.endPanel();
    ui_.finish();

    ToolbarResult result;
    const bool hovered = ui_.hovered("board-controls") || ui_.hovered("sound-controls") || ui_.hovered("tools");
    Text help;
    for (const auto& button : tools) if (button.active) help = button.help;
    auto read = [&](std::span<const Button> buttons) {
        for (const auto& button : buttons) {
            if (ui_.clicked(button.id)) result.action = button.action;
            if (ui_.hovered(button.id)) help = button.help;
        }
    };
    read(boardControls);
    read(audio);
    read(tools);
    notice_ = !state.notice.empty() && !hovered;
    const auto message = notice_ ? state.notice : (typing ? exitHint : help);
    const auto& face = labelFont(message);
    hint_ = fit(face, message, hintScale(face), available - 20);
    const auto slot = ui_.bounds("hint").rect;
    const float hintWidth = face.measureText(hint_, hintScale(face)).x + 20;
    hintBox_ = {std::round(slot.x + (slot.width - hintWidth) / 2), slot.y, hintWidth, slot.height};

    const auto mouse = input.mousePosition();
    const bool overHint = mouse.x >= hintBox_.x && mouse.x < hintBox_.x + hintBox_.width &&
                          mouse.y >= hintBox_.y && mouse.y < hintBox_.y + hintBox_.height;
    constexpr auto left = wyrm::core::MouseButton::Left;
    // A press that leaves the strip must not place a part on release in the scene.
    if (input.mousePressed(left)) dragging_ = hovered || overHint;
    result.captured = hovered || overHint || dragging_;
    if (!input.mouseDown(left)) dragging_ = false;
    return result;
}

void Toolbar::render(wyrm::render2d::SpriteBatch& batch) {
    ui_.render(batch);
    for (const auto& [id, text] : fallbackLabels_) {
        const auto r = ui_.bounds(id).rect;
        const glm::vec2 center{r.x + (r.width - 14) / 2, r.y + r.height / 2};
        batch.drawText(*fallback_, text, glm::round(center - fallback_->measureText(text) * 0.5f), 1, ink);
    }
    for (Text id : {"board", "case", "source", "part"}) {
        const auto bounds = ui_.bounds(id);
        if (!bounds.found) continue;
        const auto r = bounds.rect;
        const float x = r.x + r.width - 12, y = r.y + r.height / 2;
        batch.drawLine({x - 2, y - 4}, {x + 2, y}, ink, 1.5f);
        batch.drawLine({x + 2, y}, {x - 2, y + 4}, ink, 1.5f);
    }
    const auto power = ui_.bounds("power").rect;
    batch.drawCircle({power.x + 13, power.y + power.height / 2}, 4, powered_ ? mint : Color{0.55f, 0.60f, 0.61f, 1});
    if (showKeys_) {
        const float scale = font_.lineHeight() == 8 ? 1.5f : 0.8f;
        for (Text key : keys) {
            const auto r = ui_.bounds(key).rect;
            const glm::vec2 middle{r.x + 16, r.y + r.height / 2};
            batch.drawRect({middle.x - 9, middle.y - 10, 18, 20}, panel);
            batch.drawText(font_, key, glm::round(middle - font_.measureText(key, scale) * 0.5f), scale, ink);
        }
    }
    auto& face = labelFont(hint_);
    const float y = hintBox_.y + (hintBox_.height - face.lineHeight() * hintScale(face)) / 2;
    batch.drawRect(hintBox_, panel);
    batch.drawText(face, hint_, {hintBox_.x + 10, std::round(y)}, hintScale(face), notice_ ? amber : ink);
}

} // namespace bitling::workbench
