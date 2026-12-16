#include "scene.hpp"
#include "workbench.hpp"

#include <wyrm/assets.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace bitling::workbench {
namespace {

using namespace wyrm::render3d;
using glm::mat4;
using glm::vec3;

constexpr vec3 up{0, 1, 0};
// One Wyrm unit is 10 cm. The 20x14 hole grid is centered on the top solder mask.
constexpr vec3 grid(float x, float z, float y = 0) {
    return {(x - 9.5f) * .0254f, y, (z - 6.5f) * .0254f};
}

mat4 anchor(const wyrm::assets::ModelData& model, const char* name) {
    const auto it = std::ranges::find(model.nodes, name, &wyrm::assets::ModelNode::name);
    if (it == model.nodes.end()) throw std::runtime_error(model.source.string() + ": missing " + name);
    const auto pose = sampleAnimation(model.skeleton, {}, 0);
    return pose.nodeWorldMatrices.at(it - model.nodes.begin());
}

// A 10 cm repeat, with 1 cm squares and mm graduations on the heavier lines.
ImageData cuttingMat() {
    ImageData image{1200, 1200, {}, ImageColorSpace::SRGB};
    image.rgba8.reserve(image.width * image.height * 4);
    auto ink = [](int x, int y) {
        if (x % 600 < 2) return 27;
        if (x % 120 < 2) return 11;
        if (x % 12 == 0 && y % 600 < (x % 60 == 0 ? 17 : 9)) return 26;
        return 0;
    };
    std::uint32_t noise = 1;
    for (unsigned y = 0; y < image.height; ++y) {
        for (unsigned x = 0; x < image.width; ++x) {
            noise = noise * 1664525u + 1013904223u;
            const int value = std::max(ink(x, y), ink(y, x)) + int(noise >> 29);
            for (int c : {16, 27, 33}) image.rgba8.push_back(c + value);
            image.rgba8.push_back(255);
        }
    }
    return image;
}

MaterialHandle displayMaterial(Renderer& renderer, std::span<const std::uint8_t> pages) {
    // Wyrm's sampler is linear-repeat. Expand the OLED cells before filtering and
    // leave a hairline dark gutter, so neighboring pixels stay distinct up close.
    constexpr int scale = 4;
    ImageData image{128 * scale, 64 * scale};
    image.rgba8.resize(image.width * image.height * 4);
    auto pixel = image.rgba8.data();
    for (unsigned v = 0; v < image.height; ++v) {
        for (unsigned u = 0; u < image.width; ++u) {
            const unsigned x = u / scale, y = v / scale;
            const bool lit = (pages[(y / 8) * 128 + x] >> (y % 8)) & 1;
            const bool tick = u % (16 * scale) == 0 || v % (16 * scale) == 0;
            const bool gutter = (u % scale == 0 || v % scale == 0);
            // A dark border texel prevents light leaking to the opposite edge.
            const bool edge = !u || !v || u + 1 == image.width || v + 1 == image.height;
            const int value = lit ? (gutter ? 158 : 255) : (tick ? 4 : 0);
            pixel[0] = pixel[1] = pixel[2] = edge ? 0 : value;
            pixel[3] = 255;
            pixel += 4;
        }
    }
    auto texture = renderer.createTexture(image);
    return renderer.createMaterial({.baseColor = {.01f, .05f, .07f, 1}, .roughness = .28f,
                                    .emissive = {.12f, 2.6f, 3.4f}, .baseColorTexture = texture,
                                    .emissiveTexture = texture});
}

// A soft ribbon of flux vapor on the same Blender plane as the mat.
SceneObject vapor(Renderer& renderer, MeshData plane) {
    for (auto& vertex : plane.vertices) vertex.texCoord /= 10;
    ImageData image{64, 128};
    for (unsigned y = 0; y < image.height; ++y) {
        const float h = 1 - (y + .5f) / image.height;
        for (unsigned x = 0; x < image.width; ++x) {
            const float dx = (x + .5f) / image.width - .5f - .14f * std::sin(h * 10) * h;
            const float spread = .035f + .18f * h;
            const float density = std::exp(-dx * dx / (spread * spread)) * h * (1 - h) * (1 - h);
            image.rgba8.insert(image.rgba8.end(), {224, 235, 255, std::uint8_t(610 * density)});
        }
    }
    auto material = renderer.createMaterial({.emissive = {.2f, .23f, .28f},
                                             .baseColorTexture = renderer.createTexture(image),
                                             .alphaMode = AlphaMode::Blend});
    return {renderer.createMesh(plane), material};
}

struct Cable {
    vec3 a, b;
    vec3 exitA, exitB;
    float lane = 0;
    bool operator==(const Cable&) const = default;
};

// Sweep the insulation using parallel-transported rings. Exit tangents follow
// each socket; the span droops under gravity between the two strain reliefs.
MeshData sweep(const Cable& cable, bool trace) {
    const auto& [a, b, exitA, exitB, lane] = cable;
    const float span = glm::distance(a, b);
    const float rise = std::min(.24f, .026f + span * (.44f + lane * .07f));
    const float bow = std::min(.32f, span * (.73f - lane * .16f));
    const int steps = trace ? 1 : 48;
    const float radius = trace ? .0029f : .008f;
    auto position = [&](float t) {
        if (trace) return glm::mix(a, b, t);
        const float arch = 4 * t * (1 - t);
        const float sag = span * .37f * (std::cosh(1.25f) - std::cosh(2.5f * (t - .5f)));
        vec3 p = glm::mix(a, b, glm::smoothstep(0.f, 1.f, t))
               + glm::mix(exitA, exitB, t) * arch * rise
               + vec3(0, -sag, bow) * arch * arch;
        p.y = std::max(p.y, radius);
        return p;
    };
    constexpr unsigned sides = 12;
    MeshData mesh;
    mesh.vertices.reserve((steps + 1) * sides);
    mesh.indices.reserve(steps * sides * 6);
    vec3 right{1, 0, 0};
    for (int i = 0; i <= steps; ++i) {
        const float t = float(i) / steps;
        const vec3 center = position(t);
        vec3 tangent = position(std::min(t + .001f, 1.f)) - position(std::max(t - .001f, 0.f));
        tangent = glm::length(tangent) > 1e-8f ? glm::normalize(tangent) : up;
        if (std::abs(glm::dot(right, tangent)) > .99f)
            right = std::abs(tangent.y) < .9f ? up : vec3(1, 0, 0);
        const vec3 across = glm::normalize(glm::cross(tangent, right));
        right = glm::cross(across, tangent);
        for (unsigned j = 0; j < sides; ++j) {
            const float angle = j * glm::two_pi<float>() / sides;
            const vec3 n = right * std::cos(angle) + across * std::sin(angle);
            mesh.vertices.push_back({.position = center + radius * n, .normal = n});
            if (i == steps) continue;
            const unsigned p = i * sides + j, q = i * sides + (j + 1) % sides;
            mesh.indices.insert(mesh.indices.end(), {p, q, p + sides, p + sides, q, q + sides});
        }
    }
    return mesh;
}

} // namespace

