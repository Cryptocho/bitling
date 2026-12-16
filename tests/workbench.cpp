#include "workbench/session.hpp"
#include "workbench/scene.hpp"
#include "workbench/workbench.hpp"

#include <nlohmann/json.hpp>
#include <wyrm/assets.hpp>
#include <wyrm/graphics/device.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace bitling::workbench;
namespace sim = bitling::sim;
namespace daemon = bitling::daemon;
using wyrm::graphics::Pixel;
namespace fs = std::filesystem;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

// The perfboards have geometry, not a separate glTF anchor per hole. Check the
// circular bore on *both* faces at each simulated pad, including the corners.
void checkBores(const wyrm::assets::ModelData& model, const wyrm::render3d::SkeletonPose& pose,
                const sim::Board& board) {
    const float pitch = 10 * board.pitchMeters;
    std::vector<unsigned> faces(board.gridWidth * board.gridHeight);
    for (std::size_t i = 0; i < model.nodes.size(); ++i) {
        for (const auto instance : model.nodes[i].primitives) {
            for (const auto& vertex : model.primitives.at(instance.primitive).mesh.vertices) {
                const auto p = pose.nodeWorldMatrices[i] * glm::vec4(vertex.position, 1);
                const int x = std::lround(p.x / pitch + (board.gridWidth - 1) * .5f);
                const int z = std::lround(p.z / pitch + (board.gridHeight - 1) * .5f);
                if (x < 0 || x >= board.gridWidth || z < 0 || z >= board.gridHeight) continue;
                const auto center = worldUnits(sim::gridToBoardMeters(board, x, z));
                const float dx = p.x - center.x, dz = p.z - center.z;
                if (std::abs(std::hypot(dx, dz) - .005f) > .0001f) continue;
                const unsigned quadrant = (dx > 0) + 2 * (dz > 0);
                auto& mask = faces[z * board.gridWidth + x];
                if (std::abs(p.y) < .001f) mask |= 1u << quadrant;
                if (std::abs(p.y + .016f) < .001f) mask |= 16u << quadrant;
            }
        }
    }
    require(std::ranges::all_of(faces, [](unsigned m) { return m == 255; }),
            board.substrateAsset + ": perforations do not match both faces of the grid");
}

