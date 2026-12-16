#include "workspace.hpp"

#include <nlohmann/json.hpp>
#include <png.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <pty.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <termios.h>
#include <unistd.h>
#include <utility>

namespace bitling::daemon {
namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxImageSize = 16 * 1024 * 1024;
constexpr std::size_t kHostUartQueueCapacity = 64 * 1024;
constexpr std::size_t kMaxJsonSize = 64 * 1024 * 1024;
constexpr std::uint32_t kDefaultSocRamBytes = 8U * 1024U * 1024U;
constexpr std::uint32_t kMinimumSocRamBytes = 4U * 1024U * 1024U;
constexpr std::uint32_t kMaximumSocRamBytes = 16U * 1024U * 1024U;
// Limit lock holds so daemon requests run between catch-up quanta.
constexpr std::uint32_t kMaxQuantaPerStepLock = 1;

std::uint64_t wallSeconds() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<
        std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

void writeAll(int fd, const std::uint8_t* data, std::size_t size) {
    while (size != 0) {
        const ssize_t count = ::write(fd, data, size);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            throw std::runtime_error("failed writing workspace file");
        }
        data += count;
        size -= static_cast<std::size_t>(count);
    }
}

void atomicWrite(const std::filesystem::path& path,
                 const std::vector<std::uint8_t>& contents) {
    struct stat parentStatus {};
    if (::lstat(path.parent_path().c_str(), &parentStatus) < 0 ||
        !S_ISDIR(parentStatus.st_mode)) {
        throw std::runtime_error("workspace parent is not a real directory: " +
                                 path.parent_path().string());
    }
    static std::atomic<std::uint64_t> sequence{0};
    const auto temp = path.string() + ".tmp." + std::to_string(::getpid()) +
                      "." + std::to_string(sequence.fetch_add(1));
    int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                                      O_NOFOLLOW,
                    S_IRUSR | S_IWUSR);
    if (fd < 0) {
        throw std::runtime_error("open temporary file: " +
                                 std::string(std::strerror(errno)));
    }
    try {
        if (!contents.empty()) {
            writeAll(fd, contents.data(), contents.size());
        }
        if (::fsync(fd) < 0) {
            throw std::runtime_error("fsync temporary file failed");
        }
        const int closeResult = ::close(fd);
        fd = -1;
        if (closeResult < 0) {
            throw std::runtime_error("close temporary file failed");
        }
        if (::rename(temp.c_str(), path.c_str()) < 0) {
            throw std::runtime_error("rename temporary file: " +
                                     std::string(std::strerror(errno)));
        }
        const int dirFd = ::open(path.parent_path().c_str(),
                                 O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dirFd < 0) {
            throw std::runtime_error("open workspace directory for fsync failed");
        }
        const int syncResult = ::fsync(dirFd);
        ::close(dirFd);
        if (syncResult < 0) {
            throw std::runtime_error("fsync workspace directory failed");
        }
    } catch (...) {
        if (fd >= 0) {
            ::close(fd);
        }
        ::unlink(temp.c_str());
        throw;
    }
}

void atomicWriteText(const std::filesystem::path& path, std::string_view text) {
    atomicWrite(path, std::vector<std::uint8_t>(text.begin(), text.end()));
}

std::optional<std::vector<std::uint8_t>> readFile(
    const std::filesystem::path& path, std::size_t maximumSize,
    bool allowMissing) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (allowMissing && errno == ENOENT) {
            return std::nullopt;
        }
        throw std::runtime_error("cannot open workspace file " + path.string() +
                                 ": " + std::strerror(errno));
    }
    struct stat status {};
    if (::fstat(fd, &status) < 0) {
        const int error = errno;
        ::close(fd);
        throw std::runtime_error("workspace path is not a regular file: " +
                                 path.string() + ": " + std::strerror(error));
    }
    if (!S_ISREG(status.st_mode)) {
        ::close(fd);
        throw std::runtime_error("workspace path is not a regular file: " +
                                 path.string());
    }
    if (status.st_size < 0 ||
        static_cast<std::uint64_t>(status.st_size) > maximumSize) {
        ::close(fd);
        throw std::runtime_error("workspace file exceeds size limit: " +
                                 path.string());
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(status.st_size));
    std::array<std::uint8_t, 4096> buffer{};
    for (;;) {
        const ssize_t count = ::read(fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            const int error = errno;
            ::close(fd);
            throw std::runtime_error("cannot read workspace file " +
                                     path.string() + ": " +
                                     std::strerror(error));
        }
        if (count == 0) {
            break;
        }
        if (bytes.size() + static_cast<std::size_t>(count) > maximumSize) {
            ::close(fd);
            throw std::runtime_error("workspace file grew beyond size limit: " +
                                     path.string());
        }
        bytes.insert(bytes.end(), buffer.begin(),
                     buffer.begin() + static_cast<std::ptrdiff_t>(count));
    }
    ::close(fd);
    return bytes;
}

std::optional<std::string> readOptionalText(
    const std::filesystem::path& path) {
    const auto bytes = readFile(path, kMaxJsonSize, true);
    if (!bytes) {
        return std::nullopt;
    }
    return std::string(bytes->begin(), bytes->end());
}

std::vector<std::uint8_t> readBinary(const std::filesystem::path& path) {
    auto bytes = readFile(path, kMaxImageSize, true);
    return bytes ? std::move(*bytes) : std::vector<std::uint8_t>{};
}

std::filesystem::path ensureBoardDirectory(
    const std::filesystem::path& workspace, std::string_view id,
    std::vector<std::filesystem::path>* createdDirectories = nullptr) {
    const auto boards = workspace / "boards";
    const auto board = boards / std::string(id);
    for (const auto& path : {boards, board}) {
        struct stat status {};
        if (::lstat(path.c_str(), &status) < 0) {
            if (errno != ENOENT || ::mkdir(path.c_str(), S_IRWXU) < 0) {
                throw std::runtime_error("cannot create workspace directory " +
                                         path.string() + ": " +
                                         std::strerror(errno));
            }
            if (createdDirectories) {
                createdDirectories->push_back(path);
            }
            if (::lstat(path.c_str(), &status) < 0) {
                throw std::runtime_error("cannot inspect workspace directory " +
                                         path.string());
            }
        }
        if (!S_ISDIR(status.st_mode) || S_ISLNK(status.st_mode)) {
            throw std::runtime_error("workspace path is not a safe directory: " +
                                     path.string());
        }
    }
    return board;
}

class EmptyDirectoryRollback final {
public:
    explicit EmptyDirectoryRollback(
        const std::vector<std::filesystem::path>& directories)
        : directories_(directories) {}

    ~EmptyDirectoryRollback() {
        if (!active_) {
            return;
        }
        for (auto it = directories_.rbegin(); it != directories_.rend(); ++it) {
            (void)::rmdir(it->c_str());
        }
    }

    void commit() noexcept { active_ = false; }

private:
    const std::vector<std::filesystem::path>& directories_;
    bool active_ = true;
};

