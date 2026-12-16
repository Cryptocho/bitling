#include "client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

using json = nlohmann::json;

std::filesystem::path defaultSocket() {
    if (const char* socket = std::getenv("BITLING_SOCKET")) {
        return socket;
    }
    if (const char* workspace = std::getenv("BITLING_WORKSPACE")) {
        return std::filesystem::path(workspace) / "bitling.sock";
    }
    if (const char* home = std::getenv("HOME")) {
        return std::filesystem::path(home) / ".local" / "share" /
               "bitling" / "bitling.sock";
    }
    return std::filesystem::path("bitling-workspace") / "bitling.sock";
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

std::vector<std::uint8_t> decodeBase64(std::string_view encoded) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (encoded.size() % 4 != 0) {
        throw std::invalid_argument("invalid base64 response");
    }
    std::vector<std::uint8_t> result;
    result.reserve((encoded.size() / 4) * 3);
    for (std::size_t i = 0; i < encoded.size(); i += 4) {
        std::uint32_t word = 0;
        unsigned padding = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const char c = encoded[i + j];
            if (c == '=') {
                ++padding;
                word <<= 6;
                continue;
            }
            if (padding != 0) {
                throw std::invalid_argument("invalid base64 padding");
            }
            const std::size_t value = alphabet.find(c);
            if (value == std::string_view::npos) {
                throw std::invalid_argument("invalid base64 response");
            }
            word = (word << 6) | static_cast<std::uint32_t>(value);
        }
        if (padding > 2 || (padding != 0 && i + 4 != encoded.size())) {
            throw std::invalid_argument("invalid base64 padding");
        }
        result.push_back(static_cast<std::uint8_t>(word >> 16));
        if (padding < 2) {
            result.push_back(static_cast<std::uint8_t>(word >> 8));
        }
        if (padding == 0) {
            result.push_back(static_cast<std::uint8_t>(word));
        }
    }
    return result;
}

std::string encodeHex(std::string_view bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0f]);
    }
    return result;
}

void writePty(int fd, std::string_view bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t written = ::write(fd, bytes.data() + offset,
                                        bytes.size() - offset);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd event{fd, POLLOUT, 0};
            if (::poll(&event, 1, 1'000) > 0) {
                continue;
            }
        }
        throw std::runtime_error("cannot write to host_uart PTY");
    }
}

std::string readPty(int fd, std::size_t maximum) {
    std::string result;
    result.reserve(maximum);
    while (result.size() < maximum) {
        pollfd event{fd, POLLIN, 0};
        const int timeout = result.empty() ? 1'000 : 30;
        const int ready = ::poll(&event, 1, timeout);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            throw std::runtime_error("cannot poll host_uart PTY");
        }
        if (ready == 0) {
            break;
        }
        std::array<char, 4096> buffer{};
        const std::size_t capacity =
            std::min(buffer.size(), maximum - result.size());
        const ssize_t count = ::read(fd, buffer.data(), capacity);
        if (count > 0) {
            result.append(buffer.data(), static_cast<std::size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        break;
    }
    return result;
}

[[noreturn]] void usageError() {
    throw std::invalid_argument(
        "usage: bitlingctl [--socket PATH] status|boards|board add ID [CHIP] "
        "[--perfboard-36x24] [--soc-ram-mib 4..16]|"
        "board flash ID ELF|board inspect ID|board reset ID|board power ID on|off|"
        "board shell ID ASSET|none|"
        "component add ID TYPE [OHMS|CHANNEL] [OPTIONS]|"
        "component remove ID|component channel ID CHANNEL|components|"
        "wire|solder|disconnect|desolder DEVICE PIN DEVICE PIN|"
        "button ID on|off|pull DEVICE PIN none|up|down|"
        "step [--quanta N]|pin ID PIN|net DEVICE PIN|samples DEVICE PIN [MAX]|"
        "oled ID [--png FILE]|uart read|write ENDPOINT [COUNT|TEXT]|"
        "chrono [attach BOARD [ID]|BOARD]|nvram ID [WORD]|"
        "host-uart [ENDPOINT]|host-socket list|rf|rf-peer|"
        "entangled-peer|shutdown");
}

std::uint32_t parseQuanta(const char* text) {
    const unsigned long value = std::stoul(text);
    if (value > 1'000'000) {
        throw std::invalid_argument("step limit is 1000000 quanta");
    }
    return static_cast<std::uint32_t>(value);
}

json makeRequest(const std::string& method, const json& params = json::object()) {
    static std::uint64_t nextId = 1;
    return json{{"jsonrpc", "2.0"},
                {"id", nextId++},
                {"method", method},
                {"params", params}};
}

} // namespace

