#include "client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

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

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

pid_t launch(const std::vector<std::string>& arguments) {
    const pid_t pid = ::fork();
    if (pid < 0) {
        throw std::runtime_error("fork failed");
    }
    if (pid == 0) {
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string& argument : arguments) {
            argv.push_back(const_cast<char*>(argument.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(argv.front(), argv.data());
        _exit(127);
    }
    return pid;
}

void waitForExit(pid_t pid) {
    int status = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                    "bitlingd exited unsuccessfully");
            return;
        }
        if (result < 0) {
            throw std::runtime_error("waitpid failed");
        }
        std::this_thread::sleep_for(10ms);
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, &status, 0);
    throw std::runtime_error("bitlingd did not stop");
}

struct DaemonProcess {
    explicit DaemonProcess(pid_t value) : pid(value) {}
    ~DaemonProcess() {
        if (pid > 0) {
            (void)::kill(pid, SIGKILL);
            (void)::waitpid(pid, nullptr, 0);
        }
    }
    void stop() {
        const pid_t current = std::exchange(pid, -1);
        waitForExit(current);
    }
    pid_t pid = -1;
};

pid_t startDaemon(const std::string& daemonPath,
                  const std::filesystem::path& workspace,
                  const std::filesystem::path& socket,
                  bool hostUart,
                  std::optional<std::uint16_t> rspPort = std::nullopt,
                  bool fixedStep = true,
                  bool demo = false,
                  std::string hostUartBoard = "pet") {
    std::vector<std::string> arguments{
        daemonPath, "--workspace", workspace.string(), "--socket", socket.string()};
    if (fixedStep) {
        arguments.emplace_back("--fixed-step");
    }
    if (demo) {
        arguments.emplace_back("--demo");
    }
    if (hostUart) {
        arguments.emplace_back("--host-uart");
        arguments.emplace_back(std::move(hostUartBoard));
    }
    if (rspPort) {
        arguments.emplace_back("--rsp");
        arguments.emplace_back("pet:" + std::to_string(*rspPort));
    }
    const pid_t pid = launch(arguments);
    bitling::daemon::Client client(socket);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (client.isConnected()) {
            return pid;
        }
        std::this_thread::sleep_for(10ms);
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, nullptr, 0);
    throw std::runtime_error("bitlingd did not create its IPC socket");
}

std::uint16_t freeLoopbackPort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "cannot allocate TCP socket for RSP test");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) < 0) {
        ::close(fd);
        throw std::runtime_error("cannot reserve a local RSP test port");
    }
    socklen_t size = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) < 0) {
        ::close(fd);
        throw std::runtime_error("cannot read local RSP test port");
    }
    const std::uint16_t port = ntohs(address.sin_port);
    ::close(fd);
    return port;
}

json call(bitling::daemon::Client& client, const std::string& method,
          const json& params = json::object()) {
    static std::uint64_t id = 1;
    return client.request({{"jsonrpc", "2.0"},
                           {"id", id++},
                           {"method", method},
                           {"params", params}});
}

std::string runCtlOutput(const std::string& ctlPath, const std::string& socket,
                         std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), {"--socket", socket});
    arguments.insert(arguments.begin(), ctlPath);
    std::string invocation;
    for (const std::string& argument : arguments) {
        invocation += " [" + argument + "]";
    }
    int pipes[2]{};
    require(::pipe2(pipes, O_CLOEXEC) == 0, "pipe2 for bitlingctl failed");
    const pid_t pid = ::fork();
    require(pid >= 0, "fork for bitlingctl failed");
    if (pid == 0) {
        (void)::close(pipes[0]);
        if (::dup2(pipes[1], STDOUT_FILENO) < 0) {
            _exit(126);
        }
        if (::dup2(pipes[1], STDERR_FILENO) < 0) {
            _exit(126);
        }
        (void)::close(pipes[1]);
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string& argument : arguments) {
            argv.push_back(const_cast<char*>(argument.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(argv.front(), argv.data());
        _exit(127);
    }
    (void)::close(pipes[1]);
    int status = 0;
    std::string output;
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t count = ::read(pipes[0], buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count >= 0, "reading bitlingctl output failed");
        if (count == 0) {
            break;
        }
        output.append(buffer.data(), static_cast<std::size_t>(count));
    }
    (void)::close(pipes[0]);
    require(::waitpid(pid, &status, 0) == pid &&
                WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "bitlingctl command failed" + invocation + ": " + output);
    return output;
}

