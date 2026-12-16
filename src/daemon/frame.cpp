#include "frame.hpp"

#include "layout_json.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <set>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace bitling::daemon {
namespace {

using json = nlohmann::json;
namespace wire = json_detail;
constexpr std::string_view kBase64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string encodeBase64(const std::vector<std::uint8_t>& bytes) {
    std::string encoded;
    encoded.reserve((bytes.size() + 2U) / 3U * 4U);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const unsigned a = bytes[i];
        const unsigned b = i + 1 < bytes.size() ? bytes[i + 1] : 0U;
        const unsigned c = i + 2 < bytes.size() ? bytes[i + 2] : 0U;
        encoded.push_back(kBase64Alphabet[a >> 2U]);
        encoded.push_back(kBase64Alphabet[((a & 0x03U) << 4U) | (b >> 4U)]);
        encoded.push_back(i + 1 < bytes.size()
                              ? kBase64Alphabet[((b & 0x0fU) << 2U) | (c >> 6U)]
                              : '=');
        encoded.push_back(i + 2 < bytes.size() ? kBase64Alphabet[c & 0x3fU] : '=');
    }
    return encoded;
}

std::vector<std::uint8_t> decodeBase64(std::string_view encoded) {
    if (encoded.size() % 4U != 0) {
        throw std::invalid_argument("invalid base64 panel framebuffer");
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(encoded.size() / 4U * 3U);
    for (std::size_t i = 0; i < encoded.size(); i += 4) {
        const auto value = [](char ch) -> int {
            const auto index = kBase64Alphabet.find(ch);
            return index == std::string_view::npos ? -1 : static_cast<int>(index);
        };
        const int a = value(encoded[i]);
        const int b = value(encoded[i + 1]);
        const bool pad2 = encoded[i + 2] == '=';
        const bool pad3 = encoded[i + 3] == '=';
        const int c = pad2 ? 0 : value(encoded[i + 2]);
        const int d = pad3 ? 0 : value(encoded[i + 3]);
        const bool last = i + 4 == encoded.size();
        if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) ||
            ((pad2 || pad3) && !last)) {
            throw std::invalid_argument("invalid base64 panel framebuffer");
        }
        bytes.push_back(static_cast<std::uint8_t>((a << 2U) | (b >> 4U)));
        if (!pad2) {
            bytes.push_back(static_cast<std::uint8_t>((b << 4U) | (c >> 2U)));
        }
        if (!pad3) {
            bytes.push_back(static_cast<std::uint8_t>((c << 6U) | d));
        }
    }
    return bytes;
}

std::string chipName(Chip chip) {
    switch (chip) {
    case Chip::M0: return "BL-M0";
    case Chip::DSP1: return "BL-DSP1";
    case Chip::SOC1: return "BL-SOC1";
    }
    throw std::invalid_argument("invalid chip value");
}

Chip parseChip(std::string_view name) {
    if (name == "BL-M0") return Chip::M0;
    if (name == "BL-DSP1") return Chip::DSP1;
    if (name == "BL-SOC1") return Chip::SOC1;
    throw std::invalid_argument("unknown chip type: " + std::string(name));
}

json optionalFault(std::optional<NetFault> fault) {
    return fault ? json("short_circuit") : json(nullptr);
}

std::optional<NetFault> parseNetFault(const json& value) {
    if (value.is_null()) return std::nullopt;
    if (value.get<std::string>() == "short_circuit") return NetFault::ShortCircuit;
    throw std::invalid_argument("unknown net fault");
}

json optionalComponentFault(std::optional<ComponentFault> fault) {
    return fault ? json("overcurrent") : json(nullptr);
}

std::optional<ComponentFault> parseComponentFault(const json& value) {
    if (value.is_null()) return std::nullopt;
    if (value.get<std::string>() == "overcurrent") return ComponentFault::Overcurrent;
    throw std::invalid_argument("unknown component fault");
}

json pinSnapshotToJson(const PinSnapshot& pin) {
    return {{"voltage", pin.voltage}, {"floating", pin.floating},
            {"fault", optionalFault(pin.fault)}};
}

PinSnapshot pinSnapshotFromJson(const json& value) {
    return {value.at("voltage").get<float>(), value.at("floating").get<bool>(),
            parseNetFault(value.at("fault"))};
}

json boardSnapshotToJson(const BoardSnapshot& board) {
    return {{"id", board.id}, {"chip", chipName(board.chip)},
            {"powered", board.powered}, {"halted", board.halted},
            {"cycles", board.cycles}, {"pc", board.pc},
            {"cpu_fault", board.cpu_fault ? json(*board.cpu_fault) : json(nullptr)},
            {"electrical_fault", optionalFault(board.electrical_fault)}};
}

BoardSnapshot boardSnapshotFromJson(const json& value) {
    const json& cpuFault = value.at("cpu_fault");
    return {value.at("id").get<std::string>(), parseChip(value.at("chip").get<std::string>()),
            value.at("powered").get<bool>(), value.at("halted").get<bool>(),
            value.at("cycles").get<std::uint64_t>(), value.at("pc").get<std::uint32_t>(),
            cpuFault.is_null() ? std::nullopt
                               : std::optional{cpuFault.get<std::uint32_t>()},
            parseNetFault(value.at("electrical_fault"))};
}

