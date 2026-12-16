#pragma once

#include <nlohmann/json.hpp>

#include <filesystem>

namespace bitling::daemon {

// A small Unix-domain IPC client shared by the CLI and in-process clients.
// Requests use one JSON-RPC 2.0 object per newline-delimited connection.
class Client {
public:
    explicit Client(std::filesystem::path socketPath);

    // Workbench frame and command requests have a bounded deadline.
    nlohmann::json request(const nlohmann::json& request) const;
    bool isConnected() const noexcept;

private:
    std::filesystem::path socketPath_;
};

} // namespace bitling::daemon
