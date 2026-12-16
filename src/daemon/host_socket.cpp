#include "host_socket.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace bitling::daemon {
namespace {

[[noreturn]] void throwSocketError(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

void setNonblockingCloseOnExec(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        throwSocketError("fcntl O_NONBLOCK");
    }
    const int descriptorFlags = ::fcntl(fd, F_GETFD, 0);
    if (descriptorFlags < 0 ||
        ::fcntl(fd, F_SETFD, descriptorFlags | FD_CLOEXEC) < 0) {
        throwSocketError("fcntl FD_CLOEXEC");
    }
}

class ByteQueue {
public:
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t available() const noexcept {
        return bytes_.size() - size_;
    }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

    void push(const std::uint8_t* bytes, std::size_t count) noexcept {
        const std::size_t tail = (head_ + size_) % bytes_.size();
        const std::size_t first = std::min(count, bytes_.size() - tail);
        std::copy_n(bytes, first, bytes_.begin() +
                                     static_cast<std::ptrdiff_t>(tail));
        std::copy_n(bytes + first, count - first, bytes_.begin());
        size_ += count;
    }

    [[nodiscard]] std::size_t front(const std::uint8_t*& bytes,
                                    std::size_t limit) const noexcept {
        bytes = bytes_.data() + head_;
        return std::min({size_, bytes_.size() - head_, limit});
    }

    void pop(std::size_t count) noexcept {
        head_ = (head_ + count) % bytes_.size();
        size_ -= count;
    }

    bool pop(std::uint8_t& byte) noexcept {
        if (empty()) {
            return false;
        }
        byte = bytes_[head_];
        pop(1);
        return true;
    }

    void clear() noexcept {
        head_ = 0;
        size_ = 0;
    }

private:
    std::array<std::uint8_t, HostSocket::kQueueCapacity> bytes_{};
    std::size_t head_ = 0;
    std::size_t size_ = 0;
};

} // namespace

struct HostSocket::Impl {
    explicit Impl(std::string_view endpoint) {
        try {
            open(endpoint);
        } catch (...) {
            cleanup();
            throw;
        }
    }

    ~Impl() { cleanup(); }

    void open(std::string_view endpoint) {
        if (endpoint.starts_with("unix:")) {
            openUnix(endpoint.substr(5));
            return;
        }
        constexpr std::string_view tcpPrefix = "tcp:127.0.0.1:";
        if (endpoint.starts_with(tcpPrefix)) {
            openTcp(endpoint.substr(tcpPrefix.size()));
            return;
        }
        throw std::invalid_argument(
            "host_socket endpoint must be unix:/absolute/path or "
            "tcp:127.0.0.1:<port>");
    }

