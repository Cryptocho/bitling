#include "workbench/circuit.hpp"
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
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace bitling::workbench;
using wyrm::graphics::Pixel;
namespace fs = std::filesystem;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

void checkKit(const fs::path& dir, Circuit& circuit) {
    const auto assembly = makeDefaultComponents();
    std::set<std::tuple<unsigned, int, int>> holes;
    for (const auto& entry : fs::directory_iterator(dir)) {
        const auto path = entry.path();
        if (path.extension() != ".glb") continue;
        const auto id = path.stem().string();
        std::ifstream input(dir / (id + ".json"));
        require(input.good(), id + ": missing descriptor");
        const auto desc = nlohmann::json::parse(input);
        require(desc.at("id") == id && desc.at("mesh") == path.filename().string(), id + ": wrong mesh");
        const auto& anchors = desc.at("anchors");
        for (const std::string pin : desc.at("pins"))
            require(anchors.contains(pin), id + ": no position declared for " + pin);
        if (id == "scope_case") {
            for (const char* name : {"board_mount", "cutout_display_0", "cutout_ctrl_0", "cutout_port_0"})
                require(anchors.contains(name), id + ": missing " + name);
        }
        if (id == "led") require(anchors.contains("led_0"), "missing LED lens");
        if (id == "oled") require(anchors.contains("display_0"), "missing OLED face");
        if (id == "button") require(anchors.contains("ctrl_btn_0"), "missing button cap");
        if (id == "m0_loom") {
            // A permanent harness terminates on existing leads, not on six new holes.
            constexpr std::array signals{bitling::Pin::Uart0Tx, bitling::Pin::Uart0Rx, bitling::Pin::Gnd};
            for (int i = 0; i < 6; ++i) {
                const auto& xyz = anchors.at("pin_" + std::to_string(i));
                const float x = xyz.at(0).get<float>() / .0254f + 9.5f;
                const float z = xyz.at(2).get<float>() / .0254f + 6.5f;
                const int col = i < 3 ? 7 - i : 16 + (i - 3);
                const int row = i < 3 ? 3 : 10;
                const auto contact = circuit.pinAt({kM0BoardIndex, col, row});
                require(std::abs(x - col) < .001f && std::abs(z - row) < .001f &&
                            contact && contact->pin == signals[i % 3],
                        "m0_loom: misplaced or miswired pin_" + std::to_string(i));
            }
        }

        const auto model = wyrm::assets::loadGlb(path);
        const auto pose = wyrm::render3d::sampleAnimation(model.skeleton, {}, 0);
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
            if (!name.starts_with("pin_")) continue;
            for (const auto& component : assembly) {
                if (component.kind != id) continue;
                const auto rotation = glm::rotate(glm::mat4(1), -component.quarterTurns * glm::half_pi<float>(),
                                                  glm::vec3(0, 1, 0));
                const auto offset = rotation * glm::vec4(center, 0) / .0254f;
                const float x = component.center.x + offset.x;
                const float z = component.center.z + offset.z;
                const int col = std::lround(x), row = std::lround(z);
                const auto pad = component.id + "/" + name;
                require(std::abs(x - col) < .001f && std::abs(z - row) < .001f, pad + ": off-grid");
                require(col >= 0 && col < 20 && row >= 0 && row < 14, pad + ": outside board");
                require(holes.emplace(component.board, col, row).second, pad + ": occupied hole");
            }
        }
    }
}

void checkReadback(ViewState state, const fs::path& output) {
    constexpr wyrm::core::Extent2D extent{1600, 900};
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

    // Sample the projected center of each *guest* pixel. A mirrored, upside-down
    // or stale framebuffer would also produce thousands of bright cyan pixels.
    const auto& objects = scene.objects;
    const auto face = std::ranges::find(objects, "display_0", &wyrm::render3d::SceneObject::name);
    require(face != objects.end() && state.oled.size() == 1024, "missing active 128x64 OLED");
    const auto clip = state.camera.projection(float(extent.width) / extent.height) *
                      state.camera.view() * face->transform;
    unsigned expected = 0, matching = 0;
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 128; ++x) {
            if (!(state.oled[(y / 8) * 128 + x] & (1u << (y % 8)))) continue;
            ++expected;
            const auto p = clip * glm::vec4((x - 63.5f) * .42f / 128, 0, (y - 31.5f) * .21f / 64, 1);
            const auto u = int((p.x / p.w + 1) * extent.width * .5f);
            const auto v = int((p.y / p.w + 1) * extent.height * .5f);
            require(u >= 0 && u < int(extent.width) && v >= 0 && v < int(extent.height), "OLED cropped");
            const auto pixel = assembled[v * extent.width + u];
            if (pixel.b > 150 && pixel.g > 130 && pixel.b > pixel.r + 45) ++matching;
        }
    }
    require(expected > 128, "guest OLED has no UART transitions");
    require(matching * 10 > expected * 8, "projected trace does not match guest bits");

    // Subtract an unlit frame: neither blue insulation nor red plastic is evidence
    // that an emissive draw actually reached the offscreen target.
    auto dark = state;
    dark.oled = {};
    for (auto& part : dark.components) part.lit = false;
    const auto unlit = capture(view.update(dark));
    unsigned cyan = 0, red = 0;
    for (std::size_t i = 0; i < assembled.size(); ++i) {
        const auto a = assembled[i], b = unlit[i];
        if (a.b > 175 && a.g > 155 && a.b > b.b + 90 && a.g > b.g + 90) ++cyan;
        // Count the enclosed RUN lamp, not the generator's heartbeat on the left.
        if (i % extent.width > extent.width / 2 && a.r > 195 && a.r > a.g + 80 && a.r > b.r + 20)
            ++red;
    }
    require(cyan > 300, "no illuminated guest trace in the assembled case");
    require(red > 60, "LED did not brighten in the assembled case");

    state.caseMode = CaseMode::XRay;
    const auto translucent = capture(view.update(state));
    state.caseMode = CaseMode::Off;
    const auto bare = capture(view.update(state));
    unsigned shell = 0;
    for (std::size_t i = 0; i < assembled.size(); ++i) {
        // The frosted top must pass some PCB color without disappearing entirely.
        if (assembled[i].r > translucent[i].r + 40 && translucent[i].b > bare[i].b + 10) ++shell;
    }
    require(shell > 2000, "opaque, X-ray and bare states did not reveal distinct surfaces");
    std::cout << "RGBA " << extent.width << 'x' << extent.height << ": bits=" << matching << '/'
              << expected << " trace=" << cyan
              << " LED=" << red << " translucent=" << shell << '\n';
}

} // namespace

int main(int argc, char** argv) try {
    require(argc == 3 || argc == 4, "expected uart.elf scope.elf [capture.png]");
    Circuit circuit{loadFirmwareImage(argv[1]), loadFirmwareImage(argv[2])};
    checkKit(BITLING_COMPONENT_DIR, circuit);
    // 300 ms: after several screen refreshes and inside the first LED high interval.
    circuit.step(450);
    auto state = makeDefaultViewState();
    syncViewState(circuit, state);
    checkReadback(state, argc == 4 ? argv[3] : "");
    return 0;
} catch (const std::exception& error) {
    std::cerr << "workbench: " << error.what() << '\n';
    return 1;
}