void checkKit(const fs::path& dir, const sim::Layout& layout) {
    std::set<std::tuple<std::string, int, int>> holes;
    for (const auto& entry : fs::directory_iterator(dir)) {
        const auto path = entry.path();
        if (path.extension() != ".glb") continue;
        const auto id = path.stem().string();
        std::ifstream input(dir / (id + ".json"));
        require(input.good(), id + ": missing descriptor");
        const auto desc = nlohmann::json::parse(input);
        require(desc.at("id") == id && desc.at("mesh") == path.filename().string(), id + ": wrong mesh");
        const auto& anchors = desc.at("anchors");
        const auto& pins = desc.at("pins");
        for (const std::string pin : pins)
            require(anchors.contains(pin), id + ": no position declared for " + pin);
        if ((desc.contains("pin_names") || id.starts_with("BL-")) && !pins.empty()) {
            const auto leads = sim::Circuit::partLeadOffsets(id);
            require(leads.size() == pins.size(), id + ": electrical lead count differs from model");
            for (const auto& lead : leads) {
                const std::string pin = pins.at(lead.assetPinIndex);
                const auto& xyz = anchors.at(pin);
                const float pitch = 10 * sim::kPadPitchMeters;
                require((!desc.contains("pin_names") || desc.at("pin_names").at(pin) == lead.terminalName) &&
                            std::abs(xyz[0].get<float>() - lead.xHoles * pitch) < 1e-5f &&
                            std::abs(xyz[2].get<float>() - lead.zHoles * pitch) < 1e-5f,
                        id + "/" + pin + ": terminal label or footprint mismatch");
            }
        }
        if (id == "scope_case") {
            for (const char* name : {"board_mount", "cutout_display_0", "cutout_ctrl_0", "cutout_port_0"})
                require(anchors.contains(name), id + ": missing " + name);
        }
        if (id == "led" || id.starts_with("led_") || id == "ether_sense")
            require(anchors.contains("led_0"), id + ": missing LED lens");
        if (id == "oled" || id == "terminal_display" || id == "tft")
            require(anchors.contains("display_0"), id + ": missing display face");
        if (id == "button" || id == "pet_button") require(anchors.contains("ctrl_btn_0"), "missing button cap");
        if (id == "pot" || id == "encoder") require(anchors.contains("ctrl_knob_0"), id + ": missing knob");
        if (id == "regulator" || id == "toggle") require(anchors.contains("ctrl_sw_0"), id + ": missing switch");
        if (id == "host_audio_out") require(anchors.contains("sound_0"), "missing audio jack");
        if (id == "host_uart") require(anchors.contains("port_0"), "missing serial port");
        if (id == "pet_case" || id == "synth_case") {
            for (const char* name : {"board_mount", "cutout_ctrl_0", "cutout_ctrl_1", "cutout_ctrl_2",
                                     "cutout_sound_0"})
                require(anchors.contains(name), id + ": missing " + name);
        }
        if (id == "keyboard") {
            for (int key = 0; key < 40; ++key)
                require(anchors.contains("ctrl_btn_" + std::to_string(key)), "missing key " + std::to_string(key));
        }
        if (id == "terminal_case" || id == "radio_case" || id == "motherboard_tray")
            require(anchors.contains("board_mount"), id + ": missing mount");
        if (id == "m0_loom" && std::ranges::find(layout.parts, id, &sim::Part::kind) != layout.parts.end()) {
            // A permanent harness terminates on existing leads, not on six new holes.
            constexpr std::array signals{bitling::Pin::Uart0Tx, bitling::Pin::Uart0Rx, bitling::Pin::Gnd};
            for (int i = 0; i < 6; ++i) {
                const auto& xyz = anchors.at("pin_" + std::to_string(i));
                const float x = xyz.at(0).get<float>() / .0254f + 9.5f;
                const float z = xyz.at(2).get<float>() / .0254f + 6.5f;
                const int col = i < 3 ? 7 - i : 16 + (i - 3);
                const int row = i < 3 ? 3 : 10;
                const auto contact = std::ranges::find(layout.padBindings, Pad{"m0", col, row}, &sim::PadBinding::pad);
                require(std::abs(x - col) < .001f && std::abs(z - row) < .001f &&
                            contact != layout.padBindings.end() && contact->pin.pin == signals[i % 3],
                        "m0_loom: misplaced or miswired pin_" + std::to_string(i));
            }
        }

        const auto model = wyrm::assets::loadGlb(path);
        const auto pose = wyrm::render3d::sampleAnimation(model.skeleton, {}, 0);
        if (id == "perfboard" || id == "perfboard_36x24") {
            sim::Board board;
            board.substrateAsset = id;
            if (id == "perfboard_36x24") {
                board.gridWidth = 36;
                board.gridHeight = 24;
            }
            checkBores(model, pose, board);
        }
        for (const auto& node : model.nodes) {
            if (!node.name.starts_with("pin_")) continue;
            require(anchors.contains(node.name), id + ": undeclared GLB pin " + node.name);
        }
        for (const auto& [name, xyz] : anchors.items()) {
            const auto it = std::ranges::find(model.nodes, name, &wyrm::assets::ModelNode::name);
            const auto label = id + "/" + name;
            require(it != model.nodes.end(), label + ": missing GLB node");
            const glm::vec3 center(pose.nodeWorldMatrices.at(it - model.nodes.begin())[3]);
            const glm::vec3 declared(xyz.at(0).get<float>(), xyz.at(1).get<float>(), xyz.at(2).get<float>());
            require(glm::distance(center, declared) < 1e-5f, label + ": anchor offset/scale mismatch");
            if (name.starts_with("display_") || name.starts_with("led_") || name.starts_with("ctrl_"))
                require(!it->primitives.empty(), label + ": missing drawable");
            if (!name.starts_with("pin_") || id == "m0_loom") continue;
            for (const auto& component : layout.parts) {
                if (component.kind != id) continue;
                const auto board = std::ranges::find(layout.boards, component.board, &sim::Board::id);
                require(board != layout.boards.end(), component.id + ": missing board");
                const auto offset = worldPose(component.transform) * glm::vec4(center, 1);
                const float x = (board->gridWidth - 1) * .5f + offset.x / (10 * board->pitchMeters);
                const float z = (board->gridHeight - 1) * .5f + offset.z / (10 * board->pitchMeters);
                const int col = std::lround(x), row = std::lround(z);
                const auto pad = component.id + "/" + name;
                require(std::abs(x - col) < .001f && std::abs(z - row) < .001f, pad + ": off-grid");
                require(col >= 0 && col < board->gridWidth && row >= 0 && row < board->gridHeight,
                        pad + ": outside board");
                require(holes.emplace(component.board, col, row).second, pad + ": occupied hole");
            }
        }
    }
}

