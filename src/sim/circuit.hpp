#pragma once

#include "desk.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace bitling::sim {

struct Vec3 final {
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;

    friend bool operator==(const Vec3&, const Vec3&) = default;
};

// Positions are metres; rotations are radians, applied about local X, then Y, then Z.
struct Transform final {
    Vec3 positionMeters{};
    Vec3 rotationRadians{};

    friend bool operator==(const Transform&, const Transform&) = default;
};

inline constexpr float kPadPitchMeters = 0.00254F;

struct Pad final {
    std::string board;
    int x = 0;
    int z = 0;

    friend bool operator==(const Pad&, const Pad&) = default;
};

struct Board final {
    std::string id;
    Chip chip = Chip::M0;
    std::string substrateAsset = "perfboard";
    std::string shellAsset;
    Transform transform{};       // Grid center (hole 9.5,6.5) in world space.
    Transform shellTransform{};  // Shell transform relative to the board.
    int gridWidth = 20;
    int gridHeight = 14;
    float pitchMeters = kPadPitchMeters;
    bool powered = true;
};

struct Part final {
    std::string id;
    std::string kind;  // Physical asset stem and electrical device kind.
    std::string board;
    Transform transform{};  // Relative to the board; translation is in metres.
    bool fixed = false;     // Visible infrastructure, not a movable UI component.
    float normalizedValue = 0.5F;  // E.g. a potentiometer's persisted knob position.
    float resistanceOhms = 0.0F;  // Zero selects the kind's default.
    std::uint64_t chronoElapsedSeconds = 0;
    std::uint64_t chronoUnixEpochSeconds = 0;
    std::string channelId;
    std::uint32_t baudHz = 9'600;  // Used by host_uart parts.
};

struct PadBinding final {
    Pad pad;
    PinRef pin;
    std::string ownerId;

    friend bool operator==(const PadBinding&, const PadBinding&) = default;
};

struct Endpoint final {
    PinRef pin;
    std::optional<Pad> pad;  // Empty for electrical-only CLI links.

    friend bool operator==(const Endpoint&, const Endpoint&) = default;
};

struct Connection final {
    ConnectionKind kind = ConnectionKind::Wire;
    Endpoint a;
    Endpoint b;

    friend bool operator==(const Connection&, const Connection&) = default;
};

// Independent hole state, including the exact lead/base pair when soldering a
// component lead creates an electrical joint.
struct SolderPad final {
    Pad pad;
    std::optional<PinRef> lead;
    std::optional<PinRef> base;

    friend bool operator==(const SolderPad&, const SolderPad&) = default;
};

struct PullSetting final {
    PinRef pin;
    Pull pull = Pull::None;

    friend bool operator==(const PullSetting&, const PullSetting&) = default;
};

// A complete value-only physical/electrical layout. It is intentionally
// independent of JSON, rendering, firmware files, and host filesystem APIs.
struct Layout final {
    std::uint32_t version = 1;
    std::vector<Board> boards;
    std::vector<Part> parts;
    std::vector<PadBinding> padBindings;
    std::vector<Connection> connections;
    std::vector<SolderPad> solderPads;
    std::vector<PullSetting> pulls;
    std::uint64_t nextPartId = 1;
};

enum class Preset : std::uint8_t {
    Starter,
    GuestSynth,
    Pet,
    Scope,
    LivingDesk,
};

// A non-owning bridge between a Desk and its physical, serializable layout.
// Construction is empty and never creates boards, components, or generic pads.
class Circuit final {
public:
    explicit Circuit(Desk& desk);
    ~Circuit();

    Circuit(const Circuit&) = delete;
    Circuit& operator=(const Circuit&) = delete;
    Circuit(Circuit&&) = delete;
    Circuit& operator=(Circuit&&) = delete;

    // Presets create their boards and real Desk devices, but never flash firmware.
    void installPreset(Preset preset);
    void restore(const Layout& layout);
    [[nodiscard]] Layout layout() const;

