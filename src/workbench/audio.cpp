#include "audio.hpp"

#include <wyrm/audio.hpp>

#include <glm/geometric.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <thread>
#include <vector>

namespace bitling::workbench {
namespace {

constexpr std::size_t ringMask = SpatialAudioMixer::ringCapacitySamples - 1;
constexpr float centerPanGain = 0.70710678118f;
constexpr float minimumVectorLength = 1.0e-6f;

static_assert((SpatialAudioMixer::ringCapacitySamples &
               (SpatialAudioMixer::ringCapacitySamples - 1)) == 0);

[[nodiscard]] bool finite(glm::vec3 value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
           std::isfinite(value.z);
}

[[nodiscard]] float length(glm::vec3 value) noexcept {
    return std::sqrt(glm::dot(value, value));
}

[[nodiscard]] float clampPcm(float value) noexcept {
    return std::isfinite(value) ? std::clamp(value, -1.0f, 1.0f) : 0.0f;
}

} // namespace

struct SpatialAudioMixer::Impl final {
    enum class SlotState : std::uint8_t { Free, Reserved, Active, Retiring };
    static constexpr std::size_t outputCapacityFrames =
        SpatialAudioMixer::ringCapacitySamples * 2;
    // Do not accumulate more deferred output than one source ring can hold.
    static constexpr std::size_t outputChunkFrames =
        SpatialAudioMixer::ringCapacitySamples / 2;

    struct Source final {
        std::array<float, ringCapacitySamples> samples{};
        std::atomic<std::uint64_t> readPosition{0};
        std::atomic<std::uint64_t> writePosition{0};
        std::atomic<SlotState> state{SlotState::Free};
        std::atomic<std::uint32_t> generation{0};

        std::atomic<float> x{0.0f};
        std::atomic<float> y{0.0f};
        std::atomic<float> z{0.0f};
        std::atomic<float> gain{1.0f};
        std::atomic<float> minDistance{1.0f};
        std::atomic<float> maxDistance{100.0f};
        std::atomic<float> rolloff{1.0f};
        std::atomic<bool> directMonitor{false};

        std::atomic<std::uint64_t> underrunSamples{0};
        std::atomic<std::uint64_t> overrunSamples{0};
    };

    struct Gains final {
        float left = 0.0f;
        float right = 0.0f;
        bool active = false;
    };

    [[nodiscard]] static std::size_t checkedCapacity(std::size_t value) {
        if (value == 0 || value > std::numeric_limits<std::uint32_t>::max()) {
            throw std::invalid_argument("audio emitter capacity is out of range");
        }
        return value;
    }

    explicit Impl(std::size_t emitterCapacity)
        : capacity(checkedCapacity(emitterCapacity)),
          sources(std::make_unique<Source[]>(capacity)), gains(capacity) {}

    [[nodiscard]] Source* source(AudioEmitterId id) noexcept {
        if (id.generation == 0 || id.slot >= capacity) {
            return nullptr;
        }
        Source& candidate = sources[id.slot];
        return candidate.state.load(std::memory_order_acquire) ==
                       SlotState::Active &&
                       candidate.generation.load(std::memory_order_acquire) ==
                           id.generation
                   ? &candidate
                   : nullptr;
    }

    [[nodiscard]] const Source* source(AudioEmitterId id) const noexcept {
        if (id.generation == 0 || id.slot >= capacity) {
            return nullptr;
        }
        const Source& candidate = sources[id.slot];
        return candidate.state.load(std::memory_order_acquire) ==
                       SlotState::Active &&
                       candidate.generation.load(std::memory_order_acquire) ==
                           id.generation
                   ? &candidate
                   : nullptr;
    }

    void publishPosition(Source& target, glm::vec3 position) noexcept {
        target.x.store(position.x, std::memory_order_relaxed);
        target.y.store(position.y, std::memory_order_relaxed);
        target.z.store(position.z, std::memory_order_relaxed);
    }

    [[nodiscard]] glm::vec3 readPosition(const Source& target) const noexcept {
        return {target.x.load(std::memory_order_relaxed),
                target.y.load(std::memory_order_relaxed),
                target.z.load(std::memory_order_relaxed)};
    }

