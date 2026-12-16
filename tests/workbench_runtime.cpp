#include "workbench/session.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

using namespace bitling;
using namespace bitling::workbench;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

Session makeSession(char** argv) {
    EmbeddedConfig config;
    config.firmwareByBoard = {
        {"m0", argv[1]}, {"dsp1", argv[2]}, {"synth", argv[3]}, {"pet", argv[4]}};
    return Session::embedded(std::move(config));
}

std::optional<sim::Pad> padForPin(const sim::Layout& layout, std::string_view board,
                                  Pin pin) {
    const auto found = std::ranges::find_if(layout.padBindings, [board, pin](const auto& binding) {
        return binding.pin.device == board && binding.pin.pin == pin;
    });
    return found == layout.padBindings.end() ? std::nullopt
                                              : std::optional<sim::Pad>(found->pad);
}

const BoardSnapshot* boardSnapshot(const daemon::Frame& frame, std::string_view id) {
    const auto found = std::ranges::find(frame.boards, id, &BoardSnapshot::id);
    return found == frame.boards.end() ? nullptr : &*found;
}

const daemon::PartFrame* partFrame(const daemon::Frame& frame, std::string_view id) {
    const auto found = std::ranges::find(frame.parts, id, &daemon::PartFrame::id);
    return found == frame.parts.end() ? nullptr : &*found;
}