constexpr wyrm::core::Extent2D extent{1600, 900};

const auto& draw(const wyrm::Scene& scene, const std::string& name) {
    const auto it = std::ranges::find(scene.objects, name, &wyrm::render3d::SceneObject::name);
    require(it != scene.objects.end(), "missing draw " + name);
    return *it;
}

void checkPreview(SceneView& view, ViewState& state) {
    const auto& board = state.layout.boards.front();
    auto& part = state.previewComponent.emplace();
    part.id = "preview";
    part.kind = "led_amber";
    part.board = board.id;
    part.transform.positionMeters = sim::gridToBoardMeters(board, board.gridWidth - 1, board.gridHeight - 1.5f);
    part.transform.rotationRadians.y = sim::yawForQuarterTurns(1);
    state.hover = Pad{board.id, board.gridWidth - 1, board.gridHeight - 1};
    state.tool = Tool::Place;
    const auto& scene = view.update(state);
    require(!draw(scene, "preview/led_0").castShadow, "preview casts a physical shadow");
    const auto local = glm::inverse(state.boards.at(board.id).pose) * draw(scene, "preview/led_0").transform;
    for (int i = 0; i < 2; ++i) {
        // Recover the two bent legs from the lens origin. The rotated pair must
        // enter the last column's final two holes, even after a board rotation.
        const auto pin = local * glm::vec4(i ? .0127f : -.0127f, -.118f, 0, 1);
        const auto pad = sim::gridToBoardMeters(board, board.gridWidth - 1, board.gridHeight - 2 + i);
        require(glm::distance(glm::vec3(pin), worldUnits(pad)) < 1e-5f, "preview misses last column");
        const auto center = glm::vec3(state.boards.at(board.id).pose * pin);
        require(std::ranges::any_of(scene.debugLines.lines, [&](const auto& line) {
            return glm::distance(line.from, center) < .012f;
        }), "preview omitted a lead marker");
    }
    // Parts also supplied by an assembly must not duplicate their pin rings.
    const auto linesPerPin = scene.debugLines.lines.size() / 2;
    for (const char* kind : {"host_uart", "oled", "BL-M0", "BL-DSP1", "BL-SOC1"}) {
        part.kind = kind;
        part.transform = {};
        const bool dip = part.kind == "BL-M0" || part.kind == "BL-DSP1";
        part.transform.positionMeters = sim::gridToBoardMeters(board, 9.5f, dip ? 6.f : 6.5f);
        const auto& preview = view.update(state);
        require(std::ranges::any_of(preview.objects, [](const auto& object) {
                    return object.name.starts_with("preview/");
                }) && preview.debugLines.lines.size() == linesPerPin * sim::Circuit::partLeadOffsets(kind).size(),
                part.kind + ": missing preview or duplicate contact markers");
    }
    state.hover.reset();
    state.tool = Tool::Hand;
    state.previewComponent.reset();
}

Pixel projected(std::span<const Pixel> rgba, glm::vec4 clip) {
    const int u = int((clip.x / clip.w + 1) * extent.width * .5f);
    const int v = int((clip.y / clip.w + 1) * extent.height * .5f);
    require(u >= 0 && u < int(extent.width) && v >= 0 && v < int(extent.height), "display cropped");
    return rgba[v * extent.width + u];
}

