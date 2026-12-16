#include "circuit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace bitling::sim {

void installLivingDesk(Circuit& circuit);

namespace {

constexpr float kWyrmUnitMeters = 0.1F;
constexpr float kHalfTurn = 1.57079632679489661923F;
constexpr float kTolerance = 0.001F;
constexpr std::string_view kM0 = "m0";
constexpr std::string_view kDsp1 = "dsp1";

struct PadHash final {
    std::size_t operator()(const Pad& pad) const noexcept {
        std::size_t value = std::hash<std::string>{}(pad.board);
        value ^= static_cast<std::size_t>(pad.x + 1) * 0x9e3779b1U;
        value ^= static_cast<std::size_t>(pad.z + 1) * 0x85ebca6bU;
        return value;
    }
};

struct Lead final {
    Pin pin;
    float x;
    float z;
    std::string device;
};

bool finite(const Vec3& value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool finite(const Transform& value) noexcept {
    return finite(value.positionMeters) && finite(value.rotationRadians);
}

bool samePadPair(const Pad& a, const Pad& b, const Pad& c, const Pad& d) noexcept {
    return (a == c && b == d) || (a == d && b == c);
}

bool samePinPair(const PinRef& a, const PinRef& b, const PinRef& c,
                 const PinRef& d) noexcept {
    return (a == c && b == d) || (a == d && b == c);
}

Vec3 rotateXYZ(Vec3 point, Vec3 rotation) noexcept {
    const float cx = std::cos(rotation.x);
    const float sx = std::sin(rotation.x);
    const float cy = std::cos(rotation.y);
    const float sy = std::sin(rotation.y);
    const float cz = std::cos(rotation.z);
    const float sz = std::sin(rotation.z);

    point = {point.x, cx * point.y - sx * point.z, sx * point.y + cx * point.z};
    point = {cy * point.x + sy * point.z, point.y, -sy * point.x + cy * point.z};
    return {cz * point.x - sz * point.y, sz * point.x + cz * point.y, point.z};
}

Vec3 transformPoint(const Transform& transform, Vec3 local) noexcept {
    const Vec3 rotated = rotateXYZ(local, transform.rotationRadians);
    return {transform.positionMeters.x + rotated.x,
            transform.positionMeters.y + rotated.y,
            transform.positionMeters.z + rotated.z};
}

std::vector<Lead> leadsFor(const Part& part) {
    const auto lead = [&part](Pin pin, float x, float z,
                              std::string device = {}) -> Lead {
        return {pin, x, z, device.empty() ? part.id : std::move(device)};
    };

    if (part.kind == "led") {
        return {lead(Pin::A, -0.5F, 0), lead(Pin::B, 0.5F, 0)};
    }
    if (part.kind == "resistor") {
        return {lead(Pin::A, -2, 0), lead(Pin::B, 2, 0)};
    }
    if (part.kind == "button") {
        return {lead(Pin::A, -1, -1), lead(Pin::B, 1, -1)};
    }
    if (part.kind == "pet_button") {
        return {lead(Pin::A, -1, 0), lead(Pin::B, 1, 0)};
    }
    if (part.kind == "pot") {
        return {lead(Pin::A, -1, 0), lead(Pin::Wiper, 0, 0),
                lead(Pin::B, 1, 0)};
    }
    if (part.kind == "echo_crystal") {
        return {lead(Pin::In, -2, -3), lead(Pin::DelayCv, -1, -3),
                lead(Pin::FeedbackCv, 0, -3), lead(Pin::Out, 1, -3)};
    }
    if (part.kind == "oled") {
        return {lead(Pin::A, -3.5F, -4.5F, part.id + "-pin0"),
                lead(Pin::A, -2.5F, -4.5F, part.id + "-pin1"),
                lead(Pin::Sck, -1.5F, -4.5F), lead(Pin::Mosi, -0.5F, -4.5F),
                lead(Pin::Cs, 0.5F, -4.5F),
                lead(Pin::A, 1.5F, -4.5F, part.id + "-pin5"),
                lead(Pin::A, 2.5F, -4.5F, part.id + "-pin6")};
    }
    if (part.kind == "terminal_display") {
        return {lead(Pin::A, -3.5F, -2.5F, part.id + "-pin0"),
                lead(Pin::A, -2.5F, -2.5F, part.id + "-pin1"),
                lead(Pin::Sck, -1.5F, -2.5F), lead(Pin::Mosi, -0.5F, -2.5F),
                lead(Pin::Cs, 0.5F, -2.5F),
                lead(Pin::A, 1.5F, -2.5F, part.id + "-pin5"),
                lead(Pin::A, 2.5F, -2.5F, part.id + "-pin6")};
    }
    if (part.kind == "tft") {
        return {lead(Pin::A, -3.0F, -3.5F, part.id + "-pin0"),
                lead(Pin::A, -2.0F, -3.5F, part.id + "-pin1"),
                lead(Pin::Sck, -1.0F, -3.5F), lead(Pin::Mosi, 0.0F, -3.5F),
                lead(Pin::Cs, 1.0F, -3.5F),
                lead(Pin::A, 2.0F, -3.5F, part.id + "-pin5"),
                lead(Pin::A, 3.0F, -3.5F, part.id + "-pin6")};
    }
    if (part.kind == "keyboard") {
        std::vector<Lead> leads;
        leads.reserve(14);
        for (unsigned i = 0; i < 10; ++i) {
            leads.push_back(lead(static_cast<Pin>(
                                     static_cast<unsigned>(Pin::Column0) + i),
                                 static_cast<float>(i) - 6.5F, 1.0F));
        }
        for (unsigned i = 0; i < 4; ++i) {
            leads.push_back(lead(static_cast<Pin>(
                                     static_cast<unsigned>(Pin::Row0) + i),
                                 static_cast<float>(i) + 3.5F, 1.0F));
        }
        return leads;
    }
    if (part.kind == "card_slot") {
        constexpr std::array<Pin, 6> pins = {
            Pin::Present, Pin::Vcc, Pin::Contact2, Pin::Contact3, Pin::Contact4,
            Pin::Contact5};
        std::vector<Lead> leads;
        leads.reserve(pins.size());
        for (std::size_t i = 0; i < pins.size(); ++i) {
            leads.push_back(lead(pins[i], static_cast<float>(i) - 2.5F, -1.5F));
        }
        return leads;
    }
    if (part.kind == "rf_port") {
        return {lead(Pin::A, 0, 0, part.id + "-pin0")};
    }
    if (part.kind == "RF-TRX1") {
        constexpr std::array<std::pair<float, float>, 8> offsets = {{
            {-1, 1}, {0, 1}, {1, 1}, {1, 0},
            {1, -1}, {0, -1}, {-1, -1}, {-1, 0},
        }};
        std::vector<Lead> leads;
        leads.reserve(offsets.size());
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            leads.push_back(lead(Pin::A, offsets[i].first, offsets[i].second,
                                 part.id + "-pin" + std::to_string(i)));
        }
        return leads;
    }
    if (part.kind == "speaker") {
        return {lead(Pin::A, -1, -3, part.id + "-pin0"),
                lead(Pin::A, 1, -3, part.id + "-pin1")};
    }
    if (part.kind == "piezo") {
        return {lead(Pin::A, -1, 0, part.id + "-pin0"),
                lead(Pin::A, 1, 0, part.id + "-pin1")};
    }
    if (part.kind == "chrono_cell") {
        return {lead(Pin::A, -1, 0, part.id + "-pin0"),
                lead(Pin::A, 0, 0, part.id + "-pin1"),
                lead(Pin::A, 1, 0, part.id + "-pin2")};
    }
    if (part.kind == "host_uart") {
        return {lead(Pin::Tx, -0.5F, -0.5F),
                lead(Pin::Rx, 0.5F, -0.5F)};
    }
    if (part.kind == "entangled_pin") {
        return {lead(Pin::A, 0, 0)};
    }
    return {};
}

Part makePart(std::string id, std::string kind, std::string board, Vec3 positionMeters,
              bool fixed = false, float normalizedValue = 0.5F,
              float resistanceOhms = 0.0F) {
    Part part;
    part.id = std::move(id);
    part.kind = std::move(kind);
    part.board = std::move(board);
    part.transform.positionMeters = positionMeters;
    part.fixed = fixed;
    part.normalizedValue = normalizedValue;
    part.resistanceOhms = resistanceOhms;
    return part;
}

std::vector<Pad> m0PinPositions(std::string_view board) {
    std::vector<Pad> positions;
    positions.reserve(20);
    for (int x = 4; x <= 13; ++x) {
        positions.push_back({std::string(board), x, 7});
    }
    for (int x = 13; x >= 4; --x) {
        positions.push_back({std::string(board), x, 3});
    }
    return positions;
}

std::vector<Pad> dsp1PinPositions(std::string_view board, int frontRow, int backRow) {
    std::vector<Pad> positions;
    positions.reserve(36);
    for (int x = 1; x <= 18; ++x) {
        positions.push_back({std::string(board), x, frontRow});
    }
    for (int x = 18; x >= 1; --x) {
        positions.push_back({std::string(board), x, backRow});
    }
    return positions;
}

std::array<Pin, 20> m0Pins() {
    std::array<Pin, 20> pins{};
    for (std::size_t i = 0; i < 16; ++i) {
        pins[i] = static_cast<Pin>(static_cast<unsigned>(Pin::Gpio0) + i);
    }
    pins[16] = Pin::Uart0Tx;
    pins[17] = Pin::Uart0Rx;
    pins[18] = Pin::Gnd;
    pins[19] = Pin::Vcc;
    return pins;
}

std::array<Pin, 36> dsp1Pins() {
    std::array<Pin, 36> pins{};
    constexpr std::array<Pin, 16> gpioPins = {
        Pin::Gpio2, Pin::Gpio3, Pin::Gpio4, Pin::Gpio5,
        Pin::Gpio6, Pin::Gpio0, Pin::Gpio7, Pin::Gpio8,
        Pin::Gpio9, Pin::Gpio10, Pin::Gpio11, Pin::Gpio12,
        Pin::Gpio13, Pin::Gpio1, Pin::Gpio14, Pin::Gpio15,
    };
    std::copy(gpioPins.begin(), gpioPins.end(), pins.begin());
    pins[16] = Pin::Uart0Tx;
    pins[17] = Pin::Uart0Rx;
    pins[18] = Pin::Gnd;
    pins[19] = Pin::Vcc;
    pins[20] = Pin::Adc1;
    pins[21] = Pin::Adc0;
    pins[22] = Pin::Dac0;
    pins[23] = Pin::Gnd;
    pins[24] = Pin::Vcc;
    pins[25] = Pin::Gnd;
    pins[26] = Pin::Spi0Cs;
    pins[27] = Pin::Spi0Mosi;
    pins[28] = Pin::Spi0Sck;
    pins[29] = Pin::Adc2;
    pins[30] = Pin::Adc3;
    pins[31] = Pin::Dac1;
    pins[32] = Pin::Dac2;
    pins[33] = Pin::Dac3;
    pins[34] = Pin::Gnd;
    pins[35] = Pin::Vcc;
    return pins;
}

}  // namespace