json ledToJson(const LedSnapshot& led) {
    return {{"id", led.id}, {"current_ma", led.current_ma}, {"lit", led.lit},
            {"brightness", led.brightness}, {"peak_current_ma", led.peak_current_ma},
            {"lit_samples", led.lit_samples}, {"smoke_events", led.smoke_events},
            {"fault", optionalComponentFault(led.fault)}};
}

LedSnapshot ledFromJson(const json& value) {
    return {value.at("id").get<std::string>(), value.at("current_ma").get<float>(),
            value.at("lit").get<bool>(), value.at("brightness").get<float>(),
            value.at("peak_current_ma").get<float>(),
            value.at("lit_samples").get<std::uint64_t>(),
            value.at("smoke_events").get<std::uint64_t>(),
            parseComponentFault(value.at("fault"))};
}

json rgbLedToJson(const RgbLedSnapshot& led) {
    return {{"id", led.id}, {"current_ma", led.current_ma},
            {"brightness", led.brightness}, {"faulted", led.faulted},
            {"common_cathode_voltage", led.common_cathode_voltage}};
}

RgbLedSnapshot rgbLedFromJson(const json& value) {
    return {value.at("id").get<std::string>(),
            value.at("current_ma").get<std::array<float, 3>>(),
            value.at("brightness").get<std::array<float, 3>>(),
            value.at("faulted").get<std::array<bool, 3>>(),
            value.at("common_cathode_voltage").get<float>()};
}

json oledToJson(const OledSnapshot& display) {
    json bytes = json::array();
    for (const std::uint8_t byte : display.framebuffer) bytes.push_back(byte);
    return {{"id", display.id}, {"frame_count", display.frame_count},
            {"framebuffer", std::move(bytes)}};
}

OledSnapshot oledFromJson(const json& value) {
    OledSnapshot result;
    result.id = value.at("id").get<std::string>();
    result.frame_count = value.at("frame_count").get<std::uint64_t>();
    const json& bytes = value.at("framebuffer");
    if (!bytes.is_array() || bytes.size() != result.framebuffer.size()) {
        throw std::invalid_argument("invalid OLED framebuffer length");
    }
    for (std::size_t i = 0; i < result.framebuffer.size(); ++i) {
        result.framebuffer[i] = bytes.at(i).get<std::uint8_t>();
    }
    return result;
}

json panelToJson(const PanelSnapshot& panel, bool pixelsChanged) {
    json result{{"id", panel.id}, {"width", panel.width}, {"height", panel.height},
                {"frame_count", panel.frame_count},
                {"framebuffer_changed", pixelsChanged}};
    if (pixelsChanged) {
        result["framebuffer_base64"] = encodeBase64(panel.framebuffer);
    }
    return result;
}

PanelSnapshot panelFromJson(const json& value) {
    PanelSnapshot result;
    result.id = value.at("id").get<std::string>();
    result.width = value.at("width").get<std::uint32_t>();
    result.height = value.at("height").get<std::uint32_t>();
    result.frame_count = value.at("frame_count").get<std::uint64_t>();
    if (result.width == 0 || result.height == 0 ||
        result.width > std::numeric_limits<std::size_t>::max() / 2 / result.height) {
        throw std::invalid_argument("invalid panel framebuffer dimensions");
    }
    const std::size_t expectedBytes =
        static_cast<std::size_t>(result.width) * result.height * 2U;
    const bool pixelsChanged = value.value(
        "framebuffer_changed", value.contains("framebuffer_base64"));
    if (!pixelsChanged) return result;
    const std::string encoded = value.at("framebuffer_base64").get<std::string>();
    if (encoded.size() % 4U != 0 ||
        encoded.size() / 4U * 3U < expectedBytes ||
        encoded.size() / 4U * 3U > expectedBytes + 2U) {
        throw std::invalid_argument("invalid panel framebuffer dimensions");
    }
    result.framebuffer = decodeBase64(encoded);
    if (result.framebuffer.size() != expectedBytes) {
        throw std::invalid_argument("invalid panel framebuffer length");
    }
    return result;
}

json keyboardToJson(const KeyboardMatrixSnapshot& keyboard) {
    return {{"id", keyboard.id}, {"keys", keyboard.keys}};
}

KeyboardMatrixSnapshot keyboardFromJson(const json& value) {
    KeyboardMatrixSnapshot result;
    result.id = value.at("id").get<std::string>();
    const json& keys = value.at("keys");
    if (!keys.is_array() || keys.size() != result.keys.size()) {
        throw std::invalid_argument("invalid keyboard matrix length");
    }
    for (std::size_t i = 0; i < result.keys.size(); ++i) {
        result.keys[i] = keys.at(i).get<bool>();
    }
    return result;
}

json buttonToJson(const ButtonSnapshot& button) {
    return {{"id", button.id}, {"pressed", button.pressed}};
}

