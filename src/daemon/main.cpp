#include "workspace.hpp"
#include "rsp_listener.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef BITLING_FIRMWARE_DIR
#define BITLING_FIRMWARE_DIR "firmware"
#endif

namespace {

struct RspOptIn {
    std::string board;
    std::uint16_t port = 0;
};

std::pair<std::string, std::uint16_t> parseIpv4Endpoint(
    std::string_view value, std::string_view option, bool allowZeroPort) {
    const std::size_t separator = value.rfind(':');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == value.size()) {
        throw std::invalid_argument(std::string(option) +
                                    " endpoints must be IPv4:PORT");
    }
    unsigned port = 0;
    const std::string_view digits = value.substr(separator + 1);
    const auto parsed =
        std::from_chars(digits.data(), digits.data() + digits.size(), port);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != digits.data() + digits.size() || port > 65535 ||
        (!allowZeroPort && port == 0)) {
        throw std::invalid_argument(std::string(option) +
                                    " contains an invalid port");
    }
    return {std::string(value.substr(0, separator)),
            static_cast<std::uint16_t>(port)};
}

std::uint32_t parseUnsigned(std::string_view value, std::string_view option) {
    std::uint32_t result = 0;
    const auto parsed =
        std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != value.data() + value.size()) {
        throw std::invalid_argument(std::string(option) +
                                    " contains an invalid unsigned integer");
    }
    return result;
}

bitling::daemon::HostSocketOptIn parseHostSocketOptIn(
    std::string_view value) {
    const std::size_t separator = value.find('=');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == value.size()) {
        throw std::invalid_argument(
            "--host-socket must be UART_PART_ID=ENDPOINT");
    }
    return {std::string(value.substr(0, separator)),
            std::string(value.substr(separator + 1))};
}

bitling::daemon::HostRfPeerConfig parseHostRfPeer(std::string_view value) {
    const std::size_t separator = value.find('=');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == value.size()) {
        throw std::invalid_argument(
            "--host-rf-peer must be LOCAL_IPV4:PORT=PEER_IPV4:PORT[,FREQ,BW]");
    }
    bitling::daemon::HostRfPeerConfig config;
    const auto [bindAddress, bindPort] =
        parseIpv4Endpoint(value.substr(0, separator), "--host-rf-peer", true);
    config.bind_address = bindAddress;
    config.bind_port = bindPort;

    std::string_view peer = value.substr(separator + 1);
    const std::size_t firstComma = peer.find(',');
    const std::string_view endpoint = peer.substr(0, firstComma);
    const auto [peerAddress, peerPort] =
        parseIpv4Endpoint(endpoint, "--host-rf-peer", false);
    config.peer_address = peerAddress;
    config.peer_port = peerPort;
    if (firstComma != std::string_view::npos) {
        peer.remove_prefix(firstComma + 1);
        const std::size_t secondComma = peer.find(',');
        config.frequency_hz =
            parseUnsigned(peer.substr(0, secondComma), "--host-rf-peer");
        if (secondComma != std::string_view::npos) {
            peer.remove_prefix(secondComma + 1);
            if (peer.find(',') != std::string_view::npos) {
                throw std::invalid_argument(
                    "--host-rf-peer accepts at most frequency and bandwidth");
            }
            config.bandwidth_hz =
                parseUnsigned(peer, "--host-rf-peer");
        }
    }
    return config;
}

bitling::daemon::EntangledChannelPeerConfig parseHostEntangledPeer(
    std::string_view role, std::string_view channel,
    std::string_view endpoints) {
    bitling::daemon::EntangledChannelPeerConfig config;
    if (role == "source") {
        config.role = bitling::daemon::EntangledPeerRole::Source;
    } else if (role == "sink") {
        config.role = bitling::daemon::EntangledPeerRole::Sink;
    } else {
        throw std::invalid_argument(
            "--host-entangled-peer role must be source or sink");
    }
    if (!bitling::sim::validChannelName(channel) ||
        channel.size() >
            bitling::daemon::EntangledChannelPeer::kMaxChannelIdBytes) {
        throw std::invalid_argument(
            "--host-entangled-peer needs a valid transport channel name");
    }
    config.channel_id = channel;
    const std::size_t separator = endpoints.find('=');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == endpoints.size()) {
        throw std::invalid_argument(
            "--host-entangled-peer endpoints must be LOCAL_IPV4:PORT=PEER_IPV4:PORT");
    }
    const auto [bindAddress, bindPort] =
        parseIpv4Endpoint(endpoints.substr(0, separator),
                          "--host-entangled-peer", true);
    const auto [peerAddress, peerPort] =
        parseIpv4Endpoint(endpoints.substr(separator + 1),
                          "--host-entangled-peer", false);
    config.bind_address = bindAddress;
    config.bind_port = bindPort;
    config.peer_address = peerAddress;
    config.peer_port = peerPort;
    return config;
}