bool validId(std::string_view value) {
    if (value.empty() || value.size() > 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

CaptureRequest frameRequestFromJson(const json& params, std::uint64_t quanta,
                                   std::uint64_t layoutRevision) {
    CaptureRequest request;
    request.quanta = quanta;
    request.layoutRevision = layoutRevision;
    if (params.contains("layout_revision")) {
        request.knownLayoutRevision =
            params.at("layout_revision").get<std::uint64_t>();
    }
    request.audioSince = params.value("audio_since", std::uint64_t{0});
    if (params.contains("panel_frames")) {
        const json& panelFrames = params.at("panel_frames");
        if (!panelFrames.is_object()) {
            throw std::invalid_argument("panel_frames must be an object");
        }
        for (const auto& [id, frameCount] : panelFrames.items()) {
            if (!validId(id)) {
                throw std::invalid_argument(
                    "panel_frames contains an invalid part ID");
            }
            request.knownPanelFrames[id] =
                frameCount.get<std::uint64_t>();
        }
    }
    if (params.contains("probe") && !params.at("probe").is_null()) {
        request.probe = json_detail::deserializePad(params.at("probe"));
    }
    return request;
}

void validateLayoutIds(const sim::Layout& layout) {
    std::set<std::string, std::less<>> boardIds;
    for (const sim::Board& board : layout.boards) {
        if (!validId(board.id) || !boardIds.insert(board.id).second) {
            throw std::runtime_error("invalid or duplicate board ID in workspace");
        }
    }
    std::set<std::string, std::less<>> partIds;
    for (const sim::Part& part : layout.parts) {
        if (!validId(part.id) || !partIds.insert(part.id).second ||
            !validId(part.board) || !boardIds.contains(part.board)) {
            throw std::runtime_error("invalid or duplicate part in workspace layout");
        }
    }
    const auto validPin = [](const PinRef& pin) {
        return validId(pin.device);
    };
    for (const sim::PadBinding& binding : layout.padBindings) {
        if (!validId(binding.pad.board) || !validPin(binding.pin) ||
            !boardIds.contains(binding.pad.board)) {
            throw std::runtime_error("invalid pad binding in workspace layout");
        }
    }
    for (const sim::Connection& connection : layout.connections) {
        if (!validPin(connection.a.pin) || !validPin(connection.b.pin) ||
            (connection.a.pad &&
             (!validId(connection.a.pad->board) ||
              !boardIds.contains(connection.a.pad->board))) ||
            (connection.b.pad &&
             (!validId(connection.b.pad->board) ||
              !boardIds.contains(connection.b.pad->board)))) {
            throw std::runtime_error("invalid connection in workspace layout");
        }
    }
    for (const sim::SolderPad& solder : layout.solderPads) {
        if (!validId(solder.pad.board) || !boardIds.contains(solder.pad.board) ||
            (solder.lead && !validPin(*solder.lead)) ||
            (solder.base && !validPin(*solder.base))) {
            throw std::runtime_error("invalid solder pad in workspace layout");
        }
    }
    for (const sim::PullSetting& pull : layout.pulls) {
        if (!validPin(pull.pin)) {
            throw std::runtime_error("invalid pin pull in workspace layout");
        }
    }
}

std::string chipName(Chip chip) {
    switch (chip) {
    case Chip::M0: return "BL-M0";
    case Chip::DSP1: return "BL-DSP1";
    case Chip::SOC1: return "BL-SOC1";
    }
    throw std::invalid_argument("unknown chip type");
}

Chip parseChip(std::string_view chip) {
    if (chip == "BL-M0" || chip == "M0") {
        return Chip::M0;
    }
    if (chip == "BL-DSP1" || chip == "DSP1") {
        return Chip::DSP1;
    }
    if (chip == "BL-SOC1" || chip == "SOC1") {
        return Chip::SOC1;
    }
    throw std::invalid_argument("unknown chip type: " + std::string(chip));
}

std::string flashName(Chip chip) {
    switch (chip) {
    case Chip::M0: return "bl-m0.flash.bin";
    case Chip::DSP1: return "bl-dsp1.flash.bin";
    case Chip::SOC1: return "bl-soc1.flash.bin";
    }
    throw std::invalid_argument("unknown chip type");
}

std::string nvramName(Chip chip) {
    switch (chip) {
    case Chip::M0: return "bl-m0.nvram.bin";
    case Chip::DSP1: return "bl-dsp1.nvram.bin";
    case Chip::SOC1: return "bl-soc1.nvram.bin";
    }
    throw std::invalid_argument("unknown chip type");
}

std::string slotImageName(Chip chip) {
    return chip == Chip::SOC1 ? "bl-soc1.slots.bin" : std::string{};
}

std::string demoFirmwareName(const sim::Board& board) {
    if (board.id == "dsp1") return "scope.elf";
    if (board.id == "pet") {
        return "pet.elf";
    }
    if (board.id == "synth") {
        return "synth.elf";
    }
    if (board.id == "motherboard") return "motherboard.elf";
    if (board.id == "terminal") return "terminal.elf";
    if (board.id == "radio") return "radio.elf";
    if (board.chip == Chip::M0) {
        return "uart.elf";
    }
    if (board.chip == Chip::SOC1) {
        return "motherboard.elf";
    }
    return "scope.elf";
}

json hostRfPeerToJson(const HostRfPeerConfig& config) {
    return json{{"bind_address", config.bind_address},
                {"bind_port", config.bind_port},
                {"peer_address", config.peer_address},
                {"peer_port", config.peer_port},
                {"frequency_hz", config.frequency_hz},
                {"bandwidth_hz", config.bandwidth_hz}};
}

HostRfPeerConfig hostRfPeerFromJson(const json& value) {
    HostRfPeerConfig config;
    config.trusted = false;
    config.bind_address = value.at("bind_address").get<std::string>();
    config.bind_port = value.at("bind_port").get<std::uint16_t>();
    config.peer_address = value.at("peer_address").get<std::string>();
    config.peer_port = value.at("peer_port").get<std::uint16_t>();
    config.frequency_hz = value.at("frequency_hz").get<std::uint32_t>();
    config.bandwidth_hz = value.at("bandwidth_hz").get<std::uint32_t>();
    return config;
}

std::string entangledPeerRoleName(EntangledPeerRole role) {
    switch (role) {
    case EntangledPeerRole::Source:
        return "source";
    case EntangledPeerRole::Sink:
        return "sink";
    }
    throw std::invalid_argument("invalid entangled peer role");
}

EntangledPeerRole parseEntangledPeerRole(std::string_view role) {
    if (role == "source") {
        return EntangledPeerRole::Source;
    }
    if (role == "sink") {
        return EntangledPeerRole::Sink;
    }
    throw std::invalid_argument("unknown entangled peer role");
}

json entangledChannelPeerToJson(const EntangledChannelPeerConfig& config) {
    return json{{"role", entangledPeerRoleName(config.role)},
                {"channel_id", config.channel_id},
                {"bind_address", config.bind_address},
                {"bind_port", config.bind_port},
                {"peer_address", config.peer_address},
                {"peer_port", config.peer_port}};
}

EntangledChannelPeerConfig entangledChannelPeerFromJson(const json& value) {
    EntangledChannelPeerConfig config;
    config.trusted = false;
    config.role = parseEntangledPeerRole(value.at("role").get<std::string>());
    config.channel_id = value.at("channel_id").get<std::string>();
    config.bind_address = value.at("bind_address").get<std::string>();
    config.bind_port = value.at("bind_port").get<std::uint16_t>();
    config.peer_address = value.at("peer_address").get<std::string>();
    config.peer_port = value.at("peer_port").get<std::uint16_t>();
    return config;
}

bool addPartAtFreePads(sim::Circuit& circuit, sim::Part& part,
                      const sim::Board& board) {
    const std::vector<sim::PartLeadOffset> leads =
        sim::Circuit::partLeadOffsets(part.kind);
    const auto needsHalfHoleOffset = [&leads](bool xAxis) {
        return std::any_of(
            leads.begin(), leads.end(), [xAxis](const sim::PartLeadOffset& lead) {
                const float coordinate = xAxis ? lead.xHoles : lead.zHoles;
                return std::abs(coordinate - std::round(coordinate)) > 1.0e-4F;
            });
    };
    const float xOffset = needsHalfHoleOffset(true) ? 0.5F : 0.0F;
    const float zOffset = needsHalfHoleOffset(false) ? 0.5F : 0.0F;
    for (int z = 1; z < board.gridHeight - 1; ++z) {
        for (int x = 1; x < board.gridWidth - 1; ++x) {
            sim::Part candidate = part;
            candidate.transform.positionMeters = sim::gridToBoardMeters(
                board, static_cast<float>(x) + xOffset,
                static_cast<float>(z) + zOffset);
            if (circuit.addPart(candidate)) {
                part = std::move(candidate);
                return true;
            }
        }
    }
    return false;
}

std::vector<std::uint8_t> decodeBase64(std::string_view encoded) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (encoded.size() > ((kMaxImageSize + 2) / 3) * 4) {
        throw std::invalid_argument("firmware image exceeds size limit");
    }
    if (encoded.size() % 4 != 0) {
        throw std::invalid_argument("invalid base64 firmware image");
    }
    const std::size_t padding =
        encoded.ends_with("==") ? 2U : encoded.ends_with("=") ? 1U : 0U;
    if (padding > 0 &&
        encoded.find('=') != encoded.size() - padding) {
        throw std::invalid_argument("invalid base64 padding");
    }
    std::vector<std::uint8_t> result;
    result.reserve(encoded.size() * 3 / 4);
    unsigned accumulator = 0;
    int bits = -8;
    bool padded = false;
    for (const char character : encoded) {
        if (character == '=') {
            padded = true;
            continue;
        }
        if (padded) {
            throw std::invalid_argument("invalid base64 padding");
        }
        const std::size_t value = alphabet.find(character);
        if (value == std::string_view::npos) {
            throw std::invalid_argument("invalid base64 firmware image");
        }
        accumulator = (accumulator << 6) | static_cast<unsigned>(value);
        bits += 6;
        if (bits >= 0) {
            result.push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xff));
            bits -= 8;
        }
    }
    if (result.size() > kMaxImageSize) {
        throw std::invalid_argument("firmware image exceeds size limit");
    }
    return result;
}

std::string encodeHex(const std::uint8_t* data, std::size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string output;
    output.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        output.push_back(digits[data[i] >> 4]);
        output.push_back(digits[data[i] & 0x0f]);
    }
    return output;
}

std::string encodeBase64(std::span<const std::uint8_t> bytes) {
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

std::vector<std::uint8_t> encodeOledPng(const OledSnapshot& oled) {
    std::array<std::uint8_t, 128 * 64> pixels{};
    for (std::size_t y = 0; y < 64; ++y) {
        for (std::size_t x = 0; x < 128; ++x) {
            const std::size_t index = (y / 8) * 128 + x;
            const bool lit =
                (oled.framebuffer[index] & (std::uint8_t{1} << (y % 8))) != 0;
            pixels[y * 128 + x] = lit ? 0xff : 0x00;
        }
    }
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    image.width = 128;
    image.height = 64;
    image.format = PNG_FORMAT_GRAY;
    png_alloc_size_t size = 0;
    if (!png_image_write_to_memory(&image, nullptr, &size, 0, pixels.data(), 0,
                                   nullptr)) {
        const std::string message = image.message;
        png_image_free(&image);
        throw std::runtime_error("PNG size calculation failed: " + message);
    }
    std::vector<std::uint8_t> png(static_cast<std::size_t>(size));
    if (!png_image_write_to_memory(&image, png.data(), &size, 0, pixels.data(), 0,
                                   nullptr)) {
        const std::string message = image.message;
        png_image_free(&image);
        throw std::runtime_error("PNG encoding failed: " + message);
    }
    png_image_free(&image);
    png.resize(static_cast<std::size_t>(size));
    return png;
}

Pin parsePin(std::string_view name) {
    static constexpr std::array<std::pair<std::string_view, Pin>, 80> pins{{
        {"UART0_TX", Pin::Uart0Tx},
        {"UART0_RX", Pin::Uart0Rx}, {"SPI0_SCK", Pin::Spi0Sck},
        {"SPI0_MOSI", Pin::Spi0Mosi}, {"SPI0_CS", Pin::Spi0Cs},
        {"ADC0", Pin::Adc0}, {"ADC1", Pin::Adc1}, {"ADC2", Pin::Adc2},
        {"ADC3", Pin::Adc3}, {"DAC0", Pin::Dac0}, {"DAC1", Pin::Dac1},
        {"DAC2", Pin::Dac2}, {"DAC3", Pin::Dac3},
        {"GND", Pin::Gnd}, {"VCC", Pin::Vcc}, {"A", Pin::A}, {"B", Pin::B},
        {"WIPER", Pin::Wiper}, {"SCK", Pin::Sck}, {"MOSI", Pin::Mosi},
        {"CS", Pin::Cs}, {"IN", Pin::In}, {"OUT", Pin::Out},
        {"DELAY_CV", Pin::DelayCv}, {"FEEDBACK_CV", Pin::FeedbackCv},
        {"TX", Pin::Tx}, {"RX", Pin::Rx},
        {"UART1_TX", Pin::Uart1Tx}, {"UART1_RX", Pin::Uart1Rx},
        {"COLUMN0", Pin::Column0}, {"COLUMN1", Pin::Column1},
        {"COLUMN2", Pin::Column2}, {"COLUMN3", Pin::Column3},
        {"COLUMN4", Pin::Column4}, {"COLUMN5", Pin::Column5},
        {"COLUMN6", Pin::Column6}, {"COLUMN7", Pin::Column7},
        {"COLUMN8", Pin::Column8}, {"COLUMN9", Pin::Column9},
        {"ROW0", Pin::Row0}, {"ROW1", Pin::Row1},
        {"ROW2", Pin::Row2}, {"ROW3", Pin::Row3},
        {"BLOCK_PRESENT", Pin::BlockPresent}, {"PRESENT", Pin::Present},
        {"CONTACT2", Pin::Contact2}, {"CONTACT3", Pin::Contact3},
        {"CONTACT4", Pin::Contact4}, {"CONTACT5", Pin::Contact5},
        {"I2C0_SCL", Pin::I2c0Scl}, {"I2C0_SDA", Pin::I2c0Sda},
        {"SCL", Pin::Scl}, {"SDA", Pin::Sda},
        {"SPI1_SCK", Pin::Spi1Sck}, {"SPI1_MOSI", Pin::Spi1Mosi},
        {"SPI1_CS", Pin::Spi1Cs}, {"D1", Pin::D1}, {"D2", Pin::D2},
        {"D3", Pin::D3}, {"DC", Pin::Dc},
        {"CONTACT0", Pin::Contact0}, {"CONTACT1", Pin::Contact1},
        {"CONTACT6", Pin::Contact6}, {"CONTACT7", Pin::Contact7},
        {"CONTACT8", Pin::Contact8}, {"CONTACT9", Pin::Contact9},
        {"CONTACT10", Pin::Contact10}, {"CONTACT11", Pin::Contact11},
        {"CONTACT12", Pin::Contact12}, {"CONTACT13", Pin::Contact13},
        {"CONTACT14", Pin::Contact14}, {"CONTACT15", Pin::Contact15},
        {"PLUS", Pin::Plus}, {"MINUS", Pin::Minus}, {"K", Pin::K},
        {"COMMON", Pin::Common}, {"V5", Pin::V5}, {"Y", Pin::Y},
        {"R", Pin::R}, {"G", Pin::G},
    }};
    if (name.starts_with("GPIO")) {
        unsigned index = 0;
        const std::string_view digits = name.substr(4);
        const auto parsed = std::from_chars(
            digits.data(), digits.data() + digits.size(), index);
        if (!digits.empty() && parsed.ec == std::errc{} &&
            parsed.ptr == digits.data() + digits.size() && index < 48) {
            return static_cast<Pin>(index < 32 ? index : index + 27);
        }
        throw std::invalid_argument("unknown pin: " + std::string(name));
    }
    for (const auto& [pinName, pin] : pins) {
        if (name == pinName) {
            return pin;
        }
    }
    throw std::invalid_argument("unknown pin: " + std::string(name));
}

std::string pinName(Pin pin) {
    const unsigned index = static_cast<unsigned>(pin);
    if (index < 32) {
        return "GPIO" + std::to_string(index);
    }
    if (index >= 59 && index < 75) {
        return "GPIO" + std::to_string(index - 27);
    }
    static constexpr std::array<std::string_view, 27> basicNames{{
        "UART0_TX", "UART0_RX", "SPI0_SCK", "SPI0_MOSI", "SPI0_CS",
        "ADC0", "ADC1", "ADC2", "ADC3", "DAC0", "DAC1", "DAC2", "DAC3",
        "GND", "VCC", "A", "B", "WIPER", "SCK", "MOSI", "CS",
        "IN", "OUT", "DELAY_CV", "FEEDBACK_CV", "TX", "RX",
    }};
    if (index >= 32 && index < 59) {
        return std::string(basicNames[index - 32]);
    }
    static constexpr std::array<std::string_view, 53> extendedNames{{
        "UART1_TX", "UART1_RX",
        "COLUMN0", "COLUMN1", "COLUMN2", "COLUMN3", "COLUMN4",
        "COLUMN5", "COLUMN6", "COLUMN7", "COLUMN8", "COLUMN9",
        "ROW0", "ROW1", "ROW2", "ROW3",
        "BLOCK_PRESENT", "PRESENT", "CONTACT2", "CONTACT3", "CONTACT4",
        "CONTACT5", "I2C0_SCL", "I2C0_SDA", "SCL", "SDA",
        "SPI1_SCK", "SPI1_MOSI", "SPI1_CS", "D1", "D2", "D3", "DC",
        "CONTACT0", "CONTACT1", "CONTACT6", "CONTACT7", "CONTACT8",
        "CONTACT9", "CONTACT10", "CONTACT11", "CONTACT12", "CONTACT13",
        "CONTACT14", "CONTACT15", "PLUS", "MINUS", "K", "COMMON", "V5",
        "Y", "R", "G",
    }};
    if (index >= 75 && index - 75 < extendedNames.size()) {
        return std::string(extendedNames[index - 75]);
    }
    throw std::invalid_argument("invalid pin value");
}

PinRef parsePinRef(const json& value) {
    const std::string device = value.at("device").get<std::string>();
    if (!validId(device)) {
        throw std::invalid_argument("invalid pin device ID");
    }
    return {device, parsePin(value.at("pin").get<std::string>())};
}

} // namespace

