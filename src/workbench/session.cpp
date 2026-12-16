#include "session.hpp"

#include "daemon/client.hpp"
#include "daemon/layout_json.hpp"
#include "sim/desk.hpp"

#include <algorithm>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace bitling::workbench {
namespace {

using json = nlohmann::json;

std::vector<std::uint8_t> readFirmware(const std::filesystem::path& path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > 64U * 1024U * 1024U) {
        throw std::runtime_error("invalid firmware image: " + path.string());
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open firmware image: " + path.string());
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!input.read(reinterpret_cast<char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("cannot read firmware image: " + path.string());
    }
    return bytes;
}

json makeRequest(std::uint64_t id, std::string_view method, json params) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"method", std::string(method)},
            {"params", std::move(params)}};
}

} // namespace

struct Session::Impl final {
    struct Local final {
        bitling::Desk desk;
        sim::Circuit circuit;
        std::uint64_t quanta = 0;

        Local() : circuit(desk) {}
    };

    std::unique_ptr<Local> local;
    std::unique_ptr<daemon::Client> client;
    bool connected = false;
    std::uint64_t requestId = 1;
    std::uint64_t layoutRevision = 0;
    std::optional<std::uint64_t> lastFrameRevision;
    std::uint64_t audioCursor = 0;
    std::map<std::string, PanelSnapshot, std::less<>> panels;
    std::map<std::string, std::vector<std::string>, std::less<>> compatibleShells;
    std::vector<std::string> namedChannels;
};

Session::Session(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Session Session::embedded(EmbeddedConfig config) {
    auto state = std::make_unique<Impl>();
    state->local = std::make_unique<Impl::Local>();
    auto& local = *state->local;
    for (const sim::Preset preset : config.presets) {
        local.circuit.installPreset(preset);
    }

    const sim::Layout layout = local.circuit.layout();
    for (const auto& [boardId, path] : config.firmwareByBoard) {
        const auto board = std::find_if(layout.boards.begin(), layout.boards.end(),
                                        [&boardId](const sim::Board& item) {
                                            return item.id == boardId;
                                        });
        if (board == layout.boards.end()) {
            throw std::invalid_argument("firmware board is not in selected preset: " + boardId);
        }
        const auto image = readFirmware(path);
        local.desk.flash(boardId, image);
    }

    state->layoutRevision = 1;
    state->connected = true;
    return Session(std::move(state));
}

Session Session::socket(std::filesystem::path socketPath) {
    auto state = std::make_unique<Impl>();
    state->client = std::make_unique<daemon::Client>(std::move(socketPath));
    return Session(std::move(state));
}

std::span<const sim::PartCatalogItem> Session::supportedPartCatalog() noexcept {
    return sim::Circuit::supportedPartCatalog();
}

std::vector<sim::PartLeadOffset> Session::partLeadOffsets(std::string_view kind) {
    return sim::Circuit::partLeadOffsets(kind);
}

bool Session::validChannelName(std::string_view channelId) noexcept {
    return sim::validChannelName(channelId);
}

Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&&) noexcept = default;
Session::~Session() = default;

bool Session::isEmbedded() const noexcept {
    return impl_ && static_cast<bool>(impl_->local);
}

bool Session::connected() const noexcept {
    return impl_ && (impl_->local || impl_->connected);
}

