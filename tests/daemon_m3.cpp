#include "client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <iterator>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class TempDirectory final {
public:
    TempDirectory() {
        std::string pattern =
            (std::filesystem::temp_directory_path() / "bitling-daemon-m3-XXXXXX")
                .string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        char* created = ::mkdtemp(name.data());
        require(created != nullptr, "mkdtemp failed");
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

pid_t launch(const std::vector<std::string>& arguments, bool quiet = false) {
    const pid_t pid = ::fork();
    if (pid < 0) {
        throw std::runtime_error("fork failed");
    }
    if (pid == 0) {
        if (quiet) {
            const int sink = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (sink >= 0) {
                (void)::dup2(sink, STDOUT_FILENO);
                (void)::dup2(sink, STDERR_FILENO);
                ::close(sink);
            }
        }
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
    for (int attempt = 0; attempt < 3'000; ++attempt) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                    "child process exited unsuccessfully");
            return;
        }
        if (result < 0) {
            throw std::runtime_error("waitpid failed");
        }
        std::this_thread::sleep_for(10ms);
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, &status, 0);
    throw std::runtime_error("child process did not stop");
}

void waitForFailure(pid_t pid) {
    int status = 0;
    for (int attempt = 0; attempt < 3'000; ++attempt) {
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            require(WIFEXITED(status) && WEXITSTATUS(status) != 0,
                    "expected startup validation to fail");
            return;
        }
        if (result < 0) {
            throw std::runtime_error("waitpid failed");
        }
        std::this_thread::sleep_for(10ms);
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, &status, 0);
    throw std::runtime_error("expected failed startup did not exit");
}

class DaemonProcess final {
public:
    explicit DaemonProcess(pid_t pid) : pid_(pid) {}
    ~DaemonProcess() {
        if (pid_ > 0) {
            (void)::kill(pid_, SIGKILL);
            (void)::waitpid(pid_, nullptr, 0);
        }
    }
    void stop() {
        const pid_t current = std::exchange(pid_, -1);
        waitForExit(current);
    }

private:
    pid_t pid_ = -1;
};

DaemonProcess startDaemon(const std::string& daemonPath,
                          const std::filesystem::path& workspace,
                          const std::filesystem::path& socket,
                          std::vector<std::string> extra = {},
                          bool fixedStep = true) {
    std::vector<std::string> args{daemonPath, "--workspace", workspace.string(),
                                  "--socket", socket.string()};
    if (fixedStep) {
        args.emplace_back("--fixed-step");
    }
    args.insert(args.end(), extra.begin(), extra.end());
    const pid_t pid = launch(args);
    bitling::daemon::Client client(socket);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (client.isConnected()) {
            return DaemonProcess(pid);
        }
        std::this_thread::sleep_for(10ms);
    }
    (void)::kill(pid, SIGKILL);
    (void)::waitpid(pid, nullptr, 0);
    throw std::runtime_error("bitlingd did not create its IPC socket");
}

json call(bitling::daemon::Client& client, const std::string& method,
          const json& params = json::object()) {
    static std::uint64_t nextId = 1;
    return client.request({{"jsonrpc", "2.0"}, {"id", nextId++},
                           {"method", method}, {"params", params}});
}

std::vector<std::uint8_t> readBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("cannot open file: " + path.string());
    }
    return {std::istreambuf_iterator<char>(file), {}};
}

std::string encodeBase64(const std::vector<std::uint8_t>& bytes) {
    constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t a = bytes[i];
        const std::uint32_t b = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t c = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t word = (a << 16) | (b << 8) | c;
        result.push_back(alphabet[(word >> 18) & 0x3f]);
        result.push_back(alphabet[(word >> 12) & 0x3f]);
        result.push_back(i + 1 < bytes.size() ? alphabet[(word >> 6) & 0x3f] : '=');
        result.push_back(i + 2 < bytes.size() ? alphabet[word & 0x3f] : '=');
    }
    return result;
}

void addWire(bitling::daemon::Client& client, std::string_view boardPin,
             std::string_view bridgePin, std::string_view bridgeId) {
    const json result = call(
        client, "connection.add",
        {{"a", {{"device", "pet"}, {"pin", std::string(boardPin)}}},
         {"b", {{"device", std::string(bridgeId)},
                {"pin", std::string(bridgePin)}}},
         {"kind", "wire"}});
    require(result.at("applied").get<bool>(), "could not wire host_uart part");
}

int connectTcp(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "could not allocate TCP client socket");
    const timeval timeout{2, 0};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) < 0) {
        const int error = errno;
        ::close(fd);
        throw std::runtime_error("could not connect to local host_socket: " +
                                 std::string(std::strerror(error)));
    }
    return fd;
}

std::uint16_t freeLoopbackUdpPort() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "could not allocate UDP test socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
               sizeof(address)) < 0) {
        const int error = errno;
        ::close(fd);
        throw std::runtime_error("could not bind UDP test socket: " +
                                 std::string(std::strerror(error)));
    }
    socklen_t size = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) < 0) {
        const int error = errno;
        ::close(fd);
        throw std::runtime_error("could not inspect UDP test port: " +
                                 std::string(std::strerror(error)));
    }
    const std::uint16_t port = ntohs(address.sin_port);
    ::close(fd);
    return port;
}

void runCtl(const std::string& ctlPath,
            const std::filesystem::path& socket,
            std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), {"--socket", socket.string()});
    arguments.insert(arguments.begin(), ctlPath);
    waitForExit(launch(arguments, true));
}