struct SceneView::Impl {
    Renderer& renderer;
    wyrm::Scene scene;
    std::map<std::string, std::vector<SceneObject>> kit;
    mat4 caseMount{1};
    vec3 cableOut{};
    SceneObject smoke;
    MeshHandle straight;
    MaterialHandle glass, smokedGlass, screen, off, indicator, copper;
    std::array<MaterialHandle, 3> insulation;
    std::array<std::uint8_t, kOledFramebufferBytes> previous{};

    struct Segment {
        Cable cable{};
        MeshHandle mesh;
    };
    std::vector<Segment> segments;
    std::size_t nextSegment = 0;

    Impl(Renderer& r, const std::filesystem::path& directory) : renderer(r) {
        for (const char* id : {"mat", "perfboard", "m0_loom", "BL-M0", "BL-DSP1", "resistor", "led", "oled",
                               "header", "button", "jumper", "probe", "scope_case", "solder", "iron"}) {
            auto model = wyrm::assets::loadGlb(directory / (std::string(id) + ".glb"));
            if (std::string_view(id) == "mat") smoke = vapor(r, model.primitives.at(0).mesh);
            if (std::string_view(id) == "scope_case") caseMount = glm::inverse(anchor(model, "board_mount"));
            if (std::string_view(id) == "jumper") cableOut = vec3(anchor(model, "cable_out")[3]);
            kit[id] = wyrm::assets::uploadModel(r, model).objects;
        }
        auto mat = r.createMaterial({.roughness = .94f, .baseColorTexture = r.createTexture(cuttingMat())});
        for (auto& part : kit.at("mat")) part.material = mat;
        glass = r.createMaterial({.baseColor = {.25f, .65f, .74f, .18f}, .roughness = .23f,
                                  .alphaMode = AlphaMode::Blend, .doubleSided = false});
        smokedGlass = r.createMaterial({.baseColor = {.04f, .12f, .15f, .55f}, .roughness = .35f,
                                        .alphaMode = AlphaMode::Blend, .doubleSided = false});
        off = r.createMaterial({.baseColor = {.004f, .009f, .012f, 1}, .roughness = .28f});
        indicator = r.createMaterial({.baseColor = {1, .03f, .01f, 1}, .roughness = .22f,
                                      .emissive = {3.8f, .052f, .008f}});
        copper = r.createMaterial({.baseColor = {.94f, .32f, .08f, 1}, .metallic = .8f, .roughness = .3f});
        straight = r.createMesh(sweep({{}, {1, 0, 0}, {}, {}}, true));
        insulation = {r.createMaterial({.baseColor = {.97f, .115f, .015f, 1}, .roughness = .39f}),
                      r.createMaterial({.baseColor = {.007f, .38f, .45f, 1}, .roughness = .4f}),
                      r.createMaterial({.baseColor = {.9f, .59f, .045f, 1}, .roughness = .43f})};

        scene.sky.zenithColor = {.21f, .25f, .31f};
        scene.sky.horizonColor = {.33f, .39f, .42f};
        scene.sky.starDensity = 0;
        scene.lighting.ambientColor = {.045f, .05f, .055f};
        scene.lighting.directional = {.direction = {.72f, -1, .32f}, .color = {1, .89f, .76f},
                                      .intensity = 2.18f, .shadowExtent = 1.05f, .shadowNear = .01f,
                                      .shadowFar = 3.5f, .shadowMapSize = 2048};
        r.setSettings({.volume = false, .fog = false, .exposureEV = -.5f, .bloomThreshold = 1.25f,
                       .bloomIntensity = .12f, .aoRadius = .085f, .aoIntensity = 1});
    }