daemon::Frame Session::poll(std::optional<sim::Pad> probe) {
    if (!impl_) throw std::logic_error("session was moved from");
    if (impl_->local) {
        daemon::CaptureRequest request;
        request.quanta = impl_->local->quanta;
        request.layoutRevision = impl_->layoutRevision;
        request.knownLayoutRevision = impl_->lastFrameRevision;
        request.audioSince = impl_->audioCursor;
        request.probe = std::move(probe);
        daemon::Frame frame = daemon::capture(impl_->local->desk,
                                               impl_->local->circuit, request);
        impl_->lastFrameRevision = frame.layoutRevision;
        impl_->audioCursor = frame.sampleIndex;
        if (frame.layout) {
            impl_->compatibleShells = frame.compatibleShells;
            impl_->namedChannels = frame.namedChannels;
        } else {
            frame.compatibleShells = impl_->compatibleShells;
            frame.namedChannels = impl_->namedChannels;
        }
        return frame;
    }

    json params{{"audio_since", impl_->audioCursor}};
    json panelFrames = json::object();
    for (const auto& [id, panel] : impl_->panels) {
        panelFrames[id] = panel.frame_count;
    }
    params["panel_frames"] = std::move(panelFrames);
    if (impl_->lastFrameRevision) {
        params["layout_revision"] = *impl_->lastFrameRevision;
    }
    if (probe) params["probe"] = daemon::json_detail::serializePad(*probe);
    try {
        const json response = impl_->client->request(
            makeRequest(impl_->requestId++, "workbench.frame", std::move(params)));
        daemon::Frame frame = daemon::frameFromJson(response);
        if (frame.layout) {
            impl_->panels.clear();
            impl_->compatibleShells = frame.compatibleShells;
            impl_->namedChannels = frame.namedChannels;
        } else {
            frame.compatibleShells = impl_->compatibleShells;
            frame.namedChannels = impl_->namedChannels;
        }
        std::vector<std::string> activePanels;
        for (auto& part : frame.parts) {
            if (!part.panel) continue;
            activePanels.push_back(part.id);
            const auto cached = impl_->panels.find(part.id);
            if (!part.panelPixelsChanged) {
                if (cached == impl_->panels.end() ||
                    cached->second.frame_count != part.panel->frame_count ||
                    cached->second.width != part.panel->width ||
                    cached->second.height != part.panel->height) {
                    throw std::runtime_error(
                        "daemon omitted a panel frame without a matching cached image");
                }
                part.panel->framebuffer = cached->second.framebuffer;
            } else {
                impl_->panels.insert_or_assign(part.id, *part.panel);
            }
        }
        std::erase_if(impl_->panels, [&activePanels](const auto& entry) {
            return std::find(activePanels.begin(), activePanels.end(), entry.first) ==
                   activePanels.end();
        });
        impl_->lastFrameRevision = frame.layoutRevision;
        impl_->audioCursor = frame.sampleIndex;
        impl_->layoutRevision = frame.layoutRevision;
        impl_->connected = true;
        return frame;
    } catch (...) {
        impl_->connected = false;
        impl_->lastFrameRevision.reset();
        impl_->audioCursor = 0;
        impl_->layoutRevision = 0;
        impl_->panels.clear();
        impl_->compatibleShells.clear();
        impl_->namedChannels.clear();
        throw;
    }
}

daemon::ApplyResult Session::apply(const daemon::Command& command) {
    if (!impl_) throw std::logic_error("session was moved from");
    if (impl_->local) {
        daemon::ApplyResult result = daemon::apply(impl_->local->desk,
                                                   impl_->local->circuit, command);
        if (result.layoutChanged) {
            ++impl_->layoutRevision;
            impl_->compatibleShells.clear();
            impl_->namedChannels.clear();
        }
        impl_->connected = true;
        return result;
    }

    try {
        const json response = impl_->client->request(makeRequest(
            impl_->requestId++, "workbench.command", daemon::commandToJson(command)));
        daemon::ApplyResult result;
        result.applied = response.value("applied", false);
        result.layoutChanged = response.value("layout_changed", false);
        if (response.contains("created_id") && !response.at("created_id").is_null()) {
            result.createdId = response.at("created_id").get<std::string>();
        }
        if (response.contains("layout_revision")) {
            const std::uint64_t revision =
                response.at("layout_revision").get<std::uint64_t>();
            if (!response.contains("layout_changed")) {
                result.layoutChanged = result.applied &&
                                       revision != impl_->layoutRevision;
            }
            impl_->layoutRevision = revision;
        }
        if (result.layoutChanged) {
            impl_->panels.clear();
            impl_->compatibleShells.clear();
            impl_->namedChannels.clear();
        }
        impl_->connected = true;
        return result;
    } catch (...) {
        impl_->connected = false;
        impl_->lastFrameRevision.reset();
        impl_->audioCursor = 0;
        impl_->layoutRevision = 0;
        impl_->panels.clear();
        impl_->compatibleShells.clear();
        impl_->namedChannels.clear();
        throw;
    }
}

void Session::advance(std::uint32_t quanta, TimeInput time) {
    if (!impl_) throw std::logic_error("session was moved from");
    if (!impl_->local) {
        throw std::logic_error("remote sessions are advanced by the daemon");
    }
    auto& local = *impl_->local;
    if (quanta > std::numeric_limits<std::uint64_t>::max() - local.quanta) {
        throw std::overflow_error("simulation quantum counter overflow");
    }

    for (const sim::Part& part : local.circuit.parts()) {
        if (part.kind == "chrono_cell") {
            local.desk.setChronoTime(part.id, time.elapsedSeconds,
                                     time.unixEpochSeconds);
        }
    }
    if (quanta != 0) {
        local.desk.step(quanta);
        local.quanta += quanta;
    }
}

} // namespace bitling::workbench
