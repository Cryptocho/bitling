#include "workbench/soundscape.hpp"

#include "daemon/frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

namespace bitling::workbench {
namespace {

constexpr float kMetersPerWyrmUnit = 0.1f;
constexpr float kBoardFullScaleVolts = 3.3f;
constexpr float kDcBlockerPole = 0.9986919f; // 20 Hz corner at 96 kHz.
constexpr std::size_t kSizzleSamples = 2'400; // 25 ms at 96 kHz.
constexpr std::size_t kSizzleVoices = 4;
constexpr float kSizzleGain = 0.24f;

[[nodiscard]] std::size_t checkedEmitterCapacity(std::size_t maxSources) {
    if (maxSources == 0 ||
        maxSources > std::numeric_limits<std::uint32_t>::max() -
                         kSizzleVoices) {
        throw std::invalid_argument("soundscape source capacity is out of range");
    }
    return maxSources + kSizzleVoices;
}

[[nodiscard]] glm::vec3 inMeters(glm::vec3 wyrmPosition) noexcept {
    return wyrmPosition * kMetersPerWyrmUnit;
}

[[nodiscard]] glm::vec3 inMeters(sim::Vec3 position) noexcept {
    return {position.x, position.y, position.z};
}

[[nodiscard]] std::uint64_t blockEndSample(const daemon::AudioBlock& block) noexcept {
    const auto sampleCount = static_cast<std::uint64_t>(block.voltages.size());
    if (sampleCount > std::numeric_limits<std::uint64_t>::max() -
                          block.firstSample) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return block.firstSample + sampleCount;
}

} // namespace

struct Soundscape::Impl final {
    struct Source final {
        std::optional<AudioEmitterId> emitter;
        std::uint64_t nextSample = 0;
        bool hasSampleCursor = false;
        bool present = false;
        bool muted = false;
        bool directMonitor = false;
        bool dcInitialized = false;
        float previousInput = 0.0f;
        float previousOutput = 0.0f;
    };

    explicit Impl(std::size_t maxSources)
        : mixer(checkedEmitterCapacity(maxSources)) {
        for (AudioEmitterId& emitter : sizzleEmitters) {
            const auto created = mixer.createEmitter(
                {.gain = kSizzleGain,
                 .minDistance = 0.05f,
                 .maxDistance = 1.5f,
                 .rolloff = 1.0f});
            if (!created) {
                throw std::logic_error("soundscape sizzle emitter capacity missing");
            }
            emitter = *created;
        }
    }

    [[nodiscard]] Source& ensureSource(const std::string& id) {
        Source& source = sources[id];
        if (!source.emitter && !source.muted) {
            const auto created = mixer.createEmitter(
                {.minDistance = 0.1f,
                 .maxDistance = 4.0f,
                 .rolloff = 1.0f});
            if (created) {
                source.emitter = *created;
                mixer.setDirectMonitor(*source.emitter, source.directMonitor);
            }
        }
        return source;
    }

    void pushBlock(Source& source, const daemon::AudioBlock& block,
                   bool queueAudio,
                   std::array<float, SpatialAudioMixer::ringCapacitySamples>&
                       converted) noexcept {
        if (block.sampleRateHz != SpatialAudioMixer::inputSampleRate) {
            return;
        }

        const std::uint64_t endSample = blockEndSample(block);
        std::size_t firstNewSample = 0;
        if (source.hasSampleCursor) {
            if (endSample <= source.nextSample) {
                return;
            }
            if (block.firstSample < source.nextSample) {
                const std::uint64_t overlap =
                    source.nextSample - block.firstSample;
                firstNewSample = static_cast<std::size_t>(
                    std::min<std::uint64_t>(overlap, block.voltages.size()));
            } else if (block.firstSample > source.nextSample) {
                advanceDcSilence(source,
                                 block.firstSample - source.nextSample);
            }
        }

        const std::size_t sampleCount =
            block.voltages.size() - firstNewSample;
        // A stale first capture can contain the entire retained history. Keep
        // only its newest ring-sized tail rather than introducing long latency.
        const std::size_t tailSkip =
            sampleCount > converted.size() ? sampleCount - converted.size() : 0;
        const std::size_t queuedSamples = sampleCount - tailSkip;

        if (sampleCount != 0) {
            for (std::size_t i = 0; i < sampleCount; ++i) {
                const float voltage =
                    block.voltages[firstNewSample + i];
                const float input =
                    std::isfinite(voltage)
                        ? std::clamp(voltage, 0.0f, kBoardFullScaleVolts) *
                                  (2.0f / kBoardFullScaleVolts) -
                              1.0f
                        : 0.0f;
                const float output = filterSample(source, input);
                if (i >= tailSkip) {
                    converted[i - tailSkip] = output;
                }
            }
            if (queueAudio && source.emitter && !source.muted &&
                queuedSamples != 0) {
                (void)mixer.pushPcm96k(
                    *source.emitter,
                    std::span<const float>(converted.data(), queuedSamples));
            }
        }

        // Gaps are already rendered as underrun silence in real time. Advance
        // the filter state, but do not enqueue old silence that delays new audio.
        source.nextSample = std::max(source.nextSample, endSample);
        source.hasSampleCursor = true;
    }

