#pragma once

#include "workbench/audio.hpp"

#include <glm/vec3.hpp>

#include <cstddef>
#include <memory>
#include <string_view>

namespace wyrm::audio {
class AudioDevice;
}

namespace bitling::daemon {
struct Frame;
}

namespace bitling::workbench {

// Bridges value-only daemon Frames (embedded or socket) into the realtime
// mixer. Layout audio anchors are in metres; workbench positions use 0.1 m per
// Wyrm unit, so listener and solder-event positions are converted on input.
class Soundscape final {
public:
    explicit Soundscape(std::size_t maxSources = 32);
    ~Soundscape();

    Soundscape(const Soundscape&) = delete;
    Soundscape& operator=(const Soundscape&) = delete;
    Soundscape(Soundscape&&) = delete;
    Soundscape& operator=(Soundscape&&) = delete;

    // Call once per received Frame. Camera orientation vectors are unitless.
    void update(const daemon::Frame& frame, glm::vec3 listenerPositionWyrm,
                glm::vec3 listenerForward = {0.0f, 0.0f, -1.0f},
                glm::vec3 listenerUp = {0.0f, 1.0f, 0.0f});

    void setDirectMonitor(std::string_view sourceId, bool enabled);
    void setMuted(std::string_view sourceId, bool muted);

    // Call only after a newly accepted solder or wick action. The position is
    // in Wyrm world units and anchors the short procedural effect at the pad.
    void sizzleAtWyrmPosition(glm::vec3 position);

    // Device output is opt-in; the Wyrm host device is created only here.
    // Tests and headless clients can inject a headless Wyrm device.
    void startDevice();
    // Device injection keeps integration tests isolated from host audio.
    void startDevice(wyrm::audio::AudioDevice& device);
    void stopDevice() noexcept;
    [[nodiscard]] SpatialAudioMixer& mixer() noexcept;
    [[nodiscard]] const SpatialAudioMixer& mixer() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling::workbench