std::filesystem::path defaultWorkspace() {
    if (const char* workspace = std::getenv("BITLING_WORKSPACE")) {
        return workspace;
    }
    if (const char* home = std::getenv("HOME")) {
        return std::filesystem::path(home) / ".local" / "share" / "bitling";
    }
    return "bitling-workspace";
}

RspOptIn parseRspOptIn(std::string_view value) {
    const std::size_t separator = value.rfind(':');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == value.size()) {
        throw std::invalid_argument("--rsp must be BOARD:PORT (0 selects a free port)");
    }
    unsigned port = 0;
    const std::string_view digits = value.substr(separator + 1);
    const auto parsed =
        std::from_chars(digits.data(), digits.data() + digits.size(), port);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() ||
        port > 65535) {
        throw std::invalid_argument("invalid --rsp TCP port");
    }
    return {std::string(value.substr(0, separator)),
            static_cast<std::uint16_t>(port)};
}

void usage() {
    std::cout
        << "Usage: bitlingd [--workspace DIR] [--socket PATH] [--fixed-step] "
           "[--demo|--living] [--host-uart BOARD] "
           "[--host-socket PART=ENDPOINT] [--host-rf-peer LOCAL=PEER[,FREQ,BW]] "
           "[--host-entangled-peer source|sink CHANNEL LOCAL=PEER] "
           "[--rsp BOARD:PORT]\n"
        << "  --fixed-step    advance only on explicit IPC step commands\n"
        << "  --demo          seed a new workspace with example boards/firmware\n"
        << "  --living        seed a new workspace with the six-board LivingDesk\n"
        << "  --host-uart ID  explicitly enable a PTY bridge for board ID\n"
        << "  --host-socket   explicitly bind a saved UART part to a local socket\n"
        << "  --host-rf-peer  explicitly connect a numeric IPv4 UDP RF peer\n"
        << "  --host-entangled-peer ROLE CHANNEL LOCAL=PEER opt in to one directed pin channel\n"
        << "  --rsp BOARD:PORT opt in to a localhost-only GDB RSP endpoint\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        std::filesystem::path workspacePath = defaultWorkspace();
        std::filesystem::path socketPath;
        bitling::daemon::WorkspaceOptions workspaceOptions;
        std::vector<RspOptIn> rspOptIns;
        bool fixedStep = false;
        for (int arg = 1; arg < argc; ++arg) {
            const std::string option = argv[arg];
            if (option == "--help" || option == "-h") {
                usage();
                return 0;
            }
            if (option == "--fixed-step") {
                fixedStep = true;
            } else if (option == "--demo") {
                workspaceOptions.demo = true;
            } else if (option == "--living") {
                workspaceOptions.living = true;
            } else if (option == "--workspace" || option == "--socket" ||
                       option == "--host-uart" || option == "--rsp" ||
                       option == "--host-socket" ||
                       option == "--host-rf-peer" ||
                       option == "--host-entangled-peer") {
                if (++arg >= argc) {
                    throw std::invalid_argument(option + " requires a value");
                }
                if (option == "--workspace") {
                    workspacePath = argv[arg];
                } else if (option == "--socket") {
                    socketPath = argv[arg];
                } else if (option == "--rsp") {
                    rspOptIns.push_back(parseRspOptIn(argv[arg]));
                } else if (option == "--host-socket") {
                    workspaceOptions.hostSockets.push_back(
                        parseHostSocketOptIn(argv[arg]));
                } else if (option == "--host-rf-peer") {
                    if (workspaceOptions.hostRfPeer) {
                        throw std::invalid_argument(
                            "--host-rf-peer may be specified only once");
                    }
                    workspaceOptions.hostRfPeer =
                        parseHostRfPeer(argv[arg]);
                } else if (option == "--host-entangled-peer") {
                    if (workspaceOptions.hostEntangledPeer) {
                        throw std::invalid_argument(
                            "--host-entangled-peer may be specified only once");
                    }
                    if (arg + 2 >= argc) {
                        throw std::invalid_argument(
                            "--host-entangled-peer requires ROLE CHANNEL LOCAL=PEER");
                    }
                    workspaceOptions.hostEntangledPeer =
                        parseHostEntangledPeer(argv[arg], argv[arg + 1],
                                               argv[arg + 2]);
                    arg += 2;
                } else {
                    workspaceOptions.hostUartBoards.emplace_back(argv[arg]);
                }
            } else {
                throw std::invalid_argument("unknown option: " + option);
            }
        }
        if (socketPath.empty()) {
            if (const char* socket = std::getenv("BITLING_SOCKET")) {
                socketPath = socket;
            } else {
                socketPath = workspacePath / "bitling.sock";
            }
        }

        sigset_t signals;
        ::sigemptyset(&signals);
        ::sigaddset(&signals, SIGINT);
        ::sigaddset(&signals, SIGTERM);
        if (::sigprocmask(SIG_BLOCK, &signals, nullptr) < 0) {
            throw std::runtime_error("cannot block termination signals");
        }

        bitling::daemon::WorkspaceLock workspaceLock(workspacePath);
        bitling::daemon::Workspace workspace(workspaceLock.directory());
        workspaceOptions.firmwareDirectory = BITLING_FIRMWARE_DIR;
        workspace.load(std::move(workspaceOptions));
        std::vector<std::unique_ptr<bitling::daemon::RspListener>> rspListeners;
        rspListeners.reserve(rspOptIns.size());
        for (const RspOptIn& option : rspOptIns) {
            auto listener = std::make_unique<bitling::daemon::RspListener>(
                workspace.rspCallbacks(option.board), option.port);
            listener->start();
            std::cout << "rsp board=" << option.board
                      << " address=127.0.0.1:" << listener->port() << '\n';
            rspListeners.push_back(std::move(listener));
        }
        bitling::daemon::IpcServer server(workspace, socketPath);
        server.start();
        std::cout << "bitlingd socket=" << server.socketPath().string()
                  << " mode=" << (fixedStep ? "fixed-step" : "realtime") << '\n';
        for (const std::string& bridge : workspace.hostUartPaths()) {
            std::cout << "host_uart " << bridge << '\n';
        }
        for (const std::string& endpoint : workspace.hostSocketPaths()) {
            std::cout << "host_socket " << endpoint << '\n';
        }
        std::cout.flush();

        using Clock = std::chrono::steady_clock;
        auto lastStep = Clock::now();
        bool stop = false;
        while (!stop && !workspace.shutdownRequested()) {
            timespec timeout{0, 5'000'000};
            siginfo_t signalInfo{};
            const int signal = ::sigtimedwait(&signals, &signalInfo, &timeout);
            if (signal == SIGINT || signal == SIGTERM) {
                stop = true;
                continue;
            }
            if (signal < 0 && errno != EAGAIN && errno != EINTR) {
                throw std::runtime_error("sigtimedwait failed");
            }
            workspace.refreshClock();
            if (fixedStep) {
                if (workspace.debugExecutionRequested()) {
                    workspace.step(8);
                }
                continue;
            }
            const auto now = Clock::now();
            const auto elapsed = now - lastStep;
            const auto elapsedNanos =
                std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            const auto quanta = elapsedNanos * 96'000 / 64'000'000'000LL;
            if (quanta > 0) {
                const auto count = static_cast<std::uint32_t>(
                    std::min<std::int64_t>(quanta, 10'000));
                workspace.step(count);
                lastStep += std::chrono::nanoseconds(
                    static_cast<std::int64_t>(count) * 64'000'000'000LL /
                    96'000);
            }
        }

        for (auto& listener : rspListeners) {
            listener->stop();
        }
        server.stop();
        workspace.closeBridges();
        workspace.save();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "bitlingd: " << error.what() << '\n';
        return 1;
    }
}