Vec3 gridToBoardMeters(const Board& board, float x, float z, float y) noexcept {
    return {(x - (static_cast<float>(board.gridWidth) - 1.0F) * 0.5F) *
                board.pitchMeters,
            y,
            (z - (static_cast<float>(board.gridHeight) - 1.0F) * 0.5F) *
                board.pitchMeters};
}

struct Circuit::Impl final {
    Desk& desk;
    Layout state;
    std::unordered_map<Pad, std::vector<std::size_t>, PadHash> padIndex;
    std::unordered_map<std::string, std::vector<std::string>> deskIdsByPart;
    std::unordered_map<std::string, PinRef> audioPins;

    explicit Impl(Desk& owner) : desk(owner) {}

    Board* findBoard(std::string_view id) noexcept {
        const auto it = std::find_if(state.boards.begin(), state.boards.end(),
                                     [id](const Board& entry) { return entry.id == id; });
        return it == state.boards.end() ? nullptr : &*it;
    }

    const Board* findBoard(std::string_view id) const noexcept {
        const auto it = std::find_if(state.boards.begin(), state.boards.end(),
                                     [id](const Board& entry) { return entry.id == id; });
        return it == state.boards.end() ? nullptr : &*it;
    }

    Part* findPart(std::string_view id) noexcept {
        const auto it = std::find_if(state.parts.begin(), state.parts.end(),
                                     [id](const Part& entry) { return entry.id == id; });
        return it == state.parts.end() ? nullptr : &*it;
    }

    const Part* findPart(std::string_view id) const noexcept {
        const auto it = std::find_if(state.parts.begin(), state.parts.end(),
                                     [id](const Part& entry) { return entry.id == id; });
        return it == state.parts.end() ? nullptr : &*it;
    }

    Vec3 radioPosition(const Part& radio) const noexcept {
        const Board* board = findBoard(radio.board);
        if (!board) {
            return {};
        }
        const Part* antenna = nullptr;
        for (const Part& candidate : state.parts) {
            if (candidate.board == radio.board && candidate.kind == "rf_port") {
                antenna = &candidate;
                break;
            }
        }
        Vec3 local;
        if (antenna) {
            // rf_port.json's antenna_tip is in Wyrm scene units (0.1 m each).
            local = transformPoint(antenna->transform,
                                   {0.058105F * kWyrmUnitMeters,
                                    0.35855F * kWyrmUnitMeters, 0.0F});
        } else {
            local = radio.transform.positionMeters;
        }
        return transformPoint(board->transform, local);
    }

    void updateRfPositions(std::string_view boardId) {
        for (const Part& part : state.parts) {
            if (part.board != boardId || part.kind != "RF-TRX1") {
                continue;
            }
            const Vec3 position = radioPosition(part);
            desk.setRfPosition(part.id, {position.x, position.y, position.z});
        }
    }

    bool validPad(const Pad& pad) const noexcept {
        const Board* board = findBoard(pad.board);
        return board && pad.x >= 0 && pad.x < board->gridWidth && pad.z >= 0 &&
               pad.z < board->gridHeight;
    }

    bool addBoard(Board board) {
        if (board.id.empty() || findBoard(board.id) || board.gridWidth <= 0 ||
            board.gridHeight <= 0 || !std::isfinite(board.pitchMeters) ||
            std::abs(board.pitchMeters - kPadPitchMeters) > 1e-7F ||
            !finite(board.transform) ||
            !finite(board.shellTransform)) {
            return false;
        }
        try {
            const BoardSnapshot existing = desk.board(board.id);
            if (existing.chip != board.chip) {
                return false;
            }
        } catch (const std::out_of_range&) {
            desk.addBoard(board.id, board.chip);
        }
        desk.setPowered(board.id, board.powered);
        state.boards.push_back(std::move(board));
        return true;
    }

    void rebuildPadIndex() {
        padIndex.clear();
        for (std::size_t i = 0; i < state.padBindings.size(); ++i) {
            padIndex[state.padBindings[i].pad].push_back(i);
        }
    }

    bool bind(Pad pad, PinRef pin, std::string ownerId) {
        if (!validPad(pad) || pin.device.empty()) {
            return false;
        }
        if (ownerId.empty()) {
            if (findPart(pin.device)) {
                ownerId = pin.device;
            } else if (findBoard(pin.device)) {
                ownerId = pad.board;
            } else if (pin.device.starts_with("pad-")) {
                ownerId = "pad:" + pin.device;
            } else {
                ownerId = pad.board;
            }
        }
        if (ownerId.starts_with("pad:")) {
            try {
                desk.addPad(pin.device, pad.board);
            } catch (const std::exception&) {
                // Generic Desk pads can be preinstalled by the host.
            }
        }
        const auto found = padIndex.find(pad);
        if (found != padIndex.end()) {
            for (const auto index : found->second) {
                const PadBinding& old = state.padBindings[index];
                if (old.pin == pin && old.ownerId == ownerId) {
                    return true;
                }
            }
        }
        state.padBindings.push_back({std::move(pad), std::move(pin), std::move(ownerId)});
        padIndex[state.padBindings.back().pad].push_back(state.padBindings.size() - 1);
        return true;
    }

