#pragma once

#include "sim/circuit.hpp"

#include <nlohmann/json.hpp>

namespace bitling::daemon {

[[nodiscard]] nlohmann::json layoutToJson(const sim::Layout& layout);
[[nodiscard]] sim::Layout layoutFromJson(const nlohmann::json& value);

namespace json_detail {
[[nodiscard]] nlohmann::json serializePad(const sim::Pad& value);
[[nodiscard]] sim::Pad deserializePad(const nlohmann::json& value);
[[nodiscard]] nlohmann::json serializePinRef(const PinRef& value);
[[nodiscard]] PinRef deserializePinRef(const nlohmann::json& value);
[[nodiscard]] nlohmann::json serializeTransform(const sim::Transform& value);
[[nodiscard]] sim::Transform deserializeTransform(const nlohmann::json& value);
[[nodiscard]] nlohmann::json serializeBoard(const sim::Board& value);
[[nodiscard]] sim::Board deserializeBoard(const nlohmann::json& value);
} // namespace json_detail

} // namespace bitling::daemon
