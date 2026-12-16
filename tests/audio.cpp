#include "daemon/frame.hpp"
#include "sim/circuit.hpp"
#include "sim/desk.hpp"
#include "workbench/audio.hpp"
#include "workbench/soundscape.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

using bitling::workbench::SpatialAudioMixer;
using bitling::workbench::Soundscape;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

float channelEnergy(const std::vector<float>& stereo, std::size_t channel) {
    float energy = 0.0f;
    for (std::size_t i = channel; i < stereo.size(); i += 2) {
        energy += std::abs(stereo[i]);
    }
    return energy;
}

void testDownsamplingAndStereoMix() {
    SpatialAudioMixer mixer;
    const auto firstEmitter = mixer.createEmitter(
        {.position = {0.0f, 0.0f, -1.0f}, .minDistance = 1.0f});
    const auto secondEmitter = mixer.createEmitter(
        {.position = {0.0f, 0.0f, -1.0f}, .minDistance = 1.0f});
    const std::array<float, 6> pcm{1.0f, -1.0f, 0.2f, 0.6f, 0.9f, 0.9f};
    require(mixer.pushPcm96k(firstEmitter, pcm) == pcm.size() &&
                mixer.pushPcm96k(secondEmitter, pcm) == pcm.size(),
            "PCM samples were not queued");

    std::array<float, 6> stereo{};
    mixer.renderStereo48k(stereo);
    require(std::abs(stereo[0]) < 1.0e-6f &&
                std::abs(stereo[1]) < 1.0e-6f,
            "2:1 downsampling did not average each input pair");
    require(std::abs(stereo[2] - 0.8f * 0.7071068f) < 1.0e-5f &&
                std::abs(stereo[3] - stereo[2]) < 1.0e-6f,
            "multiple centered sources did not mix to equal-power stereo");
    require(stereo[4] == 1.0f && stereo[5] == 1.0f,
            "mixed output did not limit clipped samples");
}

void testPanningFlipAndMovingListener() {
    SpatialAudioMixer mixer;
    const auto emitter = mixer.createEmitter(
        {.position = {1.0f, 0.0f, 0.0f}, .minDistance = 1.0f});
    const std::array<float, 256> pcm = [] {
        std::array<float, 256> samples{};
        samples.fill(0.5f);
        return samples;
    }();
    require(mixer.pushPcm96k(emitter, pcm) == pcm.size(),
            "source samples were not queued");

    std::vector<float> stereo(64);
    mixer.renderStereo48k(stereo);
    require(channelEnergy(stereo, 1) > channelEnergy(stereo, 0) * 1000.0f,
            "right-side emitter was not panned right");

    mixer.setEmitterPosition(emitter, {-1.0f, 0.0f, 0.0f});
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    mixer.renderStereo48k(stereo);
    require(channelEnergy(stereo, 0) > channelEnergy(stereo, 1) * 1000.0f,
            "moving emitter across the listener did not flip stereo energy");

    mixer.setListener({0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f},
                      {0.0f, 1.0f, 0.0f});
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    mixer.renderStereo48k(stereo);
    require(std::abs(channelEnergy(stereo, 0) - channelEnergy(stereo, 1)) <
                1.0e-4f,
            "camera listener orientation did not update source panning");
}

float renderDistanceGain(float distance) {
    SpatialAudioMixer mixer;
    const auto emitter = mixer.createEmitter(
        {.position = {0.0f, 0.0f, -distance},
         .minDistance = 1.0f,
         .maxDistance = 100.0f,
         .rolloff = 1.0f});
    std::array<float, 128> pcm{};
    pcm.fill(0.5f);
    (void)mixer.pushPcm96k(emitter, pcm);
    std::array<float, 32> stereo{};
    mixer.renderStereo48k(stereo);
    float energy = 0.0f;
    for (const float sample : stereo) {
        energy += std::abs(sample);
    }
    return energy;
}