    bool setPull(PinRef pin, Pull pull) {
        if (pin.device.empty()) {
            return false;
        }
        try {
            desk.setPull(pin, pull);
        } catch (const std::exception&) {
            return false;
        }
        const auto found = std::find_if(state.pulls.begin(), state.pulls.end(),
                                        [&](const PullSetting& entry) {
                                            return entry.pin == pin;
                                        });
        if (found == state.pulls.end()) {
            state.pulls.push_back({std::move(pin), pull});
        } else {
            found->pull = pull;
        }
        return true;
    }

    const PadBinding* binding(const Pad& pad, bool preferPart = true) const noexcept {
        const auto found = padIndex.find(pad);
        if (found == padIndex.end()) {
            return nullptr;
        }
        if (preferPart) {
            for (const auto index : found->second) {
                const PadBinding& item = state.padBindings[index];
                if (findPart(item.ownerId)) {
                    return &item;
                }
            }
        }
        for (const auto index : found->second) {
            const PadBinding& item = state.padBindings[index];
            if (item.ownerId == pad.board) {
                return &item;
            }
        }
        return &state.padBindings[found->second.front()];
    }

    const PadBinding* boardBinding(const Pad& pad) const noexcept {
        const auto found = padIndex.find(pad);
        if (found == padIndex.end()) {
            return nullptr;
        }
        for (const auto index : found->second) {
            if (state.padBindings[index].ownerId == pad.board) {
                return &state.padBindings[index];
            }
        }
        for (const auto index : found->second) {
            const auto& owner = state.padBindings[index].ownerId;
            if (owner.starts_with("pad:")) {
                return &state.padBindings[index];
            }
        }
        return nullptr;
    }

    std::optional<PinRef> pinAt(const Pad& pad) const {
        if (!validPad(pad)) {
            return std::nullopt;
        }
        if (const PadBinding* item = binding(pad)) {
            return item->pin;
        }
        return std::nullopt;
    }

    std::optional<PinRef> basePad(const Pad& pad, bool create) {
        if (!validPad(pad)) {
            return std::nullopt;
        }
        if (const PadBinding* item = boardBinding(pad)) {
            return item->pin;
        }
        if (!create) {
            return std::nullopt;
        }
        const std::string id = "pad-" + pad.board + "-" + std::to_string(pad.x) + "-" +
                               std::to_string(pad.z);
        PinRef ref{id, Pin::A};
        if (!bind(pad, ref, "pad:" + id)) {
            return std::nullopt;
        }
        return ref;
    }

    std::optional<PinRef> resolvePad(const Pad& pad, bool create) {
        if (const auto existing = pinAt(pad)) {
            return existing;
        }
        if (!create) {
            return std::nullopt;
        }
        return basePad(pad, true);
    }

    bool hasConnection(ConnectionKind kind, const PinRef& a, const PinRef& b) const {
        return std::any_of(state.connections.begin(), state.connections.end(),
                           [=](const Connection& item) {
                               return item.kind == kind &&
                                      samePinPair(item.a.pin, item.b.pin, a, b);
                           });
    }

    bool applyConnection(const Connection& connection) {
        if (connection.a.pin == connection.b.pin) {
            return false;
        }
        if (!hasConnection(connection.kind, connection.a.pin, connection.b.pin)) {
            if (connection.kind == ConnectionKind::Wire) {
                desk.connect(connection.a.pin, connection.b.pin);
            } else {
                desk.solder(connection.a.pin, connection.b.pin);
            }
        }
        state.connections.push_back(connection);
        return true;
    }

    bool connectPads(Pad a, Pad b, ConnectionKind kind) {
        if (!validPad(a) || !validPad(b) || a == b) {
            return false;
        }
        const auto aRef = resolvePad(a, true);
        const auto bRef = resolvePad(b, true);
        if (!aRef || !bRef || *aRef == *bRef) {
            return false;
        }
        const bool duplicate = std::any_of(
            state.connections.begin(), state.connections.end(),
            [=](const Connection& item) {
                return item.kind == kind && item.a.pad && item.b.pad &&
                       samePadPair(*item.a.pad, *item.b.pad, a, b);
            });
        if (duplicate) {
            return false;
        }
        return applyConnection({kind, {*aRef, a}, {*bRef, b}});
    }

    bool disconnectMatching(ConnectionKind kind, const PinRef& a, const PinRef& b,
                            const std::optional<Pad>& padA = std::nullopt,
                            const std::optional<Pad>& padB = std::nullopt) {
        auto found = state.connections.end();
        if (padA && padB) {
            found = std::find_if(state.connections.begin(), state.connections.end(),
                                 [&](const Connection& item) {
                                     return item.kind == kind && item.a.pad && item.b.pad &&
                                            samePadPair(*item.a.pad, *item.b.pad,
                                                        *padA, *padB);
                                 });
        } else {
            found = std::find_if(state.connections.begin(), state.connections.end(),
                                 [&](const Connection& item) {
                                     return item.kind == kind &&
                                            samePinPair(item.a.pin, item.b.pin, a, b);
                                 });
        }
        if (found == state.connections.end()) {
            return false;
        }
        const PinRef oldA = found->a.pin;
        const PinRef oldB = found->b.pin;
        state.connections.erase(found);
        if (!hasConnection(kind, oldA, oldB)) {
            if (kind == ConnectionKind::Wire) {
                desk.disconnect(oldA, oldB);
            } else {
                desk.desolder(oldA, oldB);
            }
        }
        return true;
    }

    bool registerPartLeads(const Part& part) {
        const Board* board = findBoard(part.board);
        if (!board) {
            return false;
        }
        const auto leads = leadsFor(part);
        if (leads.empty()) {
            return true;
        }
        const float gridX = part.transform.positionMeters.x / board->pitchMeters +
                            (static_cast<float>(board->gridWidth) - 1.0F) * 0.5F;
        const float gridZ = part.transform.positionMeters.z / board->pitchMeters +
                            (static_cast<float>(board->gridHeight) - 1.0F) * 0.5F;
        const float yaw = part.transform.rotationRadians.y;
        const float quarter = yaw / kHalfTurn;
        if (std::abs(quarter - std::round(quarter)) > kTolerance ||
            std::abs(part.transform.rotationRadians.x) > kTolerance ||
            std::abs(part.transform.rotationRadians.z) > kTolerance) {
            return false;
        }
        const float cs = std::cos(yaw);
        const float sn = std::sin(yaw);
        std::vector<std::pair<Pad, PinRef>> pending;
        pending.reserve(leads.size());
        for (const Lead& item : leads) {
            const float x = gridX + cs * item.x + sn * item.z;
            const float z = gridZ - sn * item.x + cs * item.z;
            const int padX = static_cast<int>(std::lround(x));
            const int padZ = static_cast<int>(std::lround(z));
            if (std::abs(x - padX) > kTolerance || std::abs(z - padZ) > kTolerance) {
                return false;
            }
            Pad pad{part.board, padX, padZ};
            if (!validPad(pad)) {
                return false;
            }
            PinRef pin{item.device, item.pin};
            const auto existing = padIndex.find(pad);
            if (existing != padIndex.end()) {
                for (const auto index : existing->second) {
                    const auto& binding = state.padBindings[index];
                    if (findPart(binding.ownerId) && binding.ownerId != part.id &&
                        binding.pin != pin) {
                        return false;
                    }
                    if (binding.ownerId == board->id && binding.pin != pin) {
                        return false;
                    }
                }
            }
            pending.emplace_back(std::move(pad), std::move(pin));
        }
        for (auto& [pad, pin] : pending) {
            if (!bind(std::move(pad), std::move(pin), part.id)) {
                return false;
            }
        }
        return true;
    }