WorkspaceLock::WorkspaceLock(std::filesystem::path directory) {
    std::filesystem::create_directories(directory);
    directory_ = std::filesystem::canonical(directory);
    const auto lockPath = directory_ / ".bitlingd.lock";
    fd_ = ::open(lockPath.c_str(),
                 O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
                 S_IRUSR | S_IWUSR);
    if (fd_ < 0) {
        throw std::runtime_error("cannot open workspace lock: " +
                                 std::string(std::strerror(errno)));
    }
    struct stat status {};
    if (::fstat(fd_, &status) < 0) {
        const int error = errno;
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("cannot inspect workspace lock: " +
                                 std::string(std::strerror(error)));
    }
    if (!S_ISREG(status.st_mode) ||
        ::fchmod(fd_, S_IRUSR | S_IWUSR) < 0) {
        const int error = errno == 0 ? EINVAL : errno;
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("workspace lock is not a regular file: " +
                                 std::string(std::strerror(error)));
    }
    if (::flock(fd_, LOCK_EX | LOCK_NB) < 0) {
        const int error = errno;
        ::close(fd_);
        fd_ = -1;
        if (error == EWOULDBLOCK || error == EAGAIN) {
            throw std::runtime_error("workspace already has a daemon writer");
        }
        throw std::runtime_error("cannot lock workspace: " +
                                 std::string(std::strerror(error)));
    }
}

WorkspaceLock::~WorkspaceLock() {
    if (fd_ >= 0) {
        (void)::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
}

const std::filesystem::path& WorkspaceLock::directory() const noexcept {
    return directory_;
}

struct Workspace::HostUart {
    int masterFd = -1;
    std::string board;
    std::string slavePath;
    std::mutex txMutex;
    std::deque<std::uint8_t> tx;
    std::deque<std::uint8_t> rx;

    ~HostUart() {
        if (masterFd >= 0) {
            ::close(masterFd);
        }
    }
};

struct Workspace::HostSocketBridge {
    std::unique_ptr<HostSocket> socket;
    std::optional<std::uint8_t> pendingRx;
};

Workspace::Workspace(std::filesystem::path directory)
    : directory_(std::move(directory)), circuit_(desk_) {}

Workspace::~Workspace() {
    closeBridges();
}

void Workspace::load(WorkspaceOptions options) {
    std::lock_guard lock(mutex_);
    std::filesystem::create_directories(directory_);
    directory_ = std::filesystem::canonical(directory_);
    firmwareDirectory_ = options.firmwareDirectory.empty()
        ? std::filesystem::current_path() / "firmware"
        : std::filesystem::absolute(std::move(options.firmwareDirectory));
    if (options.demo && options.living) {
        throw std::invalid_argument("--demo and --living are mutually exclusive");
    }
    hostUartOptIns_.clear();
    for (const auto& id : options.hostUartBoards) {
        if (!validId(id)) {
            throw std::invalid_argument("invalid host_uart board ID: " + id);
        }
        hostUartOptIns_.insert(id);
    }

    const auto deskPath = directory_ / "desk.json";
    const auto deskText = readOptionalText(deskPath);
    struct stat savedBoardsStatus {};
    const bool savedBoardsDirectory =
        ::lstat((directory_ / "boards").c_str(), &savedBoardsStatus) == 0;
    workspaceWasNew_ = !deskText && !savedBoardsDirectory;
    if ((options.demo || options.living) && !workspaceWasNew_) {
        throw std::runtime_error(
            options.demo ? "--demo is only allowed for a new workspace"
                         : "--living is only allowed for a new workspace");
    }
    std::vector<std::filesystem::path> startupCreatedDirectories;
    startupCreatedDirectories.reserve(circuit_.boards().size() + 1);
    EmptyDirectoryRollback startupDirectoryRollback(
        startupCreatedDirectories);

    sim::Layout layout;
    if (deskText) {
        const json workspace = json::parse(*deskText);
        const int version = workspace.value("version", 0);
        if (version != 2) {
            throw std::runtime_error("unsupported workspace version");
        }
        quanta_ = workspace.value("quanta", std::uint64_t{0});
        layoutRevision_ = workspace.value("layout_revision", std::uint64_t{0});
        lastCheckpointEpoch_ =
            workspace.value("last_checkpoint_epoch_seconds", std::uint64_t{0});
        if (lastCheckpointEpoch_ == 0) {
            lastCheckpointEpoch_ = wallSeconds();
        }
        layout = layoutFromJson(workspace.at("layout"));
        validateLayoutIds(layout);
        burnedLeds_.clear();
        burnedRgbLedChannels_.clear();
        if (workspace.contains("led_faults")) {
            const json& faults = workspace.at("led_faults");
            if (!faults.is_object()) {
                throw std::runtime_error("led_faults config must be an object");
            }
            for (const auto& [id, state] : faults.items()) {
                if (!validId(id)) {
                    throw std::runtime_error("invalid LED fault component ID");
                }
                if (state.is_boolean()) {
                    if (state.get<bool>()) {
                        burnedLeds_.insert(id);
                    }
                    continue;
                }
                if (!state.is_array() || state.size() != 3) {
                    throw std::runtime_error(
                        "RGB LED fault state must have three channels");
                }
                std::array<bool, 3> channels{};
                for (std::size_t i = 0; i < channels.size(); ++i) {
                    channels[i] = state.at(i).get<bool>();
                }
                if (std::any_of(channels.begin(), channels.end(),
                                [](bool faulted) { return faulted; })) {
                    burnedRgbLedChannels_.emplace(id, channels);
                }
            }
        }
        hostSocketSettings_.clear();
        if (workspace.contains("host_sockets")) {
            const json& settings = workspace.at("host_sockets");
            if (!settings.is_object()) {
                throw std::runtime_error("host_sockets config must be an object");
            }
            for (const auto& [id, endpoint] : settings.items()) {
                if (!validId(id) || !endpoint.is_string()) {
                    throw std::runtime_error(
                        "invalid inert host_sockets workspace config");
                }
                hostSocketSettings_[id] = endpoint.get<std::string>();
            }
        }
        hostRfPeerSettings_.reset();
        if (workspace.contains("host_rf_peer") &&
            !workspace.at("host_rf_peer").is_null()) {
            if (!workspace.at("host_rf_peer").is_object()) {
                throw std::runtime_error(
                    "host_rf_peer config must be an object");
            }
            hostRfPeerSettings_ =
                hostRfPeerFromJson(workspace.at("host_rf_peer"));
        }
        hostEntangledPeerSettings_.reset();
        if (workspace.contains("host_entangled_peer") &&
            !workspace.at("host_entangled_peer").is_null()) {
            if (!workspace.at("host_entangled_peer").is_object()) {
                throw std::runtime_error(
                    "host_entangled_peer config must be an object");
            }
            hostEntangledPeerSettings_ =
                entangledChannelPeerFromJson(
                    workspace.at("host_entangled_peer"));
        }
    } else {
        lastCheckpointEpoch_ = wallSeconds();
    }

    if (options.demo) {
        circuit_.installPreset(sim::Preset::Starter);
        circuit_.installPreset(sim::Preset::GuestSynth);
        circuit_.installPreset(sim::Preset::Pet);
        layout = circuit_.layout();
    } else if (options.living) {
        circuit_.installPreset(sim::Preset::LivingDesk);
        layout = circuit_.layout();
    } else if (deskText) {
        circuit_.restore(layout);
    }
    restoreLedFaultsLocked();

    const std::uint64_t now = wallSeconds();
    const std::uint64_t offlineSeconds =
        now >= lastCheckpointEpoch_ ? now - lastCheckpointEpoch_ : 0;
    layout = circuit_.layout();
    startupCreatedDirectories.reserve(circuit_.boards().size() + 1);
    for (const sim::Board& board : layout.boards) {
        if (!validId(board.id)) {
            throw std::runtime_error("invalid board ID in workspace layout");
        }
        const auto boardDirectory = ensureBoardDirectory(
            directory_, board.id, &startupCreatedDirectories);
        const bool presetWorkspace = options.demo || options.living;
        auto image = presetWorkspace
            ? readBinary(firmwareDirectory_ / demoFirmwareName(board))
            : readBinary(boardDirectory / flashName(board.chip));
        if (presetWorkspace && image.empty()) {
            throw std::runtime_error(
                "preset firmware is missing for board " + board.id);
        }
        if (!image.empty()) {
            firmwareImages_[board.id] = image;
            desk_.flash(board.id, image);
        }
        if (board.chip == Chip::SOC1 && !presetWorkspace) {
            const auto blockImage = readFile(
                boardDirectory / slotImageName(board.chip), kMaxImageSize, true);
            if (blockImage &&
                !desk_.restoreBlockImage(board.id, *blockImage)) {
                throw std::runtime_error(
                    "invalid SOC1 block-slot image for board " + board.id);
            }
            desk_.clearBlockDirty(board.id);
        }
        const auto nonvolatile = presetWorkspace
            ? std::vector<std::uint8_t>{}
            : readBinary(boardDirectory / nvramName(board.chip));
        std::uint32_t word = 0;
        if (nonvolatile.size() >= sizeof(std::uint32_t)) {
            word =
                static_cast<std::uint32_t>(nonvolatile[0]) |
                (static_cast<std::uint32_t>(nonvolatile[1]) << 8) |
                (static_cast<std::uint32_t>(nonvolatile[2]) << 16) |
                (static_cast<std::uint32_t>(nonvolatile[3]) << 24);
        }
        desk_.setFlashDataWord(board.id, word);
        persistedFlashDataWords_[board.id] = word;
    }

    for (const sim::Part& part : layout.parts) {
        if (part.kind == "chrono_cell") {
            const std::uint64_t elapsed =
                part.chronoElapsedSeconds >
                        std::numeric_limits<std::uint64_t>::max() - offlineSeconds
                    ? std::numeric_limits<std::uint64_t>::max()
                    : part.chronoElapsedSeconds + offlineSeconds;
            (void)circuit_.setChrono(part.id, elapsed, now);
        }
    }

    if (hostUartOptIns_.contains("motherboard") &&
        findBoardLocked("motherboard") &&
        findBoardLocked("motherboard")->chip == Chip::SOC1) {
        constexpr std::string_view bridgeId = "host-uart-motherboard";
        const auto existing = findPartLocked(bridgeId);
        if (!existing) {
            sim::Part bridge;
            bridge.id = std::string(bridgeId);
            bridge.kind = "host_uart";
            bridge.board = "motherboard";
            bridge.baudHz = 9'600;
            const auto board = findBoardLocked("motherboard");
            if (!board || !addPartAtFreePads(circuit_, bridge, *board)) {
                throw std::runtime_error(
                    "could not attach authorized motherboard UART1 bridge");
            }
            const sim::Layout bridgeLayout = circuit_.layout();
            const auto findPad = [&bridgeLayout](
                                     const PinRef& pin,
                                     std::string_view boardId)
                -> std::optional<sim::Pad> {
                const auto found = std::find_if(
                    bridgeLayout.padBindings.begin(),
                    bridgeLayout.padBindings.end(),
                    [&](const sim::PadBinding& binding) {
                        return binding.pin == pin &&
                               binding.pad.board == boardId;
                    });
                if (found == bridgeLayout.padBindings.end()) {
                    return std::nullopt;
                }
                return found->pad;
            };
            const auto boardTx = findPad({"motherboard", Pin::Uart1Tx},
                                         "motherboard");
            const auto boardRx = findPad({"motherboard", Pin::Uart1Rx},
                                         "motherboard");
            const auto bridgeTx = findPad({std::string(bridgeId), Pin::Tx},
                                          "motherboard");
            const auto bridgeRx = findPad({std::string(bridgeId), Pin::Rx},
                                          "motherboard");
            if (!boardTx || !boardRx || !bridgeTx || !bridgeRx ||
                !circuit_.connect(*boardTx, *bridgeRx) ||
                !circuit_.connect(*bridgeTx, *boardRx)) {
                throw std::runtime_error(
                    "could not wire motherboard UART1 header to host bridge");
            }
            ++layoutRevision_;
        } else if (existing->kind != "host_uart" ||
                   existing->board != "motherboard") {
            throw std::runtime_error(
                "saved host-uart-motherboard part has an unexpected type");
        }
    }

    for (const HostSocketOptIn& socket : options.hostSockets) {
        if (!validId(socket.partId) || socket.endpoint.empty() ||
            !hostSocketOptIns_.insert(socket.partId).second) {
            throw std::invalid_argument(
                "invalid or duplicate --host-socket configuration");
        }
        const auto part = findPartLocked(socket.partId);
        if (!part || part->kind != "host_uart") {
            throw std::invalid_argument(
                "--host-socket requires a saved host_uart part: " +
                socket.partId);
        }
        hostSocketSettings_[socket.partId] = socket.endpoint;
        createHostSocketLocked(socket.partId, socket.endpoint);
    }

    if (options.hostRfPeer) {
        HostRfPeerConfig peer = *options.hostRfPeer;
        peer.trusted = true;
        if (!hostRfPeer_.activate(peer)) {
            throw std::runtime_error("could not activate host_rf_peer");
        }
        peer.trusted = false;
        hostRfPeerSettings_ = std::move(peer);
        desk_.setRfTxCallback([this](RfAirFrame frame) {
            if (hostRfTxQueue_.size() < 256) {
                hostRfTxQueue_.push_back(std::move(frame));
            }
        });
    }

    if (options.hostEntangledPeer) {
        EntangledChannelPeerConfig peer = *options.hostEntangledPeer;
        if (!sim::validChannelName(peer.channel_id) ||
            peer.channel_id.size() >
                EntangledChannelPeer::kMaxChannelIdBytes) {
            throw std::invalid_argument(
                "--host-entangled-peer needs a valid transport channel name");
        }
        const bool channelExists = std::any_of(
            circuit_.parts().begin(), circuit_.parts().end(),
            [&peer](const sim::Part& part) {
                return part.kind == "entangled_pin" &&
                       part.channelId == peer.channel_id;
            });
        if (!channelExists) {
            throw std::invalid_argument(
                "--host-entangled-peer requires an existing local "
                "entangled_pin channel: " + peer.channel_id);
        }
        peer.trusted = true;
        if (!hostEntangledPeer_.activate(peer)) {
            throw std::runtime_error(
                "could not activate host_entangled_peer");
        }
        peer.trusted = false;
        hostEntangledPeerSettings_ = std::move(peer);
    }

    reconcileHostUartsLocked();
    saveLocked();
    startupDirectoryRollback.commit();
}

std::filesystem::path Workspace::directory() const {
    return directory_;
}

std::vector<std::string> Workspace::hostUartPaths() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> paths;
    for (const auto& [id, uart] : hostUarts_) {
        paths.push_back(id + "=" + uart->slavePath);
    }
    return paths;
}

