#pragma once

#include "sim/desk.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bitling::workbench {

inline constexpr std::uint8_t kM0BoardIndex = 0;
inline constexpr std::uint8_t kDsp1BoardIndex = 1;
inline constexpr std::uint8_t kBoardCount = 2;

// Coordinates use the 20x14 perfboard hole grid, counted from its left/back corner.
struct Pad final {
    std::uint8_t board = 0;
    int x = 0;
    int z = 0;

    friend bool operator==(const Pad&, const Pad&) = default;
};

struct Link final {
    Pad from{};
    Pad to{};

    friend bool operator==(const Link&, const Link&) = default;
};

struct GridPoint final {
    float x = 0.0f;
    float z = 0.0f;
};

// `kind` is also the kit GLB stem. Electrical identity and visual placement share this record.
struct ComponentPlacement final {
    std::string id;
    std::string kind;
    std::uint8_t board = 0;
    GridPoint center{};
    std::uint8_t quarterTurns = 0;
    bool lit = false;
    bool pressed = false;
};

[[nodiscard]] std::vector<ComponentPlacement> makeDefaultComponents();
[[nodiscard]] std::vector<Link> makeDefaultWires();
[[nodiscard]] std::vector<std::uint8_t> loadFirmwareImage(const std::filesystem::path& path);

// Owns the editable physical-to-electrical mapping and the same deterministic sim used by the
// daemon. This class deliberately has no Wyrm/rendering types or dependency.
class Circuit final {
public:
    Circuit(std::span<const std::uint8_t> m0Firmware = {},
            std::span<const std::uint8_t> dsp1Firmware = {});
    ~Circuit();

    Circuit(const Circuit&) = delete;
    Circuit& operator=(const Circuit&) = delete;
    Circuit(Circuit&&) = delete;
    Circuit& operator=(Circuit&&) = delete;

    void step(std::uint32_t quanta = 1);
    [[nodiscard]] bool place(std::string_view kind, std::uint8_t board, GridPoint center,
                             std::uint8_t quarterTurns = 0);
    [[nodiscard]] bool removeComponent(std::string_view id);
    [[nodiscard]] bool solderPad(Pad pad);
    [[nodiscard]] bool desolderPad(Pad pad);
    [[nodiscard]] bool solder(Pad a, Pad b);
    [[nodiscard]] bool desolder(Pad a, Pad b);
    [[nodiscard]] bool connect(Pad a, Pad b);
    [[nodiscard]] bool disconnect(Pad a, Pad b);
    [[nodiscard]] bool pressButton(std::string_view id);
    [[nodiscard]] bool releaseButton(std::string_view id);
    [[nodiscard]] bool setPowered(std::uint8_t board, bool powered);

    [[nodiscard]] std::optional<PinRef> pinAt(Pad pad);
    [[nodiscard]] std::optional<PinSnapshot> inspect(Pad pad);
    [[nodiscard]] std::optional<NetSnapshot> inspectNet(Pad pad);
    [[nodiscard]] std::vector<float> pinSamples(Pad pad, std::size_t maxSamples = 0);
    [[nodiscard]] std::vector<float> adcSamples(std::uint8_t board, unsigned channel = 0,
                                                std::size_t maxSamples = 0) const;
    [[nodiscard]] BoardSnapshot board(std::uint8_t index) const;
    [[nodiscard]] LedSnapshot led(std::string_view id) const;
    [[nodiscard]] OledSnapshot oled(std::string_view id) const;
    [[nodiscard]] ButtonSnapshot button(std::string_view id) const;

    [[nodiscard]] const std::vector<ComponentPlacement>& components() const noexcept;
    [[nodiscard]] const std::vector<Link>& traces() const noexcept;
    [[nodiscard]] const std::vector<Link>& wires() const noexcept;
    [[nodiscard]] const std::vector<Pad>& solderPads() const noexcept;
    [[nodiscard]] std::span<const std::uint8_t> oledFramebuffer() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace bitling::workbench