    bool createDeskDevices(const Part& part) {
        std::vector<std::string> owned;
        bool createdRadio = false;
        try {
            if (part.kind == "resistor") {
                desk.addResistor(part.id, part.resistanceOhms);
                owned.push_back(part.id);
            } else if (part.kind == "led") {
                desk.addLed(part.id);
                owned.push_back(part.id);
            } else if (part.kind == "button" || part.kind == "pet_button") {
                desk.addButton(part.id);
                owned.push_back(part.id);
            } else if (part.kind == "oled") {
                desk.addOled(part.id);
                owned.push_back(part.id);
                for (unsigned i : {0U, 1U, 5U, 6U}) {
                    const std::string terminal = part.id + "-pin" + std::to_string(i);
                    desk.addPad(terminal, part.board);
                    owned.push_back(terminal);
                }
            } else if (part.kind == "terminal_display") {
                desk.addPanel(part.id, 320, 240);
                owned.push_back(part.id);
                for (unsigned i : {0U, 1U, 5U, 6U}) {
                    const std::string terminal = part.id + "-pin" + std::to_string(i);
                    desk.addPad(terminal, part.board);
                    owned.push_back(terminal);
                }
            } else if (part.kind == "tft") {
                desk.addPanel(part.id, 160, 128);
                owned.push_back(part.id);
                for (unsigned i : {0U, 1U, 5U, 6U}) {
                    const std::string terminal = part.id + "-pin" + std::to_string(i);
                    desk.addPad(terminal, part.board);
                    owned.push_back(terminal);
                }
            } else if (part.kind == "keyboard") {
                desk.addKeyboardMatrix(part.id);
                owned.push_back(part.id);
            } else if (part.kind == "card_slot") {
                desk.addCardSlot(part.id, true);
                owned.push_back(part.id);
            } else if (part.kind == "rf_port") {
                const std::string terminal = part.id + "-pin0";
                desk.addPad(terminal, part.board);
                owned.push_back(terminal);
            } else if (part.kind == "RF-TRX1") {
                const Vec3 position = radioPosition(part);
                desk.addRfTrx1(part.id, {position.x, position.y, position.z});
                createdRadio = true;
                desk.attachRfTrx1(part.board, part.id);
                for (unsigned i = 0; i < 8; ++i) {
                    const std::string terminal = part.id + "-pin" + std::to_string(i);
                    desk.addPad(terminal, part.board);
                    owned.push_back(terminal);
                }
            } else if (part.kind == "pot") {
                desk.addPotentiometer(part.id, part.resistanceOhms);
                desk.setPotentiometer(part.id, part.normalizedValue);
                owned.push_back(part.id);
            } else if (part.kind == "echo_crystal") {
                desk.addEchoCrystal(part.id);
                owned.push_back(part.id);
            } else if (part.kind == "chrono_cell") {
                desk.addChronoCell(part.id, part.chronoElapsedSeconds,
                                   part.chronoUnixEpochSeconds);
                desk.attachChronoCell(part.board, part.id);
                owned.push_back(part.id);
                for (unsigned i = 0; i < 3; ++i) {
                    const std::string terminal = part.id + "-pin" + std::to_string(i);
                    desk.addPad(terminal, part.board);
                    owned.push_back(terminal);
                }
            } else if (part.kind == "speaker" || part.kind == "piezo") {
                for (unsigned i = 0; i < 2; ++i) {
                    const std::string terminal = part.id + "-pin" + std::to_string(i);
                    desk.addPad(terminal, part.board);
                    owned.push_back(terminal);
                }
                audioPins[part.id] = {part.id + "-pin0", Pin::A};
            } else if (part.kind == "host_uart") {
                desk.addUartBridge(part.id, part.baudHz);
                owned.push_back(part.id);
            } else if (part.kind == "entangled_pin") {
                desk.addEntangledPin(part.id, part.channelId);
                owned.push_back(part.id);
            }
        } catch (...) {
            if (createdRadio) {
                try {
                    desk.rfEther().removeTrx1(part.id);
                } catch (...) {
                }
            }
            for (auto it = owned.rbegin(); it != owned.rend(); ++it) {
                try {
                    desk.removeComponent(*it);
                } catch (...) {
                }
            }
            audioPins.erase(part.id);
            return false;
        }
        if (!owned.empty()) {
            deskIdsByPart[part.id] = std::move(owned);
        }
        return true;
    }

    bool addPart(Part part) {
        if (part.id.empty() || part.kind.empty() || findPart(part.id) ||
            !findBoard(part.board) || !finite(part.transform) ||
            !std::isfinite(part.normalizedValue) || part.normalizedValue < 0.0F ||
            part.normalizedValue > 1.0F || part.baudHz == 0) {
            return false;
        }
        if (part.kind == "resistor" && part.resistanceOhms == 0.0F) {
            part.resistanceOhms = 220.0F;
        } else if (part.kind == "pot" && part.resistanceOhms == 0.0F) {
            part.resistanceOhms = 10'000.0F;
        }
        if ((part.kind == "resistor" || part.kind == "pot") &&
            (!std::isfinite(part.resistanceOhms) || part.resistanceOhms <= 0.0F)) {
            return false;
        }
        if (!createDeskDevices(part)) {
            return false;
        }
        state.parts.push_back(part);
        if (!registerPartLeads(state.parts.back())) {
            state.parts.pop_back();
            const auto owned = deskIdsByPart.find(part.id);
            if (owned != deskIdsByPart.end()) {
                for (auto it = owned->second.rbegin(); it != owned->second.rend(); ++it) {
                    try {
                        desk.removeComponent(*it);
                    } catch (...) {
                    }
                }
                deskIdsByPart.erase(owned);
            }
            audioPins.erase(part.id);
            rebuildPadIndex();
            return false;
        }
        updateRfPositions(part.board);
        return true;
    }

    std::vector<Pad> padsForPart(std::string_view id) const {
        std::vector<Pad> result;
        for (const PadBinding& binding : state.padBindings) {
            if (binding.ownerId == id &&
                std::find(result.begin(), result.end(), binding.pad) == result.end()) {
                result.push_back(binding.pad);
            }
        }
        std::sort(result.begin(), result.end(), [](const Pad& a, const Pad& b) {
            return std::tie(a.board, a.z, a.x) < std::tie(b.board, b.z, b.x);
        });
        return result;
    }

    bool hasPartConnections(std::string_view id) const {
        const auto owned = deskIdsByPart.find(std::string(id));
        for (const Connection& connection : state.connections) {
            if (connection.a.pin.device == id || connection.b.pin.device == id) {
                return true;
            }
            if (owned != deskIdsByPart.end() &&
                (std::find(owned->second.begin(), owned->second.end(),
                           connection.a.pin.device) != owned->second.end() ||
                 std::find(owned->second.begin(), owned->second.end(),
                           connection.b.pin.device) != owned->second.end())) {
                return true;
            }
        }
        return false;
    }