ButtonSnapshot buttonFromJson(const json& value) {
    return {value.at("id").get<std::string>(), value.at("pressed").get<bool>()};
}

json chronoToJson(const ChronoSnapshot& chrono) {
    return {{"id", chrono.id}, {"elapsed_seconds", chrono.elapsed_seconds},
            {"unix_epoch_seconds", chrono.unix_epoch_seconds}};
}

ChronoSnapshot chronoFromJson(const json& value) {
    return {value.at("id").get<std::string>(),
            value.at("elapsed_seconds").get<std::uint64_t>(),
            value.at("unix_epoch_seconds").get<std::uint64_t>()};
}

json regulatorToJson(const RegulatorSnapshot& regulator) {
    return {{"id", regulator.id},
            {"five_volt", pinSnapshotToJson(regulator.five_volt)},
            {"three_volt3", pinSnapshotToJson(regulator.three_volt3)}};
}

RegulatorSnapshot regulatorFromJson(const json& value) {
    return {value.at("id").get<std::string>(),
            pinSnapshotFromJson(value.at("five_volt")),
            pinSnapshotFromJson(value.at("three_volt3"))};
}

json potentiometerToJson(const PotentiometerSnapshot& knob) {
    return {{"id", knob.id}, {"position", knob.position}, {"voltage", knob.voltage}};
}

PotentiometerSnapshot potentiometerFromJson(const json& value) {
    return {value.at("id").get<std::string>(), value.at("position").get<float>(),
            value.at("voltage").get<float>()};
}

json echoCrystalToJson(const EchoCrystalSnapshot& echo) {
    return {{"id", echo.id}, {"delay_samples", echo.delay_samples},
            {"feedback", echo.feedback}, {"output_voltage", echo.output_voltage}};
}

EchoCrystalSnapshot echoCrystalFromJson(const json& value) {
    return {value.at("id").get<std::string>(),
            value.at("delay_samples").get<std::uint32_t>(),
            value.at("feedback").get<float>(), value.at("output_voltage").get<float>()};
}

json entangledPinToJson(const EntangledPinSnapshot& pin) {
    return {{"id", pin.id}, {"channel_id", pin.channel_id}, {"voltage", pin.voltage}};
}

EntangledPinSnapshot entangledPinFromJson(const json& value) {
    return {value.at("id").get<std::string>(), value.at("channel_id").get<std::string>(),
            value.at("voltage").get<float>()};
}

json etherSenseToJson(const EtherSenseSnapshot& sense) {
    return {{"id", sense.id},
            {"position_meters", {sense.position.x, sense.position.y, sense.position.z}},
            {"power_mw", sense.power_mw}, {"rssi_dbm", sense.rssi_dbm},
            {"voltage", sense.voltage}};
}

EtherSenseSnapshot etherSenseFromJson(const json& value) {
    const json& position = value.at("position_meters");
    if (!position.is_array() || position.size() != 3) {
        throw std::invalid_argument("invalid EtherSense position");
    }
    return {value.at("id").get<std::string>(),
            {position.at(0).get<double>(), position.at(1).get<double>(),
             position.at(2).get<double>()},
            value.at("power_mw").get<double>(),
            value.at("rssi_dbm").get<double>(),
            value.at("voltage").get<float>()};
}

json partFrameToJson(const PartFrame& part) {
    return {{"id", part.id}, {"kind", part.kind},
            {"led", part.led ? ledToJson(*part.led) : json(nullptr)},
            {"rgb_led", part.rgbLed ? rgbLedToJson(*part.rgbLed) : json(nullptr)},
            {"display", part.display ? oledToJson(*part.display) : json(nullptr)},
            {"panel", part.panel ? panelToJson(*part.panel, part.panelPixelsChanged)
                                  : json(nullptr)},
            {"keyboard", part.keyboard ? keyboardToJson(*part.keyboard) : json(nullptr)},
            {"button", part.button ? buttonToJson(*part.button) : json(nullptr)},
            {"chrono", part.chrono ? chronoToJson(*part.chrono) : json(nullptr)},
            {"normalized_value", part.normalizedValue
                                     ? json(*part.normalizedValue)
                                     : json(nullptr)},
            {"knob", part.knob ? potentiometerToJson(*part.knob) : json(nullptr)},
            {"regulator", part.regulator
                              ? regulatorToJson(*part.regulator)
                              : json(nullptr)},
            {"echo_crystal", part.echoCrystal ? echoCrystalToJson(*part.echoCrystal)
                                                : json(nullptr)},
            {"entangled_pin", part.entangledPin
                                  ? entangledPinToJson(*part.entangledPin)
                                  : json(nullptr)},
            {"ether_sense", part.etherSense
                                ? etherSenseToJson(*part.etherSense)
                                : json(nullptr)}};
}