void checkWorkshop(SceneView& view, wyrm::render3d::Renderer& renderer, wyrm::graphics::Device& device) {
    bitling::Desk desk;
    sim::Circuit circuit(desk);
    sim::Board board;
    board.id = "large";
    board.gridWidth = 36;
    board.gridHeight = 24;
    board.substrateAsset = "perfboard_36x24";
    board.transform = {{0, .006f, 0}, {0, .14f, 0}};
    require(circuit.addBoard(board), "36x24 board rejected");
    auto add = [&](const std::string& kind, float x, float z) {
        sim::Part part;
        part.id = kind;
        part.kind = kind;
        part.board = board.id;
        part.transform.positionMeters = sim::gridToBoardMeters(board, x, z);
        part.normalizedValue = 0;
        require(circuit.addPart(part), kind + ": installation failed");
    };
    add("regulator", 4, 6);
    add("toggle", 11, 6);
    add("encoder", 17, 6);
    add("led_green", 24.5f, 6);
    add("led_rgb", 30.5f, 6);
    add("resistor", 30, 11);
    add("74HC595", 6.5f, 15.5f);
    add("gate_xor", 15, 16);
    add("host_audio_out", 20, 20);
    add("resistor_1k", 24, 16);
    add("header_female", 31, 16);

    auto state = makeDefaultViewState();
    state.camera.target = {0, .08f, 0};
    state.camera.position = {0, 1.3f, .7f};
    daemon::CaptureRequest request;
    auto refresh = [&](unsigned quanta = 1) -> const wyrm::Scene& {
        desk.step(quanta);
        request.quanta += quanta;
        syncViewState(daemon::capture(desk, circuit, request), state);
        return view.update(state);
    };
    const auto& initial = refresh();
    const auto green = draw(initial, "led_green/led_0");
    const auto lever = draw(initial, "toggle/ctrl_sw_0").transform;
    const auto dial = draw(initial, "encoder/ctrl_knob_0").transform;
    const auto slider = draw(initial, "regulator/ctrl_sw_0").transform;
    checkPreview(view, state);
    using bitling::Pin;
    auto connect = [&](bitling::PinRef from, bitling::PinRef to) {
        require(circuit.connect(from, to), "workshop wire rejected");
    };
    connect({board.id, Pin::Vcc}, {"resistor_1k", Pin::A});
    connect({"resistor_1k", Pin::B}, {"led_green", Pin::A});
    connect({"led_green", Pin::B}, {board.id, Pin::Gnd});
    // Common cathode: drive only the red die via the physical R/K contacts.
    const auto rgbPin = [&](int index) { return circuit.pinAt({board.id, 29 + index, 6}).value(); };
    connect({board.id, Pin::Vcc}, {"resistor", Pin::A});
    connect({"resistor", Pin::B}, rgbPin(0));
    connect(rgbPin(1), {board.id, Pin::Gnd});
    require(circuit.setPartValue("toggle", 1) && circuit.setPartValue("regulator", 1) &&
            circuit.rotateEncoder("encoder", 5), "workshop control edit rejected");
    const auto& powered = refresh();
    const auto moved = draw(powered, "toggle/ctrl_sw_0").transform;
    require(glm::distance(moved[1], glm::rotate(lever, glm::radians(-36.f), {0, 0, 1})[1]) < .0001f &&
            moved[3] == lever[3], "toggle missed its pivot");
    const auto turned = draw(powered, "encoder/ctrl_knob_0").transform;
    require(glm::distance(turned[0], glm::rotate(dial, glm::radians(-90.f), {0, 1, 0})[0]) < .0001f &&
            turned[3] == dial[3], "encoder did not advance five clockwise detents");
    require(glm::distance(draw(powered, "regulator/ctrl_sw_0").transform[3],
                          slider[3] + slider[0] * .0244f) < .0001f, "regulator missed on position");
    require(draw(powered, "led_green/led_0").material != green.material, "LED missed current");
    renderer.renderFrame(powered);
    const auto clip = state.camera.projection(float(extent.width) / extent.height) * state.camera.view();
    const auto rgba = device.pixels();
    const auto pixel = projected(rgba, clip * green.transform[3]);
    require(pixel.g > pixel.r + 60 && pixel.g > pixel.b + 60, "green LED has wrong emission color");
    const auto red = projected(rgba, clip * draw(powered, "led_rgb/led_0").transform[3]);
    require(red.r > red.g + 60 && red.r > red.b + 60, "RGB did not follow red channel current");

    const auto redLens = draw(powered, "led_rgb/led_0");
    const auto count = powered.objects.size();
    state.parts.at("led_rgb").rgbLed->brightness[0] *= .5f;
    const auto& dimmed = draw(view.update(state), "led_rgb/led_0");
    require(dimmed.material == redLens.material && dimmed.emissiveMultiplier == .5f * redLens.emissiveMultiplier,
            "changing RGB current replaced the lens or missed the brightness change");
    // Bypass current limiting only on the green die. After one flash and a
    // short puff, the independent red die should still be emitting.
    connect({board.id, Pin::Vcc}, rgbPin(2));
    const auto& flash = refresh();
    require(flash.objects.size() > count && draw(flash, "led_rgb/led_0").material != redLens.material,
            "RGB overcurrent failed to flash and smoke");
    const auto& settled = refresh(1500);
    const auto& recovered = draw(settled, "led_rgb/led_0");
    require(settled.objects.size() == count && recovered.material == redLens.material &&
            recovered.emissiveMultiplier == redLens.emissiveMultiplier,
            "RGB fault replayed or extinguished a healthy channel");

    // Imported names may refer to an unavailable asset. They are identifiers,
    // not paths or permission to render a bench prop as a component.
    state.layout.boards.front().shellAsset = "../unknown";
    auto& invalid = state.layout.parts.emplace_back();
    invalid.board = board.id;
    invalid.kind = "mat";
    require(view.update(state).objects.size() == count, "unsupported asset ID changed the desk");
}

