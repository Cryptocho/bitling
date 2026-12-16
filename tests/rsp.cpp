#include "daemon/rsp.hpp"
#include "sim/desk.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

constexpr std::uint32_t kMemoryBase = 0x20000000u;

struct Breakpoint {
    bitling::RspBreakpoint type;
    std::uint32_t address;
    std::uint32_t length;
};

struct FakeTarget {
    std::vector<std::uint32_t> registers = std::vector<std::uint32_t>(68);
    std::array<std::uint8_t, 256> memory{};
    std::vector<Breakpoint> breakpoints;
    bool stopped = true;
    std::uint8_t signal = 5;

    FakeTarget() {
        for (std::size_t i = 0; i < registers.size(); ++i) {
            registers[i] = static_cast<std::uint32_t>(0x100 + i);
        }
        registers[0] = 0;
        registers[32] = 0x1000;
    }

    bitling::RspCallbacks callbacks() {
        return {
            [this] { return registers; },
            [this](std::span<const std::uint32_t> values) {
                if (values.size() != registers.size()) {
                    return false;
                }
                registers.assign(values.begin(), values.end());
                registers[0] = 0;
                return true;
            },
            [this](std::uint32_t address, std::span<std::uint8_t> output) {
                if (address < kMemoryBase || output.size() > memory.size() ||
                    address - kMemoryBase > memory.size() - output.size()) {
                    return false;
                }
                const auto offset = static_cast<std::size_t>(address - kMemoryBase);
                std::copy_n(memory.begin() + static_cast<std::ptrdiff_t>(offset),
                            output.size(), output.begin());
                return true;
            },
            [this](std::uint32_t address,
                   std::span<const std::uint8_t> input) {
                if (address < kMemoryBase || input.size() > memory.size() ||
                    address - kMemoryBase > memory.size() - input.size()) {
                    return false;
                }
                const auto offset = static_cast<std::size_t>(address - kMemoryBase);
                std::copy(input.begin(), input.end(),
                          memory.begin() + static_cast<std::ptrdiff_t>(offset));
                return true;
            },
            [this] {
                stopped = true;
                return true;
            },
            [this] {
                stopped = false;
                signal = 5;
                return true;
            },
            [this] {
                registers[32] += 4;
                stopped = true;
                signal = 5;
                return true;
            },
            [this] { return stopped; },
            [this] { return signal; },
            [this](bitling::RspBreakpoint type, std::uint32_t address,
                   std::uint32_t length) {
                breakpoints.push_back({type, address, length});
                return true;
            },
            [this](bitling::RspBreakpoint type, std::uint32_t address,
                   std::uint32_t length) {
                for (auto it = breakpoints.begin(); it != breakpoints.end(); ++it) {
                    if (it->type == type && it->address == address &&
                        it->length == length) {
                        breakpoints.erase(it);
                        return true;
                    }
                }
                return false;
            },
        };
    }
};

void sendAll(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto written = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        assert(written > 0);
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
}

void readAll(int fd, char* buffer, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const auto count = ::recv(fd, buffer + offset, size - offset, 0);
        assert(count > 0);
        offset += static_cast<std::size_t>(count);
    }
}

char hexDigit(unsigned value) {
    constexpr char digits[] = "0123456789abcdef";
    return digits[value & 0x0fu];
}

int hexValue(unsigned char c) {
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
}

std::string frame(std::string_view packet) {
    std::string result = "$";
    std::uint8_t checksum = 0;
    for (const char ch : packet) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte == '$' || byte == '#' || byte == '}' || byte == '*') {
            const char escaped[] = {'}', static_cast<char>(byte ^ 0x20u)};
            result.append(escaped, 2);
            checksum = static_cast<std::uint8_t>(checksum + escaped[0] +
                                                 escaped[1]);
        } else {
            result.push_back(ch);
            checksum = static_cast<std::uint8_t>(checksum + byte);
        }
    }
    result.push_back('#');
    result.push_back(hexDigit(checksum >> 4));
    result.push_back(hexDigit(checksum));
    return result;
}

