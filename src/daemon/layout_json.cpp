#include "layout_json.hpp"

#include <charconv>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace bitling::daemon {
namespace {

using json = nlohmann::json;

json vec3ToJson(const sim::Vec3& value) {
    return json::array({value.x, value.y, value.z});
}

sim::Vec3 vec3FromJson(const json& value) {
    if (!value.is_array() || value.size() != 3) {
        throw std::invalid_argument("expected three vector coordinates");
    }
    return {value.at(0).get<float>(), value.at(1).get<float>(),
            value.at(2).get<float>()};
}

json transformToJson(const sim::Transform& value) {
    return {{"position_meters", vec3ToJson(value.positionMeters)},
            {"rotation_radians", vec3ToJson(value.rotationRadians)}};
}

sim::Transform transformFromJson(const json& value) {
    return {vec3FromJson(value.at("position_meters")),
            vec3FromJson(value.at("rotation_radians"))};
}

json padToJson(const sim::Pad& value) {
    return {{"board", value.board}, {"x", value.x}, {"z", value.z}};
}

sim::Pad padFromJson(const json& value) {
    return {value.at("board").get<std::string>(), value.at("x").get<int>(),
            value.at("z").get<int>()};
}

constexpr std::pair<Pin, std::string_view> kNamedPins[] = {
    {Pin::Uart0Tx, "UART0_TX"}, {Pin::Uart0Rx, "UART0_RX"},
    {Pin::Spi0Sck, "SPI0_SCK"}, {Pin::Spi0Mosi, "SPI0_MOSI"},
    {Pin::Spi0Cs, "SPI0_CS"}, {Pin::Adc0, "ADC0"},
    {Pin::Adc1, "ADC1"}, {Pin::Adc2, "ADC2"}, {Pin::Adc3, "ADC3"},
    {Pin::Dac0, "DAC0"}, {Pin::Dac1, "DAC1"}, {Pin::Dac2, "DAC2"},
    {Pin::Dac3, "DAC3"}, {Pin::Gnd, "GND"}, {Pin::Vcc, "VCC"},
    {Pin::A, "A"}, {Pin::B, "B"}, {Pin::Wiper, "WIPER"},
    {Pin::Sck, "SCK"}, {Pin::Mosi, "MOSI"}, {Pin::Cs, "CS"},
    {Pin::In, "IN"}, {Pin::Out, "OUT"}, {Pin::DelayCv, "DELAY_CV"},
    {Pin::FeedbackCv, "FEEDBACK_CV"}, {Pin::Tx, "TX"}, {Pin::Rx, "RX"},
    {Pin::Uart1Tx, "UART1_TX"}, {Pin::Uart1Rx, "UART1_RX"},
    {Pin::Column0, "COLUMN0"}, {Pin::Column1, "COLUMN1"},
    {Pin::Column2, "COLUMN2"}, {Pin::Column3, "COLUMN3"},
    {Pin::Column4, "COLUMN4"}, {Pin::Column5, "COLUMN5"},
    {Pin::Column6, "COLUMN6"}, {Pin::Column7, "COLUMN7"},
    {Pin::Column8, "COLUMN8"}, {Pin::Column9, "COLUMN9"},
    {Pin::Row0, "ROW0"}, {Pin::Row1, "ROW1"},
    {Pin::Row2, "ROW2"}, {Pin::Row3, "ROW3"},
    {Pin::BlockPresent, "BLOCK_PRESENT"}, {Pin::Present, "PRESENT"},
    {Pin::Contact2, "CONTACT2"}, {Pin::Contact3, "CONTACT3"},
    {Pin::Contact4, "CONTACT4"}, {Pin::Contact5, "CONTACT5"},
    {Pin::I2c0Scl, "I2C0_SCL"}, {Pin::I2c0Sda, "I2C0_SDA"},
    {Pin::Scl, "SCL"}, {Pin::Sda, "SDA"},
    {Pin::Spi1Sck, "SPI1_SCK"}, {Pin::Spi1Mosi, "SPI1_MOSI"},
    {Pin::Spi1Cs, "SPI1_CS"}, {Pin::D1, "D1"}, {Pin::D2, "D2"},
    {Pin::D3, "D3"}, {Pin::Dc, "DC"},
    {Pin::Contact0, "CONTACT0"}, {Pin::Contact1, "CONTACT1"},
    {Pin::Contact6, "CONTACT6"}, {Pin::Contact7, "CONTACT7"},
    {Pin::Contact8, "CONTACT8"}, {Pin::Contact9, "CONTACT9"},
    {Pin::Contact10, "CONTACT10"}, {Pin::Contact11, "CONTACT11"},
    {Pin::Contact12, "CONTACT12"}, {Pin::Contact13, "CONTACT13"},
    {Pin::Contact14, "CONTACT14"}, {Pin::Contact15, "CONTACT15"},
    {Pin::Plus, "PLUS"}, {Pin::Minus, "MINUS"}, {Pin::K, "K"},
    {Pin::Common, "COMMON"}, {Pin::V5, "V5"}, {Pin::Y, "Y"},
    {Pin::R, "R"}, {Pin::G, "G"},
};

std::string pinName(Pin pin) {
    const unsigned value = static_cast<unsigned>(pin);
    if (value < 32) {
        return "GPIO" + std::to_string(value);
    }
    const unsigned gpio32 = static_cast<unsigned>(Pin::Gpio32);
    const unsigned gpio47 = static_cast<unsigned>(Pin::Gpio47);
    if (value >= gpio32 && value <= gpio47) {
        return "GPIO" + std::to_string(32U + value - gpio32);
    }
    for (const auto& [candidate, name] : kNamedPins) {
        if (pin == candidate) return std::string(name);
    }
    throw std::invalid_argument("invalid pin value");
}

Pin parsePin(std::string_view name) {
    if (name.starts_with("GPIO")) {
        unsigned value = 0;
        const auto digits = name.substr(4);
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (!digits.empty() && parsed.ec == std::errc{} &&
            parsed.ptr == digits.data() + digits.size()) {
            if (value < 32) return static_cast<Pin>(value);
            if (value <= 47) {
                return static_cast<Pin>(static_cast<unsigned>(Pin::Gpio32) +
                                        value - 32U);
            }
        }
    }
    for (const auto& [pin, pinText] : kNamedPins) {
        if (name == pinText) return pin;
    }
    throw std::invalid_argument("unknown pin: " + std::string(name));
}

json pinRefToJson(const PinRef& value) {
    return {{"device", value.device}, {"pin", pinName(value.pin)}};
}

PinRef pinRefFromJson(const json& value) {
    return {value.at("device").get<std::string>(),
            parsePin(value.at("pin").get<std::string>())};
}

std::string chipName(Chip chip) {
    switch (chip) {
    case Chip::M0: return "BL-M0";
    case Chip::DSP1: return "BL-DSP1";
    case Chip::SOC1: return "BL-SOC1";
    }
    throw std::invalid_argument("invalid chip value");
}

Chip parseChip(std::string_view value) {
    if (value == "BL-M0" || value == "M0") return Chip::M0;
    if (value == "BL-DSP1" || value == "DSP1") return Chip::DSP1;
    if (value == "BL-SOC1" || value == "SOC1") return Chip::SOC1;
    throw std::invalid_argument("unknown chip type: " + std::string(value));
}

json boardToJson(const sim::Board& board) {
    return {{"id", board.id}, {"chip", chipName(board.chip)},
            {"substrate_asset", board.substrateAsset},
            {"shell_asset", board.shellAsset},
            {"transform", transformToJson(board.transform)},
            {"shell_transform", transformToJson(board.shellTransform)},
            {"grid_width", board.gridWidth}, {"grid_height", board.gridHeight},
            {"pitch_meters", board.pitchMeters}, {"powered", board.powered},
            {"ram_bytes", board.ramBytes}};
}

sim::Board boardFromJson(const json& value) {
    sim::Board board;
    board.id = value.at("id").get<std::string>();
    board.chip = parseChip(value.at("chip").get<std::string>());
    board.substrateAsset = value.at("substrate_asset").get<std::string>();
    board.shellAsset = value.at("shell_asset").get<std::string>();
    board.transform = transformFromJson(value.at("transform"));
    board.shellTransform = transformFromJson(value.at("shell_transform"));
    board.gridWidth = value.at("grid_width").get<int>();
    board.gridHeight = value.at("grid_height").get<int>();
    board.pitchMeters = value.at("pitch_meters").get<float>();
    board.powered = value.at("powered").get<bool>();
    board.ramBytes = value.value("ram_bytes", std::size_t{0});
    return board;
}

std::string pullName(Pull value) {
    switch (value) {
    case Pull::None: return "none";
    case Pull::Up: return "up";
    case Pull::Down: return "down";
    }
    throw std::invalid_argument("invalid pull value");
}

Pull parsePull(std::string_view value) {
    if (value == "none") return Pull::None;
    if (value == "up") return Pull::Up;
    if (value == "down") return Pull::Down;
    throw std::invalid_argument("unknown pull: " + std::string(value));
}

std::string connectionKindName(ConnectionKind value) {
    return value == ConnectionKind::Solder ? "solder" : "wire";
}

ConnectionKind parseConnectionKind(std::string_view value) {
    if (value == "wire") return ConnectionKind::Wire;
    if (value == "solder") return ConnectionKind::Solder;
    throw std::invalid_argument("unknown connection kind: " + std::string(value));
}

json endpointToJson(const sim::Endpoint& value) {
    return {{"pin", pinRefToJson(value.pin)},
            {"pad", value.pad ? padToJson(*value.pad) : json(nullptr)}};
}

sim::Endpoint endpointFromJson(const json& value) {
    const json& pad = value.at("pad");
    return {pinRefFromJson(value.at("pin")),
            pad.is_null() ? std::nullopt : std::optional{padFromJson(pad)}};
}

} // namespace