void writeAll(int fd, std::string_view text) {
    std::size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t count = ::send(fd, text.data() + offset,
                                     text.size() - offset, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        require(count > 0, "could not write host socket stream");
        offset += static_cast<std::size_t>(count);
    }
}

std::string panelPixels(const json& frame, std::string_view id) {
    for (const auto& part : frame.at("parts")) {
        if (part.at("id") != id || part.at("panel").is_null()) {
            continue;
        }
        const json& panel = part.at("panel");
        if (panel.contains("framebuffer_base64")) {
            return panel.at("framebuffer_base64").get<std::string>();
        }
    }
    throw std::runtime_error("frame omitted panel pixels: " + std::string(id));
}

json partFrame(const json& frame, std::string_view id) {
    for (const auto& part : frame.at("parts")) {
        if (part.at("id") == id) {
            return part;
        }
    }
    throw std::runtime_error("frame omitted part: " + std::string(id));
}

std::string readAvailable(int fd) {
    std::array<char, 256> buffer{};
    pollfd event{fd, POLLIN, 0};
    const int ready = ::poll(&event, 1, 10);
    if (ready < 0 && errno == EINTR) {
        return {};
    }
    require(ready >= 0, "poll failed while reading host socket");
    if (ready == 0) {
        return {};
    }
    const ssize_t count = ::recv(fd, buffer.data(), buffer.size(), 0);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
        return {};
    }
    require(count > 0, "host socket closed before expected guest response");
    return {buffer.data(), static_cast<std::size_t>(count)};
}

std::string readPtyUntil(int fd, std::string_view marker) {
    std::string received;
    std::array<char, 512> buffer{};
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline &&
           received.find(marker) == std::string::npos) {
        pollfd event{fd, POLLIN, 0};
        const int ready = ::poll(&event, 1, 20);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        require(ready >= 0, "poll failed while reading PTY");
        if (ready == 0) {
            continue;
        }
        const ssize_t count = ::read(fd, buffer.data(), buffer.size());
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        if (count <= 0) {
            break;
        }
        received.append(buffer.data(), static_cast<std::size_t>(count));
    }
    return received;
}

std::uint64_t panelFrameCount(const json& frame, std::string_view id) {
    for (const auto& part : frame.at("parts")) {
        if (part.at("id") == id && !part.at("panel").is_null()) {
            return part.at("panel").at("frame_count").get<std::uint64_t>();
        }
    }
    throw std::runtime_error("workbench frame omitted panel: " +
                             std::string(id));
}

json panelFrameCounts(const json& frame) {
    json result = json::object();
    for (const auto& part : frame.at("parts")) {
        if (!part.at("panel").is_null()) {
            result[part.at("id").get<std::string>()] =
                part.at("panel").at("frame_count");
        }
    }
    return result;
}

double sendKey(bitling::daemon::Client& client, unsigned row,
               unsigned column) {
    const auto started = std::chrono::steady_clock::now();
    const json pressed = call(
        client, "workbench.command",
        {{"type", "key"}, {"id", "keyboard-terminal"}, {"row", row},
         {"column", column}, {"pressed", true}});
    require(pressed.at("applied").get<bool>(),
            "workbench did not apply keyboard press");
    const double pressMs = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - started)
                               .count();
    std::this_thread::sleep_for(100ms);
    const auto releaseStarted = std::chrono::steady_clock::now();
    const json released = call(
        client, "workbench.command",
        {{"type", "key"}, {"id", "keyboard-terminal"}, {"row", row},
         {"column", column}, {"pressed", false}});
    require(released.at("applied").get<bool>(),
            "workbench did not apply keyboard release");
    const double releaseMs = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - releaseStarted)
                                 .count();
    std::this_thread::sleep_for(50ms);
    return std::max(pressMs, releaseMs);
}

void stopDaemon(bitling::daemon::Client& client, DaemonProcess& daemon) {
    (void)call(client, "shutdown");
    daemon.stop();
}

void testHostSocketWorkspace(const std::string& daemonPath,
                             const std::filesystem::path& root,
                             const std::filesystem::path& firmwarePath) {
    const auto workspace = root / "socket-workspace";
    const auto socket = workspace / "bitling.sock";
    const std::string bridgeId = "socket_uart";
    {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
        bitling::daemon::Client client(socket);
        (void)call(client, "board.add", {{"id", "pet"}, {"chip", "BL-M0"}});
        (void)call(client, "host_uart.add",
                   {{"id", bridgeId}, {"board", "pet"}});
        addWire(client, "UART0_TX", "RX", bridgeId);
        addWire(client, "UART0_RX", "TX", bridgeId);
        const auto firmware = readBytes(firmwarePath);
        (void)call(client, "board.flash",
                   {{"id", "pet"}, {"image_base64", encodeBase64(firmware)}});
        (void)call(client, "step", {{"quanta", 64}});
        stopDaemon(client, daemon);
    }

    {
        DaemonProcess daemon = startDaemon(
            daemonPath, workspace, socket,
            {"--host-socket", bridgeId + "=tcp:127.0.0.1:0"});
        bitling::daemon::Client client(socket);
        const json sockets = call(client, "host_socket.list");
        require(sockets.size() == 1 && sockets[0].at("active").get<bool>(),
                "fresh host_socket opt-in did not activate listener");
        const auto port = sockets[0].at("local_port").get<std::uint16_t>();
        require(port != 0, "host_socket did not publish its ephemeral port");
        require(call(client, "host_uart.list").empty(),
                "a host_socket part also received a PTY owner");

        const int fd = connectTcp(port);
        writeAll(fd, "ping\n");
        std::string received;
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline &&
               received.find("pong\n") == std::string::npos) {
            (void)call(client, "step", {{"quanta", 16}});
            received += readAvailable(fd);
        }
        ::close(fd);
        require(received.find("pong\n") != std::string::npos,
                "host_socket stream did not traverse the guest UART circuit");
        stopDaemon(client, daemon);
    }

    {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
        bitling::daemon::Client client(socket);
        const json sockets = call(client, "host_socket.list");
        require(sockets.size() == 1 && !sockets[0].at("active").get<bool>(),
                "saved host_socket configuration activated without fresh consent");
        require(call(client, "host_uart.list").empty(),
                "saved host_socket config unexpectedly enabled a PTY");
        stopDaemon(client, daemon);
    }
}