    [[nodiscard]] Gains calculateGains(const Source& source,
                                       glm::vec3 listenerPosition,
                                       glm::vec3 listenerForward,
                                       glm::vec3 listenerUp) const noexcept {
        const float sourceGain = source.gain.load(std::memory_order_relaxed);
        if (source.directMonitor.load(std::memory_order_relaxed)) {
            return {centerPanGain * sourceGain, centerPanGain * sourceGain, true};
        }

        const float minimumDistance =
            source.minDistance.load(std::memory_order_relaxed);
        const float maximumDistance =
            source.maxDistance.load(std::memory_order_relaxed);
        const float rolloff = source.rolloff.load(std::memory_order_relaxed);
        const glm::vec3 offset = readPosition(source) - listenerPosition;
        const float distance = length(offset);
        if (distance >= maximumDistance) {
            return {0.0f, 0.0f, true};
        }

        float attenuation = 1.0f;
        if (distance > minimumDistance) {
            attenuation =
                1.0f / (1.0f + rolloff * (distance - minimumDistance));
        }

        float pan = 0.0f;
        if (distance > minimumVectorLength) {
            const glm::vec3 right = glm::cross(listenerForward, listenerUp);
            const float rightLength = length(right);
            if (rightLength > minimumVectorLength) {
                pan = std::clamp(
                    glm::dot(offset / distance, right / rightLength),
                    -1.0f, 1.0f);
            }
        }
        const float angle =
            (pan + 1.0f) * std::numbers::pi_v<float> * 0.25f;
        const float gain = sourceGain * attenuation;
        return {std::cos(angle) * gain, std::sin(angle) * gain, true};
    }

    [[nodiscard]] std::size_t push(Source& source,
                                   std::span<const float> input,
                                   bool voltage, float fullScaleVolts) noexcept {
        const std::uint64_t write =
            source.writePosition.load(std::memory_order_relaxed);
        const std::uint64_t read =
            source.readPosition.load(std::memory_order_acquire);
        const std::uint64_t queued = write - read;
        const std::size_t freeSamples =
            queued >= ringCapacitySamples
                ? 0
                : ringCapacitySamples - static_cast<std::size_t>(queued);
        const std::size_t accepted = std::min(input.size(), freeSamples);

        for (std::size_t i = 0; i < accepted; ++i) {
            const float value =
                voltage ? (input[i] - fullScaleVolts * 0.5f) *
                               (2.0f / fullScaleVolts)
                         : input[i];
            source.samples[(static_cast<std::size_t>(write) + i) & ringMask] =
                clampPcm(value);
        }
        source.writePosition.store(write + accepted, std::memory_order_release);

        const std::size_t dropped = input.size() - accepted;
        if (dropped != 0) {
            source.overrunSamples.fetch_add(dropped, std::memory_order_relaxed);
        }
        return accepted;
    }

    [[nodiscard]] float next48kSample(Source& source) noexcept {
        const std::uint64_t read =
            source.readPosition.load(std::memory_order_relaxed);
        const std::uint64_t write =
            source.writePosition.load(std::memory_order_acquire);
        const std::uint64_t available = write - read;
        if (available < 2) {
            source.underrunSamples.fetch_add(2 - available,
                                             std::memory_order_relaxed);
            return 0.0f;
        }
        const float first =
            source.samples[static_cast<std::size_t>(read) & ringMask];
        const float second =
            source.samples[static_cast<std::size_t>(read + 1) & ringMask];
        source.readPosition.store(read + 2, std::memory_order_release);
        return 0.5f * (first + second);
    }

    const std::size_t capacity;
    std::unique_ptr<Source[]> sources;
    std::vector<Gains> gains;
    // Control-side removal marks the slot Retiring, then waits for any
    // in-flight render to finish before resetting its SPSC cursors.
    std::atomic<std::uint32_t> renderReaders{0};

    std::atomic<float> listenerX{0.0f};
    std::atomic<float> listenerY{0.0f};
    std::atomic<float> listenerZ{0.0f};
    std::atomic<float> forwardX{0.0f};
    std::atomic<float> forwardY{0.0f};
    std::atomic<float> forwardZ{-1.0f};
    std::atomic<float> upX{0.0f};
    std::atomic<float> upY{1.0f};
    std::atomic<float> upZ{0.0f};