void advance(Session& session, std::uint32_t quanta) {
    session.advance(quanta, {.elapsedSeconds = quanta / 1500U,
                             .unixEpochSeconds = 1'700'000'000U});
}

void testFourRealFirmwareAndHold(char** argv) {
    Session session = makeSession(argv);
    require(session.isEmbedded() && session.connected(), "default session is embedded and connected");
    advance(session, 75);
    daemon::Frame frame = session.poll();
    require(frame.layout && frame.layout->boards.size() == 4,
            "M2 default session installs exactly four boards");
    for (std::string_view id : {"m0", "dsp1", "synth", "pet"}) {
        require(boardSnapshot(frame, id) != nullptr,
                "a real M2 guest board is missing from the frame");
    }
    require(partFrame(frame, "led-m0") && partFrame(frame, "oled-dsp1") &&
                partFrame(frame, "speaker-synth") && partFrame(frame, "piezo-pet"),
            "all four guest firmware devices are represented by live Frame parts");
    require(!frame.audioSources.empty(), "synth and pet publish stable audio source IDs");

    const auto m0Gpio1 = padForPin(*frame.layout, "m0", Pin::Gpio1);
    const auto scopeGpio1 = padForPin(*frame.layout, "dsp1", Pin::Gpio1);
    require(m0Gpio1 && scopeGpio1, "both physical HOLD pins are bound to pads");
    const auto releasedM0 = session.poll(m0Gpio1);
    require(releasedM0.probe && releasedM0.probe->pin &&
                releasedM0.probe->pin->voltage > 3.0F,
            "M0 GPIO1 pull-up reads high while HOLD is released");
    require(session.apply(daemon::SetButton{"button-m0", true}).applied,
            "M0 physical button command was accepted");
    advance(session, 75);
    frame = session.poll(m0Gpio1);
    require(frame.probe && frame.probe->pin && frame.probe->pin->voltage < 0.2F,
            "M0 HOLD button grounds GPIO1 through the real board net");
    require(session.apply(daemon::SetButton{"button-m0", false}).applied,
            "M0 physical button release was accepted");

    advance(session, 75);
    frame = session.poll(scopeGpio1);
    const auto* scopeRunLed = partFrame(frame, "led-dsp1");
    const auto* scopeButton = partFrame(frame, "button-dsp1");
    const auto* scopeOled = partFrame(frame, "oled-dsp1");
    const auto* scopeBoard = boardSnapshot(frame, "dsp1");
    require(scopeRunLed && scopeRunLed->led && scopeRunLed->led->lit &&
                scopeButton && scopeButton->button && !scopeButton->button->pressed &&
                scopeOled && scopeOled->display && scopeOled->display->frame_count > 0 &&
                scopeBoard && scopeBoard->cycles > 0,
            "scope firmware runs, commits OLED pixels and lights RUN");
    const std::uint64_t runCycles = scopeBoard->cycles;
    const std::uint64_t runFrames = scopeOled->display->frame_count;
    require(session.apply(daemon::SetButton{"button-dsp1", true}).applied,
            "scope HOLD button command was accepted");
    advance(session, 75);
    frame = session.poll(scopeGpio1);
    scopeButton = partFrame(frame, "button-dsp1");
    scopeRunLed = partFrame(frame, "led-dsp1");
    scopeOled = partFrame(frame, "oled-dsp1");
    scopeBoard = boardSnapshot(frame, "dsp1");
    require(frame.probe && frame.probe->pin && frame.probe->pin->voltage < 0.2F &&
                scopeButton && scopeButton->button && scopeButton->button->pressed,
            "scope HOLD physically grounds GPIO1");
    require(scopeBoard && scopeBoard->cycles > runCycles,
            "HOLD changes firmware output without pausing guest CPU cycles");
    require(scopeOled && scopeOled->display && scopeOled->display->frame_count == runFrames,
            "scope keeps its last OLED frame while HOLD is active");
    require(scopeRunLed && scopeRunLed->led && !scopeRunLed->led->lit,
            "scope GPIO0 RUN lamp reflects the held state");

    require(session.apply(daemon::SetButton{"button-dsp1", false}).applied,
            "scope HOLD release command was accepted");
    advance(session, 75);
    frame = session.poll(scopeGpio1);
    scopeRunLed = partFrame(frame, "led-dsp1");
    scopeOled = partFrame(frame, "oled-dsp1");
    scopeBoard = boardSnapshot(frame, "dsp1");
    require(frame.probe && frame.probe->pin && frame.probe->pin->voltage > 3.0F &&
                scopeBoard && scopeBoard->cycles > runCycles,
            "scope guest continues and GPIO1 returns high after release");
    require(scopeRunLed && scopeRunLed->led && scopeRunLed->led->lit &&
                scopeOled && scopeOled->display && scopeOled->display->frame_count > runFrames,
            "RUN LED and OLED frame stream resume on release");
}

void testSynthAndPetControls(char** argv) {
    Session session = makeSession(argv);
    advance(session, 1600);
    daemon::Frame frame = session.poll();
    require(std::ranges::any_of(frame.audio, [](const daemon::AudioBlock& block) {
                if (block.voltages.empty()) return false;
                const auto [low, high] = std::minmax_element(block.voltages.begin(),
                                                             block.voltages.end());
                return *high - *low > 0.1F;
            }),
            "synth guest creates sampled speaker voltage");

    const sim::Part* pot = nullptr;
    if (frame.layout) {
        const auto found = std::ranges::find(frame.layout->parts, "pot-pitch", &sim::Part::id);
        if (found != frame.layout->parts.end()) pot = &*found;
    }
    require(pot != nullptr, "synth guest has a physical analog pot");
    require(session.apply(daemon::SetKnob{pot->id, 0.83F}).applied,
            "analog pot typed command was accepted");
    frame = session.poll();
    const auto* updatedPot = partFrame(frame, "pot-pitch");
    require(updatedPot && updatedPot->knob &&
                std::abs(updatedPot->knob->position - 0.83F) < 0.01F,
            "analog pot input is reflected in the real DSP device");

    const auto* petButton = partFrame(frame, "button-feed");
    require(petButton && petButton->button, "pet guest has a real feed button");
    require(session.apply(daemon::SetButton{"button-feed", true}).applied,
            "pet feed button command was accepted");
    advance(session, 900);
    frame = session.poll();
    petButton = partFrame(frame, "button-feed");
    require(petButton && petButton->button && petButton->button->pressed,
            "pet feed state is visible in its frame");
    require(std::ranges::any_of(frame.audio, [](const daemon::AudioBlock& block) {
                return block.source == "piezo-pet" && !block.voltages.empty();
            }),
            "pet button produces real sampled piezo voltage");
}

} // namespace

int main(int argc, char** argv) try {
    require(argc == 5, "expected uart.elf scope.elf synth.elf pet.elf");
    testFourRealFirmwareAndHold(argv);
    testSynthAndPetControls(argv);
    std::cout << "workbench M2 runtime Session tests passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench runtime test: " << error.what() << '\n';
    return 1;
}
