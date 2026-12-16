#include "toolbar.hpp"
#include "session.hpp"
#include "workbench.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <stdexcept>
#include <utility>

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
constexpr Color base{0.12f, 0.16f, 0.18f, 1};
constexpr Color border{0.29f, 0.35f, 0.37f, 0.85f};
constexpr Color hover{0.20f, 0.31f, 0.34f, 1};
constexpr Color pressed{0.06f, 0.11f, 0.12f, 1};
constexpr float swatchWidth = 160;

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

Text groupName(Text id, bool chinese) {
    if (id == "leds") return chinese ? "指示灯" : "LEDs";
    if (id == "passives") return chinese ? "基础" : "Basics";
    if (id == "controls") return chinese ? "控制" : "Controls";
    if (id == "logic") return chinese ? "逻辑" : "Logic";
    if (id == "mcu") return chinese ? "主控" : "MCU";
    if (id == "io") return chinese ? "接口" : "I/O";
    if (id == "fantasy") return chinese ? "幻想" : "Fantasy";
    return id;
}

Text shellName(Text id, bool chinese) {
    if (id.empty()) return chinese ? "卸下外壳" : "No shell";
    if (id == "scope_case") return chinese ? "示波器外壳" : "Scope";
    if (id == "synth_case") return chinese ? "合成器外壳" : "Synth";
    if (id == "pet_case") return chinese ? "掌机外壳" : "Pet";
    if (id == "terminal_case") return chinese ? "终端外壳" : "Terminal";
    if (id == "radio_case") return chinese ? "收音机外壳" : "Radio";
    if (id == "motherboard_tray") return chinese ? "主板托盘" : "Board tray";
    return id;
}

bool dismissShortcut(const wyrm::core::InputState& input, bool typing) {
    using Key = wyrm::core::Key;
    if (input.keyPressed(Key::Escape) || input.keyPressed(Key::F1)) return true;
    if (typing) return false;
    for (Key key : {Key::N, Key::L, Key::G, Key::B, Key::Tab, Key::Num1, Key::Num2,
                    Key::Num3, Key::Num4, Key::Num5, Key::Num6}) {
        if (input.keyPressed(key)) return true;
    }
    return false;
}

} // namespace

struct Toolbar::Choice {
    Text value;
    Text label;
    bool active = false;
};

void Toolbar::button(Text id, Text label, ButtonStyle style, float scale) {
    const float space = style.size.width.value - style.padding.left - style.padding.right - 2;
    auto& face = labelFont(label);
    if (&face != &font_) {
        const float offset = (style.padding.left - style.padding.right) / 2;
        fallbackLabels_.push_back({std::string(id), fit(face, label, 1, space), offset, style.textColor});
        ui_.button(id, "", style);
        return;
    }
    style.fontSize = std::round(font_.lineHeight() * scale);
    if (font_.lineHeight() == 8 && !label.empty()) {
        // Builtin ASCII has square cells, unlike a proportional desktop font.
        style.fontSize = std::clamp(std::floor(space / label.size()), 8.0f, 12.0f);
    }
    ui_.button(id, fit(font_, label, style.fontSize / font_.lineHeight(), space), style);
}