PartFrame partFrameFromJson(const json& value) {
    PartFrame result{};
    result.id = value.at("id").get<std::string>();
    result.kind = value.at("kind").get<std::string>();
    const auto assign = [&value](const char* key, auto& destination, auto parser) {
        if (!value.contains(key)) return;
        const json& item = value.at(key);
        if (!item.is_null()) destination = parser(item);
    };
    assign("led", result.led, ledFromJson);
    assign("rgb_led", result.rgbLed, rgbLedFromJson);
    assign("display", result.display, oledFromJson);
    assign("panel", result.panel, panelFromJson);
    if (result.panel) {
        const json& panel = value.at("panel");
        result.panelPixelsChanged = panel.value(
            "framebuffer_changed", panel.contains("framebuffer_base64"));
    }
    assign("keyboard", result.keyboard, keyboardFromJson);
    assign("button", result.button, buttonFromJson);
    assign("chrono", result.chrono, chronoFromJson);
    assign("normalized_value", result.normalizedValue,
           [](const json& item) { return item.get<float>(); });
    assign("knob", result.knob, potentiometerFromJson);
    assign("regulator", result.regulator, regulatorFromJson);
    assign("echo_crystal", result.echoCrystal, echoCrystalFromJson);
    assign("entangled_pin", result.entangledPin, entangledPinFromJson);
    assign("ether_sense", result.etherSense, etherSenseFromJson);
    return result;
}

json netSnapshotToJson(const NetSnapshot& net) {
    json pins = json::array();
    for (const PinRef& pin : net.pins) pins.push_back(wire::serializePinRef(pin));
    return {{"pins", std::move(pins)}, {"voltage", net.voltage},
            {"fault", optionalFault(net.fault)}};
}

NetSnapshot netSnapshotFromJson(const json& value) {
    NetSnapshot result;
    for (const auto& pin : value.at("pins")) {
        result.pins.push_back(wire::deserializePinRef(pin));
    }
    result.voltage = value.at("voltage").get<float>();
    result.fault = parseNetFault(value.at("fault"));
    return result;
}

json frameAudioBlockToJson(const AudioBlock& block) {
    return {{"source", block.source}, {"first_sample", block.firstSample},
            {"sample_rate_hz", block.sampleRateHz}, {"voltages", block.voltages},
            {"dropped_samples", block.droppedSamples}};
}

AudioBlock frameAudioBlockFromJson(const json& value) {
    return {value.at("source").get<std::string>(),
            value.at("first_sample").get<std::uint64_t>(),
            value.at("sample_rate_hz").get<std::uint32_t>(),
            value.at("voltages").get<std::vector<float>>(),
            value.at("dropped_samples").get<std::uint64_t>()};
}

std::string connectionKindName(ConnectionKind kind) {
    return kind == ConnectionKind::Solder ? "solder" : "wire";
}

ConnectionKind parseConnectionKind(std::string_view kind) {
    if (kind == "wire") return ConnectionKind::Wire;
    if (kind == "solder") return ConnectionKind::Solder;
    throw std::invalid_argument("unknown connection kind");
}

Command commandFromType(const json& value) {
    const std::string type = value.at("type").get<std::string>();
    if (type == "place") {
        return PlacePart{value.at("kind").get<std::string>(),
                         value.at("board").get<std::string>(),
                         wire::deserializeTransform(value.at("transform")),
                         value.value("channel_id", std::string{})};
    }
    if (type == "add_board") {
        return AddBoard{wire::deserializeBoard(value.at("board"))};
    }
    if (type == "move_part") {
        return MovePart{value.at("id").get<std::string>(),
                        wire::deserializeTransform(value.at("transform"))};
    }
    if (type == "move_board") {
        return MoveBoard{value.at("id").get<std::string>(),
                         wire::deserializeTransform(value.at("transform"))};
    }
    if (type == "board_shell") {
        return SetBoardShell{value.at("board").get<std::string>(),
                             value.at("shell_asset").get<std::string>()};
    }
    if (type == "remove_part") return RemovePart{value.at("id").get<std::string>()};
    if (type == "iron_pad") return SolderPad{wire::deserializePad(value.at("pad"))};
    if (type == "wick_pad") return WickPad{wire::deserializePad(value.at("pad"))};
    if (type == "iron") {
        return SolderPads{wire::deserializePad(value.at("a")),
                          wire::deserializePad(value.at("b"))};
    }
    if (type == "wick") {
        return WickPads{wire::deserializePad(value.at("a")),
                        wire::deserializePad(value.at("b"))};
    }
    if (type == "wire") {
        return ConnectPads{wire::deserializePad(value.at("a")),
                           wire::deserializePad(value.at("b"))};
    }
    if (type == "disconnect") {
        return DisconnectPads{wire::deserializePad(value.at("a")),
                              wire::deserializePad(value.at("b"))};
    }
    if (type == "connect_pins") {
        return ConnectPins{wire::deserializePinRef(value.at("a")),
                           wire::deserializePinRef(value.at("b")),
                           parseConnectionKind(value.value("kind", std::string("wire")))};
    }
    if (type == "disconnect_pins") {
        return DisconnectPins{wire::deserializePinRef(value.at("a")),
                              wire::deserializePinRef(value.at("b")),
                              parseConnectionKind(value.value("kind", std::string("wire")))};
    }
    if (type == "power") {
        return SetPower{value.at("board").get<std::string>(),
                        value.at("powered").get<bool>()};
    }
    if (type == "switch") {
        return SetSwitch{value.at("id").get<std::string>(),
                         value.at("enabled").get<bool>()};
    }
    if (type == "button") {
        return SetButton{value.at("id").get<std::string>(),
                         value.at("pressed").get<bool>()};
    }
    if (type == "key") {
        return SetKey{value.at("id").get<std::string>(),
                      value.at("row").get<unsigned>(),
                      value.at("column").get<unsigned>(),
                      value.at("pressed").get<bool>()};
    }
    if (type == "knob") {
        return SetKnob{value.at("id").get<std::string>(),
                       value.at("normalized_value").get<float>()};
    }
    if (type == "encoder_rotate") {
        return RotateEncoder{value.at("id").get<std::string>(),
                             value.at("steps").get<int>()};
    }
    if (type == "channel") {
        return SetChannel{value.at("id").get<std::string>(),
                          value.at("channel_id").get<std::string>()};
    }
    if (type == "pull") {
        const std::string requested = value.at("pull").get<std::string>();
        Pull pull = Pull::None;
        if (requested == "up") pull = Pull::Up;
        else if (requested == "down") pull = Pull::Down;
        else if (requested != "none") throw std::invalid_argument("unknown pull value");
        return SetPull{wire::deserializePinRef(value.at("pin")), pull};
    }
    throw std::invalid_argument("unknown workbench command: " + type);
}

} // namespace