    [[nodiscard]] bool addBoard(Board board);
    // Registers the shared 36-contact DSP1 pinout on two physical perfboard
    // rows, so preset installers use the same board signal table.
    void bindDsp1PhysicalPins(std::string_view board, int frontRow, int backRow);
    [[nodiscard]] bool setBoardTransform(std::string_view board, Transform transform);
    [[nodiscard]] bool moveBoard(std::string_view board, Transform transform) {
        return setBoardTransform(board, transform);
    }
    // Caller-supplied IDs and electrical values are retained in Layout.
    [[nodiscard]] bool addPart(Part part);
    [[nodiscard]] bool bindPad(Pad pad, PinRef pin, std::string ownerId = {});
    [[nodiscard]] std::optional<std::string> place(std::string_view kind,
                                                   std::string_view board,
                                                   Transform transform);
    [[nodiscard]] bool movePart(std::string_view id, Transform transform);
    [[nodiscard]] bool removePart(std::string_view id);
    [[nodiscard]] bool setPartValue(std::string_view id, float normalizedValue);
    [[nodiscard]] bool setPull(PinRef pin, Pull pull);
    [[nodiscard]] bool setChrono(std::string_view id, std::uint64_t elapsedSeconds,
                                 std::uint64_t unixEpochSeconds);
    [[nodiscard]] bool setPowered(std::string_view board, bool powered);
    [[nodiscard]] bool pressButton(std::string_view id);
    [[nodiscard]] bool releaseButton(std::string_view id);

    [[nodiscard]] bool solderPad(Pad pad);
    [[nodiscard]] bool desolderPad(Pad pad);
    [[nodiscard]] bool solder(Pad a, Pad b);
    [[nodiscard]] bool desolder(Pad a, Pad b);
    [[nodiscard]] bool solder(PinRef a, PinRef b);
    [[nodiscard]] bool desolder(const PinRef& a, const PinRef& b);
    [[nodiscard]] bool connect(Pad a, Pad b);
    [[nodiscard]] bool disconnect(Pad a, Pad b);
    [[nodiscard]] bool connect(PinRef a, PinRef b);
    [[nodiscard]] bool disconnect(const PinRef& a, const PinRef& b);

    // Queries never allocate a Desk pad. Editing operations may create one for
    // a previously unused physical hole.
    [[nodiscard]] std::optional<PinRef> pinAt(const Pad& pad) const;
    [[nodiscard]] std::optional<PinSnapshot> inspect(const Pad& pad) const;
    [[nodiscard]] std::optional<NetSnapshot> inspectNet(const Pad& pad) const;
    [[nodiscard]] std::vector<Pad> padsForPart(std::string_view id) const;

    [[nodiscard]] BoardSnapshot board(std::string_view id) const;
    [[nodiscard]] std::optional<LedSnapshot> led(std::string_view id) const;
    [[nodiscard]] std::optional<OledSnapshot> oled(std::string_view id) const;
    [[nodiscard]] std::optional<ButtonSnapshot> button(std::string_view id) const;
    [[nodiscard]] std::optional<ChronoSnapshot> chrono(std::string_view id) const;
    [[nodiscard]] std::optional<PotentiometerSnapshot> potentiometer(
        std::string_view id) const;
    [[nodiscard]] std::optional<EchoCrystalSnapshot> echoCrystal(
        std::string_view id) const;
    [[nodiscard]] std::optional<PinRef> audioPin(std::string_view partId) const;
    [[nodiscard]] std::vector<float> audioSamples(std::string_view partId,
                                                  std::size_t maxSamples = 0) const;
    [[nodiscard]] std::optional<Vec3> audioPositionMeters(
        std::string_view partId) const;

    [[nodiscard]] const std::vector<Board>& boards() const noexcept;
    [[nodiscard]] const std::vector<Part>& parts() const noexcept;
    [[nodiscard]] const std::vector<PadBinding>& padBindings() const noexcept;
    [[nodiscard]] const std::vector<Connection>& connections() const noexcept;
    [[nodiscard]] const std::vector<SolderPad>& solderPads() const noexcept;
    [[nodiscard]] const std::vector<PullSetting>& pulls() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Wyrm's existing grid convention maps a positive quarter-turn to a negative
// board-Y yaw: +X advances toward +Z when viewed from above.
[[nodiscard]] constexpr float yawForQuarterTurns(std::uint8_t quarterTurns) noexcept {
    return -1.57079632679489661923F * static_cast<float>(quarterTurns % 4U);
}

// The pad grid is centered on the board transform; x/z are integer hole indices.
[[nodiscard]] Vec3 gridToBoardMeters(const Board& board, float x, float z,
                                     float y = 0.0F) noexcept;

}  // namespace bitling::sim