json layoutToJson(const sim::Layout& layout) {
    json boards = json::array();
    for (const auto& board : layout.boards) boards.push_back(boardToJson(board));

    json parts = json::array();
    for (const auto& part : layout.parts) {
        parts.push_back({
            {"id", part.id}, {"kind", part.kind}, {"board", part.board},
            {"transform", transformToJson(part.transform)}, {"fixed", part.fixed},
            {"normalized_value", part.normalizedValue},
            {"resistance_ohms", part.resistanceOhms},
            {"capacitance_farads", part.capacitanceFarads},
            {"chrono_elapsed_seconds", part.chronoElapsedSeconds},
            {"chrono_unix_epoch_seconds", part.chronoUnixEpochSeconds},
            {"channel_id", part.channelId},
            {"baud_hz", part.baudHz},
        });
    }

    json bindings = json::array();
    for (const auto& binding : layout.padBindings) {
        bindings.push_back({{"pad", padToJson(binding.pad)},
                            {"pin", pinRefToJson(binding.pin)},
                            {"owner_id", binding.ownerId}});
    }

    json connections = json::array();
    for (const auto& connection : layout.connections) {
        connections.push_back({{"kind", connectionKindName(connection.kind)},
                               {"a", endpointToJson(connection.a)},
                               {"b", endpointToJson(connection.b)}});
    }

    json solderPads = json::array();
    for (const auto& solderPad : layout.solderPads) {
        solderPads.push_back({
            {"pad", padToJson(solderPad.pad)},
            {"lead", solderPad.lead ? pinRefToJson(*solderPad.lead) : json(nullptr)},
            {"base", solderPad.base ? pinRefToJson(*solderPad.base) : json(nullptr)},
        });
    }

    json pulls = json::array();
    for (const auto& pull : layout.pulls) {
        pulls.push_back({{"pin", pinRefToJson(pull.pin)}, {"pull", pullName(pull.pull)}});
    }

    return {{"version", layout.version}, {"boards", std::move(boards)},
            {"parts", std::move(parts)}, {"pad_bindings", std::move(bindings)},
            {"connections", std::move(connections)},
            {"solder_pads", std::move(solderPads)}, {"pulls", std::move(pulls)},
            {"next_part_id", layout.nextPartId}};
}