void testDistanceFalloffAndDirectMonitor() {
    const float nearEnergy = renderDistanceGain(1.0f);
    const float farEnergy = renderDistanceGain(10.0f);
    require(nearEnergy > farEnergy * 9.0f,
            "distance attenuation did not reduce far-source energy");

    SpatialAudioMixer mixer;
    const auto emitter = mixer.createEmitter(
        {.position = {1.0f, 0.0f, 0.0f}, .minDistance = 1.0f});
    std::array<float, 64> pcm{};
    pcm.fill(0.5f);
    (void)mixer.pushPcm96k(emitter, pcm);
    std::array<float, 16> stereo{};
    mixer.renderStereo48k(stereo);
    require(channelEnergy(std::vector<float>(stereo.begin(), stereo.end()), 1) >
                channelEnergy(std::vector<float>(stereo.begin(), stereo.end()), 0) *
                    1000.0f,
            "spatial mode did not pan a side source");

    mixer.setDirectMonitor(emitter, true);
    mixer.renderStereo48k(stereo);
    const float left = channelEnergy(
        std::vector<float>(stereo.begin(), stereo.end()), 0);
    const float right = channelEnergy(
        std::vector<float>(stereo.begin(), stereo.end()), 1);
    require(left > 0.0f && std::abs(left - right) < 1.0e-5f,
            "direct monitor did not bypass spatial panning");
}

void testVoltageInputAndUnderrunOverrun() {
    SpatialAudioMixer mixer;
    const auto emitter = mixer.createEmitter(
        {.position = {0.0f, 0.0f, -1.0f}, .minDistance = 1.0f});
    const std::array<float, 2> volts{3.3f, 3.3f};
    require(mixer.pushVoltages96k(emitter, volts) == volts.size(),
            "voltage samples were not queued");
    std::array<float, 2> stereo{};
    mixer.renderStereo48k(stereo);
    require(std::abs(stereo[0] - 0.7071068f) < 1.0e-5f &&
                std::abs(stereo[1] - stereo[0]) < 1.0e-6f,
            "3.3 V input was not converted to normalized PCM");

    std::array<float, 4> silence{};
    mixer.renderStereo48k(silence);
    auto stats = mixer.stats(emitter);
    require(stats.underrunSamples == 4 &&
                std::all_of(silence.begin(), silence.end(),
                            [](float sample) { return sample == 0.0f; }),
            "ring underrun did not render silence and count missing samples");

    const std::array<float, 1> partial{0.8f};
    (void)mixer.pushPcm96k(emitter, partial);
    std::array<float, 2> partialOutput{1.0f, 1.0f};
    mixer.renderStereo48k(partialOutput);
    require(partialOutput[0] == 0.0f && partialOutput[1] == 0.0f &&
                mixer.stats(emitter).underrunSamples == 5,
            "partial input pair did not safely underrun");

    const std::array<float, 2> continuation{0.2f, 0.4f};
    (void)mixer.pushPcm96k(emitter, continuation);
    mixer.renderStereo48k(partialOutput);
    require(std::abs(partialOutput[0] - 0.5f * 0.7071068f) < 1.0e-5f &&
                std::abs(partialOutput[1] - partialOutput[0]) < 1.0e-6f,
            "partial underrun shifted the downsample input-pair phase");
    const std::array<float, 1> finalSample{0.4f};
    (void)mixer.pushPcm96k(emitter, finalSample);
    mixer.renderStereo48k(partialOutput);
    require(std::abs(partialOutput[0] - 0.4f * 0.7071068f) < 1.0e-5f,
            "continued input pair was not consumed after underrun");

    std::vector<float> fullRing(SpatialAudioMixer::ringCapacitySamples + 7,
                                0.25f);
    const std::size_t accepted = mixer.pushPcm96k(emitter, fullRing);
    stats = mixer.stats(emitter);
    require(accepted == SpatialAudioMixer::ringCapacitySamples &&
                stats.overrunSamples == 7,
            "ring overrun did not drop and count excess newest samples");
}

void testCapacityAndInvalidInput() {
    SpatialAudioMixer mixer(1);
    (void)mixer.createEmitter();
    bool full = false;
    try {
        (void)mixer.createEmitter();
    } catch (const std::length_error&) {
        full = true;
    }
    require(full, "emitter capacity limit was not enforced");

    bool invalidVoltageScale = false;
    try {
        (void)mixer.pushVoltages96k(0, {}, 0.0f);
    } catch (const std::invalid_argument&) {
        invalidVoltageScale = true;
    }
    require(invalidVoltageScale, "invalid voltage range was not rejected");
}

std::array<float, bitling::kSamplesPerQuantum> makeVoltageWave(
    float low, float high) {
    std::array<float, bitling::kSamplesPerQuantum> wave{};
    for (std::size_t i = 0; i < wave.size(); ++i) {
        wave[i] = ((i / 8) % 2) == 0 ? high : low;
    }
    return wave;
}