Frame capture(bitling::Desk& desk, sim::Circuit& circuit,
              const CaptureRequest& request) {
    if (request.quanta > std::numeric_limits<std::uint64_t>::max() /
                             bitling::kSamplesPerQuantum) {
        throw std::overflow_error("sample index overflow");
    }
    const std::uint64_t sampleIndex = request.quanta * bitling::kSamplesPerQuantum;
    if (request.audioSince > sampleIndex) {
        throw std::invalid_argument("audio cursor is ahead of simulation time");
    }

    Frame frame;
    frame.quanta = request.quanta;
    frame.sampleIndex = sampleIndex;
    frame.layoutRevision = request.layoutRevision;
    const bool layoutChanged = !request.knownLayoutRevision ||
                               *request.knownLayoutRevision != request.layoutRevision;
    if (layoutChanged) {
        frame.layout = circuit.layout();
    }

    for (const sim::Board& board : circuit.boards()) {
        frame.boards.push_back(desk.board(board.id));
    }

    for (const sim::Part& part : circuit.parts()) {
        PartFrame state;
        state.id = part.id;
        state.kind = part.kind;
        state.led = circuit.led(part.id);
        if (part.kind == "led_rgb") {
            state.rgbLed = desk.rgbLed(part.id);
        }
        state.display = circuit.oled(part.id);
        if (part.kind == "terminal_display" || part.kind == "tft") {
            PanelSnapshot panel = desk.panel(part.id);
            const auto known = request.knownPanelFrames.find(part.id);
            state.panelPixelsChanged =
                layoutChanged || known == request.knownPanelFrames.end() ||
                known->second != panel.frame_count;
            if (!state.panelPixelsChanged) panel.framebuffer.clear();
            state.panel = std::move(panel);
        } else if (part.kind == "keyboard") {
            state.keyboard = desk.keyboardMatrix(part.id);
        }
        state.button = circuit.button(part.id);
        state.chrono = circuit.chrono(part.id);
        state.knob = circuit.potentiometer(part.id);
        if (part.kind == "toggle" || part.kind == "regulator" ||
            part.kind == "encoder" || part.kind == "pot") {
            state.normalizedValue = part.normalizedValue;
        }
        if (part.kind == "regulator") state.regulator = desk.regulator(part.id);
        state.echoCrystal = circuit.echoCrystal(part.id);
        if (part.kind == "entangled_pin") {
            state.entangledPin = desk.entangledPin(part.id);
        }
        if (part.kind == "ether_sense") state.etherSense = desk.etherSense(part.id);
        frame.parts.push_back(std::move(state));

        if (circuit.audioPin(part.id)) {
            if (const auto position = circuit.audioPositionMeters(part.id)) {
                frame.audioSources.push_back({part.id, *position});
            }
            std::vector<float> samples = circuit.audioSamples(part.id);
            const std::uint64_t historyStart = sampleIndex >= samples.size()
                                                   ? sampleIndex - samples.size()
                                                   : 0;
            AudioBlock block;
            block.source = part.id;
            block.firstSample = std::max(request.audioSince, historyStart);
            block.droppedSamples = historyStart > request.audioSince
                                       ? historyStart - request.audioSince
                                       : 0;
            const std::size_t offset = static_cast<std::size_t>(
                block.firstSample - historyStart);
            if (offset < samples.size()) {
                block.voltages.assign(samples.begin() + static_cast<std::ptrdiff_t>(offset),
                                      samples.end());
                frame.audio.push_back(std::move(block));
            }
        }
    }

    if (request.probe) {
        ProbeFrame probe;
        probe.pad = *request.probe;
        probe.pin = circuit.inspect(*request.probe);
        probe.net = circuit.inspectNet(*request.probe);
        frame.probe = std::move(probe);
    }
    if (layoutChanged) {
        for (const sim::Board& board : circuit.boards()) {
            std::vector<std::string> shells;
            for (const std::string_view shell :
                 circuit.compatibleShells(board.id)) {
                shells.emplace_back(shell);
            }
            frame.compatibleShells.emplace(board.id, std::move(shells));
        }
        std::set<std::string, std::less<>> namedChannels;
        for (const sim::Part& part : circuit.parts()) {
            if (part.kind == "entangled_pin" &&
                sim::validChannelName(part.channelId)) {
                namedChannels.insert(part.channelId);
            }
        }
        frame.namedChannels.assign(namedChannels.begin(), namedChannels.end());
    }
    return frame;
}