// Put the tabs next to the dock so changing the number of items never moves them.
void Toolbar::pickerRows(float width, std::span<const Choice> choices, bool tabs) {
    const int maxColumns = tabs ? (width >= 640 ? static_cast<int>(width / 72) : width >= 370 ? 5 : 4)
                                : (width >= 640 ? 4 : width >= 370 ? 3 : 2);
    PanelStyle row;
    row.direction = Direction::Row;
    row.gap = 4;
    while (!choices.empty()) {
        // Keep the rows balanced (e.g. 3 + 3, not 4 + 2).
        const int count = static_cast<int>(choices.size());
        const int rows = (count + maxColumns - 1) / maxColumns;
        const int columns = (count + rows - 1) / rows;
        const float w = std::floor((width - 12 - (columns - 1) * row.gap) / columns);
        ui_.panel("", row);
        for (const auto& option : choices.first(columns)) {
            ButtonStyle style;
            style.size = {Axis::fixed(w), Axis::fixed(tabs ? 32 : 36)};
            style.padding = {1, 0, 1, 0};
            if (!tabs && tray_ == "leds" && w >= swatchWidth) style.padding.left = 36;
            style.background = tabs ? panel : base;
            style.hoverBackground = hover;
            style.pressedBackground = pressed;
            style.textColor = option.active ? (tabs ? mint : amber) : ink;
            if (tabs && option.value == "remove") style.textColor = {1, 0.59f, 0.47f, 1};
            if (option.active) {
                style.borderColor = style.textColor;
                style.borderWidth = tabs ? Insets{0, 0, 0, 2} : Insets{1, 1, 1, 1};
            }
            // User-defined channel names must not collide with other Clay IDs.
            const auto id = std::string(tabs ? "tab:" : "item:").append(option.value);
            button(id, option.label, style, tabs ? 0.9f : 1.0f);
        }
        ui_.endPanel();
        choices = choices.subspan(columns);
    }
}

void Toolbar::editChannel(const wyrm::core::InputState& input) {
    using Key = wyrm::core::Key;
    // A fast Ctrl+V can arrive as V-down and Ctrl-up in the same poll.
    // An ordinary V produces committed text; never fetch the clipboard for it.
    const bool ctrl = input.keyDown(Key::LeftControl) || input.keyDown(Key::RightControl) ||
                      input.keyReleased(Key::LeftControl) || input.keyReleased(Key::RightControl);
    if (input.keyPressed(Key::Backspace) && !channelName_.empty()) {
        auto last = channelName_.size() - 1;
        while (last && (channelName_[last] & 0xc0) == 0x80) --last;
        channelName_.resize(ctrl ? 0 : last);
    }
    if (ctrl && input.keyPressed(Key::V) && input.textInput().empty() && readClipboard_) {
        if (const char* pasted = readClipboard_()) channelName_.append(pasted);
    } else {
        // Use committed UTF-8 (including IME output), not the physical key map.
        channelName_.append(input.textInput());
    }
}