void queueFrameAudio(bitling::Desk& desk, const bitling::PinRef& speakerPin,
                     const bitling::PinRef& piezoPin,
                     std::span<const float> speaker,
                     std::span<const float> piezo) {
    desk.queueAnalogSamples(speakerPin, speaker);
    desk.queueAnalogSamples(piezoPin, piezo);
    desk.step();
}

void testSoundscapeFromFrameCapture() {
    bitling::Desk desk;
    bitling::sim::Circuit circuit(desk);

    bitling::sim::Board speakerBoard;
    speakerBoard.id = "speaker-board";
    speakerBoard.chip = bitling::Chip::DSP1;
    speakerBoard.transform.positionMeters = {0.05f, 0.0f, 0.0f};
    require(circuit.addBoard(speakerBoard), "speaker board was not added");

    bitling::sim::Board piezoBoard;
    piezoBoard.id = "piezo-board";
    piezoBoard.chip = bitling::Chip::M0;
    piezoBoard.transform.positionMeters = {0.08f, 0.0f, 0.0f};
    require(circuit.addBoard(piezoBoard), "piezo board was not added");

    bitling::sim::Transform partTransform;
    partTransform.positionMeters = {0.00127f, 0.0f, 0.00127f};
    const auto speakerId =
        circuit.place("speaker", speakerBoard.id, partTransform);
    const auto piezoId =
        circuit.place("piezo", piezoBoard.id, partTransform);
    require(speakerId && piezoId, "audio parts were not placed");
    const auto speakerPin = circuit.audioPin(*speakerId);
    const auto piezoPin = circuit.audioPin(*piezoId);
    require(speakerPin && piezoPin, "placed audio part has no sample pin");

    const auto speakerWave = makeVoltageWave(1.45f, 1.85f);
    const auto piezoWave = makeVoltageWave(0.45f, 2.85f);
    queueFrameAudio(desk, *speakerPin, *piezoPin, speakerWave, piezoWave);

    bitling::daemon::CaptureRequest request;
    request.quanta = 1;
    request.layoutRevision = 1;
    bitling::daemon::Frame first = bitling::daemon::capture(desk, circuit, request);
    require(first.audio.size() == 2 && first.audioSources.size() == 2 &&
                first.audio.front().voltages.size() == bitling::kSamplesPerQuantum,
            "Frame capture omitted speaker/piezo sample blocks or anchors");
    require(first.sampleIndex == bitling::kSamplesPerQuantum,
            "Frame capture sample index did not follow simulation quanta");

    // The same value frame is what the socket client decodes; Soundscape
    // consumes that public path without holding a sim::Circuit or Layout.
    const bitling::daemon::Frame socketFrame =
        bitling::daemon::frameFromJson(bitling::daemon::frameToJson(first));
    require(socketFrame.audio.size() == first.audio.size() &&
                socketFrame.audioSources.size() == first.audioSources.size(),
            "Frame JSON round-trip lost audio data or world anchors");

    Soundscape soundscape;
    const glm::vec3 listenerWyrm{0.0f, 0.118f, 0.0f};
    soundscape.update(socketFrame, listenerWyrm);
    std::vector<float> stereo(64);
    soundscape.mixer().renderStereo48k(stereo);
    require(channelEnergy(stereo, 1) > channelEnergy(stereo, 0) * 1000.0f,
            "multiple Frame emitters at +X did not produce right-channel energy");

    soundscape.update(socketFrame, listenerWyrm);
    std::fill(stereo.begin(), stereo.end(), 1.0f);
    soundscape.mixer().renderStereo48k(stereo);
    require(std::all_of(stereo.begin(), stereo.end(),
                        [](float sample) { return sample == 0.0f; }),
            "repeated absolute Frame sample cursor replayed already mixed audio");

    bitling::sim::Transform moved;
    moved.positionMeters = {-0.05f, 0.0f, 0.0f};
    require(circuit.moveBoard(speakerBoard.id, moved),
            "speaker board did not move");
    moved.positionMeters = {-0.08f, 0.0f, 0.0f};
    require(circuit.moveBoard(piezoBoard.id, moved),
            "piezo board did not move");
    request.quanta = 2;
    request.audioSince = first.sampleIndex;
    queueFrameAudio(desk, *speakerPin, *piezoPin, speakerWave, piezoWave);
    const bitling::daemon::Frame second =
        bitling::daemon::capture(desk, circuit, request);
    soundscape.update(second, listenerWyrm);
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    soundscape.mixer().renderStereo48k(stereo);
    require(channelEnergy(stereo, 0) > channelEnergy(stereo, 1) * 1000.0f,
            "moving both Frame emitters from +X to -X did not flip stereo energy");

    soundscape.setDirectMonitor(*speakerId, true);
    soundscape.setMuted(*piezoId, true);
    request.quanta = 3;
    request.audioSince = second.sampleIndex;
    queueFrameAudio(desk, *speakerPin, *piezoPin, speakerWave, piezoWave);
    const bitling::daemon::Frame third =
        bitling::daemon::capture(desk, circuit, request);
    soundscape.update(third, listenerWyrm);
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    soundscape.mixer().renderStereo48k(stereo);
    require(channelEnergy(stereo, 0) > 0.0f &&
                std::abs(channelEnergy(stereo, 0) -
                         channelEnergy(stereo, 1)) < 1.0e-5f,
            "per-device direct monitor/mute controls did not take effect");

    std::array<float, bitling::kSamplesPerQuantum> dc{};
    dc.fill(3.3f);
    request.quanta = 4;
    request.audioSince = third.sampleIndex;
    queueFrameAudio(desk, *speakerPin, *piezoPin, dc, dc);
    const bitling::daemon::Frame idle =
        bitling::daemon::capture(desk, circuit, request);
    soundscape.update(idle, listenerWyrm);
    std::fill(stereo.begin(), stereo.end(), 1.0f);
    soundscape.mixer().renderStereo48k(stereo);
    require(std::all_of(stereo.begin(), stereo.end(),
                        [](float sample) { return sample == 0.0f; }),
            "constant piezo/speaker DC did not become silence");

    // Leave samples queued, then remove the sources. The next Frame has no
    // source anchors, so Soundscape must silence them instead of playing stale
    // data while the layout has disconnected/removed the devices.
    request.quanta = 5;
    request.audioSince = idle.sampleIndex;
    queueFrameAudio(desk, *speakerPin, *piezoPin, speakerWave, piezoWave);
    const bitling::daemon::Frame queued =
        bitling::daemon::capture(desk, circuit, request);
    soundscape.update(queued, listenerWyrm);
    require(circuit.removePart(*speakerId) && circuit.removePart(*piezoId),
            "audio parts could not be disconnected");
    desk.step();
    request.quanta = 6;
    request.audioSince = queued.sampleIndex;
    const bitling::daemon::Frame disconnected =
        bitling::daemon::capture(desk, circuit, request);
    require(disconnected.audioSources.empty(),
            "removed audio parts remained in the captured source list");
    soundscape.update(disconnected, listenerWyrm);
    std::fill(stereo.begin(), stereo.end(), 1.0f);
    soundscape.mixer().renderStereo48k(stereo);
    require(std::all_of(stereo.begin(), stereo.end(),
                        [](float sample) { return sample == 0.0f; }),
            "removed source played stale queued samples");

    soundscape.sizzleAtWyrmPosition({1.0f, 0.118f, 0.0f});
    soundscape.sizzleAtWyrmPosition({-1.0f, 0.118f, 0.0f});
    std::vector<float> sizzle(1024);
    soundscape.mixer().renderStereo48k(sizzle);
    require(channelEnergy(sizzle, 0) > 0.0f &&
                channelEnergy(sizzle, 1) > 0.0f &&
                channelEnergy(sizzle, 0) < channelEnergy(sizzle, 1) * 2.0f &&
                channelEnergy(sizzle, 1) < channelEnergy(sizzle, 0) * 2.0f,
            "overlapping procedural solder sizzles lost their event anchors");
}

} // namespace

int main() {
    try {
        testDownsamplingAndStereoMix();
        testPanningFlipAndMovingListener();
        testDistanceFalloffAndDirectMonitor();
        testVoltageInputAndUnderrunOverrun();
        testCapacityAndInvalidInput();
        testSoundscapeFromFrameCapture();
    } catch (const std::exception& error) {
        std::cerr << "audio test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "audio tests passed\n";
    return 0;
}
