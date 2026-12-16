#include "client.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace bitling::daemon {
namespace {

constexpr std::size_t kMaxMessageBytes = 64 * 1024 * 1024;

int connectTo(const std::filesystem::path& path) {
    const std::string socketPath = path.string();
    sockaddr_un address{};
    if (socketPath.size() >= sizeof(address.sun_path)) {
        throw std::invalid_argument("Unix socket path is too long");
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        throw std::runtime_error("socket: " + std::string(std::strerror(errno)));
    }

    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, socketPath.c_str(), socketPath.size() + 1);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) < 0) {
        const int error = errno;
        ::close(fd);
        throw std::runtime_error("connect " + socketPath + ": " +
                                 std::strerror(error));
    }
    return fd;
}

void writeAll(int fd, const char* data, std::size_t size) {
    while (size != 0) {
        const ssize_t written = ::send(fd, data, size, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            throw std::runtime_error("write IPC request failed");
        }
        data += written;
        size -= static_cast<std::size_t>(written);
    }
}

} // namespace

Client::Client(std::filesystem::path socketPath)
    : socketPath_(std::move(socketPath)) {}

nlohmann::json Client::request(const nlohmann::json& requestValue) const {
    const int fd = connectTo(socketPath_);
    try {
        const std::string payload = requestValue.dump() + "\n";
        if (payload.size() > kMaxMessageBytes) {
            throw std::runtime_error("IPC request exceeds size limit");
        }
        writeAll(fd, payload.data(), payload.size());

        std::string response;
        std::array<char, 4096> buffer{};
        for (;;) {
            const ssize_t count = ::read(fd, buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count < 0) {
                throw std::runtime_error("read IPC response failed");
            }
            if (count == 0) {
                break;
            }
            response.append(buffer.data(), static_cast<std::size_t>(count));
            if (response.size() > kMaxMessageBytes) {
                throw std::runtime_error("IPC response exceeds size limit");
            }
            if (response.find('\n') != std::string::npos) {
                break;
            }
        }
        const std::size_t newline = response.find('\n');
        if (newline != std::string::npos) {
            response.resize(newline);
        }
        if (response.empty()) {
            throw std::runtime_error("daemon closed without an IPC response");
        }
        const nlohmann::json result = nlohmann::json::parse(response);
        if (result.contains("error")) {
            const auto& error = result.at("error");
            throw std::runtime_error(error.value("message", "IPC request failed"));
        }
        const nlohmann::json value =
            result.value("result", nlohmann::json::object());
        ::close(fd);
        return value;
    } catch (...) {
        ::close(fd);
        throw;
    }
}

bool Client::isConnected() const noexcept {
    try {
        const int fd = connectTo(socketPath_);
        ::close(fd);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace bitling::daemon
