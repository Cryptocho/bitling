#include "client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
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
    for (int attempt = 0; attempt < 3'000; ++attempt) {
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

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 3,
                "expected bitlingd motherboard.elf pingpong.elf");
        TempDirectory temporary;
        const std::string daemonPath = argv[1];
        const auto root = temporary.path();
        testHostSocketWorkspace(daemonPath, root, argv[2]);
        testLivingDeskPersistenceAndUart1(daemonPath, root);
        testRealtimeLivingDeskKeyboard(daemonPath, root);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "daemon M3 test: " << error.what() << '\n';
        return 1;
    }
}