void runCtl(const std::string& ctlPath, const std::string& socket,
            std::vector<std::string> arguments) {
    (void)runCtlOutput(ctlPath, socket, std::move(arguments));
}

std::string findUartPath(const json& items,
                         std::string_view endpoint = "pet_uart") {
    for (const auto& item : items) {
        if (item.at("id") == endpoint) {
            return item.at("path").get<std::string>();
        }
    }
    throw std::runtime_error("host_uart PTY was not exposed");
}

std::string exercisePty(bitling::daemon::Client& client, bool manualStep) {
    const std::string path = findUartPath(call(client, "host_uart.list"));
    const int fd = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    require(fd >= 0, "cannot open host_uart PTY");
    const char ping[] = "ping\n";
    require(::write(fd, ping, sizeof(ping) - 1) ==
                static_cast<ssize_t>(sizeof(ping) - 1),
            "cannot write host_uart PTY");

    std::string received;
    const auto deadline = std::chrono::steady_clock::now() + 100ms;
    while (std::chrono::steady_clock::now() < deadline &&
           received.find("pong\n") == std::string::npos) {
        if (manualStep) {
            (void)call(client, "step", {{"quanta", 16}});
        }
        pollfd event{fd, POLLIN, 0};
        if (::poll(&event, 1, 1) > 0 && (event.revents & POLLIN) != 0) {
            std::array<char, 32> buffer{};
            const ssize_t count = ::read(fd, buffer.data(), buffer.size());
            if (count > 0) {
                received.append(buffer.data(), static_cast<std::size_t>(count));
            }
        }
    }
    ::close(fd);
    require(received.find("pong\n") != std::string::npos,
            "UART firmware did not return pong within 100 ms");

    const int statusFd =
        ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    require(statusFd >= 0, "cannot reopen host_uart PTY");
    const char statusCommand[] = "status\n";
    require(::write(statusFd, statusCommand, sizeof(statusCommand) - 1) ==
                static_cast<ssize_t>(sizeof(statusCommand) - 1),
            "cannot write status command to host_uart PTY");
    received.clear();
    const auto statusDeadline = std::chrono::steady_clock::now() + 100ms;
    while (std::chrono::steady_clock::now() < statusDeadline &&
           received.find('\n') == std::string::npos) {
        if (manualStep) {
            (void)call(client, "step", {{"quanta", 16}});
        }
        pollfd event{statusFd, POLLIN, 0};
        if (::poll(&event, 1, 1) > 0 && (event.revents & POLLIN) != 0) {
            std::array<char, 128> buffer{};
            const ssize_t count =
                ::read(statusFd, buffer.data(), buffer.size());
            if (count > 0) {
                received.append(buffer.data(), static_cast<std::size_t>(count));
            }
        }
    }
    ::close(statusFd);
    const auto elapsedAt = received.find(" elapsed=");
    const auto unixAt = received.find(" unix=");
    require(received.starts_with("counter=") && elapsedAt != std::string::npos &&
                unixAt != std::string::npos,
            "guest status did not read chrono and persistent counter MMIO");
    const std::size_t unixStart = unixAt + 6;
    const std::size_t unixEnd = received.find('\n', unixStart);
    require(unixEnd != std::string::npos &&
                std::stoull(received.substr(unixStart, unixEnd - unixStart),
                            nullptr, 16) > 1'700'000'000,
            "guest status did not report the chrono Unix epoch");
    return received;
}

std::uint64_t guestHexField(std::string_view report, std::string_view name) {
    const std::size_t marker = report.find(name);
    require(marker != std::string_view::npos,
            "guest status field is missing: " + std::string(name));
    const std::size_t begin = marker + name.size();
    const std::size_t end = report.find_first_of(" \r\n", begin);
    return std::stoull(std::string(report.substr(
                           begin, end == std::string_view::npos
                                      ? report.size() - begin
                                      : end - begin)),
                       nullptr, 16);
}