ApplyResult apply(bitling::Desk& desk, sim::Circuit& circuit,
                  const Command& command) {
    return std::visit([&desk, &circuit](const auto& edit) -> ApplyResult {
        using T = std::decay_t<decltype(edit)>;
        if constexpr (std::is_same_v<T, PlacePart>) {
            const auto id = circuit.place(edit.kind, edit.board, edit.transform,
                                          edit.channelId);
            return {id.has_value(), id.has_value(), id};
        } else if constexpr (std::is_same_v<T, AddBoard>) {
            const bool applied = circuit.addBoard(edit.board);
            return {applied, applied,
                    applied ? std::optional<std::string>{edit.board.id}
                            : std::nullopt};
        } else if constexpr (std::is_same_v<T, MovePart>) {
            const auto part = std::find_if(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& item) { return item.id == edit.id; });
            if (part == circuit.parts().end()) return {false, false, std::nullopt};
            const bool changed = part->transform != edit.transform;
            const bool applied = circuit.movePart(edit.id, edit.transform);
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, MoveBoard>) {
            const auto board = std::find_if(
                circuit.boards().begin(), circuit.boards().end(),
                [&edit](const sim::Board& item) { return item.id == edit.id; });
            if (board == circuit.boards().end()) return {false, false, std::nullopt};
            const bool changed = board->transform != edit.transform;
            const bool applied = circuit.setBoardTransform(edit.id, edit.transform);
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetBoardShell>) {
            const bool applied = circuit.setBoardShell(edit.board, edit.shellAsset);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, RemovePart>) {
            const bool applied = circuit.removePart(edit.id);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, SolderPad>) {
            const bool applied = circuit.solderPad(edit.pad);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, WickPad>) {
            const bool applied = circuit.desolderPad(edit.pad);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, SolderPads>) {
            const bool applied = circuit.solder(edit.a, edit.b);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, WickPads>) {
            const bool applied = circuit.desolder(edit.a, edit.b);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, ConnectPads>) {
            const bool applied = circuit.connect(edit.a, edit.b);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, DisconnectPads>) {
            const bool applied = circuit.disconnect(edit.a, edit.b);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, ConnectPins>) {
            const bool applied = edit.kind == ConnectionKind::Solder
                                     ? circuit.solder(edit.a, edit.b)
                                     : circuit.connect(edit.a, edit.b);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, DisconnectPins>) {
            const bool applied = edit.kind == ConnectionKind::Solder
                                     ? circuit.desolder(edit.a, edit.b)
                                     : circuit.disconnect(edit.a, edit.b);
            return {applied, applied, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetPower>) {
            const auto board = std::find_if(
                circuit.boards().begin(), circuit.boards().end(),
                [&edit](const sim::Board& item) { return item.id == edit.board; });
            if (board == circuit.boards().end()) return {false, false, std::nullopt};
            const bool changed = board->powered != edit.powered;
            const bool applied = circuit.setPowered(edit.board, edit.powered);
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetButton>) {
            const bool applied = edit.pressed ? circuit.pressButton(edit.id)
                                              : circuit.releaseButton(edit.id);
            return {applied, false, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetSwitch>) {
            const auto part = std::find_if(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& item) {
                    return item.id == edit.id &&
                           (item.kind == "toggle" || item.kind == "regulator");
                });
            if (part == circuit.parts().end()) return {false, false, std::nullopt};
            const float target = edit.enabled ? 1.0F : 0.0F;
            const bool changed = part->normalizedValue != target;
            const bool applied = circuit.setPartValue(edit.id, target);
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetKey>) {
            const bool knownKeyboard = std::any_of(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& part) {
                    return part.id == edit.id && part.kind == "keyboard";
                });
            if (!knownKeyboard || edit.row >= 4 || edit.column >= 10) {
                return {false, false, std::nullopt};
            }
            if (edit.pressed) {
                desk.pressKey(edit.id, edit.row, edit.column);
            } else {
                desk.releaseKey(edit.id, edit.row, edit.column);
            }
            return {true, false, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetKnob>) {
            const auto part = std::find_if(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& item) { return item.id == edit.id; });
            if (part == circuit.parts().end()) return {false, false, std::nullopt};
            const bool changed = part->normalizedValue != edit.normalizedValue;
            const bool applied = circuit.setPartValue(edit.id, edit.normalizedValue);
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, RotateEncoder>) {
            const auto part = std::find_if(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& item) {
                    return item.id == edit.id && item.kind == "encoder";
                });
            if (part == circuit.parts().end()) return {false, false, std::nullopt};
            const float oldValue = part->normalizedValue;
            const bool applied = circuit.rotateEncoder(edit.id, edit.steps);
            const auto updated = std::find_if(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& item) { return item.id == edit.id; });
            const bool changed = updated != circuit.parts().end() &&
                                 updated->normalizedValue != oldValue;
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetChannel>) {
            const auto part = std::find_if(
                circuit.parts().begin(), circuit.parts().end(),
                [&edit](const sim::Part& item) {
                    return item.id == edit.id && item.kind == "entangled_pin";
                });
            if (part == circuit.parts().end()) return {false, false, std::nullopt};
            const bool changed = part->channelId != edit.channelId;
            const bool applied =
                circuit.setEntangledChannel(edit.id, edit.channelId);
            return {applied, applied && changed, std::nullopt};
        } else if constexpr (std::is_same_v<T, SetPull>) {
            const auto existing = std::find_if(
                circuit.pulls().begin(), circuit.pulls().end(),
                [&edit](const sim::PullSetting& item) { return item.pin == edit.pin; });
            const bool changed = existing == circuit.pulls().end()
                                     ? edit.pull != Pull::None
                                     : existing->pull != edit.pull;
            const bool applied = circuit.setPull(edit.pin, edit.pull);
            return {applied, applied && changed, std::nullopt};
        }
    }, command);
}