    static float filterSample(Source& source, float input) noexcept {
        if (!source.dcInitialized) {
            source.previousInput = input;
            source.previousOutput = 0.0f;
            source.dcInitialized = true;
            return 0.0f;
        }
        const float output =
            input - source.previousInput + kDcBlockerPole * source.previousOutput;
        source.previousInput = input;
        source.previousOutput = output;
        return output;
    }

    static void advanceDcSilence(Source& source,
                                 std::uint64_t samples) noexcept {
        if (!source.dcInitialized || samples == 0) {
            return;
        }
        float output =
            -source.previousInput + kDcBlockerPole * source.previousOutput;
        if (samples > 1) {
            output *= static_cast<float>(
                std::pow(kDcBlockerPole, static_cast<double>(samples - 1)));
        }
        source.previousInput = 0.0f;
        source.previousOutput = output;
    }

    SpatialAudioMixer mixer;
    std::array<AudioEmitterId, kSizzleVoices> sizzleEmitters{};
    std::size_t nextSizzleEmitter = 0;
    std::map<std::string, Source, std::less<>> sources;
    std::uint32_t noiseState = 0x9e3779b9U;
    std::uint64_t lastFrameSampleIndex = 0;
    std::uint8_t outputSampleRemainder = 0;
    bool hasOutputSampleIndex = false;
    bool hasStartedDevice = false;
    bool discardStoppedTime = false;
    bool guestSampleAdvancedThisUpdate = false;
    std::uint64_t pendingSizzleFrames = 0;

    [[nodiscard]] std::uint64_t outputFramesFor(
        const daemon::Frame& frame) noexcept {
        std::uint64_t inputSamples = 0;
        guestSampleAdvancedThisUpdate = false;
        if (hasOutputSampleIndex && !discardStoppedTime) {
            if (frame.sampleIndex >= lastFrameSampleIndex) {
                inputSamples = frame.sampleIndex - lastFrameSampleIndex;
            } else {
                outputSampleRemainder = 0;
            }
        } else {
            outputSampleRemainder = 0;
            for (const daemon::AudioBlock& block : frame.audio) {
                if (block.sampleRateHz != SpatialAudioMixer::inputSampleRate) {
                    continue;
                }
                inputSamples = std::max<std::uint64_t>(
                    inputSamples,
                    std::min<std::uint64_t>(
                        block.voltages.size(),
                        SpatialAudioMixer::ringCapacitySamples));
            }
        }
        lastFrameSampleIndex = frame.sampleIndex;
        hasOutputSampleIndex = true;
        discardStoppedTime = false;
        guestSampleAdvancedThisUpdate = inputSamples != 0;

        const std::uint64_t oddSamples =
            (inputSamples & 1U) + outputSampleRemainder;
        outputSampleRemainder = static_cast<std::uint8_t>(oddSamples & 1U);
        return inputSamples / 2 + oddSamples / 2;
    }