std::vector<std::string> Workspace::hostSocketPaths() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> paths;
    for (const auto& [id, bridge] : hostSockets_) {
        const auto endpoint = hostSocketSettings_.find(id);
        if (endpoint == hostSocketSettings_.end()) {
            continue;
        }
        std::string actual = endpoint->second;
        if (actual.starts_with("tcp:127.0.0.1:")) {
            actual = "tcp:127.0.0.1:" +
                     std::to_string(bridge->socket->localPort());
        }
        paths.push_back(id + "=" + actual);
    }
    return paths;
}

bool Workspace::shutdownRequested() const noexcept {
    return shutdownRequested_.load();
}

void Workspace::requestShutdown() noexcept {
    shutdownRequested_.store(true);
}

bool Workspace::debugExecutionRequested() const {
    std::lock_guard lock(mutex_);
    return !debuggerRunning_.empty();
}

bitling::RspCallbacks Workspace::rspCallbacks(std::string boardId) {
    {
        std::lock_guard lock(mutex_);
        if (!findBoardLocked(boardId)) {
            throw std::out_of_range("unknown RSP board: " + boardId);
        }
        debuggerRunning_.erase(boardId);
    }

    bitling::RspCallbacks callbacks;
    callbacks.read_registers = [this, boardId] {
        std::lock_guard lock(mutex_);
        const std::size_t count = desk_.debugRegisterCount(boardId);
        std::vector<std::uint32_t> registers(count);
        if (!desk_.readDebugRegisters(boardId, registers)) {
            return std::vector<std::uint32_t>{};
        }
        return registers;
    };
    callbacks.write_registers = [this, boardId](
                                    std::span<const std::uint32_t> registers) {
        std::lock_guard lock(mutex_);
        return desk_.writeDebugRegisters(boardId, registers);
    };
    callbacks.read_memory = [this, boardId](
                                std::uint32_t address,
                                std::span<std::uint8_t> bytes) {
        std::lock_guard lock(mutex_);
        return desk_.readPhysical(boardId, address, bytes);
    };
    callbacks.write_memory = [this, boardId](
                                 std::uint32_t address,
                                 std::span<const std::uint8_t> bytes) {
        std::lock_guard lock(mutex_);
        return desk_.writePhysical(boardId, address, bytes);
    };
    callbacks.halt = [this, boardId] {
        try {
            std::lock_guard lock(mutex_);
            desk_.halt(boardId);
            debuggerRunning_.erase(boardId);
            return true;
        } catch (...) {
            return false;
        }
    };
    callbacks.resume = [this, boardId] {
        try {
            std::lock_guard lock(mutex_);
            desk_.resume(boardId);
            debuggerRunning_.insert(boardId);
            return true;
        } catch (...) {
            return false;
        }
    };
    callbacks.step = [this, boardId] {
        try {
            std::lock_guard lock(mutex_);
            debuggerRunning_.erase(boardId);
            desk_.debugStep(boardId);
            updateGuestPersistenceLocked();
            return true;
        } catch (...) {
            return false;
        }
    };
    callbacks.is_stopped = [this, boardId] {
        std::lock_guard lock(mutex_);
        return desk_.isHalted(boardId);
    };
    callbacks.stop_signal = [] { return std::uint8_t{5}; };
    callbacks.insert_breakpoint = [this, boardId](
                                      bitling::RspBreakpoint breakpoint,
                                      std::uint32_t address,
                                      std::uint32_t length) {
        std::lock_guard lock(mutex_);
        const BreakpointKind kind =
            breakpoint == bitling::RspBreakpoint::Software
                ? BreakpointKind::Software
                : BreakpointKind::Hardware;
        return desk_.setBreakpoint(boardId, address, kind, length);
    };
    callbacks.remove_breakpoint = [this, boardId](
                                      bitling::RspBreakpoint breakpoint,
                                      std::uint32_t address,
                                      std::uint32_t length) {
        std::lock_guard lock(mutex_);
        const BreakpointKind kind =
            breakpoint == bitling::RspBreakpoint::Software
                ? BreakpointKind::Software
                : BreakpointKind::Hardware;
        return desk_.removeBreakpoint(boardId, address, kind, length);
    };
    return callbacks;
}

void Workspace::save() {
    std::lock_guard lock(mutex_);
    saveLocked();
}

void Workspace::saveLocked() {
    (void)refreshChronosLocked();
    lastCheckpointEpoch_ = wallSeconds();
    const sim::Layout layout = circuit_.layout();
    for (const sim::Board& board : layout.boards) {
        saveBoardLocked(board);
    }
    saveDeskLocked();
}

void Workspace::saveDeskLocked() {
    json hostSockets = json::object();
    for (const auto& [id, endpoint] : hostSocketSettings_) {
        hostSockets[id] = endpoint;
    }
    json state{
        {"version", 2},
        {"quanta", quanta_},
        {"layout_revision", layoutRevision_},
        {"last_checkpoint_epoch_seconds", lastCheckpointEpoch_},
        {"layout", layoutToJson(circuit_.layout())},
        {"host_sockets", std::move(hostSockets)},
    };
    json ledFaults = json::object();
    for (const std::string& id : burnedLeds_) {
        ledFaults[id] = true;
    }
    for (const auto& [id, channels] : burnedRgbLedChannels_) {
        ledFaults[id] = channels;
    }
    if (!ledFaults.empty()) {
        state["led_faults"] = std::move(ledFaults);
    }
    if (hostRfPeerSettings_) {
        state["host_rf_peer"] = hostRfPeerToJson(*hostRfPeerSettings_);
    }
    if (hostEntangledPeerSettings_) {
        state["host_entangled_peer"] =
            entangledChannelPeerToJson(*hostEntangledPeerSettings_);
    }
    atomicWriteText(directory_ / "desk.json", state.dump(2) + "\n");
}

void Workspace::restoreLedFaultsLocked() {
    for (auto it = burnedLeds_.begin(); it != burnedLeds_.end();) {
        const bool isLed = circuit_.led(*it).has_value();
        if (!isLed) {
            it = burnedLeds_.erase(it);
            continue;
        }
        desk_.restoreLedFault(*it);
        ++it;
    }
    for (auto it = burnedRgbLedChannels_.begin();
         it != burnedRgbLedChannels_.end();) {
        const auto part = findPartLocked(it->first);
        if (!part || part->kind != "led_rgb") {
            it = burnedRgbLedChannels_.erase(it);
            continue;
        }
        desk_.restoreRgbLedFaults(it->first, it->second);
        ++it;
    }
}

bool Workspace::updateLedFaultsLocked() {
    std::set<std::string, std::less<>> burnedLeds;
    std::map<std::string, std::array<bool, 3>, std::less<>> burnedRgbChannels;
    for (const sim::Part& part : circuit_.parts()) {
        if (const auto led = circuit_.led(part.id); led && led->fault) {
            burnedLeds.insert(part.id);
        } else if (part.kind == "led_rgb") {
            const auto rgb = desk_.rgbLed(part.id);
            if (std::any_of(rgb.faulted.begin(), rgb.faulted.end(),
                            [](bool faulted) { return faulted; })) {
                burnedRgbChannels.emplace(part.id, rgb.faulted);
            }
        }
    }
    if (burnedLeds == burnedLeds_ &&
        burnedRgbChannels == burnedRgbLedChannels_) {
        return false;
    }
    burnedLeds_ = std::move(burnedLeds);
    burnedRgbLedChannels_ = std::move(burnedRgbChannels);
    return true;
}