std::string receivePacket(int fd) {
    char byte = 0;
    do {
        readAll(fd, &byte, 1);
    } while (byte != '$');

    std::string raw;
    std::uint8_t checksum = 0;
    bool escaped = false;
    for (;;) {
        readAll(fd, &byte, 1);
        if (byte == '#' && !escaped) {
            break;
        }
        raw.push_back(byte);
        checksum = static_cast<std::uint8_t>(
            checksum + static_cast<unsigned char>(byte));
        if (byte == '}' && !escaped) {
            escaped = true;
        } else {
            escaped = false;
        }
    }
    char check[2];
    readAll(fd, check, sizeof(check));
    const int hi = hexValue(static_cast<unsigned char>(check[0]));
    const int lo = hexValue(static_cast<unsigned char>(check[1]));
    assert(hi >= 0 && lo >= 0);
    assert(checksum == static_cast<std::uint8_t>((hi << 4) | lo));

    std::string packet;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        auto ch = static_cast<unsigned char>(raw[i]);
        if (ch == '}') {
            assert(++i < raw.size());
            ch = static_cast<unsigned char>(raw[i]) ^ 0x20u;
        }
        packet.push_back(static_cast<char>(ch));
    }
    return packet;
}

std::string exchange(int fd, std::string_view command, bool no_ack) {
    const auto bytes = frame(command);
    sendAll(fd, bytes);
    if (!no_ack) {
        char ack = 0;
        readAll(fd, &ack, 1);
        assert(ack == '+');
    }
    auto response = receivePacket(fd);
    if (!no_ack) {
        sendAll(fd, "+");
    }
    return response;
}

std::string hexNumber(std::size_t value) {
    std::string result;
    do {
        result.push_back(hexDigit(static_cast<unsigned>(value)));
        value >>= 4;
    } while (value != 0);
    std::reverse(result.begin(), result.end());
    return result;
}

std::string encodeRegisters(std::span<const std::uint32_t> registers) {
    std::string encoded;
    for (const auto value : registers) {
        for (unsigned byte = 0; byte < 4; ++byte) {
            const auto part = static_cast<std::uint8_t>(value >> (byte * 8));
            encoded.push_back(hexDigit(part >> 4));
            encoded.push_back(hexDigit(part));
        }
    }
    return encoded;
}

class RealDeskTarget {
public:
    RealDeskTarget(bitling::Desk& desk, std::string board)
        : desk_(desk), board_(std::move(board)),
          first_resume_(first_resume_promise_.get_future()) {}

    bitling::RspCallbacks callbacks() {
        return {
            [this] {
                std::lock_guard lock(simulation_mutex_);
                std::vector<std::uint32_t> registers(
                    desk_.debugRegisterCount(board_));
                if (!desk_.readDebugRegisters(board_, registers)) {
                    return std::vector<std::uint32_t>{};
                }
                return registers;
            },
            [this](std::span<const std::uint32_t> registers) {
                std::lock_guard lock(simulation_mutex_);
                return desk_.writeDebugRegisters(board_, registers);
            },
            [this](std::uint32_t address, std::span<std::uint8_t> bytes) {
                std::lock_guard lock(simulation_mutex_);
                return desk_.readPhysical(board_, address, bytes);
            },
            [this](std::uint32_t address,
                   std::span<const std::uint8_t> bytes) {
                std::lock_guard lock(simulation_mutex_);
                return desk_.writePhysical(board_, address, bytes);
            },
            [this] {
                std::lock_guard lock(simulation_mutex_);
                desk_.halt(board_);
                return true;
            },
            [this] {
                std::lock_guard lock(simulation_mutex_);
                desk_.resume(board_);
                if (!resume_notified_.exchange(true)) {
                    first_resume_promise_.set_value();
                }
                return true;
            },
            [this] {
                std::lock_guard lock(simulation_mutex_);
                desk_.debugStep(board_);
                return true;
            },
            [this] {
                std::lock_guard lock(simulation_mutex_);
                return desk_.isHalted(board_);
            },
            [] { return std::uint8_t{5}; },
            [this](bitling::RspBreakpoint type, std::uint32_t address,
                   std::uint32_t length) {
                std::lock_guard lock(simulation_mutex_);
                const auto kind = type == bitling::RspBreakpoint::Software
                    ? bitling::BreakpointKind::Software
                    : bitling::BreakpointKind::Hardware;
                return desk_.setBreakpoint(board_, address, kind, length);
            },
            [this](bitling::RspBreakpoint type, std::uint32_t address,
                   std::uint32_t length) {
                std::lock_guard lock(simulation_mutex_);
                const auto kind = type == bitling::RspBreakpoint::Software
                    ? bitling::BreakpointKind::Software
                    : bitling::BreakpointKind::Hardware;
                return desk_.removeBreakpoint(board_, address, kind, length);
            },
        };
    }