    void openUnix(std::string_view path) {
        if (path.empty() || path.front() != '/' ||
            path.find('\0') != std::string_view::npos ||
            path.size() >= sizeof(sockaddr_un::sun_path)) {
            throw std::invalid_argument(
                "host_socket Unix path must be a short absolute path");
        }
        unixPath.assign(path);
        struct stat existing {};
        if (::lstat(unixPath.c_str(), &existing) == 0) {
            throw std::runtime_error(
                "refusing to replace an existing host_socket path: " +
                unixPath);
        }
        if (errno != ENOENT) {
            throwSocketError("lstat host_socket path");
        }

        listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener < 0) {
            throwSocketError("socket AF_UNIX");
        }
        setNonblockingCloseOnExec(listener);

        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, unixPath.c_str(), unixPath.size() + 1);
        if (::bind(listener, reinterpret_cast<const sockaddr*>(&address),
                   sizeof(address)) < 0) {
            throwSocketError("bind host_socket Unix path");
        }
        recordUnixPath();
        if (::chmod(unixPath.c_str(), S_IRUSR | S_IWUSR) < 0) {
            throwSocketError("chmod host_socket Unix path");
        }
        verifyUnixPath();
        if (::listen(listener, 1) < 0) {
            throwSocketError("listen host_socket Unix path");
        }
    }

    void openTcp(std::string_view portText) {
        unsigned port = 0;
        if (portText.empty()) {
            throw std::invalid_argument("host_socket TCP port is required");
        }
        const auto parsed = std::from_chars(portText.data(),
                                            portText.data() + portText.size(),
                                            port);
        if (parsed.ec != std::errc{} ||
            parsed.ptr != portText.data() + portText.size() || port > 65535U) {
            throw std::invalid_argument("invalid host_socket TCP port");
        }

        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) {
            throwSocketError("socket AF_INET");
        }
        setNonblockingCloseOnExec(listener);
        const int reuse = 1;
        if (::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse,
                         sizeof(reuse)) < 0) {
            throwSocketError("setsockopt SO_REUSEADDR");
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<std::uint16_t>(port));
        if (::bind(listener, reinterpret_cast<const sockaddr*>(&address),
                   sizeof(address)) < 0) {
            throwSocketError("bind host_socket loopback");
        }
        if (::listen(listener, 1) < 0) {
            throwSocketError("listen host_socket loopback");
        }
        socklen_t addressSize = sizeof(address);
        if (::getsockname(listener, reinterpret_cast<sockaddr*>(&address),
                          &addressSize) < 0) {
            throwSocketError("getsockname host_socket loopback");
        }
        boundPort = ntohs(address.sin_port);
    }

    void recordUnixPath() {
        struct stat status {};
        if (::lstat(unixPath.c_str(), &status) < 0) {
            throwSocketError("lstat bound host_socket path");
        }
        if (!S_ISSOCK(status.st_mode)) {
            throw std::runtime_error("host_socket path is not a socket: " +
                                     unixPath);
        }
        unixDevice = status.st_dev;
        unixInode = status.st_ino;
        ownsUnixPath = true;
    }

    void verifyUnixPath() const {
        struct stat status {};
        if (::lstat(unixPath.c_str(), &status) < 0 ||
            !S_ISSOCK(status.st_mode) || status.st_dev != unixDevice ||
            status.st_ino != unixInode) {
            throw std::runtime_error(
                "host_socket path changed while being created: " + unixPath);
        }
    }

    void cleanup() noexcept {
        if (peer >= 0) {
            ::close(peer);
            peer = -1;
        }
        if (listener >= 0) {
            ::close(listener);
            listener = -1;
        }
        if (ownsUnixPath) {
            struct stat status {};
            if (::lstat(unixPath.c_str(), &status) == 0 &&
                S_ISSOCK(status.st_mode) && status.st_dev == unixDevice &&
                status.st_ino == unixInode) {
                (void)::unlink(unixPath.c_str());
            }
            ownsUnixPath = false;
        }
    }

    void disconnectPeer() noexcept {
        if (peer >= 0) {
            ::close(peer);
            peer = -1;
        }
        // Never send one client's queued data to a later connection.
        tx.clear();
    }

    void acceptPeer() noexcept {
        if (peer >= 0 || listener < 0) {
            return;
        }
        sockaddr_storage address{};
        socklen_t addressSize = sizeof(address);
        const int accepted = ::accept(listener,
                                      reinterpret_cast<sockaddr*>(&address),
                                      &addressSize);
        if (accepted < 0) {
            return;
        }
        if (address.ss_family == AF_INET &&
            reinterpret_cast<const sockaddr_in*>(&address)->sin_addr.s_addr !=
                htonl(INADDR_LOOPBACK)) {
            ::close(accepted);
            return;
        }
        try {
            setNonblockingCloseOnExec(accepted);
        } catch (...) {
            ::close(accepted);
            return;
        }
        peer = accepted;
    }

    void pump() noexcept {
        acceptPeer();
        if (peer < 0) {
            return;
        }

        if (rx.available() != 0) {
            std::array<std::uint8_t, HostSocket::kPumpByteLimit> incoming{};
            const std::size_t capacity =
                std::min(rx.available(), incoming.size());
            const ssize_t count = ::recv(peer, incoming.data(), capacity, 0);
            if (count > 0) {
                rx.push(incoming.data(), static_cast<std::size_t>(count));
            } else if (count == 0) {
                disconnectPeer();
                return;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK &&
                       errno != EINTR) {
                disconnectPeer();
                return;
            }
        }

        if (tx.empty()) {
            return;
        }
        const std::uint8_t* outgoing = nullptr;
        const std::size_t count = tx.front(outgoing,
                                           HostSocket::kPumpByteLimit);
        const ssize_t sent = ::send(peer, outgoing, count, MSG_NOSIGNAL);
        if (sent > 0) {
            tx.pop(static_cast<std::size_t>(sent));
        } else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                   errno != EINTR) {
            disconnectPeer();
        }
    }

    bool enqueueTx(std::uint8_t byte) noexcept {
        if (peer < 0 || tx.available() == 0) {
            return false;
        }
        tx.push(&byte, 1);
        return true;
    }

    bool dequeueRx(std::uint8_t& byte) noexcept { return rx.pop(byte); }

    int listener = -1;
    int peer = -1;
    std::string unixPath;
    dev_t unixDevice = 0;
    ino_t unixInode = 0;
    bool ownsUnixPath = false;
    std::uint16_t boundPort = 0;
    ByteQueue rx;
    ByteQueue tx;
};

HostSocket::HostSocket(std::string_view endpoint)
    : impl_(std::make_unique<Impl>(endpoint)) {}

HostSocket::~HostSocket() = default;

void HostSocket::pump() noexcept { impl_->pump(); }

bool HostSocket::enqueueTx(std::uint8_t byte) noexcept {
    return impl_->enqueueTx(byte);
}

bool HostSocket::dequeueRx(std::uint8_t& byte) noexcept {
    return impl_->dequeueRx(byte);
}

std::uint16_t HostSocket::localPort() const noexcept {
    return impl_->boundPort;
}

} // namespace bitling::daemon