void testLivingDeskPersistenceAndUart1(const std::string& daemonPath,
                                      const std::filesystem::path& root) {
    const auto workspace = root / "living-workspace";
    const auto socket = workspace / "bitling.sock";
    const auto boardDirectory = workspace / "boards" / "motherboard";
    const auto slotImage = boardDirectory / "bl-soc1.slots.bin";
    {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket,
                                           {"--living"});
        bitling::daemon::Client client(socket);
        const json boards = call(client, "board.list");
        require(boards.size() == 6,
                "--living did not install the six-board LivingDesk");
        std::set<std::string> boardIds;
        for (const auto& board : boards) {
            boardIds.insert(board.at("id").get<std::string>());
            require(board.at("flash_bytes").get<std::size_t>() > 0,
                    "LivingDesk board did not receive real firmware");
        }
        require(boardIds.contains("motherboard") && boardIds.contains("terminal") &&
                    boardIds.contains("radio"),
                "LivingDesk is missing its SOC1/terminal/radio boards");
        require(call(client, "host_uart.list").empty(),
                "LivingDesk enabled a host UART without authorization");
        require(call(client, "host_socket.list").empty(),
                "LivingDesk enabled a host socket without authorization");
        require(!call(client, "host_rf_peer.status").at("active").get<bool>(),
                "LivingDesk enabled a host RF peer by default");
        const json radios = call(client, "rf.telemetry");
        require(radios.size() >= 2,
                "RF telemetry did not expose the LivingDesk radios");
        (void)call(client, "step", {{"quanta", 256}});
        require(std::filesystem::exists(slotImage),
                "SOC1 guest block writes were not checkpointed");
        require(std::filesystem::file_size(slotImage) == 1024 * 1024,
                "SOC1 slot image has the wrong size");
        const auto image = readBytes(slotImage);
        require(image.size() >= 4 && image[0] == 1,
                "SOC1 guest boot counter was not persisted in its slot image");
        require(!std::filesystem::exists(
                    workspace / "boards" / "terminal" / "bl-soc1.slots.bin"),
                "SOC1 slot image escaped its per-board workspace scope");
        stopDaemon(client, daemon);
    }

    {
        DaemonProcess daemon = startDaemon(
            daemonPath, workspace, socket, {"--host-uart", "motherboard"});
        bitling::daemon::Client client(socket);
        const json bridges = call(client, "host_uart.list");
        require(bridges.size() == 1 &&
                    bridges[0].at("id") == "host-uart-motherboard",
                "fresh motherboard authorization did not add the stable UART1 bridge");
        const std::string path = bridges[0].at("path").get<std::string>();
        const int fd = ::open(path.c_str(),
                              O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        require(fd >= 0, "cannot open authorized motherboard UART1 PTY");
        (void)call(client, "step", {{"quanta", 256}});
        const std::string banner = readPtyUntil(fd, "BOOT COUNTER 2");
        require(banner.find("BOOT COUNTER 2") != std::string::npos,
                "SOC1 guest did not read the restored slot counter after restart");
        constexpr std::string_view statusCommand = "STATUS\n";
        require(::write(fd, statusCommand.data(), statusCommand.size()) ==
                    static_cast<ssize_t>(statusCommand.size()),
                "could not send motherboard UART1 status command");
        (void)call(client, "step", {{"quanta", 128}});
        const std::string status = readPtyUntil(fd, "BLOCK OK");
        ::close(fd);
        require(status.find("BOOT 2") != std::string::npos &&
                    status.find("BLOCK OK") != std::string::npos,
                "motherboard UART1 status did not report persisted slot data");
        const auto image = readBytes(slotImage);
        require(image.size() >= 4 && image[0] == 2,
                "SOC1 slot image was not dirtied/checkpointed after restart");
        stopDaemon(client, daemon);
    }

    {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
        bitling::daemon::Client client(socket);
        require(call(client, "host_uart.list").empty(),
                "saved motherboard UART1 bridge activated without fresh consent");
        require(!call(client, "host_rf_peer.status").at("active").get<bool>(),
                "saved LivingDesk enabled a host RF peer without consent");
        stopDaemon(client, daemon);
    }

    const std::string snapshot = [&] {
        std::ifstream file(workspace / "desk.json", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    }();
    const pid_t repeatedLiving = launch(
        {daemonPath, "--workspace", workspace.string(), "--socket",
         socket.string(), "--living", "--fixed-step"});
    int status = 0;
    bool exited = false;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const pid_t result = ::waitpid(repeatedLiving, &status, WNOHANG);
        if (result == repeatedLiving) {
            exited = true;
            require(WIFEXITED(status) && WEXITSTATUS(status) != 0,
                    "--living overwrote an existing workspace");
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    if (!exited) {
        (void)::kill(repeatedLiving, SIGKILL);
        (void)::waitpid(repeatedLiving, &status, 0);
        throw std::runtime_error("--living did not reject an existing workspace");
    }
    require(std::filesystem::exists(workspace / "desk.json"),
            "workspace disappeared after rejected --living");
    std::ifstream file(workspace / "desk.json", std::ios::binary);
    const std::string after(std::istreambuf_iterator<char>(file), {});
    require(after == snapshot,
            "rejected --living modified the saved workspace");
}

void testRealtimeLivingDeskKeyboard(const std::string& daemonPath,
                                   const std::filesystem::path& root) {
    const auto workspace = root / "living-realtime-workspace";
    const auto socket = workspace / "bitling.sock";
    DaemonProcess daemon = startDaemon(
        daemonPath, workspace, socket,
        {"--living", "--host-uart", "motherboard"}, false);
    bitling::daemon::Client client(socket);
    const json bridges = call(client, "host_uart.list");
    require(bridges.size() == 1,
            "realtime LivingDesk did not activate its opted-in UART1 PTY");
    const std::string ptyPath = bridges[0].at("path").get<std::string>();
    const int fd = ::open(ptyPath.c_str(),
                          O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    require(fd >= 0, "cannot open realtime motherboard UART1 PTY");
    const std::string boot = readPtyUntil(fd, "TYPE HELP FOR COMMANDS");
    require(boot.find("TYPE HELP FOR COMMANDS") != std::string::npos,
            "realtime SOC1 firmware did not finish UART1 startup");
    std::array<char, 512> drainBuffer{};
    while (::read(fd, drainBuffer.data(), drainBuffer.size()) > 0) {
    }

    const json status = call(client, "status");
    std::uint64_t audioCursor =
        status.at("quanta").get<std::uint64_t>() *
        64U;
    json beforeFrame = call(
        client, "workbench.frame",
        {{"audio_since", audioCursor}, {"layout_revision", 0}});
    audioCursor = beforeFrame.at("sample_index").get<std::uint64_t>();
    const std::uint64_t beforePanel =
        panelFrameCount(beforeFrame, "terminal-display");
    std::uint64_t layoutRevision =
        beforeFrame.at("layout_revision").get<std::uint64_t>();
    json knownPanelFrames = panelFrameCounts(beforeFrame);
    double maxCommandMs = 0.0;
    double maxFrameMs = 0.0;
    std::size_t maxAudioSamples = 0;
    const auto pollFrame = [&] {
        const auto frameStarted = std::chrono::steady_clock::now();
        const json frame = call(
            client, "workbench.frame",
            {{"audio_since", audioCursor},
             {"layout_revision", layoutRevision},
             {"panel_frames", knownPanelFrames}});
        maxFrameMs = std::max(
            maxFrameMs,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - frameStarted)
                .count());
        for (const auto& block : frame.at("audio_blocks")) {
            maxAudioSamples = std::max(
                maxAudioSamples, block.at("voltages").size());
        }
        audioCursor = frame.at("sample_index").get<std::uint64_t>();
        layoutRevision =
            frame.at("layout_revision").get<std::uint64_t>();
        knownPanelFrames = panelFrameCounts(frame);
        return frame;
    };
    constexpr std::array<std::pair<unsigned, unsigned>, 5> helpKeys = {{
        {2, 5}, // H
        {1, 2}, // E
        {2, 8}, // L
        {1, 9}, // P
        {3, 9}, // Enter
    }};
    for (const auto& [row, column] : helpKeys) {
        maxCommandMs = std::max(maxCommandMs,
                                sendKey(client, row, column));
        for (int frame = 0; frame < 2; ++frame) {
            std::this_thread::sleep_for(16ms);
            (void)pollFrame();
        }
    }

    const std::string response = readPtyUntil(fd, "HELP STATUS");
    require(response.find("HELP STATUS") != std::string::npos,
            "realtime keyboard HELP+Enter did not reach SOC1 shell UART1");

    const auto frameDeadline = std::chrono::steady_clock::now() + 2s;
    std::uint64_t afterPanel = beforePanel;
    while (std::chrono::steady_clock::now() < frameDeadline &&
           afterPanel <= beforePanel) {
        const json frame = pollFrame();
        afterPanel = panelFrameCount(frame, "terminal-display");
        if (afterPanel <= beforePanel) {
            std::this_thread::sleep_for(20ms);
        }
    }
    ::close(fd);
    require(afterPanel > beforePanel,
            "realtime terminal panel did not redraw the keyboard response");
    require(maxCommandMs < 500.0,
            "realtime simulation catch-up starved workbench IPC dispatch");
    require(maxFrameMs < 1'000.0,
            "realtime workbench frame dispatch was starved by catch-up");
    std::cout << "realtime workbench command/frame latency: "
              << maxCommandMs << '/' << maxFrameMs << " ms, max audio block: "
              << maxAudioSamples << " samples\n";
    stopDaemon(client, daemon);
}

void testBoardConfiguration(const std::string& daemonPath,
                            const std::string& ctlPath,
                            const std::filesystem::path& root) {
    const auto workspace = root / "board-config-workspace";
    const auto socket = workspace / "bitling.sock";
    {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
        bitling::daemon::Client client(socket);
        runCtl(ctlPath, socket,
               {"board", "add", "socmem", "BL-SOC1",
                "--perfboard-36x24", "--soc-ram-mib", "4"});
        runCtl(ctlPath, socket, {"board", "add", "pet", "BL-M0"});
        runCtl(ctlPath, socket, {"board", "shell", "pet", "pet_case"});
        const json boards = call(client, "board.list");
        bool configured = false;
        for (const auto& board : boards) {
            if (board.at("id") == "socmem") {
                configured = board.at("substrate_asset") == "perfboard_36x24" &&
                             board.at("grid_width") == 36 &&
                             board.at("grid_height") == 24 &&
                             board.at("soc_ram_bytes") == 4U * 1024U * 1024U;
            }
        }
        require(configured,
                "CLI board add did not expose 36x24 perfboard and SOC RAM");
        require(call(client, "board.inspect", {{"id", "pet"}})
                    .at("shell_asset") == "pet_case",
                "board shell mount was not reflected in readback");
        const json frame =
            call(client, "workbench.frame", {{"layout_revision", 0}});
        require(std::any_of(frame.at("compatible_shells").at("pet").begin(),
                            frame.at("compatible_shells").at("pet").end(),
                            [](const json& shell) {
                                return shell == "pet_case";
                            }),
                "Frame omitted board-compatible shell choices");
        stopDaemon(client, daemon);
    }
    {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
        bitling::daemon::Client client(socket);
        const json boards = call(client, "board.list");
        bool configured = false;
        for (const auto& board : boards) {
            if (board.at("id") == "socmem") {
                configured = board.at("substrate_asset") == "perfboard_36x24" &&
                             board.at("grid_width") == 36 &&
                             board.at("grid_height") == 24 &&
                             board.at("soc_ram_bytes") == 4U * 1024U * 1024U;
            }
        }
        require(configured,
                "perfboard dimensions or SOC RAM did not survive restart");
        require(call(client, "board.inspect", {{"id", "pet"}})
                    .at("shell_asset") == "pet_case",
                "board shell state did not survive restart");
        runCtl(ctlPath, socket, {"board", "shell", "pet", "none"});
        require(call(client, "board.inspect", {{"id", "pet"}})
                    .at("shell_asset") == "",
                "board shell removal did not update persistent layout");
        stopDaemon(client, daemon);
    }
}

void testStartupFailureRetry(const std::string& daemonPath,
                             const std::filesystem::path& root) {
    const auto checkRetry =
        [&](std::string_view preset, std::size_t expectedBoards) {
            const auto workspace =
                root / ("startup-retry-" + std::string(preset.substr(2)));
            const auto socket = workspace / "bitling.sock";
            const pid_t failed = launch(
                {daemonPath, "--workspace", workspace.string(), "--socket",
                 socket.string(), std::string(preset), "--host-socket",
                 "missing=tcp:127.0.0.1:0", "--fixed-step"},
                true);
            waitForFailure(failed);
            require(!std::filesystem::exists(workspace / "boards") &&
                        !std::filesystem::exists(workspace / "desk.json"),
                    "failed preset startup left partial workspace state");

            DaemonProcess daemon =
                startDaemon(daemonPath, workspace, socket,
                            {std::string(preset)});
            bitling::daemon::Client client(socket);
            require(call(client, "board.list").size() == expectedBoards,
                    "valid preset retry did not initialize the workspace");
            stopDaemon(client, daemon);
        };
    checkRetry("--living", 6);
    checkRetry("--demo", 4);
}

void testLedFaultPersistence(const std::string& daemonPath,
                             const std::string& ctlPath,
                             const std::filesystem::path& root) {
    const auto workspace = root / "led-fault-workspace";
    const auto socket = workspace / "bitling.sock";
    DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
    bitling::daemon::Client client(socket);
    runCtl(ctlPath, socket, {"board", "add", "ledboard", "BL-M0"});
    runCtl(ctlPath, socket,
           {"component", "add", "mono", "led_green", "--board",
            "ledboard"});
    runCtl(ctlPath, socket,
           {"component", "add", "rgb", "led_rgb", "--board", "ledboard"});
    runCtl(ctlPath, socket,
           {"wire", "mono", "A", "ledboard", "VCC"});
    runCtl(ctlPath, socket,
           {"wire", "mono", "B", "ledboard", "GND"});
    runCtl(ctlPath, socket,
           {"wire", "rgb", "R", "ledboard", "VCC"});
    runCtl(ctlPath, socket,
           {"wire", "rgb", "K", "ledboard", "GND"});
    (void)call(client, "step", {{"quanta", 8}});
    const json burnedFrame =
        call(client, "workbench.frame", {{"layout_revision", 0}});
    const json burnedMono = partFrame(burnedFrame, "mono").at("led");
    const json burnedRgb = partFrame(burnedFrame, "rgb").at("rgb_led");
    require(burnedMono.at("fault") == "overcurrent" &&
                burnedMono.at("smoke_events").get<std::uint64_t>() > 0 &&
                burnedRgb.at("faulted").at(0).get<bool>(),
            "direct LED overcurrent did not burn mono and RGB channels");

    runCtl(ctlPath, socket,
           {"disconnect", "mono", "B", "ledboard", "GND"});
    runCtl(ctlPath, socket,
           {"disconnect", "rgb", "K", "ledboard", "GND"});
    runCtl(ctlPath, socket,
           {"component", "add", "mono-limit", "resistor_1k", "--board",
            "ledboard"});
    runCtl(ctlPath, socket,
           {"component", "add", "rgb-limit", "resistor_1k", "--board",
            "ledboard"});
    runCtl(ctlPath, socket,
           {"wire", "mono", "B", "mono-limit", "A"});
    runCtl(ctlPath, socket,
           {"wire", "mono-limit", "B", "ledboard", "GND"});
    runCtl(ctlPath, socket,
           {"wire", "rgb", "K", "rgb-limit", "A"});
    runCtl(ctlPath, socket,
           {"wire", "rgb-limit", "B", "ledboard", "GND"});
    (void)call(client, "step", {{"quanta", 8}});
    const json repairedMonoFrame =
        call(client, "workbench.frame", {{"layout_revision", 0}});
    require(partFrame(repairedMonoFrame, "mono")
                    .at("led")
                    .at("fault") == "overcurrent" &&
                partFrame(repairedMonoFrame, "rgb")
                    .at("rgb_led")
                    .at("faulted")
                    .at(0)
                    .get<bool>(),
            "adding series resistance repaired an already-burned LED");

    stopDaemon(client, daemon);
    DaemonProcess restarted = startDaemon(daemonPath, workspace, socket);
    bitling::daemon::Client reloaded(socket);
    const json restoredFrame =
        call(reloaded, "workbench.frame", {{"layout_revision", 0}});
    const json restoredMono = partFrame(restoredFrame, "mono").at("led");
    const json restoredRgb = partFrame(restoredFrame, "rgb").at("rgb_led");
    require(restoredMono.at("fault") == "overcurrent" &&
                !restoredMono.at("lit").get<bool>() &&
                restoredMono.at("current_ma").get<float>() == 0.0F &&
                restoredMono.at("smoke_events").get<std::uint64_t>() == 0 &&
                restoredRgb.at("faulted").at(0).get<bool>() &&
                !restoredRgb.at("faulted").at(1).get<bool>() &&
                !restoredRgb.at("faulted").at(2).get<bool>(),
            "burned LED/RGB channel or smoke state did not restore safely");

    runCtl(ctlPath, socket, {"component", "remove", "mono"});
    runCtl(ctlPath, socket, {"component", "remove", "rgb"});
    runCtl(ctlPath, socket,
           {"component", "add", "mono", "led_green", "--board",
            "ledboard"});
    runCtl(ctlPath, socket,
           {"component", "add", "rgb", "led_rgb", "--board", "ledboard"});
    runCtl(ctlPath, socket,
           {"wire", "mono", "A", "ledboard", "VCC"});
    runCtl(ctlPath, socket,
           {"wire", "mono", "B", "mono-limit", "A"});
    runCtl(ctlPath, socket,
           {"wire", "rgb", "R", "ledboard", "VCC"});
    runCtl(ctlPath, socket,
           {"wire", "rgb", "K", "rgb-limit", "A"});
    (void)call(reloaded, "step", {{"quanta", 8}});
    const json replacedFrame =
        call(reloaded, "workbench.frame", {{"layout_revision", 0}});
    const json replacedMono = partFrame(replacedFrame, "mono").at("led");
    const json replacedRgb = partFrame(replacedFrame, "rgb").at("rgb_led");
    require(replacedMono.at("fault").is_null() &&
                replacedMono.at("lit").get<bool>() &&
                !replacedRgb.at("faulted").at(0).get<bool>() &&
                replacedRgb.at("brightness").at(0).get<float>() > 0.0F,
            "replacing the LED did not restore a healthy component");
    stopDaemon(reloaded, restarted);
}

void testCatalogAudioAndEntangledChannels(
    const std::string& daemonPath, const std::string& ctlPath,
    const std::filesystem::path& root) {
    const auto workspace = root / "catalog-workspace";
    const auto socket = workspace / "bitling.sock";
    DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
    bitling::daemon::Client client(socket);
    runCtl(ctlPath, socket, {"board", "add", "pet", "BL-M0"});
    runCtl(ctlPath, socket, {"board", "add", "audio", "BL-DSP1"});
    runCtl(ctlPath, socket,
           {"component", "add", "jack-main", "host_audio_out", "--board",
            "audio"});
    runCtl(ctlPath, socket,
           {"component", "add", "entangled-a", "entangled_pin",
            "alpha 桌", "--board", "pet"});
    runCtl(ctlPath, socket,
           {"component", "add", "entangled-b", "entangled_pin",
            "alpha 桌", "--board", "audio"});
    (void)call(client, "step", {{"quanta", 64}});
    const json frame = call(
        client, "workbench.frame",
        {{"layout_revision", 0}, {"audio_since", 0}});
    bool audioSource = false;
    bool audioBlock = false;
    for (const auto& source : frame.at("audio_sources")) {
        audioSource = audioSource || source.at("id") == "jack-main";
    }
    for (const auto& block : frame.at("audio_blocks")) {
        audioBlock = audioBlock || block.at("source") == "jack-main";
    }
    require(audioSource && audioBlock,
            "host_audio_out did not use the existing frame audio contract");
    require(std::any_of(frame.at("named_channels").begin(),
                        frame.at("named_channels").end(),
                        [](const json& channel) {
                            return channel == "alpha 桌";
                        }),
            "entangled channel name was not exposed in the Frame catalog");

    runCtl(ctlPath, socket,
           {"component", "channel", "entangled-b", "β workbench channel"});
    const json changed = call(
        client, "workbench.frame",
        {{"layout_revision", 0}, {"audio_since", 0}});
    bool newChannel = false;
    for (const auto& channel : changed.at("named_channels")) {
        newChannel = newChannel || channel == "β workbench channel";
    }
    require(newChannel,
            "channel command did not update Layout/Frame with UTF-8 name");
    const json invalid = call(
        client, "workbench.command",
        {{"type", "channel"}, {"id", "entangled-b"},
         {"channel_id", " \t"}});
    require(!invalid.at("applied").get<bool>(),
            "blank entangled channel name was accepted");

    stopDaemon(client, daemon);
    DaemonProcess restarted = startDaemon(daemonPath, workspace, socket);
    bitling::daemon::Client reloaded(socket);
    bool audioPersisted = false;
    bool channelPersisted = false;
    for (const auto& part : call(reloaded, "component.list")) {
        if (part.at("id") == "jack-main") {
            audioPersisted = part.at("type") == "host_audio_out";
        } else if (part.at("id") == "entangled-b") {
            channelPersisted =
                part.at("channel_id") == "β workbench channel";
        }
    }
    require(audioPersisted && channelPersisted,
            "audio or entangled component config did not survive restart");
    stopDaemon(reloaded, restarted);
}

void testHostRfPeerWorkspaces(const std::string& daemonPath,
                              const std::filesystem::path& root) {
    const auto workspaceA = root / "rf-peer-a";
    const auto workspaceB = root / "rf-peer-b";
    const auto socketA = workspaceA / "bitling.sock";
    const auto socketB = workspaceB / "bitling.sock";
    std::uint16_t portA = freeLoopbackUdpPort();
    std::uint16_t portB = freeLoopbackUdpPort();
    while (portA == portB) {
        portB = freeLoopbackUdpPort();
    }
    const std::string endpointA =
        "127.0.0.1:" + std::to_string(portA) + "=127.0.0.1:" +
        std::to_string(portB);
    const std::string endpointB =
        "127.0.0.1:" + std::to_string(portB) + "=127.0.0.1:" +
        std::to_string(portA);

    DaemonProcess daemonA = startDaemon(
        daemonPath, workspaceA, socketA,
        {"--living", "--host-rf-peer", endpointA});
    DaemonProcess daemonB = startDaemon(
        daemonPath, workspaceB, socketB,
        {"--living", "--host-rf-peer", endpointB});
    bitling::daemon::Client a(socketA);
    bitling::daemon::Client b(socketB);
    const json statusA = call(a, "host_rf_peer.status");
    const json statusB = call(b, "host_rf_peer.status");
    require(statusA.at("active").get<bool>() &&
                statusB.at("active").get<bool>() &&
                statusA.at("bound_port") == portA &&
                statusB.at("bound_port") == portB,
            "two explicitly authorized loopback RF peers did not bind");

    (void)call(b, "board.power",
               {{"id", "motherboard"}, {"powered", false}});
    (void)call(b, "step", {{"quanta", 128}});
    const json radioBefore =
        call(b, "workbench.frame", {{"layout_revision", 0}});
    const std::string radioPixelsBefore =
        panelPixels(radioBefore, "radio-tft");

    (void)call(a, "step", {{"quanta", 800}});
    const json radioAfterLocalTx =
        call(a, "workbench.frame", {{"layout_revision", 0}});
    const std::string senderPixels =
        panelPixels(radioAfterLocalTx, "radio-tft");

    (void)call(b, "step", {{"quanta", 800}});
    const json radioAfterPeer =
        call(b, "workbench.frame", {{"layout_revision", 0}});
    const std::string radioPixelsAfter =
        panelPixels(radioAfterPeer, "radio-tft");
    require(radioPixelsAfter != radioPixelsBefore,
            "authorized peer RF frame did not reach remote radio firmware");

    (void)call(a, "step", {{"quanta", 64}});
    const json radioAfterNoEcho =
        call(a, "workbench.frame", {{"layout_revision", 0}});
    require(panelPixels(radioAfterNoEcho, "radio-tft") == senderPixels,
            "received RF frame was echoed back across the peer link");

    stopDaemon(b, daemonB);
    stopDaemon(a, daemonA);
    DaemonProcess restarted = startDaemon(daemonPath, workspaceA, socketA);
    bitling::daemon::Client reloaded(socketA);
    const json inert = call(reloaded, "host_rf_peer.status");
    require(!inert.at("active").get<bool>() &&
                inert.at("bound_port") == 0 &&
                !inert.at("config").is_null(),
            "saved RF peer config activated without fresh opt-in");
    stopDaemon(reloaded, restarted);
}

void testEntangledPeerWorkspaces(const std::string& daemonPath,
                                const std::string& ctlPath,
                                const std::filesystem::path& root) {
    const auto workspaceA = root / "entangled-peer-source";
    const auto workspaceB = root / "entangled-peer-sink";
    const auto socketA = workspaceA / "bitling.sock";
    const auto socketB = workspaceB / "bitling.sock";
    const std::string channel = "bridge α kitchen";
    const auto prepareWorkspace = [&](const std::filesystem::path& workspace,
                                      const std::filesystem::path& socket,
                                      std::string_view board,
                                      std::string_view pin,
                                      std::string_view pull) {
        DaemonProcess daemon = startDaemon(daemonPath, workspace, socket);
        bitling::daemon::Client client(socket);
        runCtl(ctlPath, socket,
               {"board", "add", std::string(board), "BL-M0"});
        runCtl(ctlPath, socket,
               {"component", "add", std::string(pin), "entangled_pin",
                channel, "--board", std::string(board)});
        runCtl(ctlPath, socket,
               {"pull", std::string(pin), "A", std::string(pull)});
        if (board == "sourceboard") {
            runCtl(ctlPath, socket,
                   {"component", "add", "source-unrelated",
                    "entangled_pin", "unrelated channel", "--board",
                    std::string(board)});
            runCtl(ctlPath, socket,
                   {"pull", "source-unrelated", "A", "up"});
        }
        stopDaemon(client, daemon);
    };
    prepareWorkspace(workspaceA, socketA, "sourceboard", "source-pin", "up");
    prepareWorkspace(workspaceB, socketB, "sinkboard", "sink-pin", "down");
    {
        DaemonProcess daemon = startDaemon(daemonPath, workspaceB, socketB);
        bitling::daemon::Client client(socketB);
        runCtl(ctlPath, socketB,
               {"component", "add", "sink-neighbor", "entangled_pin",
                channel, "--board", "sinkboard"});
        runCtl(ctlPath, socketB,
               {"component", "add", "sink-unrelated", "entangled_pin",
                "unrelated channel", "--board", "sinkboard"});
        runCtl(ctlPath, socketB,
               {"pull", "sink-unrelated", "A", "down"});
        stopDaemon(client, daemon);
    }

    std::uint16_t sourcePort = freeLoopbackUdpPort();
    std::uint16_t sinkPort = freeLoopbackUdpPort();
    while (sourcePort == sinkPort) {
        sinkPort = freeLoopbackUdpPort();
    }
    const std::string sourceEndpoints =
        "127.0.0.1:" + std::to_string(sourcePort) + "=127.0.0.1:" +
        std::to_string(sinkPort);
    const std::string sinkEndpoints =
        "127.0.0.1:" + std::to_string(sinkPort) + "=127.0.0.1:" +
        std::to_string(sourcePort);
    const std::vector<std::string> sourceOptIn{
        "--host-entangled-peer", "source", channel, sourceEndpoints};
    const std::vector<std::string> sinkOptIn{
        "--host-entangled-peer", "sink", channel, sinkEndpoints};

    DaemonProcess sourceDaemon = startDaemon(
        daemonPath, workspaceA, socketA, sourceOptIn);
    DaemonProcess sinkDaemon = startDaemon(
        daemonPath, workspaceB, socketB, sinkOptIn);
    bitling::daemon::Client source(socketA);
    bitling::daemon::Client sink(socketB);
    const json sourceStatus = call(source, "host_entangled_peer.status");
    const json sinkStatus = call(sink, "host_entangled_peer.status");
    require(sourceStatus.at("active").get<bool>() &&
                sinkStatus.at("active").get<bool>() &&
                sourceStatus.at("config").at("channel_id") == channel &&
                sinkStatus.at("config").at("channel_id") == channel,
            "explicit source/sink channel peer opt-in did not activate");

    (void)call(source, "step", {{"quanta", 1}});
    const float sourceVoltage =
        call(source, "pin.read", {{"id", "source-pin"}, {"pin", "A"}})
            .at("voltage")
            .get<float>();
    require(sourceVoltage > 3.0F,
            "source channel did not produce its pull-up waveform");
    (void)call(sink, "step", {{"quanta", 1}});
    const float mirrored =
        call(sink, "pin.read", {{"id", "sink-neighbor"}, {"pin", "A"}})
            .at("voltage")
            .get<float>();
    const float unrelated =
        call(sink, "pin.read", {{"id", "sink-unrelated"}, {"pin", "A"}})
            .at("voltage")
            .get<float>();
    require(mirrored > 3.0F && unrelated < 0.1F,
            "channel waveform did not reach only its configured local sink");
    (void)call(sink, "step", {{"quanta", 1}});
    const float released =
        call(sink, "pin.read", {{"id", "sink-neighbor"}, {"pin", "A"}})
            .at("voltage")
            .get<float>();
    require(released < 0.1F,
            "sink host input remained driven after its 64 samples drained");

    stopDaemon(sink, sinkDaemon);
    stopDaemon(source, sourceDaemon);
    DaemonProcess authorizedSource = startDaemon(
        daemonPath, workspaceA, socketA, sourceOptIn);
    DaemonProcess untrustedSink = startDaemon(daemonPath, workspaceB, socketB);
    bitling::daemon::Client sourceAgain(socketA);
    bitling::daemon::Client sinkAgain(socketB);
    (void)call(sourceAgain, "step", {{"quanta", 1}});
    const json inert = call(sinkAgain, "host_entangled_peer.status");
    require(!inert.at("active").get<bool>() &&
                inert.at("bound_port") == 0 &&
                inert.at("config").at("channel_id") == channel,
            "saved entangled peer config activated without fresh consent");
    (void)call(sinkAgain, "step", {{"quanta", 1}});
    const float noStaleDrive =
        call(sinkAgain, "pin.read",
             {{"id", "sink-neighbor"}, {"pin", "A"}})
            .at("voltage")
            .get<float>();
    require(noStaleDrive < 0.1F,
            "inert imported peer configuration still drove the sink");
    runCtl(ctlPath, socketB, {"entangled-peer"});
    stopDaemon(sinkAgain, untrustedSink);
    stopDaemon(sourceAgain, authorizedSource);
}

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 4,
                "expected bitlingd bitlingctl motherboard.elf pingpong.elf");
        TempDirectory temporary;
        const std::string daemonPath = argv[1];
        const std::string ctlPath = argv[2];
        const auto root = temporary.path();
        testStartupFailureRetry(daemonPath, root);
        testLedFaultPersistence(daemonPath, ctlPath, root);
        testBoardConfiguration(daemonPath, ctlPath, root);
        testCatalogAudioAndEntangledChannels(daemonPath, ctlPath, root);
        testHostRfPeerWorkspaces(daemonPath, root);
        testEntangledPeerWorkspaces(daemonPath, ctlPath, root);
        testHostSocketWorkspace(daemonPath, root, argv[3]);
        testLivingDeskPersistenceAndUart1(daemonPath, root);
        testRealtimeLivingDeskKeyboard(daemonPath, root);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "daemon M3 test: " << error.what() << '\n';
        return 1;
    }
}