// Sampling the actual projected guest cells catches stale, mirrored or swapped screens.
void checkDisplay(const wyrm::Scene& scene, const ViewState& state, const std::vector<Pixel>& rgba,
                  const std::string& id, bool allowIdle = false) {
    const auto& frame = state.parts.at(id).display;
    require(frame && frame->frame_count > 0, id + ": guest never updated its display");
    const auto clip = scene.camera.projection(float(extent.width) / extent.height) *
                      scene.camera.view() * draw(scene, id + "/display_0").transform;
    unsigned expected = 0, matching = 0;
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 128; ++x) {
            if (!(frame->framebuffer[(y / 8) * 128 + x] & (1u << (y % 8)))) continue;
            ++expected;
            const auto p = clip * glm::vec4((x - 63.5f) * .42f / 128, 0, (y - 31.5f) * .21f / 64, 1);
            const auto pixel = projected(rgba, p);
            if (pixel.g > 135 && pixel.b > 110 && pixel.g > pixel.r + 35) ++matching;
        }
    }
    std::cout << id << ": bits=" << matching << '/' << expected << '\n';
    require(expected > 128 || (allowIdle && expected == 128), id + ": missing guest picture or UART trace");
    require(matching * 10 > expected * 8, id + ": projected display does not match guest bits");
}

// Look straight down the normal of the authored glass, including the tilted terminal.
glm::mat4 closeup(ViewState& state, const glm::mat4& glass, float height) {
    auto& camera = state.camera;
    camera.target = glm::vec3(glass[3]);
    camera.position = camera.target + glm::vec3(glass[1]) * (height * 2.15f);
    camera.up = -glm::vec3(glass[2]);
    return camera.projection(float(extent.width) / extent.height) * camera.view() * glass;
}

// Both firmware palettes have bright green glyphs, some with and some without
// blue. Byte-swapped 565 can still be legible, as can the wrong orientation.
void checkPanel(wyrm::graphics::Device& device, wyrm::render3d::Renderer& renderer, SceneView& view,
                ViewState& state, const std::string& id, float width, float height) {
    const auto& frame = state.parts.at(id).panel;
    require(frame && frame->frame_count && frame->framebuffer.size() == 2u * frame->width * frame->height,
            id + ": missing RGB565 guest bytes");
    const auto glass = draw(view.update(state), id + "/display_0").transform;
    const auto before = state.camera;
    const auto clip = closeup(state, glass, height);
    renderer.renderFrame(view.update(state));
    const auto rgba = device.pixels();
    unsigned expected = 0, matching = 0, background = 0, dark = 0;
    for (unsigned y = 0; y < frame->height; ++y) {
        for (unsigned x = 0; x < frame->width; ++x) {
            const auto i = (y * frame->width + x) * 2;
            const int rgb = frame->framebuffer[i] * 256 + frame->framebuffer[i + 1];
            const auto p = clip * glm::vec4(((x + .5f) / frame->width - .5f) * width, 0,
                                             ((y + .5f) / frame->height - .5f) * height, 1);
            const auto pixel = projected(rgba, p);
            const int green = (rgb >> 5) & 63;
            if (green >= 55) {
                ++expected;
                if (pixel.g > 140 && (pixel.b > 135) == ((rgb & 31) > 16)) ++matching;
            } else if (green < 12) {
                ++background;
                if (pixel.g < 100) ++dark;
            }
        }
    }
    std::cout << id << ": RGB565=" << matching << '/' << expected << '\n';
    require(expected > 100 && matching * 5 > expected * 4 && dark * 10 > background * 9,
            id + ": wrong panel orientation, colors or contrast");
    state.camera = before;
}

