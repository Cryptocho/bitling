#pragma once

#include "daemon/frame.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bitling::workbench {

struct EmbeddedConfig final {
    std::vector<sim::Preset> presets{
        sim::Preset::Starter, sim::Preset::GuestSynth, sim::Preset::Pet};
    std::map<std::string, std::filesystem::path, std::less<>> firmwareByBoard;
};

struct TimeInput final {
    std::uint64_t elapsedSeconds = 0;
    std::uint64_t unixEpochSeconds = 0;
};

// One typed interface for local embedded simulation and remote daemon sessions.
// Socket mode never creates a Desk/Circuit and never steps or flashes locally.
class Session final {
public:
    [[nodiscard]] static Session embedded(EmbeddedConfig config);
    [[nodiscard]] static Session socket(std::filesystem::path socketPath);
    [[nodiscard]] static std::span<const sim::PartCatalogItem>
    supportedPartCatalog() noexcept;
    [[nodiscard]] static std::vector<sim::PartLeadOffset> partLeadOffsets(
        std::string_view kind);
    [[nodiscard]] static bool validChannelName(
        std::string_view channelId) noexcept;

    Session(Session&&) noexcept;
    Session& operator=(Session&&) noexcept;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session();

    [[nodiscard]] daemon::Frame poll(
        std::optional<sim::Pad> probe = std::nullopt);
    [[nodiscard]] daemon::ApplyResult apply(const daemon::Command& command);

    // Only embedded sessions advance. Time is explicit and shared by chrono parts.
    void advance(std::uint32_t quanta, TimeInput time);

    [[nodiscard]] bool isEmbedded() const noexcept;
    // For sockets, reflects the latest request; failures are surfaced by exception.
    [[nodiscard]] bool connected() const noexcept;

private:
    struct Impl;
    explicit Session(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling::workbench