json frameToJson(const Frame& frame) {
    json boards = json::array();
    for (const auto& board : frame.boards) boards.push_back(boardSnapshotToJson(board));
    json parts = json::array();
    for (const auto& part : frame.parts) parts.push_back(partFrameToJson(part));
    json compatibleShells = json::object();
    for (const auto& [board, shells] : frame.compatibleShells) {
        compatibleShells[board] = shells;
    }
    json audioSources = json::array();
    for (const auto& source : frame.audioSources) {
        audioSources.push_back({{"id", source.id},
                                {"position_meters", {source.positionMeters.x,
                                                      source.positionMeters.y,
                                                      source.positionMeters.z}}});
    }
    json audio = json::array();
    for (const auto& block : frame.audio) audio.push_back(frameAudioBlockToJson(block));

    json result{{"quanta", frame.quanta}, {"sample_index", frame.sampleIndex},
                {"layout_revision", frame.layoutRevision},
                {"boards", std::move(boards)}, {"parts", std::move(parts)},
                {"compatible_shells", std::move(compatibleShells)},
                {"named_channels", frame.namedChannels},
                {"audio_sources", std::move(audioSources)},
                {"audio_blocks", std::move(audio)}};
    if (frame.layout) result["layout"] = layoutToJson(*frame.layout);
    if (frame.probe) {
        json pin = frame.probe->pin ? pinSnapshotToJson(*frame.probe->pin) : json(nullptr);
        json net = frame.probe->net ? netSnapshotToJson(*frame.probe->net) : json(nullptr);
        result["probe"] = {{"pad", wire::serializePad(frame.probe->pad)},
                           {"pin", std::move(pin)}, {"net", std::move(net)}};
    }
    return result;
}

Frame frameFromJson(const json& value) {
    Frame result;
    result.quanta = value.at("quanta").get<std::uint64_t>();
    result.sampleIndex = value.at("sample_index").get<std::uint64_t>();
    result.layoutRevision = value.at("layout_revision").get<std::uint64_t>();
    if (value.contains("layout")) result.layout = layoutFromJson(value.at("layout"));
    for (const auto& board : value.at("boards")) {
        result.boards.push_back(boardSnapshotFromJson(board));
    }
    for (const auto& part : value.at("parts")) {
        result.parts.push_back(partFrameFromJson(part));
    }
    if (value.contains("compatible_shells")) {
        for (const auto& [board, shells] : value.at("compatible_shells").items()) {
            result.compatibleShells.emplace(
                board, shells.get<std::vector<std::string>>());
        }
    }
    if (value.contains("named_channels")) {
        result.namedChannels =
            value.at("named_channels").get<std::vector<std::string>>();
    }
    if (value.contains("audio_sources")) {
        for (const auto& source : value.at("audio_sources")) {
            const auto& position = source.at("position_meters");
            if (!position.is_array() || position.size() != 3) {
                throw std::invalid_argument("invalid audio source position");
            }
            result.audioSources.push_back({source.at("id").get<std::string>(),
                                           {position.at(0).get<float>(),
                                            position.at(1).get<float>(),
                                            position.at(2).get<float>()}});
        }
    }
    for (const auto& block : value.at("audio_blocks")) {
        result.audio.push_back(frameAudioBlockFromJson(block));
    }
    if (value.contains("probe")) {
        const json& probe = value.at("probe");
        ProbeFrame parsed;
        parsed.pad = wire::deserializePad(probe.at("pad"));
        const json& pin = probe.at("pin");
        const json& net = probe.at("net");
        if (!pin.is_null()) parsed.pin = pinSnapshotFromJson(pin);
        if (!net.is_null()) parsed.net = netSnapshotFromJson(net);
        result.probe = std::move(parsed);
    }
    return result;
}