void Workspace::saveBoardLocked(const sim::Board& board) {
    const auto boardDirectory = ensureBoardDirectory(directory_, board.id);
    const std::string flashFile = flashName(board.chip);
    const std::string nvramFile = nvramName(board.chip);
    const auto firmware = firmwareImages_.find(board.id);
    const std::vector<std::uint8_t> emptyFirmware;
    atomicWrite(boardDirectory / flashFile,
                firmware == firmwareImages_.end() ? emptyFirmware
                                                   : firmware->second);
    const std::uint32_t word = desk_.flashDataWord(board.id);
    persistedFlashDataWords_[board.id] = word;
    const std::array<std::uint8_t, 4> nvram{
        static_cast<std::uint8_t>(word),
        static_cast<std::uint8_t>(word >> 8),
        static_cast<std::uint8_t>(word >> 16),
        static_cast<std::uint8_t>(word >> 24),
    };
    atomicWrite(boardDirectory / nvramFile,
                std::vector<std::uint8_t>(nvram.begin(), nvram.end()));
    if (board.chip == Chip::SOC1 && desk_.blockDirty(board.id)) {
        const std::vector<std::uint8_t> image = desk_.blockImage(board.id);
        atomicWrite(boardDirectory / slotImageName(board.chip), image);
        desk_.clearBlockDirty(board.id);
    }
    json description{
        {"id", board.id},
        {"flash_file", flashFile},
        {"nvram_file", nvramFile},
    };
    if (board.chip == Chip::SOC1) {
        description["slot_image_file"] = slotImageName(board.chip);
    }
    atomicWriteText(boardDirectory / "board.json", description.dump(2) + "\n");
}

void Workspace::saveChronosLocked() {
    lastCheckpointEpoch_ = wallSeconds();
    saveDeskLocked();
}

json Workspace::boardJson(const sim::Board& board) const {
    const auto firmware = firmwareImages_.find(board.id);
    return json{
        {"id", board.id},
        {"chip", chipName(board.chip)},
        {"substrate_asset", board.substrateAsset},
        {"shell_asset", board.shellAsset},
        {"shell_transform",
         {{"position_meters",
           {board.shellTransform.positionMeters.x,
            board.shellTransform.positionMeters.y,
            board.shellTransform.positionMeters.z}},
          {"rotation_radians",
           {board.shellTransform.rotationRadians.x,
            board.shellTransform.rotationRadians.y,
            board.shellTransform.rotationRadians.z}}}},
        {"grid_width", board.gridWidth},
        {"grid_height", board.gridHeight},
        {"soc_ram_bytes", board.chip == Chip::SOC1
                              ? (board.ramBytes == 0
                                     ? kDefaultSocRamBytes
                                     : board.ramBytes)
                              : 0U},
        {"powered", board.powered},
        {"flash_bytes", firmware == firmwareImages_.end()
                            ? std::size_t{0}
                            : firmware->second.size()},
        {"nvram_word", desk_.flashDataWord(board.id)},
        {"chrono_seconds", chronoSecondsLocked(board.id)},
        {"chrono_epoch_seconds", chronoEpochSecondsLocked(board.id)},
    };
}

json Workspace::partJson(const sim::Part& part) const {
    return json{
        {"id", part.id},
        {"type", part.kind},
        {"board", part.board},
        {"position", {part.transform.positionMeters.x,
                      part.transform.positionMeters.y,
                      part.transform.positionMeters.z}},
        {"rotation", {part.transform.rotationRadians.x,
                      part.transform.rotationRadians.y,
                      part.transform.rotationRadians.z}},
        {"normalized_value", part.normalizedValue},
        {"resistance_ohms", part.resistanceOhms},
        {"capacitance_farads", part.capacitanceFarads},
        {"chrono_elapsed_seconds", part.chronoElapsedSeconds},
        {"chrono_unix_epoch_seconds", part.chronoUnixEpochSeconds},
        {"channel_id", part.channelId},
        {"baud_hz", part.baudHz},
    };
}

std::optional<sim::Board> Workspace::findBoardLocked(
    std::string_view id) const {
    const sim::Layout layout = circuit_.layout();
    const auto found = std::find_if(
        layout.boards.begin(), layout.boards.end(),
        [id](const sim::Board& board) { return board.id == id; });
    if (found == layout.boards.end()) {
        return std::nullopt;
    }
    return *found;
}

std::optional<sim::Part> Workspace::findPartLocked(
    std::string_view id) const {
    const sim::Layout layout = circuit_.layout();
    const auto found = std::find_if(
        layout.parts.begin(), layout.parts.end(),
        [id](const sim::Part& part) { return part.id == id; });
    if (found == layout.parts.end()) {
        return std::nullopt;
    }
    return *found;
}

std::uint64_t Workspace::chronoSecondsLocked(std::string_view id) const {
    const auto& parts = circuit_.parts();
    const auto found = std::find_if(
        parts.begin(), parts.end(),
        [id](const sim::Part& part) {
            return part.kind == "chrono_cell" &&
                   (id.empty() || part.id == id || part.board == id);
        });
    if (found == parts.end()) {
        return 0;
    }
    const auto chrono = circuit_.chrono(found->id);
    return chrono ? chrono->elapsed_seconds : 0;
}

std::uint64_t Workspace::chronoEpochSecondsLocked(
    std::string_view id) const {
    const auto& parts = circuit_.parts();
    const auto found = std::find_if(
        parts.begin(), parts.end(),
        [id](const sim::Part& part) {
            return part.kind == "chrono_cell" &&
                   (id.empty() || part.id == id || part.board == id);
        });
    if (found == parts.end()) {
        return 0;
    }
    const auto chrono = circuit_.chrono(found->id);
    return chrono ? chrono->unix_epoch_seconds : 0;
}

bool Workspace::refreshChronosLocked() {
    const std::uint64_t now = wallSeconds();
    bool changed = false;
    for (const sim::Part& part : circuit_.parts()) {
        if (part.kind == "chrono_cell" &&
            part.chronoUnixEpochSeconds != now) {
            (void)circuit_.setChrono(part.id, part.chronoElapsedSeconds, now);
            changed = true;
        }
    }
    return changed;
}

void Workspace::refreshClock() {
    std::lock_guard lock(mutex_);
    if (refreshChronosLocked()) {
        saveChronosLocked();
    }
}

nlohmann::json Workspace::dispatch(const nlohmann::json& request) {
    const json id = request.value("id", json{});
    try {
        if (request.value("jsonrpc", std::string{}) != "2.0") {
            throw std::invalid_argument("expected JSON-RPC 2.0 request");
        }
        if (request.at("method").get<std::string>() == "workbench.frame") {
            const json params = request.value("params", json::object());
            Frame frame;
            {
                std::lock_guard lock(mutex_);
                frame = capture(
                    desk_, circuit_,
                    frameRequestFromJson(params, quanta_, layoutRevision_));
            }
            return json{{"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", frameToJson(frame)}};
        }
        std::lock_guard lock(mutex_);
        return json{{"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", dispatchLocked(request)}};
    } catch (const std::exception& error) {
        return json{{"jsonrpc", "2.0"},
                    {"id", id},
                    {"error", {{"code", -32000}, {"message", error.what()}}}};
    }
}

ApplyResult Workspace::applyCommandLocked(const Command& command) {
    bool hostUartPartChanged = false;
    const auto* addBoard = std::get_if<AddBoard>(&command);
    const auto* removePart = std::get_if<RemovePart>(&command);
    if (const auto* place = std::get_if<PlacePart>(&command)) {
        hostUartPartChanged = place->kind == "host_uart";
    }
    bool detachedHostUart = false;
    bool detachedHostSocket = false;
    if (const auto* remove = std::get_if<RemovePart>(&command)) {
        const auto part = findPartLocked(remove->id);
        hostUartPartChanged =
            part && part->kind == "host_uart";
        if (part && part->kind == "host_uart") {
            if (hostUarts_.contains(remove->id)) {
                desk_.setUartBridgeRxCallback(remove->id, {});
                hostUarts_.erase(remove->id);
                detachedHostUart = true;
            }
            if (hostSockets_.contains(remove->id)) {
                releaseHostSocketLocked(remove->id);
                detachedHostSocket = true;
            }
        }
    }
    if (addBoard &&
        (!validId(addBoard->board.id) || findBoardLocked(addBoard->board.id) ||
         findPartLocked(addBoard->board.id))) {
        return {false, false, std::nullopt};
    }
    const ApplyResult result = apply(desk_, circuit_, command);
    if (result.applied && removePart) {
        burnedLeds_.erase(removePart->id);
        burnedRgbLedChannels_.erase(removePart->id);
    }
    if (result.applied && result.layoutChanged) {
        ++layoutRevision_;
        if (addBoard) {
            saveBoardLocked(addBoard->board);
        }
        saveDeskLocked();
        if (hostUartPartChanged) {
            reconcileHostUartsLocked();
            reconcileHostSocketsLocked();
        }
    } else if (detachedHostUart || detachedHostSocket) {
        reconcileHostUartsLocked();
        reconcileHostSocketsLocked();
    }
    return result;
}