    void accountRenderedSizzle(std::uint64_t frames) noexcept {
        pendingSizzleFrames =
            frames >= pendingSizzleFrames ? 0 : pendingSizzleFrames - frames;
    }
};

Soundscape::Soundscape(std::size_t maxSources)
    : impl_(std::make_unique<Impl>(maxSources)) {}

Soundscape::~Soundscape() = default;

void Soundscape::update(const daemon::Frame& frame,
                        glm::vec3 listenerPositionWyrm,
                        glm::vec3 listenerForward, glm::vec3 listenerUp) {
    impl_->mixer.setListener(inMeters(listenerPositionWyrm), listenerForward,
                             listenerUp);

    for (auto& [id, source] : impl_->sources) {
        (void)id;
        source.present = false;
    }

    for (const daemon::AudioSourceFrame& audioSource : frame.audioSources) {
        const auto found = impl_->sources.find(audioSource.id);
        if (found != impl_->sources.end()) {
            found->second.present = true;
        }
    }

    // Retire removed parts before allocating new ones so the bounded pool can
    // be reused immediately, even if one source is replaced by another frame.
    for (auto it = impl_->sources.begin(); it != impl_->sources.end();) {
        if (!it->second.present) {
            if (it->second.emitter) {
                impl_->mixer.removeEmitter(*it->second.emitter);
            }
            it = impl_->sources.erase(it);
        } else {
            ++it;
        }
    }

    for (const daemon::AudioSourceFrame& audioSource : frame.audioSources) {
        Impl::Source& source = impl_->ensureSource(audioSource.id);
        source.present = true;
        if (source.emitter) {
            impl_->mixer.setEmitterPosition(
                *source.emitter, inMeters(audioSource.positionMeters));
        }
    }

    std::array<float, SpatialAudioMixer::ringCapacitySamples> converted{};
    const bool queueAudio =
        !impl_->hasStartedDevice || impl_->mixer.isDeviceRunning();
    for (const daemon::AudioBlock& block : frame.audio) {
        const auto found = impl_->sources.find(block.source);
        if (found == impl_->sources.end() || !found->second.present) {
            continue;
        }
        impl_->pushBlock(found->second, block, queueAudio, converted);
    }

    for (const auto& [id, source] : impl_->sources) {
        (void)id;
        if (!source.emitter) {
            continue;
        }
        impl_->mixer.setEmitterGain(
            *source.emitter, source.muted ? 0.0f : 1.0f);
        impl_->mixer.setDirectMonitor(*source.emitter, source.directMonitor);
    }
    const std::uint64_t outputFrames = impl_->outputFramesFor(frame);
    if (queueAudio) {
        // Guest samples stay sample-clocked; only drain the local SFX tail on
        // host time while the guest clock is frozen.
        const bool pumpPausedSizzle =
            !impl_->guestSampleAdvancedThisUpdate &&
            impl_->pendingSizzleFrames != 0 &&
            impl_->mixer.isDeviceRunning();
        const std::uint64_t framesToPump =
            pumpPausedSizzle
                ? impl_->pendingSizzleFrames
                : outputFrames;
        impl_->accountRenderedSizzle(
            impl_->mixer.pumpDevice(framesToPump));
    }
}

void Soundscape::setDirectMonitor(std::string_view sourceId, bool enabled) {
    Impl::Source& source = impl_->sources[std::string(sourceId)];
    source.directMonitor = enabled;
    if (source.emitter) {
        impl_->mixer.setDirectMonitor(*source.emitter, enabled);
    }
}

void Soundscape::setMuted(std::string_view sourceId, bool muted) {
    Impl::Source& source = impl_->sources[std::string(sourceId)];
    source.muted = muted;
    if (source.emitter) {
        if (muted) {
            impl_->mixer.setEmitterGain(*source.emitter, 0.0f);
            impl_->mixer.removeEmitter(*source.emitter);
            source.emitter.reset();
        } else {
            impl_->mixer.setEmitterGain(*source.emitter, 1.0f);
        }
    }
}

void Soundscape::sizzleAtWyrmPosition(glm::vec3 position) {
    if (impl_->hasStartedDevice && !impl_->mixer.isDeviceRunning()) {
        return;
    }
    const AudioEmitterId emitter =
        impl_->sizzleEmitters[impl_->nextSizzleEmitter];
    impl_->nextSizzleEmitter =
        (impl_->nextSizzleEmitter + 1) % impl_->sizzleEmitters.size();
    impl_->mixer.setEmitterPosition(emitter, inMeters(position));

    std::array<float, kSizzleSamples> samples{};
    for (std::size_t i = 0; i < samples.size(); ++i) {
        std::uint32_t& state = impl_->noiseState;
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        const float noise =
            static_cast<float>(state & 0xffffU) * (2.0f / 65535.0f) - 1.0f;
        const float progress =
            static_cast<float>(i) / static_cast<float>(samples.size() - 1);
        const float envelope = std::exp(-7.0f * progress);
        samples[i] = noise * kSizzleGain * envelope;
    }
    (void)impl_->mixer.pushPcm96k(emitter, samples);
    impl_->pendingSizzleFrames = std::max<std::uint64_t>(
        impl_->pendingSizzleFrames, samples.size() / 2);
}

void Soundscape::startDevice() {
    const bool alreadyRunning = impl_->mixer.isDeviceRunning();
    impl_->accountRenderedSizzle(impl_->mixer.startDevice());
    if (!alreadyRunning) {
        impl_->discardStoppedTime = impl_->hasStartedDevice;
        impl_->hasStartedDevice = true;
    }
}

void Soundscape::startDevice(wyrm::audio::AudioDevice& device) {
    const bool alreadyRunning = impl_->mixer.isDeviceRunning();
    impl_->accountRenderedSizzle(impl_->mixer.startDevice(device));
    if (!alreadyRunning) {
        impl_->discardStoppedTime = impl_->hasStartedDevice;
        impl_->hasStartedDevice = true;
    }
}

void Soundscape::stopDevice() noexcept {
    impl_->mixer.stopDevice();
    impl_->pendingSizzleFrames = 0;
}

SpatialAudioMixer& Soundscape::mixer() noexcept {
    return impl_->mixer;
}

const SpatialAudioMixer& Soundscape::mixer() const noexcept {
    return impl_->mixer;
}

} // namespace bitling::workbench