    bool removePart(std::string_view id) {
        Part* part = findPart(id);
        if (!part || part->fixed) {
            return false;
        }
        const std::vector<std::string> owned =
            deskIdsByPart.contains(std::string(id))
                ? deskIdsByPart.at(std::string(id))
                : std::vector<std::string>{};
        const auto belongs = [&](const PinRef& pin) {
            return pin.device == id ||
                   std::find(owned.begin(), owned.end(), pin.device) != owned.end();
        };
        for (auto it = state.connections.begin(); it != state.connections.end();) {
            if (!belongs(it->a.pin) && !belongs(it->b.pin)) {
                ++it;
                continue;
            }
            const PinRef a = it->a.pin;
            const PinRef b = it->b.pin;
            const ConnectionKind kind = it->kind;
            it = state.connections.erase(it);
            const bool stillConnected = std::any_of(
                state.connections.begin(), state.connections.end(),
                [=](const Connection& other) {
                    return other.kind == kind && samePinPair(other.a.pin, other.b.pin, a, b);
                });
            if (!stillConnected) {
                try {
                    if (kind == ConnectionKind::Wire) {
                        desk.disconnect(a, b);
                    } else {
                        desk.desolder(a, b);
                    }
                } catch (...) {
                }
            }
        }
        std::erase_if(state.solderPads, [&](const SolderPad& solder) {
            return (solder.lead && belongs(*solder.lead)) ||
                   (solder.base && belongs(*solder.base)) ||
                   std::any_of(state.padBindings.begin(), state.padBindings.end(),
                               [&](const PadBinding& binding) {
                                   return binding.pad == solder.pad &&
                                          binding.ownerId == id;
                               });
        });
        std::erase_if(state.pulls, [&](const PullSetting& pull) {
            return belongs(pull.pin);
        });
        std::erase_if(state.padBindings, [id](const PadBinding& binding) {
            return binding.ownerId == id || binding.pin.device == id;
        });
        state.parts.erase(std::remove_if(state.parts.begin(), state.parts.end(),
                                         [id](const Part& entry) { return entry.id == id; }),
                          state.parts.end());
        audioPins.erase(std::string(id));
        deskIdsByPart.erase(std::string(id));
        rebuildPadIndex();
        for (auto it = owned.rbegin(); it != owned.rend(); ++it) {
            try {
                desk.removeComponent(*it);
            } catch (...) {
            }
        }
        return true;
    }

    bool addPath(std::initializer_list<Pad> waypoints, bool xFirst) {
        if (waypoints.size() < 2) {
            return true;
        }
        auto it = waypoints.begin();
        Pad current = *it++;
        for (; it != waypoints.end(); ++it) {
            const Pad target = *it;
            if (current.board != target.board) {
                return false;
            }
            const auto stepAxis = [&](bool xAxis) {
                int& coordinate = xAxis ? current.x : current.z;
                const int destination = xAxis ? target.x : target.z;
                const int delta = destination > coordinate ? 1 : -1;
                while (coordinate != destination) {
                    const Pad previous = current;
                    coordinate += delta;
                    if (!connectPads(previous, current, ConnectionKind::Solder)) {
                        const bool already = std::any_of(
                            state.connections.begin(), state.connections.end(),
                            [&](const Connection& entry) {
                                return entry.kind == ConnectionKind::Solder &&
                                       entry.a.pad && entry.b.pad &&
                                       samePadPair(*entry.a.pad, *entry.b.pad,
                                                   previous, current);
                            });
                        if (!already) {
                            return false;
                        }
                    }
                }
                return true;
            };
            if ((xFirst && !stepAxis(true)) || (xFirst && !stepAxis(false)) ||
                (!xFirst && !stepAxis(false)) || (!xFirst && !stepAxis(true))) {
                return false;
            }
        }
        return true;
    }

    void registerM0Pins(std::string_view boardId, bool petSpi) {
        const auto positions = m0PinPositions(boardId);
        const auto pins = m0Pins();
        for (std::size_t i = 0; i < positions.size(); ++i) {
            if (petSpi && i >= 13 && i <= 15) {
                continue;
            }
            if (!bind(positions[i], {std::string(boardId), pins[i]},
                      std::string(boardId))) {
                throw std::logic_error("failed to register M0 pin");
            }
        }
        if (petSpi) {
            for (const auto& [x, pin] :
                 std::array<std::pair<int, Pin>, 3>{{{8, Pin::Spi0Sck},
                                                     {9, Pin::Spi0Mosi},
                                                     {10, Pin::Spi0Cs}}}) {
                if (!bind({std::string(boardId), x, 3},
                          {std::string(boardId), pin}, std::string(boardId))) {
                    throw std::logic_error("failed to register pet SPI pin");
                }
            }
        }
    }

    void registerDsp1Pins(std::string_view boardId, int frontRow, int backRow) {
        const auto positions = dsp1PinPositions(boardId, frontRow, backRow);
        const auto pins = dsp1Pins();
        for (std::size_t i = 0; i < positions.size(); ++i) {
            if (!bind(positions[i], {std::string(boardId), pins[i]},
                      std::string(boardId))) {
                throw std::logic_error("failed to register DSP1 pin");
            }
        }
    }

    void makeDsp1Scope(Board board) {
        const std::string boardId = board.id;
        if (boardId.empty() || !addBoard(std::move(board))) {
            throw std::logic_error("scope board already exists");
        }
        const auto pad = [&boardId](int x, int z) {
            return Pad{boardId, x, z};
        };
        registerDsp1Pins(boardId, 8, 2);
        bind(pad(1, 11), {boardId, Pin::Uart0Tx}, boardId);
        bind(pad(2, 11), {boardId, Pin::Adc0}, boardId);
        bind(pad(3, 11), {boardId, Pin::Gnd}, boardId);

        const Board& scopeBoard = *findBoard(boardId);
        addPart(makePart("dsp1", "BL-DSP1", boardId,
                         gridToBoardMeters(scopeBoard, 9.5F, 5.0F), true));
        addPart(makePart("oled-dsp1", "oled", boardId,
                         gridToBoardMeters(scopeBoard, 9.5F, 4.5F)));
        addPart(makePart("header-dsp1", "header", boardId,
                         gridToBoardMeters(scopeBoard, 2.0F, 11.0F), true));
        addPart(makePart("button-dsp1", "button", boardId,
                         gridToBoardMeters(scopeBoard, 15.0F, 11.0F)));
        addPart(makePart("resistor-dsp1", "resistor", boardId,
                         gridToBoardMeters(scopeBoard, 8.0F, 11.0F),
                         false, 0.5F, 220.0F));
        addPart(makePart("led-dsp1", "led", boardId,
                         gridToBoardMeters(scopeBoard, 18.5F, 11.0F)));

        if (!addPath({pad(14, 10), pad(14, 8)}, false) ||
            !addPath({pad(16, 10), pad(19, 10), pad(19, 11)}, true) ||
            !addPath({pad(6, 8), pad(6, 11)}, false) ||
            !addPath({pad(10, 11), pad(18, 11)}, true) ||
            !addPath({pad(19, 11), pad(19, 13), pad(3, 13), pad(3, 11)}, false) ||
            !addPath({pad(8, 2), pad(8, 0)}, false) ||
            !addPath({pad(9, 2), pad(9, 0)}, false) ||
            !addPath({pad(10, 2), pad(10, 0)}, false)) {
            throw std::logic_error("failed to install scope solder routes");
        }
        if (!setPull({boardId, Pin::Gpio1}, Pull::Up)) {
            throw std::logic_error("failed to install scope pull-up");
        }
    }

    void makeScopeOnly() {
        Board scope;
        scope.id = std::string(kDsp1);
        scope.chip = Chip::DSP1;
        scope.shellAsset = "scope_case";
        scope.transform.positionMeters = {0.031F, 0.0075F, -0.0035F};
        makeDsp1Scope(std::move(scope));
    }