void checkScreenUpdates(wyrm::graphics::Device& device, wyrm::render3d::Renderer& renderer, SceneView& view,
                        ViewState state) {
    // Reinterpret exactly the same bytes with a new stride, not a new frame.
    auto& terminal = state.parts.at("terminal-display");
    auto& panel = *terminal.panel;
    std::swap(panel.width, panel.height);
    checkPanel(device, renderer, view, state, terminal.id, .352f, .264f);
    std::swap(panel.width, panel.height);

    const auto& scene = view.update(state);
    const auto lcd = draw(scene, terminal.id + "/display_0");
    const auto oled = draw(scene, "oled-pet/display_0");
    // Only the first and last pixels are lit. Simulate a panel delta received
    // while off, followed by an unchanged frame once back on.
    std::ranges::fill(panel.framebuffer, 0);
    panel.framebuffer[0] = panel.framebuffer[panel.framebuffer.size() - 2] = 0x07;
    panel.framebuffer[1] = panel.framebuffer.back() = 0xe0;
    state.boards.at("terminal").powered = false;
    require(draw(view.update(state), terminal.id + "/display_0").material != lcd.material, "panel stayed on");
    terminal.panelPixelsChanged = false;
    state.boards.at("terminal").powered = true;
    auto& pages = state.parts.at("oled-pet").display->framebuffer;
    pages.fill(0);
    pages.front() = 1;
    pages.back() = 0x80;
    auto check = [&](const auto& screen, float width, float height, unsigned cols, unsigned rows) {
        const auto clip = closeup(state, screen.transform, height);
        const auto& changed = view.update(state);
        require(draw(changed, screen.name).material == screen.material, screen.name + ": replaced on update");
        renderer.renderFrame(changed);
        const auto rgba = device.pixels();
        auto green = [&](unsigned x, unsigned y) {
            return projected(rgba, clip * glm::vec4(((x + .5f) / cols - .5f) * width, 0,
                                                    ((y + .5f) / rows - .5f) * height, 1)).g;
        };
        // Allow bloom around a single bright OLED cell, but not a second lit cell.
        require(green(0, 0) > 145 && green(cols - 1, rows - 1) > 145 &&
                green(0, rows - 1) < 100 && green(cols - 1, 0) < 100 &&
                green(0, 0) > std::max(green(1, 0), green(0, 1)) + 85,
                screen.name + ": cropped, stale or bleeding edges");
    };
    check(lcd, .352f, .264f, panel.width, panel.height);
    check(oled, .42f, .21f, 128, 64);
}