int main(int argc, char** argv) {
    try {
        std::filesystem::path socket = defaultSocket();
        int arg = 1;
        if (arg < argc && std::string_view(argv[arg]) == "--socket") {
            if (++arg >= argc) {
                usageError();
            }
            socket = argv[arg++];
        }
        if (arg >= argc) {
            usageError();
        }
        const std::string command = argv[arg++];
        if (command == "--help" || command == "help") {
            std::cout
                << "Usage: bitlingctl [--socket PATH] status|boards|components|"
                   "connections|board ...|component add ...|wire|solder|"
                   "disconnect|desolder ...|button ...|pull ...|step [--quanta N]|"
                   "pin ...|net ...|samples ...|oled ...|uart ...|chrono ...|"
                   "nvram ...|host-uart ...|host-socket list|rf|rf-peer|"
                   "frame|shutdown\n";
            return 0;
        }
        bitling::daemon::Client client(socket);
        json request;
        std::string uartOperation;
        std::string uartEndpoint;
        std::string uartPayload;
        std::size_t uartReadMaximum = 256;
        std::string pngOutput;

        if (command == "status" || command == "boards" ||
            command == "components" || command == "connections" ||
            command == "host-uart" || command == "host-socket" ||
            command == "rf" || command == "rf-peer" ||
            command == "entangled-peer" ||
            command == "shutdown") {
            if (command == "host-uart" && arg < argc) {
                if (arg + 1 != argc) {
                    usageError();
                }
                if (std::string_view(argv[arg]) == "list") {
                    request = makeRequest("host_uart.list");
                } else {
                    request = makeRequest("host_uart.enable", {{"id", argv[arg]}});
                }
                arg = argc;
            } else if (command == "host-socket") {
                if (arg + 1 != argc ||
                    std::string_view(argv[arg]) != "list") {
                    usageError();
                }
                request = makeRequest("host_socket.list");
            } else if (command == "rf" || command == "rf-peer" ||
                       command == "entangled-peer") {
                if (arg != argc) {
                    usageError();
                }
                request = makeRequest(command == "rf" ? "rf.telemetry"
                                 : command == "rf-peer"
                                       ? "host_rf_peer.status"
                                       : "host_entangled_peer.status");
            } else if (arg != argc) {
                usageError();
            } else {
                const std::string method =
                    command == "boards" ? "board.list" :
                    command == "components" ? "component.list" :
                    command == "connections" ? "connection.list" :
                    command == "host-uart" ? "host_uart.list" : command;
                request = makeRequest(method);
            }
        } else if (command == "chrono") {
            if (arg == argc) {
                request = makeRequest("chrono.read");
            } else if (std::string_view(argv[arg]) == "attach") {
                if (arg + 2 > argc || arg + 3 < argc) {
                    usageError();
                }
                const std::string board = argv[arg + 1];
                json params{{"board", board}};
                if (arg + 2 < argc) {
                    params["id"] = argv[arg + 2];
                }
                request = makeRequest("chrono.attach", params);
            } else if (arg + 1 == argc) {
                request = makeRequest("chrono.read", {{"board", argv[arg]}});
            } else {
                usageError();
            }
        } else if (command == "step") {
            if (arg < argc && std::string_view(argv[arg]) == "--quanta") {
                ++arg;
            }
            const std::uint32_t quanta =
                arg < argc ? parseQuanta(argv[arg++]) : 1;
            if (arg != argc) {
                usageError();
            }
            request = makeRequest("step", {{"quanta", quanta}});
        } else if (command == "frame") {
            if (arg + 1 < argc) {
                usageError();
            }
            json params = json::object();
            if (arg < argc) {
                params["layout_revision"] =
                    static_cast<std::uint64_t>(std::stoull(argv[arg++], nullptr, 0));
            }
            request = makeRequest("workbench.frame", params);
        } else if (command == "pin") {
            if (arg + 2 != argc) {
                usageError();
            }
            request = makeRequest("pin.read",
                                  {{"id", argv[arg]}, {"pin", argv[arg + 1]}});
        } else if (command == "net" || command == "samples") {
            if (arg + 2 > argc || arg + 3 < argc) {
                usageError();
            }
            const std::string device = argv[arg++];
            const std::string pin = argv[arg++];
            if (command == "net") {
                if (arg != argc) {
                    usageError();
                }
                request = makeRequest(
                    "net.read", {{"pin", {{"device", device}, {"pin", pin}}}});
            } else {
                const std::size_t maximum = arg < argc
                    ? static_cast<std::size_t>(std::stoul(argv[arg++], nullptr, 0))
                    : 0;
                request = makeRequest(
                    "pin.samples",
                    {{"pin", {{"device", device}, {"pin", pin}}},
                     {"max_samples", maximum}});
            }
        } else if (command == "adc-samples") {
            if (arg >= argc || arg + 3 < argc) {
                usageError();
            }
            const std::string board = argv[arg++];
            const unsigned channel = arg < argc
                ? static_cast<unsigned>(std::stoul(argv[arg++], nullptr, 0))
                : 0;
            const std::size_t maximum = arg < argc
                ? static_cast<std::size_t>(std::stoul(argv[arg++], nullptr, 0))
                : 0;
            request = makeRequest("adc.samples",
                                  {{"board", board}, {"channel", channel},
                                   {"max_samples", maximum}});
        } else if (command == "oled") {
            if (arg >= argc) {
                usageError();
            }
            const std::string id = argv[arg++];
            if (arg == argc) {
                request = makeRequest("oled.read", {{"id", id}});
            } else if (arg + 2 == argc &&
                       std::string_view(argv[arg++]) == "--png") {
                pngOutput = argv[arg++];
                request = makeRequest("oled.png", {{"id", id}});
            } else {
                usageError();
            }
        } else if (command == "led") {
            if (arg + 1 != argc) {
                usageError();
            }
            request = makeRequest("led.read", {{"id", argv[arg]}});
        } else if (command == "uart") {
            if (arg + 2 > argc) {
                usageError();
            }
            uartOperation = argv[arg++];
            uartEndpoint = argv[arg++];
            if (uartOperation == "write" && arg + 1 == argc) {
                uartPayload = argv[arg++];
            } else if (uartOperation == "read" &&
                       (arg == argc || arg + 1 == argc)) {
                if (arg < argc) {
                    uartReadMaximum = static_cast<std::size_t>(
                        std::stoul(argv[arg++], nullptr, 0));
                }
                if (uartReadMaximum == 0 || uartReadMaximum > 1'048'576) {
                    throw std::invalid_argument(
                        "UART read size must be between 1 and 1048576 bytes");
                }
            } else {
                usageError();
            }
            request = makeRequest("host_uart.enable", {{"id", uartEndpoint}});
        } else if (command == "component") {
            if (arg >= argc) {
                usageError();
            }
            const std::string action = argv[arg++];
            if (action == "remove") {
                if (arg + 1 != argc) {
                    usageError();
                }
                request = makeRequest("component.remove", {{"id", argv[arg]}});
            } else if (action == "channel") {
                if (arg + 2 != argc) {
                    usageError();
                }
                request = makeRequest(
                    "workbench.command",
                    {{"type", "channel"}, {"id", argv[arg]},
                     {"channel_id", argv[arg + 1]}});
            } else if (action == "add") {
                if (arg + 2 > argc) {
                    usageError();
                }
                const std::string id = argv[arg++];
                const std::string type = argv[arg++];
                json params{{"id", id}, {"type", type}};
                const auto parseBoardOption = [&] {
                    while (arg < argc) {
                        const std::string option = argv[arg++];
                        if (option == "--board" ||
                            option == "--ohms" ||
                            option == "--normalized-value" ||
                            option == "--capacitance-farads") {
                            if (arg >= argc) {
                                usageError();
                            }
                            const std::string_view value = argv[arg++];
                            if (option == "--board") {
                                params["board"] = value;
                            } else if (option == "--ohms") {
                                params["ohms"] = std::stof(std::string(value));
                            } else if (option == "--normalized-value") {
                                params["normalized_value"] =
                                    std::stof(std::string(value));
                            } else {
                                params["capacitance_farads"] =
                                    std::stod(std::string(value));
                            }
                        } else {
                            usageError();
                        }
                    }
                };
                if (type == "resistor") {
                    if (arg < argc &&
                        std::string_view(argv[arg]) != "--board" &&
                        std::string_view(argv[arg]) != "--ohms") {
                        params["ohms"] = std::stof(argv[arg++]);
                    }
                    parseBoardOption();
                    if (!params.contains("ohms")) {
                        usageError();
                    }
                } else if (type == "led") {
                    if (arg < argc &&
                        std::string_view(argv[arg]) != "--board") {
                        params["forward_voltage"] = std::stof(argv[arg++]);
                    }
                    if (arg < argc &&
                        std::string_view(argv[arg]) != "--board") {
                        params["max_current_ma"] = std::stof(argv[arg++]);
                    }
                    parseBoardOption();
                } else if (type == "oled" || type == "button" ||
                           type == "pot" || type == "speaker" ||
                           type == "piezo" || type == "echo_crystal" ||
                           type == "host_audio_out" ||
                           type == "ether_sense") {
                    parseBoardOption();
                } else if (type == "entangled_pin") {
                    if (arg >= argc ||
                        std::string_view(argv[arg]) == "--board") {
                        usageError();
                    }
                    params["channel_id"] = argv[arg++];
                    parseBoardOption();
                } else if (type == "host_uart" || type == "chrono_cell") {
                    if (arg + 1 != argc) {
                        usageError();
                    }
                    params["board"] = argv[arg++];
                    if (type == "host_uart") {
                        request = makeRequest(
                            "host_uart.add",
                            {{"id", id}, {"board", params["board"]}});
                    }
                } else {
                    parseBoardOption();
                }
                if (request.is_null()) {
                    request = makeRequest("component.add", params);
                }
            } else {
                usageError();
            }
        } else if (command == "wire" || command == "solder" ||
                   command == "disconnect" || command == "desolder") {
            if (arg + 4 != argc) {
                usageError();
            }
            const std::string aDevice = argv[arg++];
            const std::string aPin = argv[arg++];
            const std::string bDevice = argv[arg++];
            const std::string bPin = argv[arg++];
            const bool remove = command == "disconnect" || command == "desolder";
            request = makeRequest(remove ? "connection.remove" : "connection.add",
                                  {{"a", {{"device", aDevice}, {"pin", aPin}}},
                                   {"b", {{"device", bDevice}, {"pin", bPin}}},
                                   {"kind", (command == "solder" || command == "desolder")
                                                ? "solder" : "wire"}});
        } else if (command == "button") {
            if (arg < argc && std::string_view(argv[arg]) == "read") {
                if (arg + 2 != argc) {
                    usageError();
                }
                request = makeRequest("button.read", {{"id", argv[arg + 1]}});
                arg += 2;
            } else if (arg + 2 == argc) {
                const std::string id = argv[arg++];
                const std::string state = argv[arg++];
                if (state != "on" && state != "off") {
                    usageError();
                }
                request = makeRequest("button.set",
                                      {{"id", id}, {"pressed", state == "on"}});
            } else {
                usageError();
            }
        } else if (command == "pull") {
            if (arg + 3 != argc) {
                usageError();
            }
            const std::string device = argv[arg++];
            const std::string pin = argv[arg++];
            const std::string pull = argv[arg++];
            request = makeRequest("pull.set",
                                  {{"pin", {{"device", device}, {"pin", pin}}},
                                   {"pull", pull}});
        } else if (command == "board") {
            if (arg >= argc) {
                usageError();
            }
            const std::string action = argv[arg++];
            if (action == "add") {
                if (arg >= argc) {
                    usageError();
                }
                const std::string id = argv[arg++];
                std::string chip = "BL-M0";
                if (arg < argc && !std::string_view(argv[arg]).starts_with("--")) {
                    chip = argv[arg++];
                }
                json params{{"id", id}, {"chip", chip}};
                while (arg < argc) {
                    const std::string option = argv[arg++];
                    if (option == "--perfboard-36x24") {
                        params["substrate_asset"] = "perfboard_36x24";
                        params["grid_width"] = 36;
                        params["grid_height"] = 24;
                    } else if (option == "--soc-ram-mib") {
                        if (arg >= argc) {
                            usageError();
                        }
                        const unsigned mib =
                            static_cast<unsigned>(std::stoul(argv[arg++]));
                        if (mib < 4 || mib > 16) {
                            throw std::invalid_argument(
                                "SOC RAM must be 4-16 MiB");
                        }
                        params["soc_ram_bytes"] =
                            static_cast<std::uint32_t>(mib) * 1024U * 1024U;
                    } else {
                        usageError();
                    }
                }
                request = makeRequest("board.add", std::move(params));
            } else if (action == "flash") {
                if (arg + 2 != argc) {
                    usageError();
                }
                const std::string id = argv[arg++];
                const std::filesystem::path path = argv[arg++];
                const auto size = std::filesystem::file_size(path);
                if (size > 16 * 1024 * 1024) {
                    throw std::invalid_argument("firmware image exceeds 16 MiB");
                }
                std::ifstream file(path, std::ios::binary);
                if (!file) {
                    throw std::runtime_error("cannot open firmware file: " + path.string());
                }
                const std::vector<std::uint8_t> bytes{
                    std::istreambuf_iterator<char>(file), {}};
                request = makeRequest("board.flash",
                                      {{"id", id},
                                       {"image_base64", encodeBase64(bytes)}});
            } else if (action == "inspect" || action == "reset") {
                if (arg + 1 != argc) {
                    usageError();
                }
                const std::string id = argv[arg++];
                request = makeRequest(action == "inspect" ? "board.inspect"
                                                           : "board.reset",
                                      {{"id", id}});
            } else if (action == "power") {
                if (arg + 2 != argc) {
                    usageError();
                }
                const std::string id = argv[arg++];
                const std::string value = argv[arg++];
                if (value != "on" && value != "off") {
                    usageError();
                }
                request = makeRequest("board.power",
                                      {{"id", id}, {"powered", value == "on"}});
            } else if (action == "shell") {
                if (arg + 2 != argc) {
                    usageError();
                }
                const std::string id = argv[arg++];
                std::string asset = argv[arg++];
                if (asset == "none") {
                    asset.clear();
                }
                request = makeRequest(
                    "workbench.command",
                    {{"type", "board_shell"}, {"board", id},
                     {"shell_asset", std::move(asset)}});
            } else {
                usageError();
            }
        } else if (command == "nvram") {
            if (arg >= argc || arg + 2 < argc) {
                usageError();
            }
            const std::string id = argv[arg++];
            if (arg == argc) {
                request = makeRequest("nvram.read", {{"id", id}});
            } else {
                const auto value = static_cast<std::uint32_t>(std::stoul(argv[arg++], nullptr, 0));
                request = makeRequest("nvram.write", {{"id", id}, {"word", value}});
            }
        } else {
            usageError();
        }
        const json response = client.request(request);
        if (!pngOutput.empty()) {
            const std::vector<std::uint8_t> png =
                decodeBase64(response.at("png_base64").get<std::string>());
            std::ofstream file(pngOutput, std::ios::binary | std::ios::trunc);
            if (!file) {
                throw std::runtime_error("cannot create PNG file: " + pngOutput);
            }
            file.write(reinterpret_cast<const char*>(png.data()),
                       static_cast<std::streamsize>(png.size()));
            if (!file) {
                throw std::runtime_error("failed writing PNG file: " + pngOutput);
            }
            std::cout << json{{"path", pngOutput},
                              {"width", response.value("width", 128)},
                              {"height", response.value("height", 64)},
                              {"bytes", png.size()}}
                             .dump(2)
                      << '\n';
            return 0;
        }
        if (!uartOperation.empty()) {
            const std::string path = response.at("path").get<std::string>();
            const int fd = ::open(path.c_str(),
                                  O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                throw std::runtime_error("open host_uart PTY: " +
                                         std::string(std::strerror(errno)));
            }
            try {
                if (uartOperation == "write") {
                    writePty(fd, uartPayload);
                    std::cout << json{{"endpoint", uartEndpoint},
                                      {"written", uartPayload.size()}}
                                     .dump(2)
                              << '\n';
                } else {
                    const std::string data = readPty(fd, uartReadMaximum);
                    std::cout << json{{"endpoint", uartEndpoint},
                                      {"bytes", data.size()},
                                      {"hex", encodeHex(data)}}
                                     .dump(2)
                              << '\n';
                }
            } catch (...) {
                ::close(fd);
                throw;
            }
            ::close(fd);
            return 0;
        }
        std::cout << response.dump(2) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "bitlingctl: " << error.what() << '\n';
        return 1;
    }
}
