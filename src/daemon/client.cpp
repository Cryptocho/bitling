#include "client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace bitling::daemon {
namespace {

constexpr std::size_t kMaxMessageBytes = 64 * 1024 * 1024;
constexpr auto kWorkbenchRequestTimeout = std::chrono::seconds(1);

using Deadline = std::optional<std::chrono::steady_clock::time_point>;

void checkDeadline(const Deadline& deadline, const char* operation) {
    if (deadline && std::chrono::steady_clock::now() >= *deadline) {
        throw std::runtime_error(std::string("IPC request timed out during ") +
                                 operation);
    }
}

void waitFor(int fd, short events, const Deadline& deadline,
             const char* operation) {
    if (!deadline) {
        return;
    }

    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = *deadline - now;
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            throw std::runtime_error(std::string("IPC request timed out during ") +
                                     operation);
        }
        auto milliseconds =
            std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
        if (milliseconds < remaining) {
            ++milliseconds;
        }
        const auto bounded = std::min<std::int64_t>(
            milliseconds.count(), std::numeric_limits<int>::max());

        pollfd descriptor{fd, events, 0};
        const int result = ::poll(&descriptor, 1, static_cast<int>(bounded));
        if (result > 0) {
            return;
        }
        if (result == 0) {
            checkDeadline(deadline, operation);
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        throw std::runtime_error(std::string("poll IPC ") + operation +
                                 " failed: " + std::strerror(errno));
    }
}

int connectTo(const std::filesystem::path& path, const Deadline& deadline) {
    const std::string socketPath = path.string();
    sockaddr_un address{};
    if (socketPath.size() >= sizeof(address.sun_path)) {
        throw std::invalid_argument("Unix socket path is too long");
    }

    const int flags = SOCK_STREAM | SOCK_CLOEXEC |
                      (deadline ? SOCK_NONBLOCK : 0);
    const int fd = ::socket(AF_UNIX, flags, 0);
    if (fd < 0) {
        throw std::runtime_error("socket: " + std::string(std::strerror(errno)));
    }

    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, socketPath.c_str(), socketPath.size() + 1);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) < 0) {
        const int error = errno;
        if (deadline && (error == EINPROGRESS || error == EALREADY ||
                         error == EAGAIN || error == EINTR)) {
            try {
                waitFor(fd, POLLOUT, deadline, "connect");
                int connectError = 0;
                socklen_t length = sizeof(connectError);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &connectError,
                                 &length) < 0) {
                    throw std::runtime_error(
                        "getsockopt IPC connect failed: " +
                        std::string(std::strerror(errno)));
                }
                if (connectError == 0 || connectError == EISCONN) {
                    checkDeadline(deadline, "connect");
                    return fd;
                }
                throw std::runtime_error("connect " + socketPath + ": " +
                                         std::strerror(connectError));
            } catch (...) {
                ::close(fd);
                throw;
            }
        }
        ::close(fd);
        throw std::runtime_error("connect " + socketPath + ": " +
                                 std::strerror(error));
    }
    try {
        checkDeadline(deadline, "connect");
    } catch (...) {
        ::close(fd);
        throw;
    }
    return fd;
}

void writeAll(int fd, const char* data, std::size_t size,
              const Deadline& deadline) {
    while (size != 0) {
        checkDeadline(deadline, "send");
        const ssize_t written = ::send(fd, data, size, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && deadline &&
            (errno == EAGAIN || errno == EWOULDBLOCK)) {
            waitFor(fd, POLLOUT, deadline, "send");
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
    Deadline deadline;
    if (requestValue.is_object() && requestValue.contains("method") &&
        requestValue.at("method").is_string()) {
        const std::string& method =
            requestValue.at("method").get_ref<const std::string&>();
        if (method == "workbench.frame" || method == "workbench.command") {
            deadline = std::chrono::steady_clock::now() +
                       kWorkbenchRequestTimeout;
        }
    }

    const int fd = connectTo(socketPath_, deadline);
    try {
        const std::string payload = requestValue.dump() + "\n";
        if (payload.size() > kMaxMessageBytes) {
            throw std::runtime_error("IPC request exceeds size limit");
        }
        writeAll(fd, payload.data(), payload.size(), deadline);

        std::string response;
        std::array<char, 4096> buffer{};
        std::size_t newline = std::string::npos;
        for (;;) {
            checkDeadline(deadline, "receive");
            const ssize_t count = ::recv(fd, buffer.data(), buffer.size(), 0);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count < 0 && deadline &&
                (errno == EAGAIN || errno == EWOULDBLOCK)) {
                waitFor(fd, POLLIN, deadline, "receive");
                continue;
            }
            if (count < 0) {
                throw std::runtime_error("read IPC response failed");
            }
            if (count == 0) {
                break;
            }
            const std::size_t previousSize = response.size();
            response.append(buffer.data(), static_cast<std::size_t>(count));
            if (response.size() > kMaxMessageBytes) {
                throw std::runtime_error("IPC response exceeds size limit");
            }
            newline = response.find('\n', previousSize);
            if (newline != std::string::npos) {
                break;
            }
        }
        checkDeadline(deadline, "receive");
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
        const int fd = connectTo(socketPath_, std::nullopt);
        ::close(fd);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace bitling::daemon