void requireNoPong(bitling::daemon::Client& client,
                   const std::string& path) {
    const int fd =
        ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    require(fd >= 0, "cannot open host_uart PTY for disconnect test");
    constexpr std::string_view ping = "ping\n";
    require(::write(fd, ping.data(), ping.size()) ==
                static_cast<ssize_t>(ping.size()),
            "cannot send ping for disconnect test");
    std::string received;
    const auto deadline = std::chrono::steady_clock::now() + 60ms;
    while (std::chrono::steady_clock::now() < deadline) {
        (void)call(client, "step", {{"quanta", 16}});
        pollfd event{fd, POLLIN, 0};
        if (::poll(&event, 1, 1) > 0 && (event.revents & POLLIN) != 0) {
            std::array<char, 64> buffer{};
            const ssize_t count = ::read(fd, buffer.data(), buffer.size());
            if (count > 0) {
                received.append(buffer.data(), static_cast<std::size_t>(count));
            }
        }
    }
    ::close(fd);
    require(received.find("pong\n") == std::string::npos,
            "disconnected host_uart still delivered guest UART traffic");
}

std::string readText(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(static_cast<bool>(file), "cannot read test file: " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

std::uint64_t fileInode(const std::filesystem::path& path) {
    struct stat status {};
    require(::stat(path.c_str(), &status) == 0,
            "cannot stat test file: " + path.string());
    return static_cast<std::uint64_t>(status.st_ino);
}

void requireFailure(pid_t pid, std::string_view message) {
    int status = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            require(WIFEXITED(status) && WEXITSTATUS(status) != 0,
                    std::string(message));
            return;
        }
        if (result < 0) {
            throw std::runtime_error("waitpid failed");
        }
        std::this_thread::sleep_for(10ms);
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, &status, 0);
    throw std::runtime_error(std::string(message) + ": process did not fail");
}