    bool halted() {
        std::lock_guard lock(simulation_mutex_);
        return desk_.isHalted(board_);
    }

    std::uint64_t cycles() {
        std::lock_guard lock(simulation_mutex_);
        return desk_.board(board_).cycles;
    }

    std::optional<bitling::DebugBreakpoint> breakpointHit() {
        std::lock_guard lock(simulation_mutex_);
        return desk_.debugBreakpointHit(board_);
    }

    void stepQuantum() {
        std::lock_guard lock(simulation_mutex_);
        desk_.step();
    }

    bool waitForResume() {
        return first_resume_.wait_for(std::chrono::seconds(2)) ==
               std::future_status::ready;
    }

private:
    bitling::Desk& desk_;
    std::string board_;
    std::mutex simulation_mutex_;
    std::promise<void> first_resume_promise_;
    std::future<void> first_resume_;
    std::atomic_bool resume_notified_ = false;
};

void testRSP() {
    FakeTarget target;
    int sockets[2]{};
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    std::thread server([&] {
        bitling::RspServer rsp(target.callbacks());
        rsp.run(sockets[1]);
    });

    // Bad checksums are rejected without ending the session.
    sendAll(sockets[0], "$?#00");
    char ack = 0;
    readAll(sockets[0], &ack, 1);
    assert(ack == '-');

    const auto supported = exchange(sockets[0], "qSupported", false);
    assert(supported.find("QStartNoAckMode+") != std::string::npos);
    assert(supported.find("swbreak+") != std::string::npos);
    assert(supported.find("hwbreak+") != std::string::npos);
    assert(exchange(sockets[0], "QStartNoAckMode", false) == "OK");

    const auto registers = exchange(sockets[0], "g", true);
    assert(registers.size() == target.registers.size() * 8);
    assert(registers.substr(8, 8) == "01010000");
    assert(exchange(sockets[0], "P1=78563412", true) == "OK");
    assert(exchange(sockets[0], "p1", true) == "78563412");

    auto updated = target.registers;
    updated[1] = 0xaabbccddu;
    updated[32] = 0x2000;
    assert(exchange(sockets[0], "G" + encodeRegisters(updated), true) == "OK");
    assert(exchange(sockets[0], "g", true).substr(8, 8) == "ddccbbaa");

    assert(exchange(sockets[0], "M20000000,3:414243", true) == "OK");
    assert(exchange(sockets[0], "m20000000,3", true) == "414243");
    std::string binary_write = "X20000010,4:";
    binary_write.append("$#}\0", 4);
    assert(exchange(sockets[0], binary_write, true) == "OK");
    assert(target.memory[16] == '$' && target.memory[17] == '#' &&
           target.memory[18] == '}' && target.memory[19] == 0);

    assert(exchange(sockets[0], "Z0,1000,4", true) == "OK");
    assert(exchange(sockets[0], "Z1,1004,2", true) == "OK");
    assert(target.breakpoints.size() == 2);
    assert(target.breakpoints[0].type == bitling::RspBreakpoint::Software);
    assert(target.breakpoints[1].type == bitling::RspBreakpoint::Hardware);
    assert(exchange(sockets[0], "z0,1000,4", true) == "OK");
    assert(exchange(sockets[0], "z1,1004,2", true) == "OK");
    assert(target.breakpoints.empty());

    std::string xml;
    for (std::size_t offset = 0;;) {
        const auto request = "qXfer:features:read:target.xml:" +
            hexNumber(offset) + ",1000";
        const auto chunk = exchange(sockets[0], request, true);
        assert(!chunk.empty() && (chunk[0] == 'm' || chunk[0] == 'l'));
        xml.append(chunk.begin() + 1, chunk.end());
        offset = xml.size();
        if (chunk[0] == 'l') {
            break;
        }
    }
    assert(xml.find("name=\"x0\"") != std::string::npos);
    assert(xml.find("name=\"pc\"") != std::string::npos);
    assert(xml.find("name=\"f0\"") != std::string::npos);
    assert(xml.find("name=\"fcsr\"") != std::string::npos);

    assert(exchange(sockets[0], "s", true) == "S05");
    assert(target.registers[32] == 0x2004);

    sendAll(sockets[0], frame("c"));
    sendAll(sockets[0], "\x03");
    assert(receivePacket(sockets[0]) == "S02");
    assert(exchange(sockets[0], "?", true) == "S02");
    assert(exchange(sockets[0], "D", true) == "OK");
    assert(!target.stopped);

    server.join();
    ::close(sockets[0]);
    ::close(sockets[1]);
}

