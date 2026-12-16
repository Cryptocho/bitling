#include "client.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <cstdlib>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

struct TempDirectory {
    explicit TempDirectory(std::filesystem::path value)
        : path(std::move(value)) {}
    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

struct RequestResult {
    bool timedOut = false;
    json value;
};

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::string readRequest(int fd) {
    std::string request;
    std::array<char, 1024> buffer{};
    for (;;) {
        const ssize_t count = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            throw std::runtime_error("client closed before sending its request");
        }
        request.append(buffer.data(), static_cast<std::size_t>(count));
        const std::size_t newline = request.find('\n');
        if (newline != std::string::npos) {
            request.resize(newline);
            return request;
        }
    }
}

bool waitForClientClose(int fd) {
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    for (;;) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            return false;
        }
        auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
            remaining);
        if (timeout < remaining) {
            ++timeout;
        }
        pollfd descriptor{fd, POLLIN | POLLHUP, 0};
        const int ready = ::poll(&descriptor, 1, static_cast<int>(timeout.count()));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready <= 0) {
            return false;
        }
        char byte = 0;
        const ssize_t count = ::recv(fd, &byte, sizeof(byte), 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        return count == 0;
    }
}

void sendResponse(int fd, const std::string& response) {
    std::size_t offset = 0;
    while (offset != response.size()) {
        const ssize_t count = ::send(fd, response.data() + offset,
                                     response.size() - offset, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            throw std::runtime_error("stub failed to send its response");
        }
        offset += static_cast<std::size_t>(count);
    }
}

int acceptClient(int listener) {
    for (;;) {
        const int fd = ::accept(listener, nullptr, nullptr);
        if (fd >= 0 || errno != EINTR) {
            return fd;
        }
    }
}

void runStub(int listener, std::exception_ptr& failure,
             std::array<bool, 2>& clientClosed) {
    try {
        constexpr std::array<std::string_view, 2> timedMethods{
            "workbench.frame", "workbench.command"};
        for (std::size_t index = 0; index < timedMethods.size(); ++index) {
            const int fd = acceptClient(listener);
            if (fd < 0) {
                throw std::runtime_error("stub accept failed");
            }
            const json request = json::parse(readRequest(fd));
            require(request.at("method").get<std::string>() == timedMethods[index],
                    "client sent the wrong timed method");
            clientClosed[index] = waitForClientClose(fd);
            (void)::close(fd);
        }

        const int fd = acceptClient(listener);
        if (fd < 0) {
            throw std::runtime_error("stub accept failed for recovery request");
        }
        const json request = json::parse(readRequest(fd));
        require(request.at("method").get<std::string>() == "workbench.frame",
                "client did not reconnect for a normal frame request");
        sendResponse(fd,
                     R"({"jsonrpc":"2.0","id":3,"result":{"turn":17,"score":9001}})"
                     "\n");
        (void)::close(fd);
    } catch (...) {
        failure = std::current_exception();
    }
}

RequestResult timedRequest(bitling::daemon::Client& client,
                           const json& request) {
    try {
        return {false, client.request(request)};
    } catch (const std::exception& error) {
        return {std::string(error.what()).find("timed out") != std::string::npos,
                json::object()};
    } catch (...) {
        return {false, json::object()};
    }
}

} // namespace

int main() {
    try {
        char directoryTemplate[] = "/tmp/bitling-client-timeout-XXXXXX";
        char* directory = ::mkdtemp(directoryTemplate);
        require(directory != nullptr, "could not create temporary directory");
        TempDirectory temp(directory);
        const std::filesystem::path socketPath = temp.path / "daemon.sock";

        const int listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        require(listener >= 0, "could not create Unix socket");
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const std::string socketName = socketPath.string();
        require(socketName.size() < sizeof(address.sun_path),
                "temporary socket path is too long");
        std::memcpy(address.sun_path, socketName.c_str(), socketName.size() + 1);
        require(::bind(listener, reinterpret_cast<const sockaddr*>(&address),
                       sizeof(address)) == 0,
                "could not bind temporary Unix socket");
        require(::listen(listener, 4) == 0, "could not listen on temporary socket");

        std::exception_ptr serverFailure;
        std::array<bool, 2> clientClosed{};
        std::thread server(runStub, listener, std::ref(serverFailure),
                           std::ref(clientClosed));
        bitling::daemon::Client client(socketPath);

        json frameRequest{{"jsonrpc", "2.0"},
                          {"id", 1},
                          {"method", "workbench.frame"},
                          {"params", {{"gameplay_data", {{"turn", 17}}}}}};
        const json originalFrameRequest = frameRequest;
        const RequestResult frameResult = timedRequest(client, frameRequest);
        const bool frameInputUnchanged = frameRequest == originalFrameRequest;

        json commandRequest{{"jsonrpc", "2.0"},
                            {"id", 2},
                            {"method", "workbench.command"},
                            {"params", {{"type", "button"},
                                        {"gameplay_data", {{"turn", 17}}}}}};
        const json originalCommandRequest = commandRequest;
        const RequestResult commandResult = timedRequest(client, commandRequest);
        const bool commandInputUnchanged = commandRequest == originalCommandRequest;

        json recoveryResponse;
        bool recoverySucceeded = false;
        try {
            recoveryResponse = client.request(
                {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "workbench.frame"}});
            recoverySucceeded = true;
        } catch (...) {
        }

        server.join();
        (void)::close(listener);
        if (serverFailure) {
            std::rethrow_exception(serverFailure);
        }

        require(frameResult.timedOut, "workbench.frame did not time out");
        require(commandResult.timedOut, "workbench.command did not time out");
        require(clientClosed[0] && clientClosed[1],
                "timed-out requests did not close their Unix sockets");
        require(frameInputUnchanged && commandInputUnchanged,
                "a timed-out request changed caller gameplay data");
        require(recoverySucceeded && recoveryResponse == json{{"turn", 17},
                                                              {"score", 9001}},
                "Client did not recover for the normal response");

        std::cout << "client timeout checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "client timeout test failed: " << error.what() << '\n';
        return 1;
    }
}
