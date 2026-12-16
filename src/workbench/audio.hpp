#pragma once

#include <glm/vec3.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace wyrm::audio {
class AudioDevice;
}

namespace bitling::workbench {

class Soundscape;

struct AudioEmitterId final {
    std::uint32_t slot = 0;
    std::uint32_t generation = 0;

    friend bool operator==(const AudioEmitterId&, const AudioEmitterId&) = default;
};

struct AudioEmitterParams final {
    glm::vec3 position{0.0f};
    float gain = 1.0f;
    float minDistance = 1.0f;
    float maxDistance = 100.0f;
    float rolloff = 1.0f;
    bool directMonitor = false;
};

struct AudioEmitterStats final {
    std::uint64_t underrunSamples = 0;
    std::uint64_t overrunSamples = 0;
};

// Mixes mono 96 kHz board signals to interleaved 48 kHz stereo. Each emitter
// has one sample producer; offline rendering or the device pump is the single
// consumer. Listener/emitter controls are safe to update while running.
class SpatialAudioMixer final {
public:
    static constexpr std::uint32_t sampleRate = 48'000;
    static constexpr std::uint32_t inputSampleRate = 96'000;
    static constexpr std::size_t ringCapacitySamples = 4096;

    explicit SpatialAudioMixer(std::size_t maxEmitters = 32);
    ~SpatialAudioMixer();

    SpatialAudioMixer(const SpatialAudioMixer&) = delete;
    SpatialAudioMixer& operator=(const SpatialAudioMixer&) = delete;
    SpatialAudioMixer(SpatialAudioMixer&&) = delete;
    SpatialAudioMixer& operator=(SpatialAudioMixer&&) = delete;

    // Full capacity returns nullopt. Removal/reuse is safe against an in-flight
    // render callback; the sole producer must stop pushing before removal.
    [[nodiscard]] std::optional<AudioEmitterId> createEmitter(
        AudioEmitterParams params = {});
    void removeEmitter(AudioEmitterId emitter) noexcept;
    void setEmitterPosition(AudioEmitterId emitter, glm::vec3 position) noexcept;
    void setEmitterGain(AudioEmitterId emitter, float gain) noexcept;
    void setDirectMonitor(AudioEmitterId emitter, bool enabled) noexcept;

    // Voltage input is centered on half of fullScaleVolts and normalized to
    // [-1, 1]. PCM and voltage samples are clamped before entering the ring.
    [[nodiscard]] std::size_t pushPcm96k(
        AudioEmitterId emitter, std::span<const float> samples) noexcept;
    [[nodiscard]] std::size_t pushVoltages96k(
        AudioEmitterId emitter, std::span<const float> volts,
        float fullScaleVolts = 3.3f);

    void setListener(glm::vec3 position, glm::vec3 forward = {0.0f, 0.0f, -1.0f},
                     glm::vec3 up = {0.0f, 1.0f, 0.0f});

    // Writes interleaved L/R frames; an odd trailing sample is set to silence.
    // This remains available for deterministic offline mixing.
    void renderStereo48k(std::span<float> interleavedStereo) noexcept;
    [[nodiscard]] AudioEmitterStats stats(AudioEmitterId emitter) const noexcept;

    [[nodiscard]] bool isDeviceRunning() const noexcept;

private:
    friend class Soundscape;
    // Creates the Wyrm output device lazily with headless fallback disabled.
    [[nodiscard]] std::uint64_t startDevice();
    [[nodiscard]] std::uint64_t startDevice(
        wyrm::audio::AudioDevice& device);
    void stopDevice() noexcept;
    [[nodiscard]] std::uint64_t pumpDevice(std::uint64_t frames);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling::workbench