void testDeskBreakpointAndDetach() {
    bitling::Desk desk;
    const std::string board = desk.addBoard("debug-board", bitling::Chip::M0);
    const std::array<std::uint8_t, 4> loop = {0x6f, 0x00, 0x00, 0x00};
    desk.flash(board, loop);
    RealDeskTarget target(desk, board);
    bitling::RspServer rsp(target.callbacks());

    // Constructing the listener's callbacks must not halt an idle board.
    assert(!desk.isHalted(board));
    int sockets[2]{};
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    std::thread server([&] { rsp.run(sockets[1]); });

    assert(exchange(sockets[0], "?", false) == "S05");
    assert(target.halted());
    assert(exchange(sockets[0], "qSupported", false).find("swbreak+") !=
           std::string::npos);
    const auto before_step = target.cycles();
    assert(exchange(sockets[0], "s", false) == "S05");
    assert(target.halted());
    assert(target.cycles() > before_step);

    assert(exchange(sockets[0], "Z0,0,4", false) == "OK");
    sendAll(sockets[0], frame("c"));
    char ack = 0;
    readAll(sockets[0], &ack, 1);
    assert(ack == '+');
    assert(target.waitForResume());

    // Run a real Desk quantum while continue is active; its CPU breakpoint
    // comparator should halt before completing another loop iteration.
    target.stepQuantum();
    assert(receivePacket(sockets[0]) == "S05");
    sendAll(sockets[0], "+");
    assert(target.halted());
    const auto hit = target.breakpointHit();
    assert(hit);
    assert(hit->address == 0);
    assert(hit->kind == bitling::DebugBreakpoint::Kind::Software);

    assert(exchange(sockets[0], "z0,0,4", false) == "OK");
    const auto before_detach = target.cycles();
    assert(exchange(sockets[0], "D", false) == "OK");
    server.join();

    assert(!target.halted());
    target.stepQuantum();
    assert(target.cycles() > before_detach);
    ::close(sockets[0]);
    ::close(sockets[1]);
}

} // namespace

int main() {
    testRSP();
    testDeskBreakpointAndDetach();
}
