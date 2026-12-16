#include "workbench/interaction.hpp"
#include "workbench/session.hpp"
#include "workbench/toolbar.hpp"
#include "workbench/workbench.hpp"

#include <wyrm/graphics/device.hpp>
#include <wyrm/render2d.hpp>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace bitling;
using namespace bitling::workbench;
namespace daemon = bitling::daemon;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

Session makeLivingSession(char** argv) {
    EmbeddedConfig config;
    config.presets = {sim::Preset::LivingDesk};
    config.firmwareByBoard = {
        {"dsp1", argv[2]}, {"synth", argv[3]}, {"pet", argv[4]},
        {"terminal", argv[5]}, {"radio", argv[6]}, {"motherboard", argv[7]}};
    return Session::embedded(std::move(config));
}

ToolbarResult update(Toolbar& toolbar, wyrm::core::InputState& input,
                     ToolbarState& state, WorkbenchInput& controls,
                     Session& session, ViewState& view,
                     wyrm::core::Extent2D extent = {1440, 900}) {
    input.beginStep();
    state.keyboardFocused = controls.keyboardFocused();
    const ToolbarResult result = toolbar.update(input, extent, 1.0f / 60.0f, state);
    controls.setUiPointerCaptured(result.captured);
    controls.setUiKeyboardCaptured(result.keyboardCaptured, session, view);
    (void)controls.update(input, extent, 1.0f / 60.0f, session, true, view);
    return result;
}

ToolbarResult click(Toolbar& toolbar, wyrm::core::InputState& input,
                    ToolbarState& state, WorkbenchInput& controls,
                    Session& session, ViewState& view,
                    glm::vec2 pixel,
                    wyrm::core::Extent2D extent = {1440, 900}) {
    input.setMousePosition(pixel);
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    (void)update(toolbar, input, state, controls, session, view, extent);
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    return update(toolbar, input, state, controls, session, view, extent);
}

const daemon::PartFrame* partById(const daemon::Frame& frame, std::string_view id) {
    const auto found = std::ranges::find(frame.parts, id, &daemon::PartFrame::id);
    return found == frame.parts.end() ? nullptr : &*found;
}

