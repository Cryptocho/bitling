#include "daemon/frame.hpp"
#include "sim/circuit.hpp"
#include "sim/desk.hpp"
#include "workbench/audio.hpp"
#include "workbench/soundscape.hpp"

#include <wyrm/audio.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <numbers>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using bitling::workbench::SpatialAudioMixer;
using bitling::workbench::Soundscape;
using bitling::workbench::AudioEmitterId;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

AudioEmitterId createEmitter(SpatialAudioMixer& mixer,
                             bitling::workbench::AudioEmitterParams params = {}) {
    const auto emitter = mixer.createEmitter(params);
    require(emitter.has_value(), "audio emitter capacity unexpectedly full");
    return *emitter;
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
    const auto firstEmitter = createEmitter(mixer,
        {.position = {0.0f, 0.0f, -1.0f}, .minDistance = 1.0f});
    const auto secondEmitter = createEmitter(mixer,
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
    const auto emitter = createEmitter(mixer,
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
    const auto emitter = createEmitter(mixer,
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
    const auto emitter = createEmitter(mixer,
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
    const auto emitter = createEmitter(mixer,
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
    const auto first = createEmitter(mixer);
    require(!mixer.createEmitter(),
            "emitter capacity exhaustion did not return an empty result");

    const std::array<float, 2> oldSamples{0.75f, 0.75f};
    require(mixer.pushPcm96k(first, oldSamples) == oldSamples.size(),
            "initial emitter did not accept samples");
    mixer.removeEmitter(first);
    const auto reused = mixer.createEmitter();
    require(reused && reused->slot == first.slot &&
                reused->generation != first.generation,
            "removed emitter slot was not safely recycled");
    require(mixer.pushPcm96k(first, oldSamples) == 0,
            "stale emitter ID wrote into a reused slot");
    std::array<float, 2> silence{1.0f, 1.0f};
    mixer.renderStereo48k(silence);
    require(silence[0] == 0.0f && silence[1] == 0.0f &&
                mixer.stats(*reused).underrunSamples == 2,
            "reused emitter retained its predecessor's queued samples or stats");

    bool invalidVoltageScale = false;
    try {
        (void)mixer.pushVoltages96k(AudioEmitterId{}, {}, 0.0f);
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

bitling::daemon::Frame makeAudioFrame(
    const std::string& source, bitling::sim::Vec3 position,
    std::uint64_t firstSample, std::span<const float> volts,
    std::uint64_t droppedSamples = 0) {
    bitling::daemon::Frame frame;
    frame.sampleIndex = firstSample + volts.size();
    frame.audioSources.push_back({source, position});
    bitling::daemon::AudioBlock block;
    block.source = source;
    block.firstSample = firstSample;
    block.droppedSamples = droppedSamples;
    block.voltages.assign(volts.begin(), volts.end());
    frame.audio.push_back(std::move(block));
    return frame;
}

bitling::daemon::Frame makeSourceOnlyFrame(
    const std::string& source, bitling::sim::Vec3 position) {
    bitling::daemon::Frame frame;
    frame.audioSources.push_back({source, position});
    return frame;
}

std::vector<float> makeTone(std::size_t sampleCount, float frequencyHz,
                            float amplitudeVolts = 0.5f) {
    std::vector<float> volts(sampleCount);
    for (std::size_t i = 0; i < sampleCount; ++i) {
        const float phase = 2.0f * std::numbers::pi_v<float> * frequencyHz *
                            static_cast<float>(i) /
                            static_cast<float>(SpatialAudioMixer::inputSampleRate);
        volts[i] = 1.65f + amplitudeVolts * std::sin(phase);
    }
    return volts;
}

void testConcurrentEmitterRetirement() {
    SpatialAudioMixer mixer(1);
    AudioEmitterId emitter = createEmitter(mixer);
    std::atomic<bool> stop{false};
    std::thread callback([&] {
        std::array<float, 32> output{};
        while (!stop.load(std::memory_order_acquire)) {
            mixer.renderStereo48k(output);
        }
    });

    std::array<float, 64> samples{};
    samples.fill(0.4f);
    bool recycled = true;
    for (int i = 0; i < 64; ++i) {
        (void)mixer.pushPcm96k(emitter, samples);
        mixer.removeEmitter(emitter);
        const auto next = mixer.createEmitter();
        if (!next) {
            recycled = false;
            break;
        }
        emitter = *next;
    }
    stop.store(true, std::memory_order_release);
    callback.join();
    require(recycled,
            "emitter slot was not reusable while a render callback was active");
}

void testContinuousDcBlockerAndFrameSplits() {
    constexpr std::size_t sampleCount = 1024;
    constexpr std::size_t split = 384;
    const std::vector<float> tone = makeTone(sampleCount, 35.0f);
    const bitling::sim::Vec3 sourcePosition{0.0f, 0.0f, -0.1f};
    const glm::vec3 listenerPosition{0.0f, 0.0f, 0.0f};

    Soundscape whole(1);
    whole.update(makeAudioFrame("bass", sourcePosition, 0, tone),
                 listenerPosition);
    std::vector<float> wholeOutput(sampleCount);
    whole.mixer().renderStereo48k(wholeOutput);

    Soundscape splitStream(1);
    splitStream.update(makeAudioFrame(
                           "bass", sourcePosition, 0,
                           std::span<const float>(tone.data(), split)),
                       listenerPosition);
    std::vector<float> splitOutput(sampleCount);
    splitStream.mixer().renderStereo48k(
        std::span<float>(splitOutput.data(), split));
    splitStream.update(makeAudioFrame(
                           "bass", sourcePosition, split,
                           std::span<const float>(tone.data() + split,
                                                  tone.size() - split)),
                       listenerPosition);
    splitStream.mixer().renderStereo48k(
        std::span<float>(splitOutput.data() + split, sampleCount - split));

    for (std::size_t i = 0; i < sampleCount; ++i) {
        require(std::abs(wholeOutput[i] - splitOutput[i]) < 1.0e-6f,
                "DC blocking changed when a low-frequency stream was split");
    }
    require(channelEnergy(wholeOutput, 0) > 1.0f,
            "DC blocker removed the low-frequency signal with its DC offset");

    Soundscape idle(1);
    const std::vector<float> constant(128, 3.3f);
    idle.update(makeAudioFrame("idle", sourcePosition, 0, constant),
                listenerPosition);
    std::vector<float> silence(constant.size(), 1.0f);
    idle.mixer().renderStereo48k(silence);
    require(std::all_of(silence.begin(), silence.end(),
                        [](float sample) { return sample == 0.0f; }),
            "constant DC at source initialization was audible");
}

void testTransientBlocksOverlapAndDroppedDuration() {
    const bitling::sim::Vec3 position{0.0f, 0.0f, -0.1f};
    const glm::vec3 listener{0.0f, 0.0f, 0.0f};
    const std::vector<float> tone = makeTone(192, 60.0f);
    Soundscape overlap(1);
    Soundscape contiguous(1);
    overlap.update(makeAudioFrame(
                       "source", position, 0,
                       std::span<const float>(tone.data(), 128)),
                   listener);
    overlap.update(makeAudioFrame(
                       "source", position, 64,
                       std::span<const float>(tone.data() + 64, 128)),
                   listener);
    contiguous.update(makeAudioFrame("source", position, 0, tone), listener);
    std::vector<float> overlapOutput(192);
    std::vector<float> contiguousOutput(192);
    overlap.mixer().renderStereo48k(overlapOutput);
    contiguous.mixer().renderStereo48k(contiguousOutput);
    for (std::size_t i = 0; i < overlapOutput.size(); ++i) {
        require(std::abs(overlapOutput[i] - contiguousOutput[i]) < 1.0e-6f,
                "overlapping Frame blocks replayed consumed samples");
    }

    Soundscape transient(1);
    const std::vector<float> first = makeTone(64, 440.0f);
    transient.update(makeAudioFrame("live", position, 0, first), listener);
    std::vector<float> output(32);
    transient.mixer().renderStereo48k(output); // Consume only half of the block.
    transient.update(makeSourceOnlyFrame("live", position), listener);
    std::fill(output.begin(), output.end(), 0.0f);
    transient.mixer().renderStereo48k(output);
    require(channelEnergy(output, 0) > 0.0f || channelEnergy(output, 1) > 0.0f,
            "a transient missing block muted buffered output");

    const std::vector<float> resumed = makeTone(64, 440.0f);
    transient.update(makeAudioFrame("live", position, 128, resumed, 64),
                     listener);
    std::fill(output.begin(), output.end(), 0.0f);
    transient.mixer().renderStereo48k(output);
    require(channelEnergy(output, 0) > 0.0f || channelEnergy(output, 1) > 0.0f,
            "dropped sample duration delayed current audio");

    transient.update(makeAudioFrame("live", position, 192, resumed), listener);
    bitling::daemon::Frame removed;
    transient.update(removed, listener);
    std::fill(output.begin(), output.end(), 1.0f);
    transient.mixer().renderStereo48k(output);
    require(std::all_of(output.begin(), output.end(),
                        [](float sample) { return sample == 0.0f; }),
            "source removal played stale buffered samples");
    transient.update(makeSourceOnlyFrame("live", position), listener);
    std::fill(output.begin(), output.end(), 1.0f);
    transient.mixer().renderStereo48k(output);
    require(std::all_of(output.begin(), output.end(),
                        [](float sample) { return sample == 0.0f; }),
            "reinserted source inherited its removed predecessor's queue");
}

void testSoundscapeSourceChurnAndCapacity() {
    Soundscape soundscape(1);
    const std::vector<float> tone = makeTone(64, 440.0f);
    for (int i = 0; i < 80; ++i) {
        const std::string id = "part-" + std::to_string(i);
        soundscape.update(
            makeAudioFrame(id, {0.05f, 0.0f, 0.0f}, 0, tone),
            {0.0f, 0.0f, 0.0f});
        soundscape.update(bitling::daemon::Frame{},
                          {0.0f, 0.0f, 0.0f});
    }

    const auto right = makeAudioFrame("right", {0.05f, 0.0f, 0.0f}, 0, tone);
    const auto left = makeAudioFrame("left", {-0.05f, 0.0f, 0.0f}, 0, tone);
    bitling::daemon::Frame overCapacity;
    overCapacity.audioSources = right.audioSources;
    overCapacity.audioSources.insert(overCapacity.audioSources.end(),
                                     left.audioSources.begin(),
                                     left.audioSources.end());
    overCapacity.audio = right.audio;
    overCapacity.audio.insert(overCapacity.audio.end(), left.audio.begin(),
                              left.audio.end());
    soundscape.update(overCapacity, {0.0f, 0.0f, 0.0f});
    std::vector<float> stereo(64);
    soundscape.mixer().renderStereo48k(stereo);
    require(channelEnergy(stereo, 1) > channelEnergy(stereo, 0) * 1000.0f,
            "over-capacity live sources threw or displaced the first source");

    auto leftNext = left;
    leftNext.audio.front().firstSample = 64;
    soundscape.update(leftNext, {0.0f, 0.0f, 0.0f});
    std::fill(stereo.begin(), stereo.end(), 0.0f);
    soundscape.mixer().renderStereo48k(stereo);
    require(channelEnergy(stereo, 0) > channelEnergy(stereo, 1) * 1000.0f,
            "source addition did not reuse the removed source's slot");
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
                        [](float sample) { return std::isfinite(sample); }),
            "DC transition generated non-finite audio");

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

void testWyrmHeadlessOutputAndPartialWrites() {
    wyrm::audio::AudioDevice audio({.headless = true});
    Soundscape soundscape(3);
    soundscape.startDevice(audio);
    require(soundscape.mixer().isDeviceRunning(),
            "Wyrm headless AudioStream did not start");

    const bitling::sim::Vec3 position{0.0f, 0.0f, -0.1f};
    const glm::vec3 listener{0.0f, 0.0f, 0.0f};
    const std::vector<float> tone = makeTone(4096, 440.0f);
    for (std::uint64_t firstSample = 0; firstSample < 4 * tone.size();
         firstSample += tone.size()) {
        soundscape.update(
            makeAudioFrame("live", position, firstSample, tone), listener);
    }

    // Four blocks fill the 8192-frame Wyrm ring. Draining 1024 frames leaves
    // room for only half of the fifth mixed block.
    audio.update(1024.0 / SpatialAudioMixer::sampleRate);
    soundscape.update(
        makeAudioFrame("live", position, 4 * tone.size(), tone), listener);

    const AudioEmitterId stalledEmitter = createEmitter(soundscape.mixer());
    const auto stalledBefore = soundscape.mixer().stats(stalledEmitter);
    const std::array<float, 2> firstFreshSamples{0.5f, 0.5f};
    soundscape.update(
        makeAudioFrame("live", position, 5 * tone.size(),
                       firstFreshSamples),
        listener);
    require(soundscape.mixer().stats(stalledEmitter).underrunSamples ==
                stalledBefore.underrunSamples,
            "mixer consumed source frames while a partial Wyrm write was blocked");

    // Freeing the stream ring lets Bitling flush the retained tail and resume
    // rendering source frames in sample-index order.
    audio.update(8192.0 / SpatialAudioMixer::sampleRate);
    const std::array<float, 2> secondFreshSamples{0.6f, 0.6f};
    soundscape.update(
        makeAudioFrame("live", position, 5 * tone.size() + 2,
                       secondFreshSamples),
        listener);
    require(soundscape.mixer().stats(stalledEmitter).underrunSamples ==
                stalledBefore.underrunSamples + 4,
            "mixer did not resume queued frames after Wyrm ring space became available");

    const AudioEmitterId bufferedEmitter = createEmitter(soundscape.mixer());
    const std::array<float, 2> bufferedSamples{0.8f, 0.8f};
    require(soundscape.mixer().pushPcm96k(bufferedEmitter, bufferedSamples) ==
                bufferedSamples.size(),
            "test source did not queue samples before device stop");
    soundscape.stopDevice();
    require(!soundscape.mixer().isDeviceRunning(),
            "stopped Wyrm AudioStream remained active");
    audio.update(0.01);

    soundscape.startDevice(audio);
    require(soundscape.mixer().isDeviceRunning(),
            "Wyrm AudioStream did not restart after stop");
    const std::array<float, 2> freshSamples{0.5f, 0.5f};
    soundscape.update(
        makeAudioFrame("live", position, 5 * tone.size() + 4,
                       freshSamples),
        listener);
    require(soundscape.mixer().stats(bufferedEmitter).underrunSamples == 2,
            "stop/restart replayed queued or stale device output");
    audio.update(1.0 / SpatialAudioMixer::sampleRate);

    soundscape.stopDevice();
    require(!soundscape.mixer().isDeviceRunning(),
            "restarted Wyrm AudioStream remained active after stop");
}

void testSizzlePlaysWhileGuestClockIsFrozen() {
    wyrm::audio::AudioDevice audio({.headless = true});
    Soundscape soundscape(1);
    soundscape.startDevice(audio);
    const AudioEmitterId probeEmitter = createEmitter(soundscape.mixer());
    const glm::vec3 listener{0.0f, 0.0f, 0.0f};

    bitling::daemon::Frame frame;
    soundscape.update(frame, listener);
    soundscape.sizzleAtWyrmPosition({1.0f, 0.0f, 0.0f});

    frame.sampleIndex = 800; // 400 output frames of guest time.
    soundscape.update(frame, listener);
    require(soundscape.mixer().stats(probeEmitter).underrunSamples == 800,
            "guest-time pump did not consume only the current sample interval");

    soundscape.update(frame, listener); // Guest clock is now frozen.
    require(soundscape.mixer().stats(probeEmitter).underrunSamples == 2400,
            "local sizzle tail did not play after guest sample time stopped");
    soundscape.update(frame, listener);
    require(soundscape.mixer().stats(probeEmitter).underrunSamples == 2400,
            "frozen guest polls pumped silence or replayed a completed sizzle");

    audio.update(1200.0 / SpatialAudioMixer::sampleRate);
    soundscape.stopDevice();
    require(!soundscape.mixer().isDeviceRunning(),
            "stopped frozen-clock SFX stream remained active");
}

} // namespace

int main() {
    try {
        testDownsamplingAndStereoMix();
        testPanningFlipAndMovingListener();
        testDistanceFalloffAndDirectMonitor();
        testVoltageInputAndUnderrunOverrun();
        testCapacityAndInvalidInput();
        testConcurrentEmitterRetirement();
        testContinuousDcBlockerAndFrameSplits();
        testTransientBlocksOverlapAndDroppedDuration();
        testSoundscapeSourceChurnAndCapacity();
        testSoundscapeFromFrameCapture();
        testWyrmHeadlessOutputAndPartialWrites();
        testSizzlePlaysWhileGuestClockIsFrozen();
    } catch (const std::exception& error) {
        std::cerr << "audio test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "audio tests passed\n";
    return 0;
}
