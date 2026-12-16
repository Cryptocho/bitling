#include "daemon/rsp.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace bitling {
namespace {

constexpr std::size_t kMaxPacketSize = 4096;
constexpr std::size_t kMaxWirePacketSize = kMaxPacketSize * 2 + 16;
constexpr std::size_t kMaxMemoryAccess = 2048;
constexpr std::size_t kPcRegister = 32;

enum class ReadResult { Packet, Closed };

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

char hexDigit(unsigned value) {
    constexpr char digits[] = "0123456789abcdef";
    return digits[value & 0x0fu];
}

bool parseHex(std::string_view text, std::uint32_t& value) {
    if (text.empty()) {
        return false;
    }
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(),
                                        parsed, 16);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        parsed > UINT32_MAX) {
        return false;
    }
    value = static_cast<std::uint32_t>(parsed);
    return true;
}

bool parseHexSize(std::string_view text, std::size_t& value) {
    if (text.empty()) {
        return false;
    }
    std::uint64_t parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(),
                                        parsed, 16);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        parsed > SIZE_MAX) {
        return false;
    }
    value = static_cast<std::size_t>(parsed);
    return true;
}

bool parseHexBytes(std::string_view text, std::vector<std::uint8_t>& bytes) {
    if ((text.size() & 1u) != 0) {
        return false;
    }
    bytes.clear();
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const auto high = hexValue(static_cast<unsigned char>(text[i]));
        const auto low = hexValue(static_cast<unsigned char>(text[i + 1]));
        if (high < 0 || low < 0) {
            return false;
        }
        bytes.push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return true;
}

std::string encodeHex(std::span<const std::uint8_t> bytes) {
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        result.push_back(hexDigit(byte >> 4));
        result.push_back(hexDigit(byte));
    }
    return result;
}

bool decodePacket(std::string_view raw, std::string& packet) {
    packet.clear();
    packet.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        auto ch = static_cast<unsigned char>(raw[i]);
        if (ch == '}') {
            if (++i == raw.size()) {
                return false;
            }
            ch = static_cast<unsigned char>(raw[i]) ^ 0x20u;
        }
        packet.push_back(static_cast<char>(ch));
        if (packet.size() > kMaxPacketSize) {
            return false;
        }
    }
    return true;
}