    std::span<SceneObject> place(const std::string& id, const mat4& pose) {
        const auto first = scene.objects.size();
        for (const auto& part : kit.at(id)) {
            auto& draw = scene.objects.emplace_back(part);
            draw.transform = pose * part.transform;
        }
        return std::span{scene.objects}.subspan(first);
    }

    // Trace geometry is invariant even when the board moves or flips.
    void trace(vec3 from, vec3 to) {
        const auto delta = to - from;
        if (glm::length(delta) < .001f) return;
        const auto x = glm::normalize(delta);
        const auto z = glm::normalize(glm::cross(x, std::abs(x.y) < .99f ? up : vec3(1, 0, 0)));
        const mat4 pose{{delta, 0}, {glm::cross(z, x), 0}, {z, 0}, {from, 1}};
        scene.objects.push_back({straight, copper, pose});
    }

    void wire(Cable cable, std::size_t color) {
        if (glm::distance(cable.a, cable.b) < .001f) return;
        if (segments.size() == nextSegment) segments.emplace_back();
        auto& cached = segments[nextSegment++];
        if (!cached.mesh || cached.cable != cable)
            cached = {cable, renderer.createMesh(sweep(cable, false))};
        scene.objects.push_back({cached.mesh, insulation[color % insulation.size()]});
    }

    const wyrm::Scene& update(const ViewState& state);
};

