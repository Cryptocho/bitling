#pragma once

#include "sim/circuit.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace bitling::daemon {

struct CaptureRequest final {
    std::uint64_t quanta = 0;
    std::uint64_t layoutRevision = 0;
    std::optional<std::uint64_t> knownLayoutRevision;
    // Socket clients can omit already-seen panel pixel buffers by sequence.
    std::map<std::string, std::uint64_t, std::less<>> knownPanelFrames;
    std::uint64_t audioSince = 0;
    std::optional<sim::Pad> probe;
};

struct PartFrame final {
    std::string id;
    std::string kind;
    std::optional<LedSnapshot> led;
    std::optional<RgbLedSnapshot> rgbLed;
    std::optional<RegulatorSnapshot> regulator;
    std::optional<OledSnapshot> display;
    std::optional<PanelSnapshot> panel;
    // False only on a socket delta; Session restores cached bytes before return.
    bool panelPixelsChanged = true;
    std::optional<KeyboardMatrixSnapshot> keyboard;
    std::optional<ButtonSnapshot> button;
    std::optional<ChronoSnapshot> chrono;
    // Persisted normalized control value for pot/toggle/regulator/encoder parts.
    std::optional<float> normalizedValue;
    std::optional<PotentiometerSnapshot> knob;
    std::optional<EchoCrystalSnapshot> echoCrystal;
    std::optional<EntangledPinSnapshot> entangledPin;
    std::optional<EtherSenseSnapshot> etherSense;
};

struct AudioBlock final {
    std::string source;
    std::uint64_t firstSample = 0;
    std::uint32_t sampleRateHz = kSampleRateHz;
    std::vector<float> voltages;
    std::uint64_t droppedSamples = 0;
};

struct AudioSourceFrame final {
    std::string id;
    sim::Vec3 positionMeters{};
};

struct ProbeFrame final {
    sim::Pad pad;
    std::optional<PinSnapshot> pin;
    std::optional<NetSnapshot> net;
};

// A value snapshot. `layout` is omitted unless the caller's revision is stale.
struct Frame final {
    std::uint64_t quanta = 0;
    std::uint64_t sampleIndex = 0;
    std::uint64_t layoutRevision = 0;
    std::optional<sim::Layout> layout;
    std::vector<BoardSnapshot> boards;
    std::vector<PartFrame> parts;
    std::map<std::string, std::vector<std::string>, std::less<>>
        compatibleShells;
    std::vector<std::string> namedChannels;
    std::vector<AudioSourceFrame> audioSources;
    std::vector<AudioBlock> audio;
    std::optional<ProbeFrame> probe;
};

struct PlacePart final {
    std::string kind;
    std::string board;
    sim::Transform transform;
    std::string channelId;
};
struct AddBoard final { sim::Board board; };
struct MovePart final { std::string id; sim::Transform transform; };
struct MoveBoard final { std::string id; sim::Transform transform; };
struct SetBoardShell final { std::string board; std::string shellAsset; };
struct RemovePart final { std::string id; };
struct SolderPad final { sim::Pad pad; };
struct WickPad final { sim::Pad pad; };
struct SolderPads final { sim::Pad a; sim::Pad b; };
struct WickPads final { sim::Pad a; sim::Pad b; };
struct ConnectPads final { sim::Pad a; sim::Pad b; };
struct DisconnectPads final { sim::Pad a; sim::Pad b; };
struct ConnectPins final { PinRef a; PinRef b; ConnectionKind kind = ConnectionKind::Wire; };
struct DisconnectPins final { PinRef a; PinRef b; ConnectionKind kind = ConnectionKind::Wire; };
struct SetPower final { std::string board; bool powered = true; };
struct SetSwitch final { std::string id; bool enabled = false; };
struct SetButton final { std::string id; bool pressed = false; };
struct SetKey final {
    std::string id;
    unsigned row = 0;
    unsigned column = 0;
    bool pressed = false;
};
struct SetKnob final { std::string id; float normalizedValue = 0.5F; };
struct RotateEncoder final { std::string id; int steps = 0; };
struct SetChannel final { std::string id; std::string channelId; };
struct SetPull final { PinRef pin; Pull pull = Pull::None; };

using Command = std::variant<PlacePart, AddBoard, MovePart, MoveBoard, RemovePart,
                             SetBoardShell, SolderPad, WickPad, SolderPads, WickPads,
                             ConnectPads, DisconnectPads, ConnectPins,
                             DisconnectPins, SetPower, SetSwitch, SetButton, SetKey,
                             SetKnob, RotateEncoder, SetChannel, SetPull>;

struct ApplyResult final {
    bool applied = false;
    bool layoutChanged = false;
    std::optional<std::string> createdId;
};

// Call under the owner's Desk/Circuit lock. Capture never steps or persists.
[[nodiscard]] Frame capture(bitling::Desk& desk, sim::Circuit& circuit,
                            const CaptureRequest& request);
// Applies edits through the shared Desk/Circuit path. A false result is a
// rejected/no-op edit; `layoutChanged` controls the owner's revision/save.
[[nodiscard]] ApplyResult apply(bitling::Desk& desk, sim::Circuit& circuit,
                                const Command& command);

[[nodiscard]] nlohmann::json frameToJson(const Frame& frame);
[[nodiscard]] Frame frameFromJson(const nlohmann::json& value);
[[nodiscard]] nlohmann::json commandToJson(const Command& command);
[[nodiscard]] Command commandFromJson(const nlohmann::json& value);

} // namespace bitling::daemon