    std::unique_ptr<wyrm::audio::AudioDevice> ownedDevice;
    std::unique_ptr<wyrm::audio::AudioStream> outputStream;
    std::vector<float> pendingOutput;
    std::size_t pendingOutputOffset = 0;
    std::uint64_t pendingDeviceFrames = 0;

    void queueDeviceFrames(std::uint64_t frames) noexcept {
        constexpr std::uint64_t maxFrames = outputChunkFrames;
        pendingDeviceFrames =
            frames >= maxFrames - pendingDeviceFrames
                ? maxFrames
                : pendingDeviceFrames + frames;
    }

    [[nodiscard]] bool flushOutput() {
        if (!outputStream || pendingOutputOffset == pendingOutput.size()) {
            return true;
        }
        const std::size_t acceptedFrames = outputStream->write(
            std::span<const float>(pendingOutput).subspan(pendingOutputOffset));
        pendingOutputOffset += acceptedFrames * 2;
        if (pendingOutputOffset == pendingOutput.size()) {
            pendingOutput.clear();
            pendingOutputOffset = 0;
            return true;
        }
        return false;
    }

    void discardBufferedOutput() noexcept {
        pendingOutput.clear();
        pendingOutputOffset = 0;
        pendingDeviceFrames = 0;
        while (renderReaders.load(std::memory_order_seq_cst) != 0) {
            std::this_thread::yield();
        }
        for (std::size_t i = 0; i < capacity; ++i) {
            Source& source = sources[i];
            const std::uint64_t write =
                source.writePosition.load(std::memory_order_acquire);
            source.readPosition.store(write, std::memory_order_release);
        }
    }
};

SpatialAudioMixer::SpatialAudioMixer(std::size_t maxEmitters)
    : impl_(std::make_unique<Impl>(maxEmitters)) {}

SpatialAudioMixer::~SpatialAudioMixer() {
    stopDevice();
}

std::optional<AudioEmitterId> SpatialAudioMixer::createEmitter(
    AudioEmitterParams params) {
    if (!finite(params.position) || !std::isfinite(params.gain) ||
        params.gain < 0.0f || !std::isfinite(params.minDistance) ||
        !std::isfinite(params.maxDistance) ||
        !std::isfinite(params.rolloff) || params.minDistance < 0.0f ||
        params.maxDistance <= params.minDistance || params.rolloff < 0.0f) {
        throw std::invalid_argument("invalid spatial audio emitter parameters");
    }

    for (std::size_t i = 0; i < impl_->capacity; ++i) {
        Impl::Source& source = impl_->sources[i];
        auto expected = Impl::SlotState::Free;
        if (!source.state.compare_exchange_strong(
                expected, Impl::SlotState::Reserved, std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            continue;
        }
        std::uint32_t generation =
            source.generation.load(std::memory_order_relaxed) + 1;
        if (generation == 0) {
            generation = 1;
        }
        source.generation.store(generation, std::memory_order_relaxed);
        source.readPosition.store(0, std::memory_order_relaxed);
        source.writePosition.store(0, std::memory_order_relaxed);
        source.underrunSamples.store(0, std::memory_order_relaxed);
        source.overrunSamples.store(0, std::memory_order_relaxed);
        impl_->publishPosition(source, params.position);
        source.gain.store(params.gain, std::memory_order_relaxed);
        source.minDistance.store(params.minDistance, std::memory_order_relaxed);
        source.maxDistance.store(params.maxDistance, std::memory_order_relaxed);
        source.rolloff.store(params.rolloff, std::memory_order_relaxed);
        source.directMonitor.store(params.directMonitor,
                                   std::memory_order_relaxed);
        source.state.store(Impl::SlotState::Active, std::memory_order_release);
        return AudioEmitterId{static_cast<std::uint32_t>(i), generation};
    }
    return std::nullopt;
}

void SpatialAudioMixer::removeEmitter(AudioEmitterId emitter) noexcept {
    if (emitter.generation == 0 || emitter.slot >= impl_->capacity) {
        return;
    }
    Impl::Source& source = impl_->sources[emitter.slot];
    if (source.generation.load(std::memory_order_acquire) !=
        emitter.generation) {
        return;
    }
    auto expected = Impl::SlotState::Active;
    if (!source.state.compare_exchange_strong(
            expected, Impl::SlotState::Retiring, std::memory_order_seq_cst,
            std::memory_order_relaxed)) {
        return;
    }

    while (impl_->renderReaders.load(std::memory_order_seq_cst) != 0) {
        std::this_thread::yield();
    }
    source.readPosition.store(0, std::memory_order_relaxed);
    source.writePosition.store(0, std::memory_order_relaxed);
    source.underrunSamples.store(0, std::memory_order_relaxed);
    source.overrunSamples.store(0, std::memory_order_relaxed);
    source.state.store(Impl::SlotState::Free, std::memory_order_seq_cst);
}

void SpatialAudioMixer::setEmitterPosition(AudioEmitterId emitter,
                                           glm::vec3 position) noexcept {
    if (!finite(position)) {
        return;
    }
    if (Impl::Source* source = impl_->source(emitter)) {
        impl_->publishPosition(*source, position);
    }
}

void SpatialAudioMixer::setEmitterGain(AudioEmitterId emitter,
                                       float gain) noexcept {
    if (Impl::Source* source = impl_->source(emitter)) {
        source->gain.store(std::isfinite(gain) && gain >= 0.0f ? gain : 0.0f,
                           std::memory_order_relaxed);
    }
}

void SpatialAudioMixer::setDirectMonitor(AudioEmitterId emitter,
                                         bool enabled) noexcept {
    if (Impl::Source* source = impl_->source(emitter)) {
        source->directMonitor.store(enabled, std::memory_order_relaxed);
    }
}

std::size_t SpatialAudioMixer::pushPcm96k(
    AudioEmitterId emitter, std::span<const float> samples) noexcept {
    Impl::Source* source = impl_->source(emitter);
    return source == nullptr ? 0 : impl_->push(*source, samples, false, 1.0f);
}

std::size_t SpatialAudioMixer::pushVoltages96k(
    AudioEmitterId emitter, std::span<const float> volts,
    float fullScaleVolts) {
    if (!std::isfinite(fullScaleVolts) || fullScaleVolts <= 0.0f) {
        throw std::invalid_argument("audio voltage full scale must be positive");
    }
    Impl::Source* source = impl_->source(emitter);
    return source == nullptr
               ? 0
               : impl_->push(*source, volts, true, fullScaleVolts);
}

void SpatialAudioMixer::setListener(glm::vec3 position, glm::vec3 forward,
                                    glm::vec3 up) {
    if (!finite(position) || !finite(forward) || !finite(up)) {
        throw std::invalid_argument("audio listener vectors must be finite");
    }
    const float forwardLength = length(forward);
    const glm::vec3 right = glm::cross(forward, up);
    const float rightLength = length(right);
    if (!std::isfinite(forwardLength) || !std::isfinite(rightLength) ||
        forwardLength <= minimumVectorLength ||
        rightLength <= minimumVectorLength) {
        throw std::invalid_argument(
            "audio listener orientation must be non-degenerate");
    }
    forward /= forwardLength;
    const glm::vec3 normalizedRight = right / rightLength;
    up = glm::normalize(glm::cross(normalizedRight, forward));

    impl_->listenerX.store(position.x, std::memory_order_relaxed);
    impl_->listenerY.store(position.y, std::memory_order_relaxed);
    impl_->listenerZ.store(position.z, std::memory_order_relaxed);
    impl_->forwardX.store(forward.x, std::memory_order_relaxed);
    impl_->forwardY.store(forward.y, std::memory_order_relaxed);
    impl_->forwardZ.store(forward.z, std::memory_order_relaxed);
    impl_->upX.store(up.x, std::memory_order_relaxed);
    impl_->upY.store(up.y, std::memory_order_relaxed);
    impl_->upZ.store(up.z, std::memory_order_relaxed);
}

void SpatialAudioMixer::renderStereo48k(
    std::span<float> interleavedStereo) noexcept {
    impl_->renderReaders.fetch_add(1, std::memory_order_seq_cst);
    const glm::vec3 listenerPosition{
        impl_->listenerX.load(std::memory_order_relaxed),
        impl_->listenerY.load(std::memory_order_relaxed),
        impl_->listenerZ.load(std::memory_order_relaxed)};
    const glm::vec3 listenerForward{
        impl_->forwardX.load(std::memory_order_relaxed),
        impl_->forwardY.load(std::memory_order_relaxed),
        impl_->forwardZ.load(std::memory_order_relaxed)};
    const glm::vec3 listenerUp{
        impl_->upX.load(std::memory_order_relaxed),
        impl_->upY.load(std::memory_order_relaxed),
        impl_->upZ.load(std::memory_order_relaxed)};

    for (std::size_t i = 0; i < impl_->capacity; ++i) {
        const Impl::Source& source = impl_->sources[i];
        if (source.state.load(std::memory_order_seq_cst) ==
            Impl::SlotState::Active) {
            impl_->gains[i] = impl_->calculateGains(
                source, listenerPosition, listenerForward, listenerUp);
        } else {
            impl_->gains[i] = {};
        }
    }

    const std::size_t frameCount = interleavedStereo.size() / 2;
    for (std::size_t frame = 0; frame < frameCount; ++frame) {
        float left = 0.0f;
        float right = 0.0f;
        for (std::size_t i = 0; i < impl_->capacity; ++i) {
            const Impl::Gains& gains = impl_->gains[i];
            if (!gains.active) {
                continue;
            }
            const float sample =
                impl_->next48kSample(impl_->sources[i]);
            left += sample * gains.left;
            right += sample * gains.right;
        }
        interleavedStereo[frame * 2] = std::clamp(left, -1.0f, 1.0f);
        interleavedStereo[frame * 2 + 1] = std::clamp(right, -1.0f, 1.0f);
    }
    if ((interleavedStereo.size() & 1U) != 0) {
        interleavedStereo.back() = 0.0f;
    }
    impl_->renderReaders.fetch_sub(1, std::memory_order_seq_cst);
}

AudioEmitterStats
SpatialAudioMixer::stats(AudioEmitterId emitter) const noexcept {
    const Impl::Source* source = impl_->source(emitter);
    if (source == nullptr) {
        return {};
    }
    return {source->underrunSamples.load(std::memory_order_relaxed),
            source->overrunSamples.load(std::memory_order_relaxed)};
}

std::uint64_t SpatialAudioMixer::pumpDevice(std::uint64_t frames) {
    impl_->queueDeviceFrames(frames);
    if (!impl_->outputStream || !impl_->flushOutput() ||
        impl_->pendingDeviceFrames == 0) {
        return 0;
    }

    const std::size_t chunkFrames =
        static_cast<std::size_t>(impl_->pendingDeviceFrames);
    impl_->pendingDeviceFrames = 0;
    impl_->pendingOutput.resize(chunkFrames * 2);
    renderStereo48k(impl_->pendingOutput);
    (void)impl_->flushOutput();
    return chunkFrames;
}

std::uint64_t SpatialAudioMixer::startDevice() {
    if (impl_->outputStream) {
        return 0;
    }
    auto device = std::make_unique<wyrm::audio::AudioDevice>(
        wyrm::audio::AudioDeviceConfig{.allowHeadlessFallback = false});
    std::uint64_t renderedFrames = 0;
    try {
        renderedFrames = startDevice(*device);
    } catch (...) {
        stopDevice();
        throw;
    }
    impl_->ownedDevice = std::move(device);
    return renderedFrames;
}

std::uint64_t SpatialAudioMixer::startDevice(
    wyrm::audio::AudioDevice& device) {
    if (impl_->outputStream) {
        return 0;
    }
    impl_->outputStream = std::make_unique<wyrm::audio::AudioStream>(
        device, sampleRate, 2,
        static_cast<std::uint32_t>(Impl::outputCapacityFrames));
    try {
        return pumpDevice(0);
    } catch (...) {
        impl_->outputStream.reset();
        throw;
    }
}

void SpatialAudioMixer::stopDevice() noexcept {
    if (!impl_) {
        return;
    }
    impl_->outputStream.reset();
    impl_->ownedDevice.reset();
    impl_->discardBufferedOutput();
}

bool SpatialAudioMixer::isDeviceRunning() const noexcept {
    return impl_->outputStream && impl_->outputStream->isPlaying();
}

} // namespace bitling::workbench