    void makeStarter() {
        Board m0;
        m0.id = std::string(kM0);
        m0.chip = Chip::M0;
        m0.transform.positionMeters = {-0.035F, 0.006F, 0.0045F};
        if (!addBoard(std::move(m0))) {
            throw std::logic_error("starter M0 board already exists");
        }
        registerM0Pins(kM0, false);

        const auto m = [](int x, int z) { return Pad{std::string(kM0), x, z}; };
        bind(m(16, 10), {std::string(kM0), Pin::Uart0Tx}, std::string(kM0));
        bind(m(17, 10), {std::string(kM0), Pin::Uart0Rx}, std::string(kM0));
        bind(m(18, 10), {std::string(kM0), Pin::Gnd}, std::string(kM0));
        const Board& m0Board = *findBoard(kM0);
        addPart(makePart("m0", "BL-M0", std::string(kM0),
                         gridToBoardMeters(m0Board, 8.5F, 5.0F), true));
        addPart(makePart("header-m0", "header", std::string(kM0),
                         gridToBoardMeters(m0Board, 17.0F, 10.0F), true));
        addPart(makePart("button-m0", "button", std::string(kM0),
                         gridToBoardMeters(m0Board, 3.0F, 11.0F)));
        addPart(makePart("resistor-m0", "resistor", std::string(kM0),
                         gridToBoardMeters(m0Board, 8.0F, 10.0F),
                         false, 0.5F, 220.0F));
        addPart(makePart("led-m0", "led", std::string(kM0),
                         gridToBoardMeters(m0Board, 13.5F, 11.0F)));
        addPart(makePart("m0-loom", "m0_loom", std::string(kM0),
                         gridToBoardMeters(m0Board, 9.5F, 6.5F), true));
        for (const auto& [hole, pin] :
             std::array<std::pair<Pad, Pin>, 6>{{
                 {m(7, 3), Pin::Uart0Tx},
                 {m(6, 3), Pin::Uart0Rx},
                 {m(5, 3), Pin::Gnd},
                 {m(16, 10), Pin::Uart0Tx},
                 {m(17, 10), Pin::Uart0Rx},
                 {m(18, 10), Pin::Gnd},
             }}) {
            bind(hole, {std::string(kM0), pin}, "m0-loom");
        }
        if (!addPath({m(4, 7), m(4, 8), m(6, 8), m(6, 10)}, true) ||
            !addPath({m(10, 10), m(10, 11), m(13, 11)}, false) ||
            !addPath({m(14, 11), m(14, 12)}, false) ||
            !addPath({m(2, 10), m(2, 6), m(5, 6), m(5, 7)}, true) ||
            !addPath({m(4, 10), m(4, 12), m(18, 12), m(18, 10)}, false)) {
            throw std::logic_error("failed to install M0 solder routes");
        }

        Board dsp1;
        dsp1.id = std::string(kDsp1);
        dsp1.chip = Chip::DSP1;
        dsp1.shellAsset = "scope_case";
        dsp1.transform.positionMeters = {0.031F, 0.0075F, -0.0035F};
        makeDsp1Scope(std::move(dsp1));

        const auto d = [](int x, int z) { return Pad{std::string(kDsp1), x, z}; };
        for (const auto& [a, b] :
             std::array<std::pair<Pad, Pad>, 3>{{
                 {m(16, 10), d(2, 11)},
                 {m(17, 10), d(1, 11)},
                 {m(18, 10), d(3, 11)},
             }}) {
            if (!connectPads(a, b, ConnectionKind::Wire)) {
                throw std::logic_error("failed to install starter jumper wires");
            }
        }
        if (!setPull({std::string(kM0), Pin::Gpio1}, Pull::Up)) {
            throw std::logic_error("failed to install M0 pull-up");
        }
    }

