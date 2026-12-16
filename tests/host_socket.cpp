#include "daemon/host_socket.hpp"
#include "sim/desk.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

using namespace bitling;
using bitling::daemon::HostSocket;
using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class TempDirectory {
public:
    TempDirectory() {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "bitling-host-socket-XXXXXX")
                .string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        char* created = ::mkdtemp(name.data());
        if (created == nullptr) {
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        }
        path_ = created;
    }

    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

class Socket {
public:
    explicit Socket(int fd) : fd_(fd) {
        if (fd_ < 0) {
            throw std::system_error(errno, std::generic_category(), "socket");
        }
        timeval timeout{};
        timeout.tv_sec = 2;
        if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout)) < 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "setsockopt SO_RCVTIMEO");
        }
    }

    ~Socket() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&&) = delete;

    int get() const noexcept { return fd_; }
    void close() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_;
};

Socket connectUnix(const std::filesystem::path& path) {
    Socket client(::socket(AF_UNIX, SOCK_STREAM, 0));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::string name = path.string();
    require(name.size() < sizeof(address.sun_path), "test Unix path too long");
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) < 0) {
        throw std::system_error(errno, std::generic_category(),
                                "connect Unix test client");
    }
    return client;
}

Socket connectLoopback(std::uint16_t port) {
    Socket client(::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(client.get(), reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) < 0) {
        throw std::system_error(errno, std::generic_category(),
                                "connect loopback test client");
    }
    return client;
}

void sendAll(int fd, const std::uint8_t* bytes, std::size_t size) {
    while (size != 0) {
        const ssize_t sent = ::send(fd, bytes, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent <= 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "send test bytes");
        }
        bytes += sent;
        size -= static_cast<std::size_t>(sent);
    }
}

std::vector<std::uint8_t> receiveExact(int fd, std::size_t size) {
    std::vector<std::uint8_t> bytes(size);
    std::size_t offset = 0;
    while (offset != size) {
        const ssize_t count = ::recv(fd, bytes.data() + offset, size - offset, 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "receive test bytes");
        }
        offset += static_cast<std::size_t>(count);
    }
    return bytes;
}

std::uint32_t encodeI(int immediate, unsigned rs1, unsigned funct3,
                      unsigned rd, unsigned opcode) {
    return ((static_cast<std::uint32_t>(immediate) & 0xfffU) << 20) |
           (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode;
}

std::uint32_t encodeS(int immediate, unsigned rs1, unsigned rs2,
                      unsigned funct3) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0xfffU;
    return ((value >> 5) << 25) | (rs2 << 20) | (rs1 << 15) |
           (funct3 << 12) | ((value & 0x1fU) << 7) | 0x23U;
}

std::uint32_t encodeB(int immediate, unsigned rs1, unsigned rs2,
                      unsigned funct3) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0x1fffU;
    return (((value >> 12) & 1U) << 31) |
           (((value >> 5) & 0x3fU) << 25) | (rs2 << 20) | (rs1 << 15) |
           (funct3 << 12) | (((value >> 1) & 0xfU) << 8) |
           (((value >> 11) & 1U) << 7) | 0x63U;
}

std::uint32_t encodeJ(int immediate, unsigned rd) {
    const std::uint32_t value =
        static_cast<std::uint32_t>(immediate) & 0x1fffffU;
    return (((value >> 20) & 1U) << 31) |
           (((value >> 1) & 0x3ffU) << 21) |
           (((value >> 11) & 1U) << 20) | (((value >> 12) & 0xffU) << 12) |
           (rd << 7) | 0x6fU;
}

std::vector<std::uint8_t> image(const std::array<std::uint32_t, 10>& words) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(words.size() * 4);
    for (std::uint32_t word : words) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<std::uint8_t>(word >> shift));
        }
    }
    return bytes;
}

void testExplicitOptInAndPathOwnership(const std::filesystem::path& directory) {
    const std::array<std::string, 6> denied{
        "", "unix:relative.sock", "tcp:0.0.0.0:9999", "tcp:localhost:9999",
        "tcp:192.0.2.1:9999", "tcp:[::1]:9999"};
    for (const std::string& endpoint : denied) {
        bool rejected = false;
        try {
            HostSocket socket(endpoint);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "disabled or non-local host_socket endpoint was accepted");
    }

    const auto occupiedPath = directory / "keep-me";
    {
        std::ofstream file(occupiedPath);
        file << "unrelated";
    }
    bool rejected = false;
    try {
        HostSocket socket("unix:" + occupiedPath.string());
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "host_socket replaced an unrelated existing path");
    std::ifstream file(occupiedPath);
    std::string contents;
    file >> contents;
    require(contents == "unrelated", "existing path was modified");
}