sim::Layout layoutFromJson(const json& value) {
    sim::Layout result;
    result.version = value.at("version").get<std::uint32_t>();
    result.nextPartId = value.at("next_part_id").get<std::uint64_t>();

    for (const auto& item : value.at("boards")) {
        result.boards.push_back(boardFromJson(item));
    }

    for (const auto& item : value.at("parts")) {
        result.parts.push_back({
            item.at("id").get<std::string>(), item.at("kind").get<std::string>(),
            item.at("board").get<std::string>(), transformFromJson(item.at("transform")),
            item.at("fixed").get<bool>(), item.at("normalized_value").get<float>(),
            item.at("resistance_ohms").get<float>(),
            item.value("capacitance_farads", 1.0e-6),
            item.at("chrono_elapsed_seconds").get<std::uint64_t>(),
            item.at("chrono_unix_epoch_seconds").get<std::uint64_t>(),
            item.value("channel_id", std::string{}),
            item.value("baud_hz", std::uint32_t{9'600}),
        });
    }

    for (const auto& item : value.at("pad_bindings")) {
        result.padBindings.push_back({padFromJson(item.at("pad")),
                                      pinRefFromJson(item.at("pin")),
                                      item.at("owner_id").get<std::string>()});
    }

    for (const auto& item : value.at("connections")) {
        result.connections.push_back({parseConnectionKind(item.at("kind").get<std::string>()),
                                      endpointFromJson(item.at("a")),
                                      endpointFromJson(item.at("b"))});
    }

    for (const auto& item : value.at("solder_pads")) {
        const json& lead = item.at("lead");
        const json& base = item.at("base");
        result.solderPads.push_back({
            padFromJson(item.at("pad")),
            lead.is_null() ? std::nullopt : std::optional{pinRefFromJson(lead)},
            base.is_null() ? std::nullopt : std::optional{pinRefFromJson(base)},
        });
    }

    for (const auto& item : value.at("pulls")) {
        result.pulls.push_back({pinRefFromJson(item.at("pin")),
                                parsePull(item.at("pull").get<std::string>())});
    }

    return result;
}

namespace json_detail {

json serializePad(const sim::Pad& value) { return padToJson(value); }
sim::Pad deserializePad(const json& value) { return padFromJson(value); }
json serializePinRef(const PinRef& value) { return pinRefToJson(value); }
PinRef deserializePinRef(const json& value) { return pinRefFromJson(value); }
json serializeTransform(const sim::Transform& value) { return transformToJson(value); }
sim::Transform deserializeTransform(const json& value) {
    return transformFromJson(value);
}
json serializeBoard(const sim::Board& value) { return boardToJson(value); }
sim::Board deserializeBoard(const json& value) { return boardFromJson(value); }

} // namespace json_detail

} // namespace bitling::daemon