json Workspace::dispatchLocked(const json& request) {
    if (request.value("jsonrpc", std::string{}) != "2.0") {
        throw std::invalid_argument("expected JSON-RPC 2.0 request");
    }
    const std::string method = request.at("method").get<std::string>();
    const json params = request.value("params", json::object());

    if (method == "ping") {
        return json{{"ok", true}};
    }
    if (method == "status") {
        if (refreshChronosLocked()) {
            saveChronosLocked();
        }
        json boards = json::array();
        for (const sim::Board& board : circuit_.boards()) {
            boards.push_back(boardJson(board));
        }
        json parts = json::array();
        for (const sim::Part& part : circuit_.parts()) {
            parts.push_back(partJson(part));
        }
        return json{{"boards", std::move(boards)},
                    {"components", std::move(parts)},
                    {"quanta", quanta_},
                    {"layout_revision", layoutRevision_},
                    {"chrono_seconds", chronoSecondsLocked()},
                    {"chrono_epoch_seconds", chronoEpochSecondsLocked()},
                    {"fixed_step_supported", true}};
    }
    if (method == "workbench.command") {
        const Command command = commandFromJson(params);
        const ApplyResult applied = applyCommandLocked(command);
        json response{{"applied", applied.applied},
                      {"layout_changed", applied.layoutChanged},
                      {"layout_revision", layoutRevision_}};
        if (applied.createdId) {
            response["created_id"] = *applied.createdId;
        }
        return response;
    }
    if (method == "board.list") {
        json boards = json::array();
        for (const sim::Board& board : circuit_.boards()) {
            boards.push_back(boardJson(board));
        }
        return boards;
    }
    if (method == "component.list" || method == "part.list") {
        json parts = json::array();
        for (const sim::Part& part : circuit_.parts()) {
            parts.push_back(partJson(part));
        }
        return parts;
    }
    if (method == "connection.list") {
        const json layout = layoutToJson(circuit_.layout());
        return layout.value("connections", json::array());
    }
    if (method == "pull.list") {
        const json layout = layoutToJson(circuit_.layout());
        return layout.value("pulls", json::array());
    }
    if (method == "board.add") {
        const std::string id = params.at("id").get<std::string>();
        if (!validId(id) || findBoardLocked(id) || findPartLocked(id)) {
            throw std::invalid_argument("invalid or duplicate board ID: " + id);
        }
        sim::Board board;
        board.id = id;
        board.chip = parseChip(params.value("chip", std::string("BL-M0")));
        const bool hasWidth = params.contains("grid_width");
        const bool hasHeight = params.contains("grid_height");
        if (hasWidth != hasHeight) {
            throw std::invalid_argument(
                "grid_width and grid_height must be provided together");
        }
        const std::string substrate =
            params.value("substrate_asset", std::string{});
        if (substrate.empty()) {
            board.gridWidth =
                hasWidth ? params.at("grid_width").get<int>() : 20;
            board.gridHeight =
                hasHeight ? params.at("grid_height").get<int>() : 14;
            board.substrateAsset =
                board.gridWidth == 36 && board.gridHeight == 24
                    ? "perfboard_36x24"
                    : "perfboard";
        } else if (substrate == "perfboard_36x24") {
            board.substrateAsset = substrate;
            board.gridWidth =
                hasWidth ? params.at("grid_width").get<int>() : 36;
            board.gridHeight =
                hasHeight ? params.at("grid_height").get<int>() : 24;
        } else if (substrate == "perfboard") {
            board.substrateAsset = substrate;
            board.gridWidth =
                hasWidth ? params.at("grid_width").get<int>() : 20;
            board.gridHeight =
                hasHeight ? params.at("grid_height").get<int>() : 14;
        } else {
            throw std::invalid_argument("unsupported board substrate: " +
                                        substrate);
        }
        const bool standardPerfboard =
            board.substrateAsset == "perfboard" &&
            board.gridWidth == 20 && board.gridHeight == 14;
        const bool largePerfboard =
            board.substrateAsset == "perfboard_36x24" &&
            board.gridWidth == 36 && board.gridHeight == 24;
        if (!standardPerfboard && !largePerfboard) {
            throw std::invalid_argument(
                "supported perfboards are 20x14 and 36x24");
        }
        const std::uint32_t ramBytes =
            params.value("soc_ram_bytes", std::uint32_t{0});
        if (ramBytes != 0 &&
            (board.chip != Chip::SOC1 ||
             ramBytes < kMinimumSocRamBytes ||
             ramBytes > kMaximumSocRamBytes)) {
            throw std::invalid_argument(
                "SOC RAM must be 4-16 MiB and requires a BL-SOC1 board");
        }
        board.ramBytes = ramBytes;
        if (!circuit_.addBoard(board)) {
            throw std::invalid_argument("could not add board: " + id);
        }
        ++layoutRevision_;
        saveBoardLocked(board);
        saveDeskLocked();
        return boardJson(*findBoardLocked(id));
    }
    if (method == "board.flash") {
        const std::string id = params.at("id").get<std::string>();
        const auto board = findBoardLocked(id);
        if (!board) {
            throw std::out_of_range("unknown board: " + id);
        }
        const std::vector<std::uint8_t> image =
            decodeBase64(params.at("image_base64").get<std::string>());
        if (image.empty()) {
            throw std::invalid_argument("firmware image is empty");
        }
        const std::uint32_t word = desk_.flashDataWord(id);
        const std::vector<std::uint8_t> slotImage =
            board->chip == Chip::SOC1 ? desk_.blockImage(id)
                                      : std::vector<std::uint8_t>{};
        desk_.flash(id, image);
        desk_.setFlashDataWord(id, word);
        if (board->chip == Chip::SOC1 &&
            !desk_.restoreBlockImage(id, slotImage)) {
            throw std::runtime_error(
                "could not restore SOC1 block-slot image after flash");
        }
        if (board->chip == Chip::SOC1) {
            const auto boardDirectory = ensureBoardDirectory(directory_, id);
            atomicWrite(boardDirectory / slotImageName(board->chip), slotImage);
            desk_.clearBlockDirty(id);
        }
        firmwareImages_[id] = image;
        saveBoardLocked(*board);
        saveDeskLocked();
        return json{{"id", id}, {"flash_bytes", image.size()}};
    }
    if (method == "board.reset") {
        const std::string id = params.at("id").get<std::string>();
        const auto board = findBoardLocked(id);
        if (!board) {
            throw std::out_of_range("unknown board: " + id);
        }
        const std::uint32_t word = desk_.flashDataWord(id);
        const std::vector<std::uint8_t> slotImage =
            board->chip == Chip::SOC1 ? desk_.blockImage(id)
                                      : std::vector<std::uint8_t>{};
        desk_.reset(id);
        desk_.setFlashDataWord(id, word);
        if (board->chip == Chip::SOC1 &&
            !desk_.restoreBlockImage(id, slotImage)) {
            throw std::runtime_error(
                "could not restore SOC1 block-slot image after reset");
        }
        if (board->chip == Chip::SOC1) {
            const auto boardDirectory = ensureBoardDirectory(directory_, id);
            atomicWrite(boardDirectory / slotImageName(board->chip), slotImage);
            desk_.clearBlockDirty(id);
        }
        updateGuestPersistenceLocked();
        return boardJson(*findBoardLocked(id));
    }
    if (method == "board.power") {
        const std::string id = params.at("id").get<std::string>();
        if (!findBoardLocked(id)) {
            throw std::out_of_range("unknown board: " + id);
        }
        const bool powered = params.at("powered").get<bool>();
        if (!circuit_.setPowered(id, powered)) {
            throw std::invalid_argument("could not change board power: " + id);
        }
        ++layoutRevision_;
        saveDeskLocked();
        return boardJson(*findBoardLocked(id));
    }
    if (method == "board.inspect") {
        const std::string id = params.at("id").get<std::string>();
        const auto board = findBoardLocked(id);
        if (!board) {
            throw std::out_of_range("unknown board: " + id);
        }
        const BoardSnapshot snapshot = desk_.board(id);
        json result = boardJson(*board);
        result["cycles"] = snapshot.cycles;
        result["pc"] = snapshot.pc;
        result["cpu_fault"] = snapshot.cpu_fault
            ? json(*snapshot.cpu_fault)
            : json(nullptr);
        result["electrical_fault"] = snapshot.electrical_fault.has_value();
        return result;
    }
    if (method == "component.add" || method == "host_uart.add") {
        const std::string id = params.at("id").get<std::string>();
        std::string kind = method == "host_uart.add"
            ? std::string("host_uart")
            : params.at("type").get<std::string>();
        if (!validId(id) || findBoardLocked(id) || findPartLocked(id)) {
            throw std::invalid_argument("invalid or duplicate part ID");
        }
        sim::Part part;
        part.id = id;
        part.kind = kind;
        part.board = params.value("board", std::string{});
        part.normalizedValue =
            params.value("normalized_value", part.normalizedValue);
        if (part.board.empty() && !circuit_.boards().empty()) {
            part.board = circuit_.boards().front().id;
        }
        if (kind == "resistor") {
            part.resistanceOhms = params.at("ohms").get<float>();
            if (!std::isfinite(part.resistanceOhms) ||
                part.resistanceOhms <= 0.0F) {
                throw std::invalid_argument("resistor ohms must be finite and positive");
            }
        } else if (kind == "led") {
            if (params.value("forward_voltage", 2.0F) != 2.0F ||
                params.value("max_current_ma", 20.0F) != 20.0F) {
                throw std::invalid_argument(
                    "the shared layout currently supports default LED electrical values");
            }
        } else if (kind == "chrono_cell") {
            if (part.board.empty()) {
                throw std::invalid_argument("chrono_cell needs a board ID");
            }
            part.chronoElapsedSeconds = 0;
            part.chronoUnixEpochSeconds = wallSeconds();
        } else if (kind == "host_uart") {
            if (part.board.empty() || !findBoardLocked(part.board)) {
                throw std::invalid_argument("host_uart needs an existing board ID");
            }
            part.baudHz = params.value("baud_hz", std::uint32_t{9'600});
            if (part.baudHz == 0) {
                throw std::invalid_argument("host_uart baud must be positive");
            }
        } else if (kind == "entangled_pin") {
            part.channelId = params.value("channel_id", std::string{});
            if (!sim::validChannelName(part.channelId)) {
                throw std::invalid_argument(
                    "entangled_pin needs a non-empty, valid channel_id");
            }
        } else if (kind == "capacitor") {
            part.capacitanceFarads =
                params.value("capacitance_farads", part.capacitanceFarads);
            if (!std::isfinite(part.capacitanceFarads) ||
                part.capacitanceFarads <= 0.0) {
                throw std::invalid_argument(
                    "capacitor capacitance must be finite and positive");
            }
        }
        const bool supportedKind = std::any_of(
            sim::Circuit::supportedPartCatalog().begin(),
            sim::Circuit::supportedPartCatalog().end(),
            [&](const sim::PartCatalogItem& item) {
                return item.kind == kind;
            });
        if (!supportedKind) {
            throw std::invalid_argument("unsupported part kind: " + kind);
        }
        if (params.contains("transform")) {
            part.transform =
                json_detail::deserializeTransform(params.at("transform"));
        } else if (params.contains("position_meters")) {
            const json& position = params.at("position_meters");
            if (!position.is_array() || position.size() != 3) {
                throw std::invalid_argument(
                    "position_meters must have three coordinates");
            }
            part.transform.positionMeters = {
                position.at(0).get<float>(), position.at(1).get<float>(),
                position.at(2).get<float>()};
            const json rotation =
                params.value("rotation_radians", json::array({0.0F, 0.0F, 0.0F}));
            if (!rotation.is_array() || rotation.size() != 3) {
                throw std::invalid_argument(
                    "rotation_radians must have three coordinates");
            }
            part.transform.rotationRadians = {
                rotation.at(0).get<float>(), rotation.at(1).get<float>(),
                rotation.at(2).get<float>()};
        }
        bool added = false;
        if (params.contains("transform") || params.contains("position_meters")) {
            added = circuit_.addPart(part);
        } else {
            const auto board = findBoardLocked(part.board);
            if (board) {
                added = addPartAtFreePads(circuit_, part, *board);
            }
        }
        if (!added) {
            throw std::invalid_argument("could not add part: " + id);
        }
        ++layoutRevision_;
        if (kind == "chrono_cell") {
            (void)circuit_.setChrono(id, 0, part.chronoUnixEpochSeconds);
        }
        saveDeskLocked();
        if (kind == "host_uart") {
            reconcileHostUartsLocked();
            reconcileHostSocketsLocked();
        }
        const auto saved = findPartLocked(id);
        return saved ? partJson(*saved) : partJson(part);
    }
    if (method == "component.remove" || method == "host_uart.remove") {
        const std::string id = params.at("id").get<std::string>();
        const auto part = findPartLocked(id);
        if (!part) {
            throw std::out_of_range("unknown part: " + id);
        }
        if (part->fixed) {
            throw std::invalid_argument("cannot remove fixed part: " + id);
        }
        if (part->kind == "host_uart") {
            const auto bridge = hostUarts_.find(id);
            if (bridge != hostUarts_.end()) {
                desk_.setUartBridgeRxCallback(id, {});
                hostUarts_.erase(bridge);
            }
            releaseHostSocketLocked(id);
        }
        if (!circuit_.removePart(id)) {
            throw std::invalid_argument("could not remove part: " + id);
        }
        burnedLeds_.erase(id);
        burnedRgbLedChannels_.erase(id);
        ++layoutRevision_;
        saveDeskLocked();
        if (part->kind == "host_uart") {
            reconcileHostUartsLocked();
            reconcileHostSocketsLocked();
        }
        return json{{"removed", id}};
    }
    if (method == "connection.add" || method == "connection.remove") {
        const PinRef a = parsePinRef(params.at("a"));
        const PinRef b = parsePinRef(params.at("b"));
        const std::string kind = params.value("kind", std::string("wire"));
        if (kind != "wire" && kind != "solder") {
            throw std::invalid_argument("connection kind must be wire or solder");
        }
        const Command command = method == "connection.add"
            ? Command{ConnectPins{a, b, kind == "solder"
                                          ? ConnectionKind::Solder
                                          : ConnectionKind::Wire}}
            : Command{DisconnectPins{a, b, kind == "solder"
                                              ? ConnectionKind::Solder
                                              : ConnectionKind::Wire}};
        const ApplyResult result = applyCommandLocked(command);
        return json{{"applied", result.applied},
                    {"kind", kind},
                    {"layout_revision", layoutRevision_}};
    }
    if (method == "button.set") {
        const std::string id = params.at("id").get<std::string>();
        const bool pressed = params.at("pressed").get<bool>();
        const ApplyResult result = applyCommandLocked(SetButton{id, pressed});
        return json{{"id", id}, {"pressed", pressed},
                    {"applied", result.applied},
                    {"layout_revision", layoutRevision_}};
    }
    if (method == "pull.set") {
        const PinRef pin = parsePinRef(params.at("pin"));
        const std::string requested = params.value("pull", std::string("none"));
        Pull pull = Pull::None;
        if (requested == "up") {
            pull = Pull::Up;
        } else if (requested == "down") {
            pull = Pull::Down;
        } else if (requested != "none") {
            throw std::invalid_argument("pull must be none, up, or down");
        }
        const ApplyResult result = applyCommandLocked(SetPull{pin, pull});
        return json{{"pull", requested}, {"applied", result.applied},
                    {"layout_revision", layoutRevision_}};
    }
    if (method == "pin.read") {
        const std::string id = params.at("id").get<std::string>();
        const Pin pin = parsePin(params.at("pin").get<std::string>());
        const PinSnapshot snapshot = desk_.inspect({id, pin});
        return json{{"voltage", snapshot.voltage},
                    {"floating", snapshot.floating},
                    {"fault", snapshot.fault.has_value()}};
    }
    if (method == "oled.read" || method == "oled.png") {
        const OledSnapshot snapshot = desk_.oled(params.at("id").get<std::string>());
        if (method == "oled.png") {
            const auto png = encodeOledPng(snapshot);
            return json{{"frame_count", snapshot.frame_count},
                        {"width", 128},
                        {"height", 64},
                        {"png_base64", encodeBase64(png)}};
        }
        return json{{"frame_count", snapshot.frame_count},
                    {"framebuffer_hex",
                     encodeHex(snapshot.framebuffer.data(), snapshot.framebuffer.size())}};
    }
    if (method == "led.read") {
        const auto snapshot = circuit_.led(params.at("id").get<std::string>());
        if (!snapshot) {
            throw std::out_of_range("unknown LED");
        }
        return json{{"current_ma", snapshot->current_ma},
                    {"lit", snapshot->lit},
                    {"brightness", snapshot->brightness},
                    {"peak_current_ma", snapshot->peak_current_ma},
                    {"lit_samples", snapshot->lit_samples},
                    {"smoke_events", snapshot->smoke_events},
                    {"fault", snapshot->fault.has_value()}};
    }
    if (method == "button.read") {
        const auto snapshot = circuit_.button(params.at("id").get<std::string>());
        if (!snapshot) {
            throw std::out_of_range("unknown button");
        }
        return json{{"pressed", snapshot->pressed}};
    }
    if (method == "net.read") {
        const PinRef pin = parsePinRef(params.at("pin"));
        const NetSnapshot snapshot = desk_.inspectNet(pin);
        json pins = json::array();
        for (const PinRef& member : snapshot.pins) {
            pins.push_back({{"device", member.device},
                            {"pin", pinName(member.pin)}});
        }
        return json{{"voltage", snapshot.voltage},
                    {"fault", snapshot.fault.has_value()},
                    {"pins", std::move(pins)}};
    }
    if (method == "pin.samples") {
        const PinRef pin = parsePinRef(params.at("pin"));
        const std::size_t maximum = params.value("max_samples", std::size_t{0});
        if (maximum > 65536) {
            throw std::invalid_argument("max_samples limit is 65536");
        }
        return json{{"samples", desk_.pinSamples(pin, maximum)}};
    }
    if (method == "adc.samples") {
        const std::string board = params.at("board").get<std::string>();
        const unsigned channel = params.value("channel", 0U);
        const std::size_t maximum = params.value("max_samples", std::size_t{0});
        if (maximum > 65536) {
            throw std::invalid_argument("max_samples limit is 65536");
        }
        return json{{"samples", desk_.adcSamples(board, channel, maximum)}};
    }
    if (method == "rf.telemetry") {
        json radios = json::array();
        for (const sim::Part& part : circuit_.parts()) {
            if (part.kind != "RF-TRX1") {
                continue;
            }
            const RfTrx1 radio = desk_.rfEther().trx1(part.id);
            const RfSignal signal = desk_.rfEther().signal(part.id);
            radios.push_back({
                {"id", radio.id},
                {"board", part.board},
                {"frequency_hz", radio.frequency_hz},
                {"bandwidth_hz", radio.bandwidth_hz},
                {"tx_power_mw", radio.tx_power_mw},
                {"noise_floor_mw", radio.noise_floor_mw},
                {"received_power_mw", signal.power_mw},
                {"rssi_dbm", signal.rssi_dbm},
                {"position_meters",
                 {radio.position.x, radio.position.y, radio.position.z}},
            });
        }
        return radios;
    }
    if (method == "chrono.read") {
        if (refreshChronosLocked()) {
            saveChronosLocked();
        }
        const std::string id = params.value("id",
            params.value("board", std::string{}));
        return json{{"offline_elapsed_seconds", chronoSecondsLocked(id)},
                    {"current_epoch_seconds", chronoEpochSecondsLocked(id)}};
    }
    if (method == "chrono.attach") {
        const std::string boardId = params.at("board").get<std::string>();
        if (!findBoardLocked(boardId)) {
            throw std::out_of_range("unknown board: " + boardId);
        }
        const std::string id = params.value("id", boardId + "_chrono");
        if (!validId(id) || findPartLocked(id) || findBoardLocked(id)) {
            throw std::invalid_argument("duplicate chrono part ID: " + id);
        }
        sim::Part part;
        part.id = id;
        part.kind = "chrono_cell";
        part.board = boardId;
        part.chronoUnixEpochSeconds = wallSeconds();
        const auto board = findBoardLocked(boardId);
        if (!board || !addPartAtFreePads(circuit_, part, *board)) {
            throw std::invalid_argument("could not add chrono cell: " + id);
        }
        (void)circuit_.setChrono(id, 0, part.chronoUnixEpochSeconds);
        ++layoutRevision_;
        saveDeskLocked();
        return json{{"board", boardId}, {"id", id}, {"seconds", 0}};
    }
    if (method == "nvram.read") {
        const std::string id = params.at("id").get<std::string>();
        if (!findBoardLocked(id)) {
            throw std::out_of_range("unknown board: " + id);
        }
        return json{{"word", desk_.flashDataWord(id)}};
    }
    if (method == "nvram.write") {
        const std::string id = params.at("id").get<std::string>();
        const auto board = findBoardLocked(id);
        if (!board) {
            throw std::out_of_range("unknown board: " + id);
        }
        desk_.setFlashDataWord(id, params.at("word").get<std::uint32_t>());
        saveBoardLocked(*board);
        return json{{"word", desk_.flashDataWord(id)}};
    }
    if (method == "host_uart.list") {
        json result = json::array();
        for (const auto& [id, bridge] : hostUarts_) {
            result.push_back({{"id", id}, {"board", bridge->board},
                              {"path", bridge->slavePath}});
        }
        return result;
    }
    if (method == "host_socket.list") {
        json result = json::array();
        for (const auto& [id, endpoint] : hostSocketSettings_) {
            const auto active = hostSockets_.find(id);
            json item{{"id", id}, {"endpoint", endpoint},
                      {"active", active != hostSockets_.end()}};
            if (active != hostSockets_.end()) {
                item["local_port"] = active->second->socket->localPort();
            }
            result.push_back(std::move(item));
        }
        return result;
    }
    if (method == "host_rf_peer.status") {
        json result{{"active", hostRfPeer_.enabled()},
                    {"bound_port", hostRfPeer_.boundPort()}};
        if (hostRfPeerSettings_) {
            result["config"] = hostRfPeerToJson(*hostRfPeerSettings_);
        } else {
            result["config"] = nullptr;
        }
        return result;
    }
    if (method == "host_entangled_peer.status") {
        json result{{"active", hostEntangledPeer_.enabled()},
                    {"bound_port", hostEntangledPeer_.boundPort()}};
        if (hostEntangledPeerSettings_) {
            result["config"] =
                entangledChannelPeerToJson(*hostEntangledPeerSettings_);
        } else {
            result["config"] = nullptr;
        }
        return result;
    }
    if (method == "host_uart.enable") {
        const std::string id = params.at("id").get<std::string>();
        const auto selectedPart = findPartLocked(id);
        const auto selectedBoard = findBoardLocked(id);
        const std::string boardId = selectedPart &&
                selectedPart->kind == "host_uart"
            ? selectedPart->board
            : selectedBoard ? selectedBoard->id : std::string{};
        if (boardId.empty()) {
            throw std::out_of_range("unknown host_uart endpoint or board: " + id);
        }
        if (!hostUartOptIns_.contains(boardId)) {
            throw std::runtime_error("host_uart needs fresh --host-uart " +
                                     boardId + " daemon opt-in");
        }
        json endpoints = json::array();
        if (selectedPart && selectedPart->kind == "host_uart") {
            if (hostSockets_.contains(id) ||
                hostSocketOptIns_.contains(id)) {
                throw std::runtime_error(
                    "host_uart part is owned by host_socket: " + id);
            }
            createHostUartLocked(*selectedPart);
            const auto bridge = hostUarts_.find(id);
            endpoints.push_back({{"id", id}, {"board", boardId},
                                 {"path", bridge->second->slavePath}});
        } else {
            for (const sim::Part& part : circuit_.parts()) {
                if (part.kind == "host_uart" && part.board == boardId &&
                    !hostSocketOptIns_.contains(part.id) &&
                    !hostSockets_.contains(part.id)) {
                    createHostUartLocked(part);
                    endpoints.push_back({
                        {"id", part.id}, {"board", boardId},
                        {"path", hostUarts_.at(part.id)->slavePath}});
                }
            }
            if (endpoints.empty()) {
                throw std::out_of_range(
                    "board has no saved host_uart endpoint: " + boardId);
            }
        }
        if (endpoints.size() == 1) {
            return endpoints.front();
        }
        return json{{"board", boardId}, {"endpoints", std::move(endpoints)}};
    }
    if (method == "step") {
        const std::uint32_t quanta = params.value("quanta", std::uint32_t{1});
        if (quanta > 1'000'000) {
            throw std::invalid_argument("step limit is 1000000 quanta");
        }
        if (quanta != 0) {
            stepLocked(quanta);
        }
        return json{{"quanta", quanta_}};
    }
    if (method == "shutdown") {
        return json{{"stopping", true}};
    }
    throw std::invalid_argument("unknown method: " + method);
}


void Workspace::step(std::uint32_t quanta) {
    while (quanta != 0) {
        const std::uint32_t count = std::min(quanta, kMaxQuantaPerStepLock);
        {
            std::lock_guard lock(mutex_);
            stepLocked(count);
        }
        quanta -= count;
        if (quanta != 0) {
            std::this_thread::yield();
        }
    }
}

void Workspace::stepLocked(std::uint32_t quanta) {
    if (quanta == 0) {
        return;
    }
    pumpHostUartsLocked();
    pumpHostSocketsLocked();
    if (hostRfPeer_.enabled() || hostEntangledPeer_.enabled()) {
        for (std::uint32_t i = 0; i < quanta; ++i) {
            if (hostRfPeer_.enabled()) {
                try {
                    (void)hostRfPeer_.poll(desk_.rfEther());
                } catch (...) {
                    hostRfPeer_.deactivate();
                    hostRfTxQueue_.clear();
                    desk_.setRfTxCallback({});
                }
            }
            receiveHostEntangledPeerLocked();
            desk_.step(1);
            ++quanta_;
            pumpHostRfPeerLocked();
            pumpHostEntangledPeerLocked();
        }
    } else {
        desk_.step(quanta);
        quanta_ += quanta;
    }
    pumpHostUartsLocked();
    pumpHostSocketsLocked();
    updateGuestPersistenceLocked();
    updateDebugExecutionLocked();
}

void Workspace::pumpHostRfPeerLocked() {
    if (!hostRfPeer_.enabled()) {
        hostRfTxQueue_.clear();
        return;
    }
    while (!hostRfTxQueue_.empty()) {
        try {
            (void)hostRfPeer_.sendFrame(hostRfTxQueue_.front());
        } catch (...) {
            hostRfPeer_.deactivate();
            hostRfTxQueue_.clear();
            desk_.setRfTxCallback({});
            return;
        }
        hostRfTxQueue_.pop_front();
    }
}

void Workspace::updateDebugExecutionLocked() {
    for (auto it = debuggerRunning_.begin(); it != debuggerRunning_.end();) {
        if (desk_.isHalted(*it)) {
            it = debuggerRunning_.erase(it);
        } else {
            ++it;
        }
    }
}

void Workspace::updateGuestPersistenceLocked() {
    const bool ledFaultChanged = updateLedFaultsLocked();
    std::vector<sim::Board> changedBoards;
    for (const sim::Board& board : circuit_.boards()) {
        bool changed = false;
        const std::uint32_t word = desk_.flashDataWord(board.id);
        const auto saved = persistedFlashDataWords_.find(board.id);
        if (saved == persistedFlashDataWords_.end() || word != saved->second) {
            persistedFlashDataWords_[board.id] = word;
            changed = true;
        }
        if (board.chip == Chip::SOC1 && desk_.blockDirty(board.id)) {
            changed = true;
        }
        if (changed) {
            changedBoards.push_back(board);
        }
    }
    if (!changedBoards.empty() || ledFaultChanged) {
        (void)refreshChronosLocked();
        for (const sim::Board& board : changedBoards) {
            saveBoardLocked(board);
        }
        lastCheckpointEpoch_ = wallSeconds();
        saveDeskLocked();
    }
}

void Workspace::createHostUartLocked(const sim::Part& part) {
    if (part.kind != "host_uart") {
        throw std::invalid_argument("part is not a host_uart endpoint");
    }
    if (hostUarts_.contains(part.id)) {
        return;
    }
    if (!findBoardLocked(part.board)) {
        throw std::out_of_range("unknown board: " + part.board);
    }
    if (!hostUartOptIns_.contains(part.board)) {
        throw std::runtime_error("host_uart needs fresh --host-uart " +
                                 part.board + " daemon opt-in");
    }
    if (hostSockets_.contains(part.id) ||
        hostSocketOptIns_.contains(part.id)) {
        throw std::invalid_argument(
            "host_uart part already has a host_socket owner: " + part.id);
    }

    int masterFd = -1;
    int slaveFd = -1;
    std::array<char, 128> slaveName{};
    if (::openpty(&masterFd, &slaveFd, slaveName.data(), nullptr, nullptr) < 0) {
        throw std::runtime_error("openpty: " +
                                 std::string(std::strerror(errno)));
    }
    termios terminal{};
    if (::tcgetattr(slaveFd, &terminal) < 0) {
        const int error = errno;
        ::close(masterFd);
        ::close(slaveFd);
        throw std::runtime_error("tcgetattr PTY: " +
                                 std::string(std::strerror(error)));
    }
    ::cfmakeraw(&terminal);
    if (::tcsetattr(slaveFd, TCSANOW, &terminal) < 0) {
        const int error = errno;
        ::close(masterFd);
        ::close(slaveFd);
        throw std::runtime_error("tcsetattr PTY: " +
                                 std::string(std::strerror(error)));
    }
    ::close(slaveFd);
    const int flags = ::fcntl(masterFd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(masterFd, F_SETFL, flags | O_NONBLOCK) < 0) {
        const int error = errno;
        ::close(masterFd);
        throw std::runtime_error("fcntl PTY: " +
                                 std::string(std::strerror(error)));
    }
    const int fdFlags = ::fcntl(masterFd, F_GETFD, 0);
    if (fdFlags >= 0) {
        (void)::fcntl(masterFd, F_SETFD, fdFlags | FD_CLOEXEC);
    }

    auto uart = std::make_shared<HostUart>();
    uart->masterFd = masterFd;
    uart->board = part.board;
    uart->slavePath = slaveName.data();
    hostUarts_.emplace(part.id, uart);
    const std::weak_ptr<HostUart> weakUart = uart;
    desk_.setUartBridgeRxCallback(part.id, [weakUart](std::uint8_t byte) {
        if (const auto bridge = weakUart.lock()) {
            std::lock_guard lock(bridge->txMutex);
            if (bridge->tx.size() < kHostUartQueueCapacity) {
                bridge->tx.push_back(byte);
            }
        }
    });
}

void Workspace::reconcileHostUartsLocked() {
    std::set<std::string, std::less<>> allowed;
    const sim::Layout layout = circuit_.layout();
    for (const sim::Part& part : layout.parts) {
        if (part.kind == "host_uart" &&
            hostUartOptIns_.contains(part.board)) {
            allowed.insert(part.id);
        }
    }
    for (auto it = hostUarts_.begin(); it != hostUarts_.end();) {
        if (!allowed.contains(it->first)) {
            desk_.setUartBridgeRxCallback(it->first, {});
            it = hostUarts_.erase(it);
        } else {
            ++it;
        }
    }
    for (const sim::Part& part : layout.parts) {
        if (part.kind == "host_uart" &&
            hostUartOptIns_.contains(part.board) &&
            !hostSocketOptIns_.contains(part.id) &&
            !hostSockets_.contains(part.id)) {
            createHostUartLocked(part);
        }
    }
}

void Workspace::createHostSocketLocked(const std::string& partId,
                                       const std::string& endpoint) {
    if (hostSockets_.contains(partId)) {
        return;
    }
    const auto part = findPartLocked(partId);
    if (!part || part->kind != "host_uart") {
        throw std::out_of_range(
            "host_socket requires a host_uart part: " + partId);
    }
    if (!hostSocketOptIns_.contains(partId)) {
        throw std::runtime_error(
            "host_socket needs fresh --host-socket configuration: " + partId);
    }
    if (hostUarts_.contains(partId)) {
        throw std::invalid_argument(
            "a host_uart part cannot have both PTY and host_socket owners");
    }

    auto bridge = std::make_unique<HostSocketBridge>();
    bridge->socket = std::make_unique<HostSocket>(endpoint);
    HostSocket* socket = bridge->socket.get();
    hostSockets_.emplace(partId, std::move(bridge));
    try {
        desk_.setUartBridgeRxCallback(partId, [socket](std::uint8_t byte) {
            (void)socket->enqueueTx(byte);
        });
    } catch (...) {
        hostSockets_.erase(partId);
        throw;
    }
}

void Workspace::releaseHostSocketLocked(const std::string& partId) {
    const auto found = hostSockets_.find(partId);
    if (found == hostSockets_.end()) {
        return;
    }
    try {
        desk_.setUartBridgeRxCallback(partId, {});
    } catch (...) {
    }
    hostSockets_.erase(found);
}

void Workspace::reconcileHostSocketsLocked() {
    const sim::Layout layout = circuit_.layout();
    std::set<std::string, std::less<>> hostUartParts;
    for (const sim::Part& part : layout.parts) {
        if (part.kind == "host_uart") {
            hostUartParts.insert(part.id);
        }
    }
    for (auto it = hostSockets_.begin(); it != hostSockets_.end();) {
        if (!hostSocketOptIns_.contains(it->first) ||
            !hostUartParts.contains(it->first) ||
            !hostSocketSettings_.contains(it->first)) {
            const std::string id = it->first;
            ++it;
            releaseHostSocketLocked(id);
        } else {
            ++it;
        }
    }
    for (const std::string& id : hostSocketOptIns_) {
        const auto endpoint = hostSocketSettings_.find(id);
        if (endpoint != hostSocketSettings_.end() &&
            hostUartParts.contains(id) && !hostSockets_.contains(id)) {
            createHostSocketLocked(id, endpoint->second);
        }
    }
}

void Workspace::pumpHostUartsLocked() {
    std::array<std::uint8_t, 512> buffer{};
    for (auto& [id, uart] : hostUarts_) {
        for (;;) {
            const std::size_t space = kHostUartQueueCapacity - uart->rx.size();
            if (space == 0) {
                break;
            }
            const std::size_t request = std::min(buffer.size(), space);
            const ssize_t count = ::read(uart->masterFd, buffer.data(), request);
            if (count > 0) {
                const std::size_t bytes = static_cast<std::size_t>(count);
                for (std::size_t i = 0; i < bytes; ++i) {
                    uart->rx.push_back(buffer[i]);
                }
                continue;
            }
            if (count < 0 && errno == EINTR) {
                continue;
            }
            break;
        }

        while (!uart->rx.empty()) {
            if (!desk_.enqueueUartBridgeTx(id, uart->rx.front())) {
                break;
            }
            uart->rx.pop_front();
        }

        std::array<std::uint8_t, 512> tx{};
        std::size_t pending = 0;
        {
            std::lock_guard lock(uart->txMutex);
            pending = std::min(tx.size(), uart->tx.size());
            for (std::size_t i = 0; i < pending; ++i) {
                tx[i] = uart->tx[i];
            }
        }
        if (pending == 0) {
            continue;
        }
        const ssize_t written = ::write(uart->masterFd, tx.data(), pending);
        if (written > 0) {
            std::lock_guard lock(uart->txMutex);
            const std::size_t consumed = std::min(
                static_cast<std::size_t>(written), uart->tx.size());
            for (std::size_t i = 0; i < consumed; ++i) {
                uart->tx.pop_front();
            }
        }
    }
}

void Workspace::pumpHostSocketsLocked() {
    for (auto& [id, bridge] : hostSockets_) {
        bridge->socket->pump();
        if (bridge->pendingRx) {
            if (!desk_.enqueueUartBridgeTx(id, *bridge->pendingRx)) {
                continue;
            }
            bridge->pendingRx.reset();
        }
        for (std::size_t count = 0; count < HostSocket::kPumpByteLimit; ++count) {
            std::uint8_t byte = 0;
            if (!bridge->socket->dequeueRx(byte)) {
                break;
            }
            if (!desk_.enqueueUartBridgeTx(id, byte)) {
                bridge->pendingRx = byte;
                break;
            }
        }
    }
}

void Workspace::receiveHostEntangledPeerLocked() {
    if (!hostEntangledPeer_.enabled() ||
        !hostEntangledPeerSettings_ ||
        hostEntangledPeerSettings_->role != EntangledPeerRole::Sink) {
        return;
    }
    try {
        const std::optional<EntangledChannelUpdate> update =
            hostEntangledPeer_.poll();
        if (!update ||
            update->channel_id != hostEntangledPeerSettings_->channel_id) {
            return;
        }
        const auto pin = std::find_if(
            circuit_.parts().begin(), circuit_.parts().end(),
            [this](const sim::Part& part) {
                return part.kind == "entangled_pin" &&
                       part.channelId ==
                           hostEntangledPeerSettings_->channel_id;
            });
        if (pin != circuit_.parts().end()) {
            desk_.queueAnalogSamples({pin->id, Pin::A}, update->samples);
        }
    } catch (...) {
        hostEntangledPeer_.deactivate();
    }
}

void Workspace::pumpHostEntangledPeerLocked() {
    if (!hostEntangledPeer_.enabled() ||
        !hostEntangledPeerSettings_ ||
        hostEntangledPeerSettings_->role != EntangledPeerRole::Source) {
        return;
    }
    const auto pin = std::find_if(
        circuit_.parts().begin(), circuit_.parts().end(),
        [this](const sim::Part& part) {
            return part.kind == "entangled_pin" &&
                   part.channelId == hostEntangledPeerSettings_->channel_id;
        });
    if (pin == circuit_.parts().end()) {
        return;
    }
    try {
        const std::vector<float> samples =
            desk_.pinSamples({pin->id, Pin::A},
                             kEntangledSamplesPerUpdate);
        if (samples.size() == kEntangledSamplesPerUpdate) {
            (void)hostEntangledPeer_.sendSamples(samples);
        }
    } catch (...) {
        hostEntangledPeer_.deactivate();
    }
}

void Workspace::closeBridges() {
    std::lock_guard lock(mutex_);
    for (const auto& [bridgeId, uart] : hostUarts_) {
        (void)uart;
        desk_.setUartBridgeRxCallback(bridgeId, {});
    }
    hostUarts_.clear();
    for (const auto& [partId, bridge] : hostSockets_) {
        (void)bridge;
        try {
            desk_.setUartBridgeRxCallback(partId, {});
        } catch (...) {
        }
    }
    hostSockets_.clear();
    desk_.setRfTxCallback({});
    hostRfPeer_.deactivate();
    hostRfTxQueue_.clear();
    hostEntangledPeer_.deactivate();
}

} // namespace bitling::daemon