void testUnixSocketUsesWireableUart(const std::filesystem::path& directory) {
    const auto path = directory / "uart.sock";
    {
        HostSocket socket("unix:" + path.string());
        require(std::filesystem::exists(path), "Unix listener was not created");
        struct stat status {};
        require(::lstat(path.c_str(), &status) == 0 &&
                    (status.st_mode & 0777) == 0600,
                "Unix socket permissions are not private");
        Socket client = connectUnix(path);
        socket.pump(); // Accept the explicitly connected local client.

        Desk desk;
        const std::string board = desk.addBoard("echo", Chip::M0);
        const std::string bridge = desk.addUartBridge("host_socket_uart");
        desk.connect({bridge, Pin::Tx}, {board, Pin::Uart0Rx});
        desk.connect({board, Pin::Uart0Tx}, {bridge, Pin::Rx});
        const std::array<std::uint32_t, 10> echoFirmware{
            0x400020b7U,                         // UART0 base
            0x00002137U,                         // baud divisor base
            encodeI(0x580, 2, 0, 2, 0x13),      // addi x2,x2,9600
            encodeS(0, 1, 2, 2),                // configure baud
            encodeI(8, 1, 2, 3, 0x03),          // poll UART status
            encodeI(2, 3, 7, 3, 0x13),          // test RX_AVAILABLE
            encodeB(-8, 3, 0, 0),              // wait for input
            encodeI(12, 1, 2, 4, 0x03),         // pop UART RX
            encodeS(4, 1, 4, 2),                // write UART TX
            encodeJ(-20, 0),                    // repeat
        };
        desk.flash(board, image(echoFirmware));
        desk.setUartBridgeRxCallback(bridge, [&socket](std::uint8_t byte) {
            (void)socket.enqueueTx(byte);
        });

        constexpr std::uint8_t incoming = 'Q';
        sendAll(client.get(), &incoming, 1);
        socket.pump();
        std::uint8_t received = 0;
        require(socket.dequeueRx(received) && received == incoming,
                "Unix peer byte did not reach the host UART ingress queue");
        require(desk.enqueueUartBridgeTx(bridge, received),
                "wireable UART bridge rejected host byte");
        desk.step(8);
        socket.pump();
        const auto echoed = receiveExact(client.get(), 1);
        require(echoed[0] == incoming,
                "guest UART output did not return to the Unix peer");
    }
    require(!std::filesystem::exists(path),
            "host_socket did not remove its own Unix endpoint");
}

void testLoopbackTrafficAndDisconnect() {
    HostSocket socket("tcp:127.0.0.1:0");
    require(socket.localPort() != 0, "loopback TCP listener has no bound port");
    Socket first = connectLoopback(socket.localPort());
    socket.pump();

    constexpr std::array<std::uint8_t, 3> inbound{0x00, 0x41, 0xff};
    sendAll(first.get(), inbound.data(), inbound.size());
    socket.pump();
    for (const std::uint8_t expected : inbound) {
        std::uint8_t received = 0;
        require(socket.dequeueRx(received) && received == expected,
                "loopback TCP ingress changed byte order or value");
    }

    constexpr std::array<std::uint8_t, 2> outbound{0x7e, 0x00};
    for (const std::uint8_t byte : outbound) {
        require(socket.enqueueTx(byte), "loopback peer rejected queued output");
    }
    socket.pump();
    require(receiveExact(first.get(), outbound.size()) ==
                std::vector<std::uint8_t>(outbound.begin(), outbound.end()),
            "loopback TCP egress changed byte order or value");

    first.close();
    socket.pump();
    require(!socket.enqueueTx(0x33),
            "disconnected peer still accepted outgoing bytes");

    Socket second = connectLoopback(socket.localPort());
    socket.pump();
    constexpr std::uint8_t marker = 0x5a;
    sendAll(second.get(), &marker, 1);
    socket.pump();
    std::uint8_t received = 0;
    require(socket.dequeueRx(received) && received == marker,
            "reconnected peer did not reach host_socket");
    require(socket.enqueueTx(marker), "reconnected peer could not receive output");
    socket.pump();
    require(receiveExact(second.get(), 1) == std::vector<std::uint8_t>{marker},
            "reconnected peer did not receive output");
}

void testBoundedQueues() {
    HostSocket socket("tcp:127.0.0.1:0");
    Socket client = connectLoopback(socket.localPort());
    socket.pump();

    std::vector<std::uint8_t> inbound(2 * HostSocket::kQueueCapacity);
    for (std::size_t i = 0; i < inbound.size(); ++i) {
        inbound[i] = static_cast<std::uint8_t>((i * 37U) % 251U);
    }
    sendAll(client.get(), inbound.data(), inbound.size());
    constexpr std::size_t pumpPasses =
        2 * HostSocket::kQueueCapacity / HostSocket::kPumpByteLimit + 16;
    for (std::size_t i = 0; i < pumpPasses; ++i) {
        socket.pump();
    }

    std::uint8_t byte = 0;
    for (std::size_t i = 0; i < HostSocket::kQueueCapacity; ++i) {
        require(socket.dequeueRx(byte) && byte == inbound[i],
                "bounded ingress queue lost or reordered data");
    }
    require(!socket.dequeueRx(byte),
            "bounded ingress queue exposed more than its capacity");

    for (std::size_t i = 0; i < pumpPasses; ++i) {
        socket.pump();
    }
    for (std::size_t i = HostSocket::kQueueCapacity;
         i < inbound.size(); ++i) {
        require(socket.dequeueRx(byte) && byte == inbound[i],
                "full ingress queue failed to apply socket backpressure");
    }
    require(!socket.dequeueRx(byte),
            "ingress queue retained bytes beyond the bounded test payload");

    for (std::size_t i = 0; i < HostSocket::kQueueCapacity; ++i) {
        require(socket.enqueueTx(static_cast<std::uint8_t>(i % 256U)),
                "bounded egress queue filled too early");
    }
    require(!socket.enqueueTx(0xee),
            "bounded egress queue accepted a byte beyond capacity");
    for (std::size_t i = 0; i < pumpPasses; ++i) {
        socket.pump();
    }
    const auto outbound = receiveExact(client.get(), HostSocket::kQueueCapacity);
    for (std::size_t i = 0; i < outbound.size(); ++i) {
        require(outbound[i] == static_cast<std::uint8_t>(i % 256U),
                "bounded egress queue lost or reordered data");
    }
}

} // namespace

int main() {
    try {
        TempDirectory directory;
        testExplicitOptInAndPathOwnership(directory.path());
        testUnixSocketUsesWireableUart(directory.path());
        testLoopbackTrafficAndDisconnect();
        testBoundedQueues();
        std::cout << "host_socket tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "host_socket test: " << error.what() << '\n';
        return 1;
    }
}