void checkReadback(Session& session, ViewState state, const fs::path& output, bool living) {
    wyrm::graphics::Device device({.extent = extent, .enableValidation = true, .enableValidationSync = true});
    wyrm::render3d::Renderer renderer(device);
    SceneView view(renderer, BITLING_COMPONENT_DIR);
    auto capture = [&](const wyrm::Scene& frame) {
        renderer.renderFrame(frame);
        const auto rgba = device.pixels();
        require(rgba.size() == extent.width * extent.height, "incomplete RGBA readback");
        return std::vector<Pixel>(rgba.begin(), rgba.end());
    };

    const auto& scene = view.update(state);
    const auto assembled = capture(scene);
    if (!output.empty()) device.savePng(output);

    checkDisplay(scene, state, assembled, "oled-dsp1");
    checkDisplay(scene, state, assembled, "oled-pet");
    const auto petScreen = draw(scene, "oled-pet/display_0").material;
    const auto scopeScreen = draw(scene, "oled-dsp1/display_0").material;
    const auto knob = draw(scene, "pot-pitch/ctrl_knob_0").transform;
    const auto button = draw(scene, "button-play/ctrl_btn_0").transform;
    const auto synthShell = draw(scene, "synth/shell");
    const auto petShell = draw(scene, "pet/shell");
    // Even a visible pixel buffer can sit too far below a misaligned shell.
    // The Blender control anchors mark the physical top of each moving part.
    require((glm::inverse(synthShell.transform) * knob[3]).y > .11f, "knob buried inside synth");
    require((glm::inverse(petShell.transform) * button[3]).y > .11f, "button buried inside pet");

    // Subtract an unlit frame: neither blue insulation nor red plastic is evidence
    // that an emissive draw actually reached the offscreen target.
    auto dark = state;
    dark.boards.at("dsp1").powered = false;
    const auto unlit = capture(view.update(dark));
    unsigned cyan = 0, red = 0;
    for (std::size_t i = 0; i < assembled.size(); ++i) {
        const auto a = assembled[i], b = unlit[i];
        if (a.b > 175 && a.g > 155 && a.b > b.b + 90 && a.g > b.g + 90) ++cyan;
        if (a.r > 195 && a.r > a.g + 80 && a.r > b.r + 20) ++red;
    }
    require(cyan > 300, "no illuminated guest trace in the assembled case");
    require(red > 60, "LED did not brighten in the assembled case");

    state.boards.at("dsp1").caseMode = CaseMode::XRay;
    const auto& xray = view.update(state);
    require(draw(xray, "synth/shell").material == synthShell.material &&
            draw(xray, "pet/shell").material == petShell.material, "case switch affected another board");
    const auto translucent = capture(xray);
    state.boards.at("dsp1").caseMode = CaseMode::Off;
    const auto bare = capture(view.update(state));
    unsigned shell = 0;
    for (std::size_t i = 0; i < assembled.size(); ++i) {
        // The frosted top must pass some PCB color without disappearing entirely.
        if (assembled[i].r > translucent[i].r + 40 && translucent[i].b > bare[i].b + 10) ++shell;
    }
    require(shell > 2000, "opaque, X-ray and bare states did not reveal distinct surfaces");
    std::cout << "RGBA " << extent.width << 'x' << extent.height << ": trace=" << cyan
              << " LED=" << red << " translucent=" << shell << '\n';

    if (living) {
        // Detaching the plastic must not turn the scope into a different
        // instrument, or move internal leads to the component side.
        const auto bareCount = view.update(state).objects.size();
        require(session.apply(daemon::SetBoardShell{"dsp1", ""}).applied, "shell removal rejected");
        syncViewState(session.poll(), state);
        const auto& detached = view.update(state);
        require(detached.objects.size() == bareCount &&
                draw(detached, "oled-dsp1/display_0").material == scopeScreen,
                "shell removal changed scope wiring or display");
        require(session.apply(daemon::SetBoardShell{"dsp1", "scope_case"}).applied, "shell remount rejected");
        syncViewState(session.poll(), state);
        require(view.update(state).objects.size() > bareCount, "remounted shell is invisible");
        state.boards.at("dsp1").caseMode = CaseMode::Off;
        checkPanel(device, renderer, view, state, "terminal-display", .352f, .264f);
        checkPanel(device, renderer, view, state, "radio-tft", .216f, .1728f);
        const auto& keyboard = view.update(state);
        const auto radioScreen = draw(keyboard, "radio-tft/display_0").material;
        const auto terminalScreen = draw(keyboard, "terminal-display/display_0").material;
        const auto tuning = draw(keyboard, "pot-radio-tune/ctrl_knob_0").transform;
        const auto volume = draw(keyboard, "pot-radio-volume/ctrl_knob_0").transform;
        std::array<float, 40> tops{};
        const auto keyName = [](unsigned i) { return "keyboard-terminal/ctrl_btn_" + std::to_string(i); };
        for (unsigned i = 0; i < tops.size(); ++i) tops[i] = draw(keyboard, keyName(i)).transform[3].y;
        require(session.apply(daemon::SetKnob{"pot-radio-tune", .8f}).applied, "tuning rejected");
        for (unsigned i : {0u, 24u, 39u})
            require(session.apply(daemon::SetKey{"keyboard-terminal", i / 10, i % 10, true}).applied,
                    "key edit rejected");
        syncViewState(session.poll(), state);
        const auto& held = view.update(state);
        require(draw(held, "radio-tft/display_0").material == radioScreen &&
                draw(held, "terminal-display/display_0").material == terminalScreen, "unchanged panel reuploaded");
        require(draw(held, "pot-radio-tune/ctrl_knob_0").transform[0] != tuning[0] &&
                draw(held, "pot-radio-volume/ctrl_knob_0").transform == volume, "wrong radio knob moved");
        for (unsigned i = 0; i < tops.size(); ++i) {
            const float travel = (i == 0 || i == 24 || i == 39) ? .005f : 0;
            require(std::abs(draw(held, keyName(i)).transform[3].y - tops[i] + travel) < .0001f,
                    "wrong keyboard travel: " + keyName(i));
        }
        capture(held);
    }

    require(session.apply(daemon::SetKnob{"pot-pitch", .75f}).applied, "knob edit rejected");
    require(session.apply(daemon::SetButton{"button-play", true}).applied, "pet input rejected");
    syncViewState(session.poll(), state);
    const auto& active = view.update(state);
    const auto turned = draw(active, "pot-pitch/ctrl_knob_0").transform;
    const auto quarterTravel = glm::rotate(knob, glm::radians(-67.5f), {0, 1, 0});
    require(glm::distance(turned[0], quarterTravel[0]) < .0001f && turned[3] == knob[3],
            "knob did not rotate about its spindle");
    const auto pressed = draw(active, "button-play/ctrl_btn_0").transform;
    require(std::abs(glm::distance(pressed[3], button[3]) - .014f) < .0001f, "pet cap did not depress");
    require(draw(active, "oled-pet/display_0").material == petScreen &&
            draw(active, "oled-dsp1/display_0").material == scopeScreen, "unchanged OLED reuploaded");
    require(state.boards.at("dsp1").caseMode == CaseMode::Off, "layout refresh reset case mode");
    const auto oldTrace = state.parts.at("oled-dsp1").display->framebuffer;
    session.advance(90, {.elapsedSeconds = 13, .unixEpochSeconds = 1'700'000'001});
    syncViewState(session.poll(), state);
    const auto& next = view.update(state);
    const bool changed = oldTrace != state.parts.at("oled-dsp1").display->framebuffer;
    require((living || changed) && draw(next, "oled-dsp1/display_0").material == scopeScreen &&
            draw(next, "oled-pet/display_0").material == petScreen,
            "OLED update replaced the material or guest trace stalled");
    const auto updated = capture(next);
    checkDisplay(next, state, updated, "oled-pet");
    // The motherboard goes idle after a reply, unlike the continuous M0 sender.
    checkDisplay(next, state, updated, "oled-dsp1", living);
    if (living) {
        checkPanel(device, renderer, view, state, "radio-tft", .216f, .1728f);
        checkScreenUpdates(device, renderer, view, state);
    }

    const auto pet = std::ranges::find(state.layout.boards, "pet", &sim::Board::id);
    require(pet != state.layout.boards.end(), "pet board missing");
    auto flip = pet->transform;
    flip.positionMeters.y = .027f;
    flip.rotationRadians.x += glm::pi<float>();
    state.boards.at("pet").caseMode = CaseMode::Off;
    require(session.apply(daemon::MoveBoard{"pet", flip}).applied, "board flip rejected");
    syncViewState(session.poll(), state);
    require(state.boards.at("pet").underside, "board flip lost on frame refresh");
    const auto& underside = view.update(state);
    require(draw(underside, "oled-pet/display_0").transform[1].y < 0 &&
            draw(underside, "oled-dsp1/display_0").transform[1].y > 0, "wrong display flipped");
    capture(underside);
    checkPreview(view, state);
    if (living) checkWorkshop(view, renderer, device);
}

} // namespace

int main(int argc, char** argv) try {
    require(argc >= 5 && argc <= 8, "expected four or six board firmware paths [capture.png]");
    const bool living = argc >= 7;
    EmbeddedConfig config;
    if (living) {
        config.presets = {sim::Preset::LivingDesk};
        config.firmwareByBoard = {{"dsp1", argv[1]}, {"synth", argv[2]}, {"pet", argv[3]},
                                  {"terminal", argv[4]}, {"radio", argv[5]}, {"motherboard", argv[6]}};
    } else {
        config.firmwareByBoard = {{"m0", argv[1]}, {"dsp1", argv[2]}, {"synth", argv[3]}, {"pet", argv[4]}};
    }
    auto session = Session::embedded(std::move(config));
    constexpr TimeInput time{.elapsedSeconds = 12, .unixEpochSeconds = 1'700'000'000};
    session.advance(450, time);
    if (living) {
        // Type HELP at five keys/s. Capture the shell reply on UART0 while the
        // terminal, radio, pet and scope are all showing their own guest frames.
        for (unsigned key : {25u, 12u, 28u, 19u, 39u}) {
            daemon::SetKey edit{"keyboard-terminal", key / 10, key % 10, true};
            require(session.apply(edit).applied, "key press rejected");
            session.advance(key == 39 ? 80 : 225, time);
            edit.pressed = false;
            require(session.apply(edit).applied, "key release rejected");
            if (key != 39) session.advance(75, time);
        }
    }
    auto state = makeDefaultViewState(float(extent.width) / extent.height, living);
    syncViewState(session.poll(), state);
    checkKit(BITLING_COMPONENT_DIR, state.layout);
    checkReadback(session, state, argc % 2 == 0 ? argv[argc - 1] : "", living);
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench: " << error.what() << '\n';
    return 1;
}