    void makeGuestSynth() {
        Board synth;
        synth.id = "synth";
        synth.chip = Chip::DSP1;
        synth.shellAsset = "synth_case";
        synth.transform.positionMeters = {0.037F, 0.0115F, -0.066F};
        synth.transform.rotationRadians.x = 9.0F * 0.017453292519943295F;
        if (!addBoard(std::move(synth))) {
            throw std::logic_error("synth board already exists");
        }
        registerDsp1Pins("synth", 7, 1);
        const Board& board = *findBoard("synth");
        addPart(makePart("dsp1-synth", "BL-DSP1", "synth",
                         gridToBoardMeters(board, 9.5F, 4.0F), true));
        addPart(makePart("speaker-synth", "speaker", "synth",
                         gridToBoardMeters(board, 3.0F, 3.0F)));
        addPart(makePart("echo-synth", "echo_crystal", "synth",
                         gridToBoardMeters(board, 16.0F, 3.0F)));
        addPart(makePart("pot-pitch", "pot", "synth",
                         gridToBoardMeters(board, 3.0F, 11.0F), false, 0.5F,
                         10'000.0F));
        addPart(makePart("pot-echo", "pot", "synth",
                         gridToBoardMeters(board, 9.0F, 11.0F), false, 0.5F,
                         10'000.0F));
        addPart(makePart("pot-mix", "pot", "synth",
                         gridToBoardMeters(board, 15.0F, 11.0F), false, 0.5F,
                         10'000.0F));

        const auto wire = [this](Pad a, Pad b) {
            if (!connectPads(std::move(a), std::move(b), ConnectionKind::Wire)) {
                throw std::logic_error("failed to wire guest synth component");
            }
        };
        wire({"synth", 14, 1}, {"synth", 14, 0});  // DAC0 -> echo.IN
        wire({"synth", 5, 1}, {"synth", 15, 0});   // DAC1 -> DELAY_CV
        wire({"synth", 4, 1}, {"synth", 16, 0});   // DAC2 -> FEEDBACK_CV
        wire({"synth", 17, 0}, {"synth", 6, 1});   // echo.OUT -> ADC3
        wire({"synth", 3, 1}, {"synth", 2, 0});    // DAC3 -> speaker
        wire({"synth", 4, 0}, {"synth", 18, 1});   // speaker return -> GND

        const std::array<int, 3> xCenters = {3, 9, 15};
        const std::array<int, 3> adcX = {15, 16, 7};
        for (std::size_t i = 0; i < xCenters.size(); ++i) {
            const int x = xCenters[i];
            const std::string id = i == 0 ? "pot-pitch" : i == 1 ? "pot-echo" : "pot-mix";
            const auto leadPads = padsForPart(id);
            if (leadPads.size() != 3) {
                throw std::logic_error("guest synth pot has missing pads");
            }
            const auto padAt = [&](int targetX) -> Pad {
                const auto found = std::find_if(leadPads.begin(), leadPads.end(),
                                                [targetX](const Pad& pad) {
                                                    return pad.x == targetX;
                                                });
                if (found == leadPads.end()) {
                    throw std::logic_error("guest synth pot pad not found");
                }
                return *found;
            };
            wire(padAt(x - 1), {"synth", 18, 1}); // Pot low end -> GND.
            wire(padAt(x), {"synth", adcX[i], 1});
            wire(padAt(x + 1), {"synth", 17, 1}); // Pot high end -> VCC.
        }
    }

    void makePet() {
        Board pet;
        pet.id = "pet";
        pet.chip = Chip::M0;
        pet.shellAsset = "pet_case";
        pet.transform.positionMeters = {-0.039F, 0.0075F, -0.066F};
        if (!addBoard(std::move(pet))) {
            throw std::logic_error("pet board already exists");
        }
        registerM0Pins("pet", true);
        const Board& board = *findBoard("pet");
        addPart(makePart("m0-pet", "BL-M0", "pet",
                         gridToBoardMeters(board, 9.5F, 5.0F), true));
        addPart(makePart("oled-pet", "oled", "pet",
                         gridToBoardMeters(board, 9.5F, 4.5F)));
        addPart(makePart("piezo-pet", "piezo", "pet",
                         gridToBoardMeters(board, 2.0F, 11.0F)));
        addPart(makePart("button-feed", "pet_button", "pet",
                         gridToBoardMeters(board, 6.0F, 11.0F)));
        addPart(makePart("button-play", "pet_button", "pet",
                         gridToBoardMeters(board, 10.0F, 11.0F)));
        addPart(makePart("button-rest", "pet_button", "pet",
                         gridToBoardMeters(board, 14.0F, 11.0F)));
        addPart(makePart("chrono-pet", "chrono_cell", "pet",
                         gridToBoardMeters(board, 18.0F, 11.0F)));

        const auto wire = [this](Pad a, Pad b) {
            if (!connectPads(std::move(a), std::move(b), ConnectionKind::Wire)) {
                throw std::logic_error("failed to wire pet component");
            }
        };
        const auto oled = padsForPart("oled-pet");
        if (oled.size() != 7) {
            throw std::logic_error("pet OLED has missing pads");
        }
        wire(oled[2], {"pet", 8, 3});  // M0 SPI0 SCK.
        wire(oled[3], {"pet", 9, 3});  // M0 SPI0 MOSI.
        wire(oled[4], {"pet", 10, 3}); // M0 SPI0 CS.

        const std::array<std::string_view, 3> buttonIds = {
            "button-feed", "button-play", "button-rest"};
        const std::array<int, 3> gpioPads = {5, 6, 7};
        for (std::size_t i = 0; i < buttonIds.size(); ++i) {
            const auto buttonPads = padsForPart(buttonIds[i]);
            if (buttonPads.size() != 2) {
                throw std::logic_error("pet button has missing pads");
            }
            const Pad left = *std::min_element(buttonPads.begin(), buttonPads.end(),
                                               [](const Pad& a, const Pad& b) {
                                                   return a.x < b.x;
                                               });
            const Pad right = *std::max_element(buttonPads.begin(), buttonPads.end(),
                                                [](const Pad& a, const Pad& b) {
                                                    return a.x < b.x;
                                                });
            wire(left, {"pet", gpioPads[i], 7});
            wire(right, {"pet", 5, 3}); // Shared ground; active-low controls.
            if (!setPull({"pet", static_cast<Pin>(
                                     static_cast<unsigned>(Pin::Gpio1) + i)},
                         Pull::Up)) {
                throw std::logic_error("failed to install pet button pull-up");
            }
        }
        const auto piezo = padsForPart("piezo-pet");
        if (piezo.size() != 2) {
            throw std::logic_error("pet piezo has missing pads");
        }
        wire(piezo[0], {"pet", 8, 7}); // GPIO4.
        wire(piezo[1], {"pet", 5, 3}); // GND.
        if (!setPull({"pet", Pin::Gpio4}, Pull::None)) {
            throw std::logic_error("failed to configure pet piezo pin");
        }
    }
};

Circuit::Circuit(Desk& desk) : impl_(std::make_unique<Impl>(desk)) {}
Circuit::~Circuit() = default;

void Circuit::installPreset(Preset preset) {
    switch (preset) {
        case Preset::Starter:
            impl_->makeStarter();
            return;
        case Preset::GuestSynth:
            impl_->makeGuestSynth();
            return;
        case Preset::Pet:
            impl_->makePet();
            return;
        case Preset::Scope:
            impl_->makeScopeOnly();
            return;
        case Preset::LivingDesk:
            installLivingDesk(*this);
            return;
    }
    throw std::invalid_argument("unknown circuit preset");
}

void Circuit::restore(const Layout& saved) {
    if (saved.version != 1) {
        throw std::invalid_argument("unsupported circuit layout version");
    }
    if (!impl_->state.boards.empty() || !impl_->state.parts.empty() ||
        !impl_->state.connections.empty() || !impl_->state.padBindings.empty()) {
        throw std::logic_error("restore requires an empty Circuit");
    }
    for (Board board : saved.boards) {
        if (!addBoard(std::move(board))) {
            throw std::invalid_argument("invalid or duplicate board in circuit layout");
        }
    }
    for (Part part : saved.parts) {
        if (!addPart(std::move(part))) {
            throw std::invalid_argument("invalid or duplicate part in circuit layout");
        }
    }
    for (const PadBinding& binding : saved.padBindings) {
        if (!impl_->bind(binding.pad, binding.pin, binding.ownerId)) {
            throw std::invalid_argument("invalid pad binding in circuit layout");
        }
    }
    for (const Connection& connection : saved.connections) {
        if (!impl_->applyConnection(connection)) {
            throw std::invalid_argument("invalid connection in circuit layout");
        }
    }
    for (const SolderPad& pad : saved.solderPads) {
        if (!impl_->validPad(pad.pad)) {
            throw std::invalid_argument("invalid solder pad in circuit layout");
        }
        impl_->state.solderPads.push_back(pad);
    }
    for (const PullSetting& setting : saved.pulls) {
        if (!setPull(setting.pin, setting.pull)) {
            throw std::invalid_argument("invalid pull setting in circuit layout");
        }
    }
    impl_->state.nextPartId = std::max<std::uint64_t>(saved.nextPartId, 1U);
}

Layout Circuit::layout() const {
    return impl_->state;
}

bool Circuit::addBoard(Board board) {
    return impl_->addBoard(std::move(board));
}

void Circuit::bindDsp1PhysicalPins(std::string_view board, int frontRow,
                                   int backRow) {
    impl_->registerDsp1Pins(board, frontRow, backRow);
}

bool Circuit::setBoardTransform(std::string_view board, Transform transform) {
    Board* target = impl_->findBoard(board);
    if (!target || !finite(transform)) {
        return false;
    }
    target->transform = transform;
    impl_->updateRfPositions(board);
    return true;
}

bool Circuit::addPart(Part part) {
    return impl_->addPart(std::move(part));
}

bool Circuit::bindPad(Pad pad, PinRef pin, std::string ownerId) {
    return impl_->bind(std::move(pad), std::move(pin), std::move(ownerId));
}

std::optional<std::string> Circuit::place(std::string_view kind,
                                          std::string_view board,
                                          Transform transform) {
    if (!impl_->findBoard(board) || kind.empty() || !finite(transform)) {
        return std::nullopt;
    }
    std::string id;
    do {
        id = std::string(kind) + "-" + std::to_string(impl_->state.nextPartId++);
    } while (impl_->findPart(id));
    Part part;
    part.id = id;
    part.kind = std::string(kind);
    part.board = std::string(board);
    part.transform = transform;
    if (part.kind == "pot") {
        part.resistanceOhms = 10'000.0F;
    } else if (part.kind == "resistor") {
        part.resistanceOhms = 220.0F;
    }
    if (!addPart(std::move(part))) {
        return std::nullopt;
    }
    return id;
}

bool Circuit::movePart(std::string_view id, Transform transform) {
    Part* part = impl_->findPart(id);
    if (!part || part->fixed || !finite(transform) || impl_->hasPartConnections(id)) {
        return false;
    }
    const Part previous = *part;
    std::erase_if(impl_->state.padBindings, [id](const PadBinding& binding) {
        return binding.ownerId == id;
    });
    impl_->rebuildPadIndex();
    part->transform = transform;
    if (!impl_->registerPartLeads(*part)) {
        *part = previous;
        std::erase_if(impl_->state.padBindings, [id](const PadBinding& binding) {
            return binding.ownerId == id;
        });
        impl_->rebuildPadIndex();
        (void)impl_->registerPartLeads(*part);
        return false;
    }
    impl_->updateRfPositions(part->board);
    return true;
}

bool Circuit::removePart(std::string_view id) {
    return impl_->removePart(id);
}

bool Circuit::setPartValue(std::string_view id, float normalizedValue) {
    Part* part = impl_->findPart(id);
    if (!part || part->kind != "pot" || !std::isfinite(normalizedValue) ||
        normalizedValue < 0.0F || normalizedValue > 1.0F) {
        return false;
    }
    impl_->desk.setPotentiometer(id, normalizedValue);
    part->normalizedValue = normalizedValue;
    return true;
}

bool Circuit::setPull(PinRef pin, Pull pull) {
    return impl_->setPull(std::move(pin), pull);
}

bool Circuit::setChrono(std::string_view id, std::uint64_t elapsedSeconds,
                        std::uint64_t unixEpochSeconds) {
    Part* part = impl_->findPart(id);
    if (!part || part->kind != "chrono_cell") {
        return false;
    }
    impl_->desk.setChronoTime(id, elapsedSeconds, unixEpochSeconds);
    part->chronoElapsedSeconds = elapsedSeconds;
    part->chronoUnixEpochSeconds = unixEpochSeconds;
    return true;
}

bool Circuit::setPowered(std::string_view boardId, bool powered) {
    Board* board = impl_->findBoard(boardId);
    if (!board) {
        return false;
    }
    impl_->desk.setPowered(boardId, powered);
    board->powered = powered;
    return true;
}

bool Circuit::pressButton(std::string_view id) {
    const Part* part = impl_->findPart(id);
    if (!part || (part->kind != "button" && part->kind != "pet_button")) {
        return false;
    }
    impl_->desk.pressButton(id);
    return true;
}

bool Circuit::releaseButton(std::string_view id) {
    const Part* part = impl_->findPart(id);
    if (!part || (part->kind != "button" && part->kind != "pet_button")) {
        return false;
    }
    impl_->desk.releaseButton(id);
    return true;
}

bool Circuit::solderPad(Pad pad) {
    if (!impl_->validPad(pad) ||
        std::any_of(impl_->state.solderPads.begin(), impl_->state.solderPads.end(),
                    [&](const SolderPad& entry) { return entry.pad == pad; })) {
        return false;
    }
    const auto pin = impl_->pinAt(pad);
    if (pin) {
        const auto lead = impl_->binding(pad);
        if (lead && lead->ownerId != pad.board && impl_->findPart(lead->ownerId)) {
            const auto base = impl_->basePad(pad, true);
            if (!base) {
                return false;
            }
            if (*base != *pin) {
                if (!impl_->applyConnection(
                        {ConnectionKind::Solder, {*pin, pad}, {*base, pad}})) {
                    return false;
                }
                impl_->state.solderPads.push_back({std::move(pad), pin, base});
                return true;
            }
        }
    } else if (!impl_->basePad(pad, true)) {
        return false;
    }
    impl_->state.solderPads.push_back({std::move(pad), std::nullopt, std::nullopt});
    return true;
}

bool Circuit::desolderPad(Pad pad) {
    const auto found = std::find_if(impl_->state.solderPads.begin(),
                                    impl_->state.solderPads.end(),
                                    [&](const SolderPad& entry) { return entry.pad == pad; });
    if (found == impl_->state.solderPads.end()) {
        return false;
    }
    if (found->lead && found->base) {
        const PinRef a = *found->lead;
        const PinRef b = *found->base;
        impl_->disconnectMatching(ConnectionKind::Solder, a, b, pad, pad);
    }
    impl_->state.solderPads.erase(found);
    return true;
}

bool Circuit::solder(Pad a, Pad b) {
    return impl_->connectPads(std::move(a), std::move(b), ConnectionKind::Solder);
}

bool Circuit::desolder(Pad a, Pad b) {
    if (a.board.empty() || b.board.empty()) {
        return false;
    }
    return impl_->disconnectMatching(ConnectionKind::Solder, {}, {}, a, b);
}

bool Circuit::solder(PinRef a, PinRef b) {
    if (a.device.empty() || b.device.empty() || a == b ||
        impl_->hasConnection(ConnectionKind::Solder, a, b)) {
        return false;
    }
    try {
        return impl_->applyConnection({ConnectionKind::Solder, {std::move(a), std::nullopt},
                                      {std::move(b), std::nullopt}});
    } catch (const std::exception&) {
        return false;
    }
}

bool Circuit::desolder(const PinRef& a, const PinRef& b) {
    return impl_->disconnectMatching(ConnectionKind::Solder, a, b);
}

bool Circuit::connect(Pad a, Pad b) {
    return impl_->connectPads(std::move(a), std::move(b), ConnectionKind::Wire);
}

bool Circuit::disconnect(Pad a, Pad b) {
    if (a.board.empty() || b.board.empty()) {
        return false;
    }
    return impl_->disconnectMatching(ConnectionKind::Wire, {}, {}, a, b);
}

bool Circuit::connect(PinRef a, PinRef b) {
    if (a.device.empty() || b.device.empty() || a == b ||
        impl_->hasConnection(ConnectionKind::Wire, a, b)) {
        return false;
    }
    try {
        return impl_->applyConnection({ConnectionKind::Wire, {std::move(a), std::nullopt},
                                      {std::move(b), std::nullopt}});
    } catch (const std::exception&) {
        return false;
    }
}

bool Circuit::disconnect(const PinRef& a, const PinRef& b) {
    return impl_->disconnectMatching(ConnectionKind::Wire, a, b);
}

std::optional<PinRef> Circuit::pinAt(const Pad& pad) const {
    return impl_->pinAt(pad);
}

std::optional<PinSnapshot> Circuit::inspect(const Pad& pad) const {
    const auto pin = impl_->pinAt(pad);
    return pin ? std::optional<PinSnapshot>{impl_->desk.inspect(*pin)} : std::nullopt;
}

std::optional<NetSnapshot> Circuit::inspectNet(const Pad& pad) const {
    const auto pin = impl_->pinAt(pad);
    return pin ? std::optional<NetSnapshot>{impl_->desk.inspectNet(*pin)} : std::nullopt;
}

std::vector<Pad> Circuit::padsForPart(std::string_view id) const {
    return impl_->padsForPart(id);
}

BoardSnapshot Circuit::board(std::string_view id) const {
    return impl_->desk.board(id);
}

std::optional<LedSnapshot> Circuit::led(std::string_view id) const {
    const Part* part = impl_->findPart(id);
    if (!part || part->kind != "led") {
        return std::nullopt;
    }
    return impl_->desk.led(id);
}

std::optional<OledSnapshot> Circuit::oled(std::string_view id) const {
    const Part* part = impl_->findPart(id);
    if (!part || part->kind != "oled") {
        return std::nullopt;
    }
    return impl_->desk.oled(id);
}

std::optional<ButtonSnapshot> Circuit::button(std::string_view id) const {
    const Part* part = impl_->findPart(id);
    if (!part || (part->kind != "button" && part->kind != "pet_button")) {
        return std::nullopt;
    }
    return impl_->desk.button(id);
}

std::optional<ChronoSnapshot> Circuit::chrono(std::string_view id) const {
    const Part* part = impl_->findPart(id);
    if (!part || part->kind != "chrono_cell") {
        return std::nullopt;
    }
    return impl_->desk.chrono(id);
}

std::optional<PotentiometerSnapshot> Circuit::potentiometer(std::string_view id) const {
    const Part* part = impl_->findPart(id);
    if (!part || part->kind != "pot") {
        return std::nullopt;
    }
    return impl_->desk.potentiometer(id);
}

std::optional<EchoCrystalSnapshot> Circuit::echoCrystal(std::string_view id) const {
    const Part* part = impl_->findPart(id);
    if (!part || part->kind != "echo_crystal") {
        return std::nullopt;
    }
    return impl_->desk.echoCrystal(id);
}

std::optional<PinRef> Circuit::audioPin(std::string_view partId) const {
    const auto found = impl_->audioPins.find(std::string(partId));
    return found == impl_->audioPins.end() ? std::nullopt
                                           : std::optional<PinRef>{found->second};
}

std::vector<float> Circuit::audioSamples(std::string_view partId,
                                        std::size_t maxSamples) const {
    const auto pin = audioPin(partId);
    return pin ? impl_->desk.pinSamples(*pin, maxSamples) : std::vector<float>{};
}

std::optional<Vec3> Circuit::audioPositionMeters(std::string_view partId) const {
    const Part* part = impl_->findPart(partId);
    const Board* board = part ? impl_->findBoard(part->board) : nullptr;
    if (!part || !board ||
        (part->kind != "speaker" && part->kind != "piezo")) {
        return std::nullopt;
    }
    const float soundHeight = part->kind == "speaker" ? 0.118F : 0.1174F;
    Vec3 local = transformPoint(part->transform,
                                {0.0F, soundHeight * kWyrmUnitMeters, 0.0F});
    return transformPoint(board->transform, local);
}

const std::vector<Board>& Circuit::boards() const noexcept {
    return impl_->state.boards;
}

const std::vector<Part>& Circuit::parts() const noexcept {
    return impl_->state.parts;
}

const std::vector<PadBinding>& Circuit::padBindings() const noexcept {
    return impl_->state.padBindings;
}

const std::vector<Connection>& Circuit::connections() const noexcept {
    return impl_->state.connections;
}

const std::vector<SolderPad>& Circuit::solderPads() const noexcept {
    return impl_->state.solderPads;
}

const std::vector<PullSetting>& Circuit::pulls() const noexcept {
    return impl_->state.pulls;
}

}  // namespace bitling::sim
