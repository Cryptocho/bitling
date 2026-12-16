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
constexpr float kSilenceThresholdVolts = 1.0e-5f;
constexpr std::size_t kSizzleSamples = 2'400; // 25 ms at 96 kHz.
constexpr std::size_t kSizzleVoices = 4;
constexpr float kSizzleGain = 0.24f;

[[nodiscard]] std::size_t checkedEmitterCapacity(std::size_t maxSources) {
    if (maxSources == 0 ||
        maxSources > std::numeric_limits<AudioEmitterId>::max() -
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
        bool receivedBlock = false;
        bool muted = false;
        bool directMonitor = false;
    };

    explicit Impl(std::size_t maxSources)
        : mixer(checkedEmitterCapacity(maxSources)) {
        for (AudioEmitterId& emitter : sizzleEmitters) {
            emitter = mixer.createEmitter(
                {.gain = kSizzleGain,
                 .minDistance = 0.05f,
                 .maxDistance = 1.5f,
                 .rolloff = 1.0f});
        }
    }

    [[nodiscard]] Source& ensureSource(const std::string& id) {
        Source& source = sources[id];
        if (!source.emitter) {
            source.emitter = mixer.createEmitter(
                {.minDistance = 0.1f,
                 .maxDistance = 4.0f,
                 .rolloff = 1.0f});
            mixer.setDirectMonitor(*source.emitter, source.directMonitor);
        }
        return source;
    }

    void pushBlock(Source& source, const daemon::AudioBlock& block,
                   std::array<float, SpatialAudioMixer::ringCapacitySamples>&
                       converted) {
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
            }
        }

        std::size_t sampleCount = block.voltages.size() - firstNewSample;
        // A stale first capture can contain the entire retained history. Keep
        // only its newest ring-sized tail rather than introducing long latency.
        if (sampleCount > converted.size()) {
            firstNewSample += sampleCount - converted.size();
            sampleCount = converted.size();
        }

        if (sampleCount != 0) {
            double mean = 0.0;
            for (std::size_t i = 0; i < sampleCount; ++i) {
                const float voltage = block.voltages[firstNewSample + i];
                mean += std::isfinite(voltage) ? voltage : 0.0f;
            }
            mean /= static_cast<double>(sampleCount);

            float peakDeviation = 0.0f;
            for (std::size_t i = 0; i < sampleCount; ++i) {
                const float voltage = block.voltages[firstNewSample + i];
                const float centered =
                    (std::isfinite(voltage) ? voltage : 0.0f) -
                    static_cast<float>(mean);
                peakDeviation = std::max(peakDeviation, std::abs(centered));
                converted[i] = centered * (2.0f / kBoardFullScaleVolts);
            }
            if (peakDeviation <= kSilenceThresholdVolts) {
                std::fill_n(converted.begin(), sampleCount, 0.0f);
            }
            (void)mixer.pushPcm96k(
                *source.emitter,
                std::span<const float>(converted.data(), sampleCount));
        }

        // `firstSample` is authoritative even when capture reports a gap in
        // `droppedSamples`; do not synthesize a delayed silence backlog.
        source.nextSample = std::max(source.nextSample, endSample);
        source.hasSampleCursor = true;
    }

    SpatialAudioMixer mixer;
    std::array<AudioEmitterId, kSizzleVoices> sizzleEmitters{};
    std::size_t nextSizzleEmitter = 0;
    std::map<std::string, Source, std::less<>> sources;
    std::uint32_t noiseState = 0x9e3779b9U;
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
        source.receivedBlock = false;
    }

    for (const daemon::AudioSourceFrame& audioSource : frame.audioSources) {
        Impl::Source& source = impl_->ensureSource(audioSource.id);
        source.present = true;
        impl_->mixer.setEmitterPosition(*source.emitter,
                                        inMeters(audioSource.positionMeters));
    }

    std::array<float, SpatialAudioMixer::ringCapacitySamples> converted{};
    for (const daemon::AudioBlock& block : frame.audio) {
        const auto found = impl_->sources.find(block.source);
        if (found == impl_->sources.end() || !found->second.present ||
            block.sampleRateHz != SpatialAudioMixer::inputSampleRate) {
            continue;
        }
        found->second.receivedBlock = true;
        impl_->pushBlock(found->second, block, converted);
    }

    for (const auto& [id, source] : impl_->sources) {
        (void)id;
        if (!source.emitter) {
            continue;
        }
        impl_->mixer.setEmitterGain(
            *source.emitter,
            source.present && source.receivedBlock && !source.muted ? 1.0f
                                                                    : 0.0f);
        impl_->mixer.setDirectMonitor(*source.emitter, source.directMonitor);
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
        const bool audible =
            source.present && source.receivedBlock && !source.muted;
        impl_->mixer.setEmitterGain(*source.emitter, audible ? 1.0f : 0.0f);
    }
}

void Soundscape::sizzleAtWyrmPosition(glm::vec3 position) {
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
}

void Soundscape::startDevice() {
    impl_->mixer.startDevice();
}

void Soundscape::stopDevice() noexcept {
    impl_->mixer.stopDevice();
}

SpatialAudioMixer& Soundscape::mixer() noexcept {
    return impl_->mixer;
}

const SpatialAudioMixer& Soundscape::mixer() const noexcept {
    return impl_->mixer;
}

} // namespace bitling::workbench