void sendRspPacket(int fd, std::string_view payload) {
    unsigned checksum = 0;
    for (const unsigned char byte : payload) {
        checksum = (checksum + byte) & 0xffu;
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string packet = "$";
    packet.append(payload);
    packet.push_back('#');
    packet.push_back(digits[checksum >> 4]);
    packet.push_back(digits[checksum & 0x0f]);
    const ssize_t written = ::write(fd, packet.data(), packet.size());
    require(written == static_cast<ssize_t>(packet.size()),
            "cannot send RSP packet");
}

std::string readRspPacket(int fd) {
    const auto readByte = [fd]() {
        char byte = 0;
        const ssize_t count = ::read(fd, &byte, 1);
        if (count != 1) {
            throw std::runtime_error("RSP socket closed before a response");
        }
        return byte;
    };
    char byte = 0;
    while ((byte = readByte()) != '$') {
    }
    std::string payload;
    unsigned checksum = 0;
    while ((byte = readByte()) != '#') {
        payload.push_back(byte);
        checksum = (checksum + static_cast<unsigned char>(byte)) & 0xffu;
    }
    const int high = readByte();
    const int low = readByte();
    const auto hexValue = [](int c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    require(hexValue(high) >= 0 && hexValue(low) >= 0 &&
                checksum == static_cast<unsigned>(
                    (hexValue(high) << 4) | hexValue(low)),
            "RSP response checksum mismatch");
    const char ack = '+';
    require(::write(fd, &ack, 1) == 1, "cannot acknowledge RSP response");
    return payload;
}

void exerciseRsp(bitling::daemon::Client& client, std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "cannot allocate RSP test socket");
    const timeval timeout{1, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    require(::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                      sizeof(address)) == 0,
            "cannot connect to opt-in localhost RSP endpoint");

    sendRspPacket(fd, "?");
    require(readRspPacket(fd) == "S05", "RSP target did not report halted state");
    const std::uint64_t cyclesBefore =
        call(client, "board.inspect", {{"id", "pet"}})
            .at("cycles").get<std::uint64_t>();
    sendRspPacket(fd, "s");
    require(readRspPacket(fd) == "S05",
            "RSP single-step did not leave the target halted");
    const std::uint64_t cyclesAfter =
        call(client, "board.inspect", {{"id", "pet"}})
            .at("cycles").get<std::uint64_t>();
    ::close(fd);
    require(cyclesAfter == cyclesBefore + 1,
            "RSP single-step did not execute exactly one instruction");
}

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 3 || argc == 4,
                "expected bitlingd bitlingctl [pingpong.elf]");
        std::array<char, 64> pattern{};
        std::strcpy(pattern.data(), "/tmp/bitlingd-test-XXXXXX");
        char* directory = ::mkdtemp(pattern.data());
        require(directory != nullptr, "mkdtemp failed");
        const TempDirectory cleanup(directory);
        const std::filesystem::path workspace =
            std::filesystem::path(directory) / "workspace";
        const std::filesystem::path socket = workspace / "bitling.sock";
        const std::string daemonPath = argv[1];
        const std::string ctlPath = argv[2];
        const bool hasFirmware = argc == 4;
        const std::string guestFirmware =
            hasFirmware ? readText(argv[3]) : std::string{};

        DaemonProcess daemon(startDaemon(daemonPath, workspace, socket, false));
        bitling::daemon::Client client(socket);
        const json board = call(client, "board.add",
                                {{"id", "pet"}, {"chip", "BL-M0"}});
        require(board.at("id") == "pet", "board creation did not round-trip");
        runCtl(ctlPath, socket,
               {"component", "add", "r1", "resistor", "220"});
        runCtl(ctlPath, socket,
               {"wire", "pet", "GPIO0", "r1", "A"});
        runCtl(ctlPath, socket, {"component", "add", "oled1", "oled"});
        runCtl(ctlPath, socket, {"component", "add", "button1", "button"});
        runCtl(ctlPath, socket, {"component", "add", "led1", "led"});
        require(call(client, "chrono.attach", {{"board", "pet"}})
                    .at("id") == "pet_chrono",
                "chrono cell was not attached");
        require(call(client, "host_uart.add",
                     {{"id", "pet_uart"}, {"board", "pet"}})
                    .at("type") == "host_uart",
                "wireable host_uart part was not created");
        const auto addWire = [&client](std::string_view boardPin,
                                       std::string_view uartPin) {
            return call(client, "connection.add",
                        {{"a", {{"device", "pet"},
                                 {"pin", std::string(boardPin)}}},
                         {"b", {{"device", "pet_uart"},
                                 {"pin", std::string(uartPin)}}},
                         {"kind", "wire"}});
        };
        (void)addWire("UART0_TX", "RX");
        (void)addWire("UART0_RX", "TX");

        require(call(client, "host_uart.list").empty(),
                "saved host_uart was activated without fresh opt-in");
        bool hostUartDenied = false;
        try {
            (void)call(client, "host_uart.enable", {{"id", "pet_uart"}});
        } catch (const std::exception&) {
            hostUartDenied = true;
        }
        require(hostUartDenied, "unopted host_uart was enabled by IPC");

        const json command = call(
            client, "workbench.command",
            {{"type", "button"}, {"id", "button1"}, {"pressed", true}});
        require(command.at("applied") && !command.at("layout_changed"),
                "workbench command did not use the shared Circuit state");
        const json frame = call(client, "workbench.frame",
                                {{"layout_revision", 0}});
        require(frame.contains("layout") && frame.at("boards").size() == 1,
                "workbench frame did not return the shared layout");
        bool buttonPressed = false;
        for (const auto& part : frame.at("parts")) {
            if (part.at("id") == "button1") {
                buttonPressed = part.at("button").at("pressed").get<bool>();
            }
        }
        require(buttonPressed, "frame did not reflect workbench button command");

        std::uint32_t savedWord = 0;
        constexpr std::uint32_t seedWord = 0x51a7c0deu;
        runCtl(ctlPath, socket, {"nvram", "pet", "0x51a7c0de"});
        require(call(client, "nvram.read", {{"id", "pet"}}).at("word") ==
                    seedWord,
                "NVRAM CLI write/read failed");
        if (hasFirmware) {
            runCtl(ctlPath, socket, {"board", "flash", "pet", argv[3]});
            (void)call(client, "step", {{"quanta", 64}});
            savedWord = call(client, "nvram.read", {{"id", "pet"}})
                            .at("word").get<std::uint32_t>();
            require(savedWord != 0,
                    "guest firmware did not mutate persistent flash data");
            require(readText(workspace / "boards" / "pet" / "bl-m0.flash.bin") ==
                        guestFirmware,
                    "guest persistent word modified immutable firmware storage");
        } else {
            savedWord = seedWord;
        }

        require(call(client, "nvram.read", {{"id", "pet"}}).at("word") ==
                    savedWord,
                "NVRAM CLI write/read failed");
        const json pin = json::parse(
            runCtlOutput(ctlPath, socket, {"pin", "pet", "GPIO0"}));
        require(pin.contains("voltage") && pin.contains("floating"),
                "pin CLI readback is incomplete");
        const json net = json::parse(
            runCtlOutput(ctlPath, socket, {"net", "pet", "UART0_TX"}));
        require(net.contains("pins") && !net.at("pins").empty(),
                "net CLI readback is incomplete");
        const json samples = json::parse(
            runCtlOutput(ctlPath, socket,
                         {"samples", "pet", "UART0_TX", "4"}));
        require(samples.at("samples").size() <= 4,
                "pin samples CLI did not honor its maximum");
        runCtl(ctlPath, socket, {"component", "add", "pot_perf", "pot"});
        const auto flashPath =
            workspace / "boards" / "pet" / "bl-m0.flash.bin";
        const auto m0NvramPath =
            workspace / "boards" / "pet" / "bl-m0.nvram.bin";
        const auto boardJsonPath =
            workspace / "boards" / "pet" / "board.json";
        const auto deskJsonPath = workspace / "desk.json";
        const std::uint64_t flashInode = fileInode(flashPath);
        const std::uint64_t nvramInode = fileInode(m0NvramPath);
        const std::uint64_t boardJsonInode = fileInode(boardJsonPath);
        const std::uint64_t deskInode = fileInode(deskJsonPath);
        const json knob = call(
            client, "workbench.command",
            {{"type", "knob"}, {"id", "pot_perf"},
             {"normalized_value", 0.75F}});
        require(knob.at("applied") && knob.at("layout_changed"),
                "workbench potentiometer command was not persisted");
        require(fileInode(flashPath) == flashInode &&
                    fileInode(m0NvramPath) == nvramInode &&
                    fileInode(boardJsonPath) == boardJsonInode,
                "layout-only knob update rewrote board storage files");
        require(fileInode(deskJsonPath) != deskInode,
                "layout-only knob update did not atomically save desk.json");
        runCtl(ctlPath, socket, {"adc-samples", "pet", "0", "4"});
        runCtl(ctlPath, socket, {"boards"});
        runCtl(ctlPath, socket, {"components"});
        runCtl(ctlPath, socket, {"connections"});
        runCtl(ctlPath, socket, {"board", "inspect", "pet"});
        runCtl(ctlPath, socket, {"led", "led1"});
        runCtl(ctlPath, socket, {"button", "read", "button1"});
        runCtl(ctlPath, socket, {"oled", "oled1"});
        const json nvram = json::parse(
            runCtlOutput(ctlPath, socket, {"nvram", "pet"}));
        require(nvram.at("word") == savedWord,
                "NVRAM CLI readback differs from guest flash word");
        const json frameCli = json::parse(
            runCtlOutput(ctlPath, socket, {"frame", "0"}));
        require(frameCli.contains("layout") &&
                    frameCli.at("layout").at("boards").size() == 1,
                "frame CLI did not return layout readback");
        const std::filesystem::path pngPath =
            std::filesystem::path(directory) / "oled.png";
        runCtl(ctlPath, socket,
               {"oled", "oled1", "--png", pngPath.string()});
        const std::string png = readText(pngPath);
        require(png.size() > 8 &&
                    png.substr(0, 8) == std::string("\x89PNG\r\n\x1a\n", 8),
                "OLED PNG CLI output is not a PNG image");
        runCtl(ctlPath, socket, {"host-uart", "list"});
        runCtl(ctlPath, socket, {"chrono", "pet"});

        const std::string firstSnapshot = readText(workspace / "desk.json");
        const auto competingSocket = workspace / "second.sock";
        const pid_t competing = launch(
            {daemonPath, "--workspace", workspace.string(), "--socket",
             competingSocket.string(), "--fixed-step"});
        requireFailure(competing, "second daemon acquired workspace writer lock");
        require(readText(workspace / "desk.json") == firstSnapshot,
                "rejected second daemon modified workspace state");

        if (hasFirmware) {
            const std::uint64_t onlineChrono =
                call(client, "chrono.read")
                    .at("offline_elapsed_seconds").get<std::uint64_t>();
            std::this_thread::sleep_for(1100ms);
            require(call(client, "chrono.read")
                        .at("offline_elapsed_seconds").get<std::uint64_t>() ==
                        onlineChrono,
                    "chrono advanced while its daemon remained online");
        }
        runCtl(ctlPath, socket, {"shutdown"});
        daemon.stop();

        json deskConfig = json::parse(readText(workspace / "desk.json"));
        deskConfig["host_sockets"]["pet_uart"] = "tcp:127.0.0.1:0";
        deskConfig["host_rf_peer"] = {
            {"bind_address", "127.0.0.1"},
            {"bind_port", 0},
            {"peer_address", "127.0.0.1"},
            {"peer_port", 9},
            {"frequency_hz", 433'000'000},
            {"bandwidth_hz", 100'000},
            {"trusted", true},
        };
        {
            std::ofstream file(workspace / "desk.json",
                               std::ios::trunc);
            file << deskConfig.dump(2) << '\n';
        }

        const std::filesystem::path nvramPath =
            workspace / "boards" / "pet" / "bl-m0.nvram.bin";
        const std::filesystem::path backupNvram =
            std::filesystem::path(directory) / "nvram.backup";
        const std::filesystem::path sentinel =
            std::filesystem::path(directory) / "sentinel.bin";
        {
            std::ofstream file(sentinel, std::ios::binary);
            file << "untouched";
        }
        std::filesystem::rename(nvramPath, backupNvram);
        std::filesystem::create_symlink(sentinel, nvramPath);
        const std::string sentinelValue = readText(sentinel);
        const pid_t symlinkDaemon = launch(
            {daemonPath, "--workspace", workspace.string(), "--socket",
             competingSocket.string(), "--fixed-step"});
        requireFailure(symlinkDaemon,
                       "daemon followed an untrusted workspace NVRAM symlink");
        require(readText(sentinel) == sentinelValue,
                "workspace symlink handling modified its target");
        std::filesystem::remove(nvramPath);
        std::filesystem::rename(backupNvram, nvramPath);

        std::this_thread::sleep_for(2100ms);
        const std::optional<std::uint16_t> rspPort =
            hasFirmware ? std::optional<std::uint16_t>(freeLoopbackPort())
                        : std::nullopt;
        if (!hasFirmware) {
            return 0;
        }

        daemon.pid = startDaemon(daemonPath, workspace, socket, true, rspPort);
        bitling::daemon::Client restarted(socket);
        const json inertSocketConfig = call(restarted, "host_socket.list");
        require(inertSocketConfig.size() == 1 &&
                    !inertSocketConfig[0].at("active").get<bool>(),
                "untrusted workspace host_socket config opened a listener");
        const json inertPeerConfig =
            call(restarted, "host_rf_peer.status");
        require(!inertPeerConfig.at("active").get<bool>() &&
                    inertPeerConfig.at("bound_port") == 0,
                "untrusted workspace host_rf_peer config opened UDP");
        bool knobPersisted = false;
        for (const auto& part : call(restarted, "component.list")) {
            if (part.at("id") == "pot_perf") {
                knobPersisted =
                    part.at("normalized_value").get<float>() == 0.75F;
            }
        }
        require(knobPersisted,
                "layout-only knob value did not survive daemon restart");
        const json enabledUart = json::parse(
            runCtlOutput(ctlPath, socket, {"host-uart", "pet"}));
        require(enabledUart.at("id") == "pet_uart",
                "host-uart CLI did not enable the authorized board endpoint");
        const json uartList = call(restarted, "host_uart.list");
        const std::string uartPath = findUartPath(uartList);
        const std::string firstGuestReport = exercisePty(restarted, true);
        const std::uint32_t secondBootWord =
            static_cast<std::uint32_t>(guestHexField(firstGuestReport, "counter="));
        require(secondBootWord == savedWord + 1,
                "guest did not read the persistent flash word after restart");
        savedWord = call(restarted, "nvram.read", {{"id", "pet"}})
                        .at("word").get<std::uint32_t>();
        require(savedWord == secondBootWord,
                "guest flash-word readback differs from status response");

        const json removedWire = call(
            restarted, "connection.remove",
            {{"a", {{"device", "pet"}, {"pin", "UART0_RX"}}},
             {"b", {{"device", "pet_uart"}, {"pin", "TX"}}},
             {"kind", "wire"}});
        require(removedWire.at("applied"),
                "could not disconnect guest UART input wire");
        requireNoPong(restarted, uartPath);
        const json restoredWire = call(
            restarted, "connection.add",
            {{"a", {{"device", "pet"}, {"pin", "UART0_RX"}}},
             {"b", {{"device", "pet_uart"}, {"pin", "TX"}}},
             {"kind", "wire"}});
        require(restoredWire.at("applied"),
                "could not reconnect guest UART input wire");

        runCtl(ctlPath, socket,
               {"uart", "write", "pet_uart", "ping\n"});
        (void)call(restarted, "step", {{"quanta", 32}});
        const json uartRead = json::parse(runCtlOutput(
            ctlPath, socket, {"uart", "read", "pet_uart", "5"}));
        require(uartRead.at("hex") == "706f6e670a",
                "UART CLI did not use the real simulated wire bridge");
        if (rspPort) {
            exerciseRsp(restarted, *rspPort);
        }

        const std::uint64_t onlineElapsed =
            call(restarted, "chrono.read")
                .at("offline_elapsed_seconds").get<std::uint64_t>();
        require(onlineElapsed >= 2,
                "chrono did not count daemon offline time");
        std::this_thread::sleep_for(1100ms);
        require(call(restarted, "chrono.read")
                    .at("offline_elapsed_seconds").get<std::uint64_t>() ==
                    onlineElapsed,
                "chrono advanced while its daemon remained online");
        require(call(restarted, "chrono.read")
                    .at("current_epoch_seconds").get<std::uint64_t>() >
                    1'700'000'000,
                "chrono did not report current Unix time");
        const json connections = call(restarted, "connection.list");
        require(connections.size() == 3,
                "workspace wiring did not survive daemon restart");
        runCtl(ctlPath, socket, {"shutdown"});
        daemon.stop();

        std::this_thread::sleep_for(2100ms);
        daemon.pid = startDaemon(daemonPath, workspace, socket, true,
                                 std::nullopt, false);
        bitling::daemon::Client realtime(socket);
        const std::string realtimeReport = exercisePty(realtime, false);
        const std::uint32_t thirdBootWord =
            static_cast<std::uint32_t>(guestHexField(realtimeReport, "counter="));
        require(thirdBootWord == savedWord + 1,
                "realtime daemon did not boot guest firmware after restart");
        require(guestHexField(realtimeReport, "elapsed=") >= onlineElapsed + 2,
                "guest did not read accumulated offline chrono after restart");
        require(call(realtime, "nvram.read", {{"id", "pet"}}).at("word") ==
                    thirdBootWord,
                "guest persistent counter did not survive multiple restarts");
        require(readText(workspace / "boards" / "pet" / "bl-m0.flash.bin") ==
                    guestFirmware,
                "daemon restart rewrote immutable guest firmware image");
        const auto realtimeElapsed =
            call(realtime, "chrono.read")
                .at("offline_elapsed_seconds").get<std::uint64_t>();
        require(realtimeElapsed == guestHexField(realtimeReport, "elapsed="),
                "guest and daemon read different offline chrono values");
        std::this_thread::sleep_for(1100ms);
        require(call(realtime, "chrono.read")
                    .at("offline_elapsed_seconds").get<std::uint64_t>() ==
                    realtimeElapsed,
                "realtime daemon advanced offline chrono while online");

        runCtl(ctlPath, socket, {"component", "remove", "pet_uart"});
        require(call(realtime, "host_uart.list").empty(),
                "removing host_uart did not close its PTY bridge");
        require(call(realtime, "connection.list").size() == 1,
                "removing host_uart left stale saved wire connections");
        bool removedEndpoint = false;
        try {
            (void)call(realtime, "host_uart.enable", {{"id", "pet_uart"}});
        } catch (const std::exception&) {
            removedEndpoint = true;
        }
        require(removedEndpoint, "removed host_uart endpoint remained accessible");
        runCtl(ctlPath, socket, {"shutdown"});
        daemon.stop();

        const std::filesystem::path demoWorkspace =
            std::filesystem::path(directory) / "demo-workspace";
        const std::filesystem::path demoSocket =
            demoWorkspace / "bitling.sock";
        DaemonProcess demoDaemon(startDaemon(
            daemonPath, demoWorkspace, demoSocket, true, std::nullopt, true,
            true, "m0"));
        bitling::daemon::Client demoClient(demoSocket);
        const json demoBoards = call(demoClient, "board.list");
        require(demoBoards.size() == 4,
                "--demo did not install the four example boards");
        std::set<std::string> demoIds;
        for (const auto& demoBoard : demoBoards) {
            demoIds.insert(demoBoard.at("id").get<std::string>());
            require(demoBoard.at("flash_bytes").get<std::size_t>() > 0,
                    "--demo did not flash real board firmware");
        }
        require(demoIds == std::set<std::string>{
                               "m0", "dsp1", "synth", "pet"},
                "--demo installed unexpected board IDs");
        require(call(demoClient, "host_uart.add",
                     {{"id", "demo_uart"}, {"board", "m0"}})
                    .at("type") == "host_uart",
                "could not attach a demo M0 UART observer");
        const auto addDemoWire = [&demoClient](std::string_view boardPin,
                                               std::string_view uartPin) {
            return call(demoClient, "connection.add",
                        {{"a", {{"device", "m0"},
                                {"pin", std::string(boardPin)}}},
                         {"b", {{"device", "demo_uart"},
                                {"pin", std::string(uartPin)}}},
                         {"kind", "wire"}});
        };
        require(addDemoWire("UART0_TX", "RX").at("applied") &&
                    addDemoWire("UART0_RX", "TX").at("applied"),
                "could not wire the demo M0 UART observer");
        const std::string demoUartPath =
            findUartPath(call(demoClient, "host_uart.list"), "demo_uart");
        const int demoUartFd = ::open(
            demoUartPath.c_str(),
            O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        require(demoUartFd >= 0, "cannot open demo UART PTY");
        std::string hiOutput;
        const auto hiDeadline = std::chrono::steady_clock::now() + 200ms;
        while (std::chrono::steady_clock::now() < hiDeadline &&
               hiOutput.find("HI\n") == std::string::npos) {
            (void)call(demoClient, "step", {{"quanta", 16}});
            pollfd event{demoUartFd, POLLIN, 0};
            if (::poll(&event, 1, 1) > 0 && (event.revents & POLLIN) != 0) {
                std::array<char, 64> buffer{};
                const ssize_t count =
                    ::read(demoUartFd, buffer.data(), buffer.size());
                if (count > 0) {
                    hiOutput.append(buffer.data(),
                                    static_cast<std::size_t>(count));
                }
            }
        }
        ::close(demoUartFd);
        require(hiOutput.find("HI\n") != std::string::npos,
                "--demo M0 firmware did not transmit its HI message");
        const json demoTrace = json::parse(
            runCtlOutput(ctlPath, demoSocket,
                         {"adc-samples", "dsp1", "0", "65536"}));
        const auto& demoSamples = demoTrace.at("samples");
        require(demoSamples.size() >= 128,
                "--demo scope did not retain UART waveform samples");
        const auto [minimum, maximum] =
            std::minmax_element(demoSamples.begin(), demoSamples.end());
        require(maximum->get<float>() - minimum->get<float>() > 2.0F,
                "--demo scope ADC did not capture M0 UART logic transitions");
        (void)call(demoClient, "workbench.frame", {{"layout_revision", 0}});
        runCtl(ctlPath, demoSocket, {"shutdown"});
        demoDaemon.stop();
        const std::string demoSnapshot = readText(demoWorkspace / "desk.json");
        const pid_t repeatedDemo = launch(
            {daemonPath, "--workspace", demoWorkspace.string(), "--socket",
             demoSocket.string(), "--fixed-step", "--demo"});
        requireFailure(repeatedDemo,
                       "--demo overwrote an existing workspace");
        require(readText(demoWorkspace / "desk.json") == demoSnapshot,
                "rejected repeated --demo modified workspace state");

        const std::filesystem::path unsupportedWorkspace =
            std::filesystem::path(directory) / "unsupported-workspace";
        std::filesystem::create_directories(unsupportedWorkspace);
        {
            std::ofstream file(unsupportedWorkspace / "desk.json");
            file << "{\"version\":1}\n";
        }
        const std::string unsupportedSnapshot =
            readText(unsupportedWorkspace / "desk.json");
        const pid_t unsupportedDaemon = launch(
            {daemonPath, "--workspace", unsupportedWorkspace.string(),
             "--socket",
             (unsupportedWorkspace / "bitling.sock").string(), "--fixed-step"});
        requireFailure(unsupportedDaemon,
                       "daemon accepted an unsupported workspace version");
        require(readText(unsupportedWorkspace / "desk.json") ==
                    unsupportedSnapshot,
                "unsupported workspace was modified during rejection");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "daemon test: " << error.what() << '\n';
        return 1;
    }
}