void testChannelTextFieldAndIme(char** argv) {
    using wyrm::core::InputState;
    using wyrm::core::Key;
    using wyrm::core::Modifier;
    constexpr wyrm::core::Extent2D extent{1440, 900};

    wyrm::graphics::Device device({.extent = extent});
    std::string clipboard = "测试 Pair A";
    std::string copied;
    unsigned reads = 0;
    Toolbar toolbar(device, std::nullopt,
                    [&] { ++reads; return clipboard; },
                    [&](std::string_view text) { copied.assign(text); });
    InputState input;
    Session session = makeLivingSession(argv);
    WorkbenchInput controls;
    ViewState view = makeDefaultViewState(16.0f / 9.0f, true);
    daemon::Frame frame = session.poll();
    syncViewState(frame, view);
    view.selectedBoard = "terminal";

    ToolbarState state{
        .tool = Tool::Place,
        .board = "终端",
        .part = "entangled_pin",
        .notice = {},
        .device = {},
        .keyboardAvailable = true,
        .keyboardFocused = controls.keyboardFocused(),
    };
    const auto step = [&] {
        return update(toolbar, input, state, controls, session, view, extent);
    };
    const auto clickAt = [&](glm::vec2 pixel) {
        return click(toolbar, input, state, controls, session, view, pixel, extent);
    };

    (void)step();
    input.setKey(Key::F1, true, Modifier::None);
    (void)step();
    input.setKey(Key::F1, false);
    (void)step();
    require(controls.keyboardFocused(),
            "F1 did not focus the actual terminal guest keyboard");

    // Open the channel tray on the same InputState step as H. The updated tray
    // must capture H even though the text field did not exist at frame start.
    input.setMousePosition({1000.0f, 839.0f});
    input.setMouseButton(wyrm::core::MouseButton::Left, true);
    (void)step();
    input.setMouseButton(wyrm::core::MouseButton::Left, false);
    input.setKey(Key::H, true, Modifier::None);
    ToolbarResult result = step();
    frame = session.poll();
    const daemon::PartFrame* keyboard = partById(frame, "keyboard-terminal");
    require(result.keyboardCaptured && controls.keyboardFocused() &&
                keyboard && keyboard->keyboard && !keyboard->keyboard->keys[25],
            "opening the channel tray leaked the same-frame H into the guest");
    input.setKey(Key::H, false);
    result = step();
    require(result.keyboardCaptured && controls.keyboardFocused(),
            "temporary toolbar capture cleared the prior terminal focus");

    // The field is the left side of the picker row above the bottom tool strip.
    result = clickAt({650.0f, 753.0f});
    require(result.keyboardCaptured && result.textInputArea.has_value(),
            "clicking the channel field did not focus text input or expose its IME area");

    input.setKey(Key::H, true, Modifier::None);
    result = step();
    frame = session.poll();
    keyboard = partById(frame, "keyboard-terminal");
    require(result.keyboardCaptured && keyboard && keyboard->keyboard &&
                !keyboard->keyboard->keys[25],
            "a focused toolbar field leaked H into the guest keyboard");
    input.setKey(Key::H, false);
    (void)step();

    input.setKey(Key::LeftControl, true);
    (void)step();
    input.setKey(Key::V, true, Modifier::Control);
    (void)step();
    input.setKey(Key::V, false);
    input.setKey(Key::LeftControl, false);
    (void)step();
    require(reads == 1, "Ctrl+V did not use the clipboard reader exactly once");

    input.setKey(Key::LeftControl, true);
    (void)step();
    input.setKey(Key::A, true, Modifier::Control);
    (void)step();
    input.setKey(Key::A, false);
    (void)step();
    input.setKey(Key::C, true, Modifier::Control);
    (void)step();
    input.setKey(Key::C, false);
    input.setKey(Key::LeftControl, false);
    (void)step();
    require(copied == clipboard, "Ctrl+C did not write the selected UTF-8 text to clipboard");

    // An active composition and its commit Enter must not submit or close the picker.
    input.setPreedit(U"ni", 1);
    result = step();
    require(result.keyboardCaptured && result.textInputArea,
            "IME composition lost keyboard capture or candidate positioning");
    input.setKey(Key::KeypadEnter, true, Modifier::None);
    result = step();
    require(result.action == ToolbarAction::None && result.keyboardCaptured,
            "confirming an IME candidate submitted or closed the channel picker");
    input.setKey(Key::KeypadEnter, false);
    (void)step();
    input.setPreedit(U"", 0);
    input.pushText("你");
    result = step();
    require(result.action == ToolbarAction::None && result.keyboardCaptured,
            "committing the IME composition submitted the channel name");

    device.clear({12, 17, 20, 255});
    wyrm::render2d::SpriteBatch sprites(device);
    sprites.begin();
    toolbar.render(sprites);
    sprites.flush();
    device.savePng(std::filesystem::current_path() / "workbench-toolbar.png");

    // Escape cancels the editor and restores guest routing without requiring F1 again.
    input.setKey(Key::Escape, true, Modifier::None);
    result = step();
    require(result.action == ToolbarAction::None && result.keyboardCaptured &&
                !result.textInputArea,
            "Escape did not cancel the channel editor or clear IME positioning");
    input.setKey(Key::Escape, false);
    result = step();
    require(!result.keyboardCaptured && controls.keyboardFocused(),
            "temporary editor capture did not restore the focused guest after Escape");
    input.setKey(Key::H, true, Modifier::None);
    result = step();
    frame = session.poll();
    keyboard = partById(frame, "keyboard-terminal");
    require(!result.keyboardCaptured && keyboard && keyboard->keyboard &&
                keyboard->keyboard->keys[25],
            "H did not resume guest input after Escape canceled the editor");
    input.setKey(Key::H, false);
    (void)step();

    // A fresh ordinary Enter commits the pasted UTF-8 channel.
    (void)clickAt({1000.0f, 839.0f});
    result = clickAt({650.0f, 753.0f});
    require(result.textInputArea.has_value(), "reopened channel field was not focused");
    input.setKey(Key::LeftControl, true);
    (void)step();
    input.setKey(Key::V, true, Modifier::Control);
    (void)step();
    input.setKey(Key::V, false);
    input.setKey(Key::LeftControl, false);
    (void)step();
    input.setKey(Key::Enter, true, Modifier::None);
    result = step();
    require(result.action == ToolbarAction::SelectChannel &&
                result.channel == clipboard,
            "a fresh Enter did not submit the pasted Chinese channel name");
    require(!result.textInputArea,
            "submitting the channel did not clear the platform IME candidate area");

    input.setKey(Key::Enter, false);
    (void)step();

    // Keypad Enter is a separate Wyrm key and must submit a focused field too.
    (void)clickAt({1000.0f, 839.0f});
    result = clickAt({650.0f, 753.0f});
    require(result.textInputArea.has_value(), "channel field lost focus before keypad Enter");
    input.setKey(Key::LeftControl, true);
    (void)step();
    input.setKey(Key::V, true, Modifier::Control);
    (void)step();
    input.setKey(Key::V, false);
    input.setKey(Key::LeftControl, false);
    (void)step();
    input.setKey(Key::KeypadEnter, true, Modifier::None);
    result = step();
    require(result.action == ToolbarAction::SelectChannel &&
                result.channel == clipboard && !result.textInputArea,
            "Keypad Enter did not submit and clear IME state for a focused channel field");
    input.setKey(Key::KeypadEnter, false);
    (void)step();
    controls.releaseHeldInputs(session, view);
}

} // namespace

int main(int argc, char** argv) try {
    require(argc == 8,
            "expected uart.elf scope.elf synth.elf pet.elf terminal.elf radio.elf motherboard.elf");
    testChannelTextFieldAndIme(argv);
    std::cout << "workbench toolbar text input passed; screenshot: workbench-toolbar.png\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench toolbar test: " << error.what() << '\n';
    return 1;
}