Toolbar::Toolbar(wyrm::graphics::Device& device, const std::optional<std::filesystem::path>& font,
                 ReadClipboard readClipboard)
    : font_(loadFont(device, font)), ui_(font_), chinese_(supportsChinese(font_)),
      readClipboard_(readClipboard) {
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
    const auto catalog = Session::supportedPartCatalog();
    const auto selected = std::ranges::find(catalog, state.part, &sim::PartCatalogItem::kind);
    const Text part = selected == catalog.end() ? state.part : tr(selected->nameZh, selected->nameEn);
    const bool removing = state.removeArmed;
    const bool channels = !removing && state.tool == Tool::Place && state.part == "entangled_pin";
    if ((tray_ == "channels" && !channels) || (tray_ == "shells" && state.shellOptions.empty())) tray_ = {};
    const bool picker = !tray_.empty();
    const bool editing = tray_ == "channels";
    if (editing) editChannel(input);
    const bool canSubmit = editing && Session::validChannelName(channelName_);
    const bool invalidName = editing && !channelName_.empty() && !canSubmit;
    const auto partCaption = [&]() -> std::string {
        if (removing) return std::string(tr("拆件", "Remove"));
        if (channels) {
            if (state.channel.empty()) return std::string(tr("频道", "Channel"));
            return std::string(viewport.width < 600 ? Text{} : tr("频道 ", "Channel ")).append(state.channel);
        }
        if (viewport.width < 600) return std::string(tr("元件", "Parts"));
        if (state.tool == Tool::Place) return std::string(part);
        return std::string(tr("元件  ", "Parts  ")).append(part);
    }();
    std::string placementHint(tr("点击放置 ", "Click to place "));
    placementHint.append(part).append(tr("，Q / E 旋转", ". Q / E to rotate."));
    const Text shell = state.caseMode == CaseMode::On ? tr("外壳", "Case")
                       : state.caseMode == CaseMode::XRay ? tr("透视", "X-ray") : tr("裸板", "PCB");
    const bool source = !state.device.empty();
    const bool typing = state.keyboardAvailable && state.keyboardFocused;
    const bool compactAdd = viewport.width < 620 && !state.board.empty();
    const Text exitHint = tr("终端输入中，按 Esc 或 F1 退出", "Typing in terminal. Esc or F1 to exit.");
    const Button board[] = {
        {"board", Action::NextBoard, state.board, tr("Tab   切换电路板", "Tab   Next board"), 162},
        {"power", Action::Power, state.powered ? tr("通电", "On") : tr("断电", "Off"),
         tr("P   切换当前板的电源", "P   Toggle board power"), 94, state.powered},
        {"case", Action::Case, shell, tr("C   切换外壳、透视和裸板", "C   Cycle case, X-ray and PCB"), 84},
        {"flip", Action::Flip, tr("翻面", "Flip"), tr("F   翻转当前板", "F   Flip board"), 66},
        {"reset", Action::Reset, tr("全景", "Home"), tr("R   回到全景", "R   Reset camera"), 92},
        {"keyboard", Action::FocusKeyboard, viewport.width < 380 ? (typing ? "Esc" : "F1")
                                      : typing ? tr("退出  Esc", "Exit  Esc") : tr("输入  F1", "Type  F1"),
         typing ? exitHint : tr("F1   用键盘向终端输入", "F1   Type in the terminal"), 108, typing},
        {"add-board", Action::AddBoard, compactAdd ? "+" : tr("+ 洞洞板", "+ Board"),
         tr("添加一块 36 × 24 扩展洞洞板", "Add a 36 x 24 perfboard"), compactAdd ? 68.0f : 88.0f},
    };
    const auto boardControls = state.board.empty() ? std::span(board).last(1) : std::span<const Button>(board);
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
        {keys[1], Action::Place, tr("放置", "Place"), placementHint, 94, state.tool == Tool::Place},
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
        {"part", Action::None, partCaption, state.shellOptions.empty()
            ? tr("选择元件或拆件，按 N 切换元件", "Choose or remove a part. N cycles parts.")
            : tr("选择元件、拆件或换壳，按 N 切换元件", "Choose a part, remove one or change shells. N cycles parts."),
            160, picker || removing},
    };

    const float width = static_cast<float>(viewport.width);
    const float height = static_cast<float>(viewport.height);
    const bool stacked = width < (state.keyboardAvailable ? 1270 : 1160);
    const float inset = stacked ? 6 : 18;
    const float available = width - 2 * inset;
    showKeys_ = available >= 690 && !typing && !editing;
    powered_ = state.powered;
    fallbackLabels_.clear();
    PanelStyle root;
    root.alignX = Align::Center;
    root.padding = {inset, inset, inset, 6};
    ui_.begin(input, {width, height}, dt, root);

    auto group = [&](Text id, std::span<const Button> buttons) {
        const auto visible = [&](const Button& button) {
            if (button.action == Action::FocusKeyboard) return state.keyboardAvailable;
            if (button.action == Action::NextDevice || button.action == Action::DirectMonitor) return source;
            return true;
        };
        float preferredWidth = 0;
        int count = 0;
        for (const auto& button : buttons) {
            if (!visible(button)) continue;
            preferredWidth += button.width;
            ++count;
        }
        const float ratio = std::min(1.0f, (available - 8 - 2 * (count - 1)) / preferredWidth);
        const float rowHeight = stacked ? 32 : (id == "tools" ? 40 : 36);
        PanelStyle rail;
        rail.direction = Direction::Row;
        rail.padding = {4, 4, 4, 4};
        rail.gap = 2;
        rail.background = panel;
        rail.borderColor = border;
        rail.borderWidth = {1, 1, 1, 1};
        ui_.panel(id, rail);
        for (const auto& button : buttons) {
            if (!visible(button)) continue;
            const bool tool = button.action >= Action::Hand && button.action <= Action::Probe;
            const bool cycle = button.action == Action::NextBoard || button.action == Action::NextDevice ||
                               button.id == "part" || button.action == Action::Case;
            const float w = std::max(26.0f, std::floor(button.width * ratio));
            ButtonStyle style;
            style.size = {Axis::fixed(w), Axis::fixed(rowHeight)};
            const float padding = w < 34 ? 0.0f : 2.0f;
            style.padding = {tool && showKeys_ ? 26.0f : button.action == Action::Power && w >= 52 ? 18.0f : padding,
                             0, cycle && w >= 72 ? 16.0f : padding, 0};
            if ((tool && button.active && !removing) || (button.id == "part" && removing)) {
                style.background = amber;
                style.hoverBackground = {1, 0.78f, 0.46f, 1};
                style.pressedBackground = {0.91f, 0.53f, 0.22f, 1};
                style.textColor = panel;
            } else {
                const bool active = button.active && !(tool && removing);
                style.background = active ? Color{0.08f, 0.23f, 0.22f, 1} : base;
                style.hoverBackground = hover;
                style.pressedBackground = pressed;
                style.textColor = active ? mint : ink;
            }
            this->button(button.id, button.label, style, width < 380 ? 0.7f : width < 480 ? 0.85f : 1.0f);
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
    std::vector<Choice> tabs;
    std::vector<Choice> items;
    if (picker) {
        for (const auto& item : catalog) {
            if (std::ranges::find(tabs, item.groupId, &Choice::value) == tabs.end()) {
                tabs.push_back({item.groupId, groupName(item.groupId, chinese_), item.groupId == tray_});
            }
            if (item.groupId == tray_) {
                const Text label = tray_ == "mcu" && available < 480
                    ? item.kind : tr(item.nameZh, item.nameEn);
                items.push_back({item.kind, label, item.kind == state.part});
            }
        }
        if (!state.shellOptions.empty()) {
            tabs.push_back({"shells", tr("换壳", "Shells"), tray_ == "shells"});
            if (tray_ == "shells") {
                for (Text id : state.shellOptions) {
                    items.push_back({id, shellName(id, chinese_), id == state.shell});
                }
            }
        }
        if (channels) {
            tabs.push_back({"channels", tr("频道", "Channel"), tray_ == "channels"});
            if (tray_ == "channels") {
                for (Text id : state.channelOptions) items.push_back({id, id, id == state.channel});
            }
        }
        tabs.push_back({"remove", tr("拆件", "Remove"), removing});
        const float trayWidth = std::min(available, 744.0f);
        PanelStyle box;
        box.size.width = Axis::fixed(trayWidth);
        box.padding = {6, 6, 6, 6};
        box.gap = 4;
        box.background = panel;
        box.borderWidth = {1, 1, 1, 1};
        box.borderColor = border;
        ui_.panel("parts", box);
        pickerRows(trayWidth, items, false);
        if (editing) {
            PanelStyle row;
            row.direction = Direction::Row;
            row.gap = 4;
            row.size.width = Axis::grow();
            ui_.panel("new-channel", row);
            PanelStyle field;
            field.size = {Axis::grow(), Axis::fixed(36)};
            field.borderColor = invalidName ? amber : mint;
            field.borderWidth = {0, 0, 0, 2};
            field.background = base;
            ui_.panel("channel-entry", field);
            ui_.endPanel();
            ButtonStyle submit;
            submit.size = {Axis::fixed(94), Axis::fixed(36)};
            submit.padding = {};
            submit.background = canSubmit ? mint : base;
            submit.hoverBackground = canSubmit ? ink : base;
            submit.pressedBackground = canSubmit ? amber : base;
            submit.textColor = canSubmit ? panel : Color{0.58f, 0.64f, 0.66f, 1};
            button("set-channel", tr("确定", "Use"), submit, 1);
            ui_.endPanel();
        }
        pickerRows(trayWidth, tabs, true);
        ui_.endPanel();
    }
    group("tools", tools);
    ui_.panel("hint", {.size = {Axis::grow(), Axis::fixed(30)}});
    ui_.endPanel();
    ui_.finish();

    ToolbarResult result;
    const bool hovered = ui_.hovered("board-controls") || ui_.hovered("sound-controls") ||
                         ui_.hovered("tools") || ui_.hovered("parts");
    Text help;
    for (const auto& button : tools) if (button.active && button.id != "part") help = button.help;
    if (removing) help = tr("点击要拆下的元件", "Click a part to remove it.");
    auto read = [&](std::span<const Button> buttons) {
        for (const auto& button : buttons) {
            if (ui_.clicked(button.id)) result.action = button.action;
            if (ui_.hovered(button.id)) help = button.help;
        }
    };
    read(boardControls);
    read(audio);
    read(tools);
    if (picker) {
        help = tr("选择元件后点击放置，按 Esc 收起", "Choose a part. Esc closes the tray.");
        if (tray_ == "mcu") help = tr("每块扩展洞洞板只能放一枚匹配型号的主控", "One matching MCU per 36 x 24 perfboard.");
        if (tray_ == "shells") help = tr("为当前电路板更换外壳", "Change the shell on the selected board.");
        if (editing) {
            help = invalidName
                ? tr("频道名不能全为空白或含有控制字符", "Use a nonblank name without control characters.")
                : tr("输入频道名，Enter 确认，Esc 取消", "Channel name: Enter to use, Esc to cancel.");
            using Key = wyrm::core::Key;
            if (canSubmit && !input.keyPressed(Key::Escape) &&
                (ui_.clicked("set-channel") || input.keyPressed(Key::Enter) || input.keyPressed(Key::KeypadEnter))) {
                result.action = Action::SelectChannel;
                result.channel = channelName_;
            }
        }
        for (const auto& tab : tabs) {
            const auto id = std::string("tab:").append(tab.value);
            if (tab.value == "remove") {
                if (ui_.hovered(id)) help = tr("点击拆下单个元件", "Click to remove one component.");
                if (ui_.clicked(id)) result.action = Action::Remove;
            } else if (ui_.clicked(id)) {
                tray_ = tab.value;
            }
        }
        for (const auto& item : items) {
            const auto id = std::string("item:").append(item.value);
            if (ui_.hovered(id) && tray_ != "mcu") {
                help = tray_ == "io" && item.value == "host_uart"
                    ? tr("主机 UART 桥接需守护进程单独授权", "Host UART bridging requires separate daemon authorization.")
                    : item.label;
            }
            if (!ui_.clicked(id)) continue;
            if (tray_ == "shells") {
                result.action = item.value.empty() ? Action::RemoveShell : Action::SelectShell;
                result.shell = item.value;
            } else if (tray_ == "channels") {
                result.action = Action::SelectChannel;
                result.channel = item.value;
            } else {
                result.action = Action::SelectPart;
                result.part = item.value;
            }
        }
    }
    notice_ = !picker && !state.notice.empty() && !hovered;
    const auto message = notice_ ? state.notice : (typing && !picker ? exitHint : help);
    const auto& face = labelFont(message);
    hint_ = fit(face, message, hintScale(face), available - 20);
    const auto slot = ui_.bounds("hint").rect;
    const float hintWidth = face.measureText(hint_, hintScale(face)).x + 20;
    hintBox_ = {std::round(slot.x + (slot.width - hintWidth) / 2), slot.y, hintWidth, slot.height};

    const auto mouse = input.mousePosition();
    const bool overHint = mouse.x >= hintBox_.x && mouse.x < hintBox_.x + hintBox_.width &&
                          mouse.y >= hintBox_.y && mouse.y < hintBox_.y + hintBox_.height;
    constexpr auto left = wyrm::core::MouseButton::Left;
    const bool dismiss = picker && input.mousePressed(left) && !hovered;
    if (ui_.clicked("part")) {
        if (picker) tray_ = {};
        else if (channels) tray_ = "channels";
        else if (!catalog.empty()) tray_ = (selected == catalog.end() ? catalog.front() : *selected).groupId;
    } else if (picker && (dismiss || result.action != Action::None || dismissShortcut(input, typing || editing))) {
        tray_ = {};
    }
    if (!editing && tray_ == "channels") channelName_.clear();
    // Keep Enter/Esc captured on the frame in which they close the editor.
    result.keyboardCaptured = editing || tray_ == "channels";
    // A press that leaves the strip must not place a part on release in the scene.
    if (input.mousePressed(left)) dragging_ = hovered || overHint || dismiss;
    result.captured = hovered || overHint || dragging_;
    if (!input.mouseDown(left)) dragging_ = false;
    return result;
}

void Toolbar::render(wyrm::render2d::SpriteBatch& batch) {
    ui_.render(batch);
    if (const auto field = ui_.bounds("channel-entry"); field.found) {
        const auto r = field.rect;
        const Text placeholder = chinese_ ? "新建频道…" : "New channel...";
        Text text = channelName_.empty() ? placeholder : Text(channelName_);
        // Shape only a visible tail for large pastes. Keep the submitted value intact.
        if (text.size() > 512) {
            text.remove_prefix(text.size() - 512);
            while (!text.empty() && (text.front() & 0xc0) == 0x80) text.remove_prefix(1);
        }
        std::string singleLine(text);
        for (char& c : singleLine) {
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = '?';
        }
        text = singleLine;
        auto& face = labelFont(text);
        const float scale = face.lineHeight() == 8 ? 1.5f : 1.0f;
        const auto size = face.measureText(text, scale);
        const float x = r.x + 12 - std::max(0.0f, size.x + 24 - r.width);
        const float cursorX = channelName_.empty() ? r.x + 8 : x + size.x + 2;
        batch.pushClipRect({r.x + 6, r.y, r.width - 12, r.height});
        batch.drawText(face, text, glm::round(glm::vec2{x, r.y + (r.height - size.y) / 2}), scale,
                       channelName_.empty() ? Color{0.63f, 0.71f, 0.73f, 1} : ink);
        batch.drawRect({std::round(cursorX), r.y + 8, 2, r.height - 16}, mint);
        batch.popClipRect();
    }
    for (const auto& [id, text, offset, color] : fallbackLabels_) {
        const auto r = ui_.bounds(id).rect;
        const glm::vec2 center{r.x + r.width / 2 + offset, r.y + r.height / 2};
        batch.drawText(*fallback_, text, glm::round(center - fallback_->measureText(text) * 0.5f), 1, color);
    }
    for (Text id : {"board", "case", "source"}) {
        const auto bounds = ui_.bounds(id);
        if (!bounds.found || bounds.rect.width < 72) continue;
        const auto r = bounds.rect;
        const float x = r.x + r.width - 12, y = r.y + r.height / 2;
        batch.drawLine({x - 2, y - 4}, {x + 2, y}, ink, 1.5f);
        batch.drawLine({x + 2, y}, {x - 2, y + 4}, ink, 1.5f);
    }
    const auto part = ui_.bounds("part").rect;
    const float arrowX = part.x + part.width - 12, arrowY = part.y + part.height / 2;
    const float dy = ui_.bounds("parts").found ? -2 : 2;
    if (part.width >= 72) {
        batch.drawLine({arrowX - 4, arrowY + dy}, {arrowX, arrowY - dy}, ink, 1.5f);
        batch.drawLine({arrowX, arrowY - dy}, {arrowX + 4, arrowY + dy}, ink, 1.5f);
    }
    if (tray_ == "leds") {
        const auto swatch = [&](Text id, Color color, float offset = 0) {
            const auto rect = ui_.bounds(id).rect;
            if (rect.width >= swatchWidth) {
                batch.drawCircle({rect.x + 20 + offset, rect.y + rect.height / 2}, 5, color);
            }
        };
        constexpr Color red{1, 0.25f, 0.24f, 1}, green{0.28f, 0.92f, 0.47f, 1};
        swatch("item:led", red);
        swatch("item:led_green", green);
        swatch("item:led_amber", amber);
        swatch("item:led_cyan", {0.14f, 0.90f, 1, 1});
        swatch("item:led_white", ink);
        swatch("item:led_rgb", red, -8);
        swatch("item:led_rgb", green);
        swatch("item:led_rgb", {0.24f, 0.54f, 1, 1}, 8);
    }
    const auto power = ui_.bounds("power").rect;
    if (power.width >= 52) {
        batch.drawCircle({power.x + 13, power.y + power.height / 2}, 4, powered_ ? mint : Color{0.55f, 0.60f, 0.61f, 1});
    }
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