bool writeAll(int fd, std::string_view bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = ::send(fd, bytes.data() + offset, bytes.size() - offset,
                                  MSG_NOSIGNAL);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

enum class ByteResult { Data, Timeout, Closed };

ByteResult readByte(int fd, std::uint8_t& byte, int timeout_ms) {
    pollfd descriptor{fd, POLLIN, 0};
    int ready;
    do {
        ready = ::poll(&descriptor, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready == 0) {
        return ByteResult::Timeout;
    }
    if (ready < 0 || (descriptor.revents & (POLLERR | POLLNVAL)) != 0) {
        return ByteResult::Closed;
    }
    if ((descriptor.revents & POLLIN) == 0 &&
        (descriptor.revents & POLLHUP) != 0) {
        return ByteResult::Closed;
    }
    char value = 0;
    ssize_t count;
    do {
        count = ::recv(fd, &value, 1, 0);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) {
        return ByteResult::Closed;
    }
    byte = static_cast<std::uint8_t>(value);
    return ByteResult::Data;
}

ReadResult readPacket(int fd, bool no_ack, std::string& packet) {
    for (;;) {
        std::uint8_t byte = 0;
        const auto first = readByte(fd, byte, -1);
        if (first != ByteResult::Data) {
            return ReadResult::Closed;
        }
        if (byte == 0x03) {
            packet.assign(1, '\x03');
            return ReadResult::Packet;
        }
        if (byte != '$') {
            continue;
        }

        std::string raw;
        raw.reserve(128);
        std::uint8_t checksum = 0;
        bool escaped = false;
        bool too_large = false;
        for (;;) {
            const auto next = readByte(fd, byte, -1);
            if (next != ByteResult::Data) {
                return ReadResult::Closed;
            }
            if (byte == '#' && !escaped) {
                break;
            }
            checksum = static_cast<std::uint8_t>(checksum + byte);
            if (raw.size() < kMaxWirePacketSize) {
                raw.push_back(static_cast<char>(byte));
            } else {
                too_large = true;
            }
            if (byte == '}' && !escaped) {
                escaped = true;
            } else {
                escaped = false;
            }
        }

        std::uint8_t check_hi = 0;
        std::uint8_t check_lo = 0;
        if (readByte(fd, check_hi, -1) != ByteResult::Data ||
            readByte(fd, check_lo, -1) != ByteResult::Data) {
            return ReadResult::Closed;
        }
        const int hi = hexValue(check_hi);
        const int lo = hexValue(check_lo);
        const bool checksum_ok = hi >= 0 && lo >= 0 &&
            checksum == static_cast<std::uint8_t>((hi << 4) | lo);
        const bool packet_ok = checksum_ok && !too_large &&
                               decodePacket(raw, packet);
        if (!no_ack) {
            if (!writeAll(fd, packet_ok ? "+" : "-")) {
                return ReadResult::Closed;
            }
        }
        if (packet_ok) {
            return ReadResult::Packet;
        }
    }
}

bool parseAddressLength(std::string_view text, std::uint32_t& address,
                        std::size_t& length) {
    const auto comma = text.find(',');
    if (comma == std::string_view::npos ||
        !parseHex(text.substr(0, comma), address) ||
        !parseHexSize(text.substr(comma + 1), length)) {
        return false;
    }
    return length <= kMaxMemoryAccess &&
        (length == 0 || address <= UINT32_MAX - (length - 1));
}

std::vector<std::uint32_t> decodeRegisters(
    std::span<const std::uint8_t> bytes) {
    std::vector<std::uint32_t> registers;
    registers.reserve(bytes.size() / 4);
    for (std::size_t i = 0; i < bytes.size(); i += 4) {
        registers.push_back(
            static_cast<std::uint32_t>(bytes[i]) |
            (static_cast<std::uint32_t>(bytes[i + 1]) << 8) |
            (static_cast<std::uint32_t>(bytes[i + 2]) << 16) |
            (static_cast<std::uint32_t>(bytes[i + 3]) << 24));
    }
    return registers;
}

std::vector<std::uint8_t> encodeRegisters(
    std::span<const std::uint32_t> registers) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(registers.size() * 4);
    for (const auto reg : registers) {
        bytes.push_back(static_cast<std::uint8_t>(reg));
        bytes.push_back(static_cast<std::uint8_t>(reg >> 8));
        bytes.push_back(static_cast<std::uint8_t>(reg >> 16));
        bytes.push_back(static_cast<std::uint8_t>(reg >> 24));
    }
    return bytes;
}

std::string registerName(std::size_t index, std::size_t count) {
    if (index < 32) {
        return "x" + std::to_string(index);
    }
    if (index == 32) {
        return "pc";
    }
    if (count == 68) {
        if (index < 65) {
            return "f" + std::to_string(index - 33);
        }
        if (index == 65) {
            return "fflags";
        }
        if (index == 66) {
            return "frm";
        }
        return "fcsr";
    }
    return "reg" + std::to_string(index);
}

std::string targetXml(std::size_t count) {
    std::string xml =
        "<?xml version=\"1.0\"?>\n"
        "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
        "<target version=\"1.0\">\n"
        "  <architecture>riscv:rv32</architecture>\n"
        "  <feature name=\"org.gnu.gdb.riscv.cpu\">\n";
    for (std::size_t i = 0; i < count; ++i) {
        if (i >= 33 && count == 68) {
            continue;
        }
        const auto type = i == 32 ? "code_ptr" : "int";
        xml += "    <reg name=\"" + registerName(i, count) +
               "\" bitsize=\"32\" regnum=\"" + std::to_string(i) +
               "\" type=\"" + type + "\"/>\n";
    }
    xml += "  </feature>\n";
    if (count == 68) {
        xml += "  <feature name=\"org.gnu.gdb.riscv.fpu\">\n";
        for (std::size_t i = 33; i < 68; ++i) {
            const auto type = i < 65 ? "ieee_single" : "int";
            xml += "    <reg name=\"" + registerName(i, count) +
                   "\" bitsize=\"32\" regnum=\"" + std::to_string(i) +
                   "\" type=\"" + type + "\"/>\n";
        }
        xml += "  </feature>\n";
    }
    xml += "</target>\n";
    return xml;
}

bool parseBreakpoint(std::string_view text, std::uint32_t& address,
                     std::uint32_t& length) {
    const auto comma = text.find(',');
    if (comma == std::string_view::npos) {
        return false;
    }
    const auto second = text.find(',', comma + 1);
    if (second == std::string_view::npos ||
        !parseHex(text.substr(comma + 1, second - comma - 1), address) ||
        !parseHex(text.substr(second + 1), length)) {
        return false;
    }
    return length != 0 &&
        address <= UINT32_MAX - (length - 1);
}

class Session {
public:
    Session(int fd, const RspCallbacks& callbacks)
        : fd_(fd), callbacks_(callbacks) {}

    void run() {
        try {
            if (!callbacks_.halt()) {
                return;
            }
            last_signal_ = callbacks_.stop_signal();
        } catch (...) {
            return;
        }

        std::string packet;
        while (readPacket(fd_, no_ack_, packet) == ReadResult::Packet) {
            if (packet.size() == 1 && packet[0] == '\x03') {
                if (!interruptAndReply()) {
                    return;
                }
                continue;
            }
            try {
                if (!process(packet)) {
                    return;
                }
            } catch (...) {
                if (!send("E01")) {
                    return;
                }
            }
        }
    }

private:
    bool send(std::string_view packet) {
        std::string framed;
        framed.reserve(packet.size() * 2 + 4);
        framed.push_back('$');
        std::uint8_t checksum = 0;
        for (const auto ch : packet) {
            const auto byte = static_cast<unsigned char>(ch);
            if (byte == '$' || byte == '#' || byte == '}' || byte == '*') {
                const char escaped[2] = {
                    '}', static_cast<char>(byte ^ 0x20u)
                };
                framed.append(escaped, 2);
                checksum = static_cast<std::uint8_t>(checksum + escaped[0] +
                                                     escaped[1]);
            } else {
                framed.push_back(ch);
                checksum = static_cast<std::uint8_t>(checksum + byte);
            }
        }
        framed.push_back('#');
        framed.push_back(hexDigit(checksum >> 4));
        framed.push_back(hexDigit(checksum));

        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            if (!writeAll(fd_, framed)) {
                return false;
            }
            if (no_ack_) {
                return true;
            }
            for (;;) {
                std::uint8_t response = 0;
                if (readByte(fd_, response, -1) != ByteResult::Data) {
                    return false;
                }
                if (response == '+') {
                    return true;
                }
                if (response == '-') {
                    break;
                }
            }
        }
        return false;
    }

    bool sendStop(std::uint8_t signal) {
        std::string response = "S00";
        response[1] = hexDigit(signal >> 4);
        response[2] = hexDigit(signal);
        return send(response);
    }

    bool waitUntilStopped(bool& interrupted) {
        interrupted = false;
        for (;;) {
            if (callbacks_.is_stopped()) {
                return true;
            }
            std::uint8_t byte = 0;
            const auto result = readByte(fd_, byte, 20);
            if (result == ByteResult::Closed) {
                return false;
            }
            if (result == ByteResult::Timeout) {
                continue;
            }
            if (byte == 0x03) {
                if (!callbacks_.halt()) {
                    return false;
                }
                interrupted = true;
            }
        }
    }

    bool interruptAndReply() {
        if (!callbacks_.halt()) {
            return send("E01");
        }
        bool interrupted = false;
        if (!waitUntilStopped(interrupted)) {
            return false;
        }
        last_signal_ = 2;
        return sendStop(2);
    }

    bool continueTarget() {
        if (!callbacks_.resume()) {
            return send("E01");
        }
        bool interrupted = false;
        if (!waitUntilStopped(interrupted)) {
            return false;
        }
        std::uint8_t signal = interrupted ? 2 : callbacks_.stop_signal();
        last_signal_ = signal;
        return sendStop(signal);
    }

    bool stepTarget() {
        if (!callbacks_.step()) {
            return send("E01");
        }
        bool interrupted = false;
        if (!waitUntilStopped(interrupted)) {
            return false;
        }
        last_signal_ = interrupted ? 2 : callbacks_.stop_signal();
        return sendStop(last_signal_);
    }

    bool setPc(std::uint32_t pc) {
        auto registers = callbacks_.read_registers();
        if (registers.size() <= kPcRegister || registers.size() > 256) {
            return false;
        }
        registers[kPcRegister] = pc;
        return callbacks_.write_registers(registers);
    }

    std::string readRegisterPacket() {
        const auto registers = callbacks_.read_registers();
        if (registers.empty() || registers.size() > 256) {
            return "E01";
        }
        return encodeHex(encodeRegisters(registers));
    }

    bool writeRegisterPacket(std::string_view data) {
        const auto registers = callbacks_.read_registers();
        if (registers.empty() || registers.size() > 256 ||
            data.size() != registers.size() * 8) {
            return false;
        }
        std::vector<std::uint8_t> bytes;
        if (!parseHexBytes(data, bytes) || bytes.size() != registers.size() * 4) {
            return false;
        }
        return callbacks_.write_registers(decodeRegisters(bytes));
    }

    std::string readTargetXml(std::string_view command) {
        constexpr std::string_view prefix =
            "qXfer:features:read:target.xml:";
        if (!command.starts_with(prefix)) {
            return {};
        }
        const auto range = command.substr(prefix.size());
        const auto comma = range.find(',');
        std::size_t offset = 0;
        std::size_t length = 0;
        if (comma == std::string_view::npos ||
            !parseHexSize(range.substr(0, comma), offset) ||
            !parseHexSize(range.substr(comma + 1), length) ||
            length == 0) {
            return "E01";
        }
        const auto registers = callbacks_.read_registers();
        if (registers.empty() || registers.size() > 256) {
            return "E01";
        }
        const auto xml = targetXml(registers.size());
        if (offset >= xml.size()) {
            return "l";
        }
        const auto count = std::min({length, xml.size() - offset,
                                     kMaxPacketSize - 1});
        std::string result(1, offset + count < xml.size() ? 'm' : 'l');
        result.append(xml, offset, count);
        return result;
    }

    bool process(std::string_view command) {
        if (command == "qSupported" ||
            command.starts_with("qSupported:")) {
            return send("PacketSize=1000;QStartNoAckMode+;swbreak+;hwbreak+;"
                        "qXfer:features:read+;vContSupported+");
        }
        if (command == "QStartNoAckMode") {
            if (!send("OK")) {
                return false;
            }
            no_ack_ = true;
            return true;
        }
        if (command.starts_with("qXfer:features:read:target.xml:")) {
            return send(readTargetXml(command));
        }
        if (command == "?") {
            return sendStop(last_signal_);
        }
        if (command == "g") {
            return send(readRegisterPacket());
        }
        if (command.starts_with("G")) {
            return send(writeRegisterPacket(command.substr(1)) ? "OK" : "E01");
        }
        if (command.starts_with("p")) {
            std::uint32_t index = 0;
            const auto registers = callbacks_.read_registers();
            if (!parseHex(command.substr(1), index) ||
                index >= registers.size() || registers.size() > 256) {
                return send("E01");
            }
            const auto encoded = encodeRegisters(
                std::span<const std::uint32_t>(&registers[index], 1));
            return send(encodeHex(encoded));
        }
        if (command.starts_with("P")) {
            const auto equals = command.find('=');
            std::uint32_t index = 0;
            std::vector<std::uint8_t> bytes;
            auto registers = callbacks_.read_registers();
            if (equals == std::string_view::npos ||
                !parseHex(command.substr(1, equals - 1), index) ||
                index >= registers.size() || registers.size() > 256 ||
                !parseHexBytes(command.substr(equals + 1), bytes) ||
                bytes.size() != 4) {
                return send("E01");
            }
            registers[index] = decodeRegisters(bytes)[0];
            return send(callbacks_.write_registers(registers) ? "OK" : "E01");
        }
        if (command.starts_with("m")) {
            std::uint32_t address = 0;
            std::size_t length = 0;
            if (!parseAddressLength(command.substr(1), address, length)) {
                return send("E01");
            }
            std::vector<std::uint8_t> bytes(length);
            if (!callbacks_.read_memory(address, bytes)) {
                return send("E01");
            }
            return send(encodeHex(bytes));
        }
        if (command.starts_with("M") || command.starts_with("X")) {
            const auto colon = command.find(':');
            std::uint32_t address = 0;
            std::size_t length = 0;
            if (colon == std::string_view::npos ||
                !parseAddressLength(command.substr(1, colon - 1), address,
                                    length)) {
                return send("E01");
            }
            std::vector<std::uint8_t> bytes;
            if (command[0] == 'M') {
                if (!parseHexBytes(command.substr(colon + 1), bytes)) {
                    return send("E01");
                }
            } else {
                const auto binary = command.substr(colon + 1);
                bytes.assign(binary.begin(), binary.end());
            }
            if (bytes.size() != length) {
                return send("E01");
            }
            return send(callbacks_.write_memory(address, bytes) ? "OK" : "E01");
        }
        if (command == "c" || command.starts_with("c")) {
            if (command.size() > 1) {
                std::uint32_t address = 0;
                if (!parseHex(command.substr(1), address) || !setPc(address)) {
                    return send("E01");
                }
            }
            return continueTarget();
        }
        if (command == "s" || command.starts_with("s")) {
            if (command.size() > 1) {
                std::uint32_t address = 0;
                if (!parseHex(command.substr(1), address) || !setPc(address)) {
                    return send("E01");
                }
            }
            return stepTarget();
        }
        if (command == "vCont?") {
            return send("vCont;c;s");
        }
        if (command == "vCont;c" || command == "vCont;c:1") {
            return continueTarget();
        }
        if (command == "vCont;s" || command == "vCont;s:1") {
            return stepTarget();
        }
        if (command.starts_with("Z") || command.starts_with("z")) {
            if (command.size() < 2 || (command[1] != '0' && command[1] != '1')) {
                return send({});
            }
            std::uint32_t address = 0;
            std::uint32_t length = 0;
            if (!parseBreakpoint(command.substr(2), address, length)) {
                return send("E01");
            }
            const auto type = command[1] == '0'
                ? RspBreakpoint::Software
                : RspBreakpoint::Hardware;
            const bool ok = command[0] == 'Z'
                ? callbacks_.insert_breakpoint(type, address, length)
                : callbacks_.remove_breakpoint(type, address, length);
            return send(ok ? "OK" : "E01");
        }
        if (command.starts_with("qXfer:")) {
            return send({});
        }
        if (command == "qAttached") {
            return send("1");
        }
        if (command == "qC") {
            return send("QC1");
        }
        if (command == "qfThreadInfo") {
            return send("m1");
        }
        if (command == "qsThreadInfo") {
            return send("l");
        }
        if (command.starts_with("H")) {
            return send("OK");
        }
        if (command.starts_with("T")) {
            return send(command == "T1" ? "OK" : "E01");
        }
        if (command == "!") {
            return send("OK");
        }
        if (command == "D") {
            if (!callbacks_.resume()) {
                return send("E01");
            }
            last_signal_ = callbacks_.stop_signal();
            if (!send("OK")) {
                return false;
            }
            return false;
        }
        if (command == "k") {
            return false;
        }
        return send({});
    }

    int fd_;
    const RspCallbacks& callbacks_;
    bool no_ack_ = false;
    std::uint8_t last_signal_ = 5;
};

bool callbacksComplete(const RspCallbacks& callbacks) {
    return callbacks.read_registers && callbacks.write_registers &&
        callbacks.read_memory && callbacks.write_memory && callbacks.halt &&
        callbacks.resume && callbacks.step && callbacks.is_stopped &&
        callbacks.stop_signal && callbacks.insert_breakpoint &&
        callbacks.remove_breakpoint;
}

} // namespace

RspServer::RspServer(RspCallbacks callbacks)
    : callbacks_(std::move(callbacks)) {
    if (!callbacksComplete(callbacks_)) {
        throw std::invalid_argument("RSP callbacks must all be provided");
    }
}

void RspServer::run(int accepted_socket) {
    if (accepted_socket < 0) {
        return;
    }
    Session(accepted_socket, callbacks_).run();
}

} // namespace bitling