json commandToJson(const Command& command) {
    return std::visit([](const auto& edit) -> json {
        using T = std::decay_t<decltype(edit)>;
        if constexpr (std::is_same_v<T, PlacePart>) {
            return {{"type", "place"}, {"kind", edit.kind}, {"board", edit.board},
                    {"transform", wire::serializeTransform(edit.transform)},
                    {"channel_id", edit.channelId}};
        } else if constexpr (std::is_same_v<T, AddBoard>) {
            return {{"type", "add_board"},
                    {"board", wire::serializeBoard(edit.board)}};
        } else if constexpr (std::is_same_v<T, MovePart>) {
            return {{"type", "move_part"}, {"id", edit.id},
                    {"transform", wire::serializeTransform(edit.transform)}};
        } else if constexpr (std::is_same_v<T, MoveBoard>) {
            return {{"type", "move_board"}, {"id", edit.id},
                    {"transform", wire::serializeTransform(edit.transform)}};
        } else if constexpr (std::is_same_v<T, SetBoardShell>) {
            return {{"type", "board_shell"}, {"board", edit.board},
                    {"shell_asset", edit.shellAsset}};
        } else if constexpr (std::is_same_v<T, RemovePart>) {
            return {{"type", "remove_part"}, {"id", edit.id}};
        } else if constexpr (std::is_same_v<T, SolderPad>) {
            return {{"type", "iron_pad"}, {"pad", wire::serializePad(edit.pad)}};
        } else if constexpr (std::is_same_v<T, WickPad>) {
            return {{"type", "wick_pad"}, {"pad", wire::serializePad(edit.pad)}};
        } else if constexpr (std::is_same_v<T, SolderPads>) {
            return {{"type", "iron"}, {"a", wire::serializePad(edit.a)},
                    {"b", wire::serializePad(edit.b)}};
        } else if constexpr (std::is_same_v<T, WickPads>) {
            return {{"type", "wick"}, {"a", wire::serializePad(edit.a)},
                    {"b", wire::serializePad(edit.b)}};
        } else if constexpr (std::is_same_v<T, ConnectPads>) {
            return {{"type", "wire"}, {"a", wire::serializePad(edit.a)},
                    {"b", wire::serializePad(edit.b)}};
        } else if constexpr (std::is_same_v<T, DisconnectPads>) {
            return {{"type", "disconnect"}, {"a", wire::serializePad(edit.a)},
                    {"b", wire::serializePad(edit.b)}};
        } else if constexpr (std::is_same_v<T, ConnectPins>) {
            return {{"type", "connect_pins"}, {"a", wire::serializePinRef(edit.a)},
                    {"b", wire::serializePinRef(edit.b)}, {"kind", connectionKindName(edit.kind)}};
        } else if constexpr (std::is_same_v<T, DisconnectPins>) {
            return {{"type", "disconnect_pins"}, {"a", wire::serializePinRef(edit.a)},
                    {"b", wire::serializePinRef(edit.b)}, {"kind", connectionKindName(edit.kind)}};
        } else if constexpr (std::is_same_v<T, SetPower>) {
            return {{"type", "power"}, {"board", edit.board}, {"powered", edit.powered}};
        } else if constexpr (std::is_same_v<T, SetSwitch>) {
            return {{"type", "switch"}, {"id", edit.id},
                    {"enabled", edit.enabled}};
        } else if constexpr (std::is_same_v<T, SetButton>) {
            return {{"type", "button"}, {"id", edit.id}, {"pressed", edit.pressed}};
        } else if constexpr (std::is_same_v<T, SetKey>) {
            return {{"type", "key"}, {"id", edit.id}, {"row", edit.row},
                    {"column", edit.column}, {"pressed", edit.pressed}};
        } else if constexpr (std::is_same_v<T, SetKnob>) {
            return {{"type", "knob"}, {"id", edit.id},
                    {"normalized_value", edit.normalizedValue}};
        } else if constexpr (std::is_same_v<T, RotateEncoder>) {
            return {{"type", "encoder_rotate"}, {"id", edit.id},
                    {"steps", edit.steps}};
        } else if constexpr (std::is_same_v<T, SetChannel>) {
            return {{"type", "channel"}, {"id", edit.id},
                    {"channel_id", edit.channelId}};
        } else if constexpr (std::is_same_v<T, SetPull>) {
            std::string pull = edit.pull == Pull::Up ? "up" :
                               edit.pull == Pull::Down ? "down" : "none";
            return {{"type", "pull"}, {"pin", wire::serializePinRef(edit.pin)},
                    {"pull", pull}};
        }
    }, command);
}

Command commandFromJson(const json& value) { return commandFromType(value); }

} // namespace bitling::daemon