const wyrm::Scene& SceneView::Impl::update(const ViewState& state) {
    scene.camera = state.camera;
    scene.objects.clear();
    scene.debugLines.clear();
    scene.lighting.pointLights = {
        {{.7f, .55f, -.72f}, {.67f, .77f, 1}, 1.1f, 2.1f},
        {{-.45f, .76f, .88f}, {1, .75f, .58f}, .52f, 1.8f},
    };
    nextSegment = 0;

    if (state.oled.empty() || !state.powered[kDsp1BoardIndex]) {
        screen = off;
    } else if (!screen || screen == off || !std::ranges::equal(previous, state.oled)) {
        if (state.oled.size() != previous.size()) throw std::invalid_argument("expected 128x64 OLED");
        screen = displayMaterial(renderer, state.oled);
        std::ranges::copy(state.oled, previous.begin());
    }

    place("mat", glm::scale(mat4(1), vec3(10)));
    for (const auto& board : state.boards) place("perfboard", board);
    // These fixed TX/RX/GND links are internal to the generator, not patch cables.
    place("m0_loom", state.boards[kM0BoardIndex]);
    if (state.caseMode != CaseMode::Off) {
        for (auto& draw : place("scope_case", state.boards[kDsp1BoardIndex] * caseMount))
            if (state.caseMode == CaseMode::XRay) draw.material = draw.name == "shell" ? glass : smokedGlass;
    }
    auto component = [&](const ComponentPlacement& c, bool preview) {
        auto pose = glm::translate(state.boards[c.board], grid(c.center.x, c.center.z));
        pose = glm::rotate(pose, -c.quarterTurns * glm::half_pi<float>(), up);
        for (auto& draw : place(c.kind, pose)) {
            if (preview) {
                draw.material = glass;
            } else if (draw.name == "display_0") {
                draw.material = screen;
            } else if (draw.name == "ctrl_btn_0" && c.pressed) {
                draw.transform[3] -= pose[1] * .014f;
            } else if (draw.name == "led_0" && c.lit) {
                draw.material = indicator;
                scene.lighting.pointLights.push_back({vec3(draw.transform[3]), {1, .045f, .01f}, 5, .088f, .057f});
            }
        }
    };
    for (const auto& c : state.components) component(c, false);
    if (state.previewComponent) component(*state.previewComponent, true);

    auto padPose = [&](Pad p, float y) {
        return glm::translate(state.boards[p.board], grid(p.x, p.z, y));
    };
    constexpr float bottom = -.016f;
    const auto underside = [&](Pad p) {
        return glm::rotate(padPose(p, bottom), glm::pi<float>(), vec3(1, 0, 0));
    };
    for (Pad p : state.solder) {
        auto pose = underside(p);
        if (p == state.hotPad) pose = glm::scale(pose, vec3(1 - .72f * std::pow(state.heat, 6.f)));
        place("solder", pose);
    }
    if (state.hotPad && state.heat > .01f) {
        const auto joint = underside(*state.hotPad);
        const vec3 center = vec3(joint[3] + joint[1] * .016f);
        scene.lighting.pointLights.push_back({center, {1, .26f, .04f}, 8 * state.heat, .085f, .035f});
        const float age = 1 - state.heat;
        const float height = .045f + age * .08f;
        const auto face = mat4(glm::transpose(glm::mat3(scene.camera.view())));
        auto& wisp = scene.objects.emplace_back(smoke);
        wisp.transform = glm::rotate(face, glm::half_pi<float>(), {1, 0, 0});
        wisp.transform[3] = glm::vec4(center + vec3(face[1]) * (height * .5f + age * .045f), 1);
        wisp.transform = glm::scale(wisp.transform, {.078f * state.heat, 1, height});
    }
    for (const auto& link : state.traces)
        trace(padPose(link.from, bottom)[3], padPose(link.to, bottom)[3]);

    auto wireEnd = [&](Pad p, std::size_t i) -> vec3 {
        const bool header = std::ranges::any_of(state.components, [&](const ComponentPlacement& c) {
            return c.board == p.board && c.kind == "header" && p.z == c.center.z &&
                   std::abs(p.x - c.center.x) <= 1;
        });
        if (!header) return padPose(p, 0)[3];
        const auto plug = padPose(p, .094f);
        for (auto& draw : place("jumper", plug))
            if (draw.name == "sleeve") draw.material = insulation[i % insulation.size()];
        return glm::translate(plug, cableOut)[3];
    };
    for (std::size_t i = 0; i < state.wires.size(); ++i) {
        const auto from = state.wires[i].from, to = state.wires[i].to;
        wire({wireEnd(from, i), wireEnd(to, i), state.boards[from.board][1], state.boards[to.board][1],
              float(i % 3) - 1}, i);
    }
    if (state.start && state.cursor) {
        const Pad p = *state.start;
        if (state.tool == Tool::Iron)
            trace(padPose(p, bottom)[3], *state.cursor);
        else
            wire({wireEnd(p, 0), *state.cursor, state.boards[p.board][1], up}, 0);
    }
    segments.resize(nextSegment);

    auto surface = [&](Pad p) {
        return state.underside[p.board] ? underside(p) : padPose(p, 0);
    };
    if (state.probe) place("probe", surface(*state.probe));
    if (state.hover && state.tool != Tool::Hand) {
        const Pad p = *state.hover;
        const auto pose = surface(p);
        const auto tip = glm::rotate(pose, -.94f, glm::normalize(vec3(-.5f, 0, 1)));
        if (state.tool == Tool::Iron && state.underside[p.board]) {
            place("iron", tip);
            scene.lighting.pointLights.push_back(
                {vec3(pose[3] + pose[1] * .019f), {1, .3f, .04f}, .85f, .055f, .019f});
        } else if (state.tool == Tool::Probe && state.probe != p) {
            for (auto& draw : place("probe", tip)) draw.material = glass;
        }
        const glm::vec4 color = state.tool == Tool::Wick ? glm::vec4(3, .2f, .02f, 1)
                                                        : glm::vec4(.05f, 1.7f, 2.5f, 1);
        auto rim = [&](int i) -> vec3 {
            const float angle = i * glm::two_pi<float>() / 32;
            return pose * glm::vec4(.012f * std::cos(angle), .002f, .012f * std::sin(angle), 1);
        };
        for (int i = 0; i < 32; ++i)
            scene.debugLines.addLine(rim(i), rim(i + 1), color, DebugLineDepth::Overlay);
    }
    return scene;
}

SceneView::SceneView(Renderer& renderer, const std::filesystem::path& componentDir)
    : impl_(std::make_unique<Impl>(renderer, componentDir)) {}

SceneView::~SceneView() = default;

const wyrm::Scene& SceneView::update(const ViewState& state) {
    return impl_->update(state);
}

} // namespace bitling::workbench
