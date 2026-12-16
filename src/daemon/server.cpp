#include "workspace.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace bitling::daemon {
namespace {

constexpr std::size_t kMaxRequestBytes = 64 * 1024 * 1024;

bool writeAll(int fd, const char* data, std::size_t size) {
    while (size != 0) {
        const ssize_t count = ::send(fd, data, size, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        data += count;
        size -= static_cast<std::size_t>(count);
    }
    return true;
}

} // namespace

IpcServer::IpcServer(Workspace& workspace, std::filesystem::path socketPath)
    : workspace_(workspace), socketPath_(std::move(socketPath)) {}

IpcServer::~IpcServer() {
    stop();
}

void IpcServer::start() {
    if (thread_.joinable()) {
        throw std::logic_error("IPC server already started");
    }
    const std::string path = socketPath_.string();
    sockaddr_un address{};
    if (path.size() >= sizeof(address.sun_path)) {
        throw std::invalid_argument("Unix socket path is too long");
    }
    if (!socketPath_.parent_path().empty()) {
        std::filesystem::create_directories(socketPath_.parent_path());
    }
    struct stat existing {};
    if (::lstat(path.c_str(), &existing) == 0) {
        if (!S_ISSOCK(existing.st_mode)) {
            throw std::runtime_error("refusing to replace non-socket path: " + path);
        }
        const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (probe < 0) {
            throw std::runtime_error("socket probe: " +
                                     std::string(std::strerror(errno)));
        }
        sockaddr_un oldAddress{};
        oldAddress.sun_family = AF_UNIX;
        std::memcpy(oldAddress.sun_path, path.c_str(), path.size() + 1);
        const int connected =
            ::connect(probe, reinterpret_cast<const sockaddr*>(&oldAddress),
                      sizeof(oldAddress));
        const int connectError = errno;
        ::close(probe);
        if (connected == 0) {
            throw std::runtime_error("daemon already listening on " + path);
        }
        if (connectError != ECONNREFUSED && connectError != ENOENT) {
            throw std::runtime_error("cannot verify existing socket: " +
                                     std::string(std::strerror(connectError)));
        }
        if (::unlink(path.c_str()) < 0) {
            throw std::runtime_error("cannot remove stale IPC socket: " +
                                     std::string(std::strerror(errno)));
        }
    } else if (errno != ENOENT) {
        throw std::runtime_error("cannot inspect IPC socket path: " +
                                 std::string(std::strerror(errno)));
    }

    listenFd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listenFd_ < 0) {
        throw std::runtime_error("socket: " + std::string(std::strerror(errno)));
    }
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (::bind(listenFd_, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) < 0) {
        const int error = errno;
        ::close(listenFd_);
        listenFd_ = -1;
        throw std::runtime_error("bind " + path + ": " + std::strerror(error));
    }
    if (::chmod(path.c_str(), S_IRUSR | S_IWUSR) < 0) {
        const int error = errno;
        ::close(listenFd_);
        listenFd_ = -1;
        ::unlink(path.c_str());
        throw std::runtime_error("chmod IPC socket: " + std::string(std::strerror(error)));
    }
    if (::listen(listenFd_, 16) < 0) {
        const int error = errno;
        ::close(listenFd_);
        listenFd_ = -1;
        ::unlink(path.c_str());
        throw std::runtime_error("listen: " + std::string(std::strerror(error)));
    }
    stopping_.store(false);
    try {
        thread_ = std::thread(&IpcServer::acceptLoop, this);
    } catch (...) {
        ::close(listenFd_);
        listenFd_ = -1;
        ::unlink(path.c_str());
        throw;
    }
}

void IpcServer::stop() {
    if (!thread_.joinable()) {
        return;
    }
    stopping_.store(true);
    const int client = activeClient_.load();
    if (client >= 0) {
        ::shutdown(client, SHUT_RDWR);
    }
    thread_.join();
    if (listenFd_ >= 0) {
        ::close(listenFd_);
    }
    listenFd_ = -1;
    ::unlink(socketPath_.c_str());
}

std::filesystem::path IpcServer::socketPath() const {
    return socketPath_;
}

void IpcServer::acceptLoop() {
    const int listenFd = listenFd_;
    while (!stopping_.load()) {
        pollfd event{listenFd, POLLIN, 0};
        const int ready = ::poll(&event, 1, 100);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready == 0) {
            continue;
        }
        if (stopping_.load()) {
            break;
        }
        if ((event.revents & POLLIN) == 0) {
            continue;
        }
        const int fd = ::accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (stopping_.load() || errno == EBADF || errno == EINVAL) {
                break;
            }
            continue;
        }
        if (stopping_.load()) {
            ::close(fd);
            break;
        }
        activeClient_.store(fd);
        if (stopping_.load()) {
            ::shutdown(fd, SHUT_RDWR);
        }
        const bool shutdownAfterReply = serve(fd);
        activeClient_.store(-1);
        ::close(fd);
        if (shutdownAfterReply) {
            workspace_.requestShutdown();
        }
    }
}

bool IpcServer::serve(int fd) {
    const timeval timeout{5, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    std::string request;
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t count = ::read(fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            break;
        }
        request.append(buffer.data(), static_cast<std::size_t>(count));
        if (request.size() > kMaxRequestBytes) {
            const std::string response =
                R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"request exceeds size limit"}})" "\n";
            (void)writeAll(fd, response.data(), response.size());
            return false;
        }
        if (request.find('\n') != std::string::npos) {
            break;
        }
    }

    const std::size_t newline = request.find('\n');
    if (newline != std::string::npos) {
        request.resize(newline);
    }
    try {
        const auto decoded = nlohmann::json::parse(request);
        const std::string response = workspace_.dispatch(decoded).dump() + "\n";
        if (!writeAll(fd, response.data(), response.size())) {
            return false;
        }
        return decoded.value("method", std::string{}) == "shutdown";
    } catch (const std::exception& error) {
        const nlohmann::json response{
            {"jsonrpc", "2.0"},
            {"id", nullptr},
            {"error", {{"code", -32700}, {"message", error.what()}}},
        };
        const std::string text = response.dump() + "\n";
        (void)writeAll(fd, text.data(), text.size());
        return false;
    }
}

} // namespace bitling::daemon
