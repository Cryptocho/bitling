#include "rsp_listener.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <sys/socket.h>
#include <poll.h>
#include <netinet/in.h>
#include <unistd.h>
#include <utility>

namespace bitling::daemon {

RspListener::RspListener(bitling::RspCallbacks callbacks, std::uint16_t port)
    : callbacks_(std::move(callbacks)), requestedPort_(port) {}

RspListener::~RspListener() {
    stop();
}

void RspListener::start() {
    if (thread_.joinable()) {
        throw std::logic_error("RSP listener already started");
    }
    listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener_ < 0) {
        throw std::runtime_error("RSP socket: " + std::string(std::strerror(errno)));
    }
    int reuseAddress = 1;
    (void)::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &reuseAddress,
                       sizeof(reuseAddress));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(requestedPort_);
    if (::bind(listener_, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) < 0) {
        const int error = errno;
        ::close(listener_);
        listener_ = -1;
        throw std::runtime_error("RSP bind: " + std::string(std::strerror(error)));
    }
    if (::listen(listener_, 1) < 0) {
        const int error = errno;
        ::close(listener_);
        listener_ = -1;
        throw std::runtime_error("RSP listen: " + std::string(std::strerror(error)));
    }
    socklen_t length = sizeof(address);
    if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) < 0) {
        const int error = errno;
        ::close(listener_);
        listener_ = -1;
        throw std::runtime_error("RSP getsockname: " +
                                 std::string(std::strerror(error)));
    }
    boundPort_ = ntohs(address.sin_port);
    stopping_.store(false);
    try {
        thread_ = std::thread(&RspListener::acceptLoop, this);
    } catch (...) {
        ::close(listener_);
        listener_ = -1;
        throw;
    }
}

void RspListener::stop() {
    if (!thread_.joinable()) {
        return;
    }
    stopping_.store(true);
    const int client = activeClient_.load();
    if (client >= 0) {
        ::shutdown(client, SHUT_RDWR);
    }
    const int listener = listener_;
    thread_.join();
    if (listener >= 0) {
        ::close(listener);
    }
    listener_ = -1;
}

std::uint16_t RspListener::port() const noexcept {
    return boundPort_;
}

void RspListener::acceptLoop() {
    const int listener = listener_;
    while (!stopping_.load()) {
        pollfd event{listener, POLLIN, 0};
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
        const int client =
            ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (stopping_.load() || errno == EBADF || errno == EINVAL) {
                break;
            }
            continue;
        }
        if (stopping_.load()) {
            ::close(client);
            break;
        }
        activeClient_.store(client);
        if (stopping_.load()) {
            ::shutdown(client, SHUT_RDWR);
        }
        bitling::RspServer server(callbacks_);
        try {
            server.run(client);
        } catch (...) {
            // A disconnected or malformed RSP session must not stop its listener.
        }
        activeClient_.store(-1);
        ::close(client);
    }
}

} // namespace bitling::daemon
