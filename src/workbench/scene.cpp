#include "scene.hpp"
#include "workbench.hpp"

#include <wyrm/assets.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace bitling::workbench {
namespace {

using namespace wyrm::render3d;
using glm::mat4;
using glm::vec3;

constexpr vec3 up{0, 1, 0};

vec3 lensColor(std::string_view kind) {
    if (kind == "led_green") return {.015f, 1, .09f};
    if (kind == "led_amber") return {1, .32f, .006f};
    if (kind == "led_cyan") return {.006f, .65f, 1};
    if (kind == "led_white") return {1, .98f, .9f};
    return {1, .014f, .002f};
}

const sim::Board& substrate(const ViewState& state, const std::string& id) {
    const auto& boards = state.layout.boards;
    const auto it = std::ranges::find(boards, id, &sim::Board::id);
    if (it == boards.end()) throw std::runtime_error("unknown board: " + id);
    return *it;
}

void markPad(DebugDraw3D& lines, const mat4& pose, bool warning) {
    const glm::vec4 color = warning ? glm::vec4(3, .15f, .01f, 1) : glm::vec4(.03f, 2, 3, 1);
    // Keep the plated hole visible inside a pair of fine concentric outlines.
    for (float radius : {.009f, .011f}) {
        vec3 previous = pose * glm::vec4(radius, .002f, 0, 1);
        for (int i = 1; i <= 24; ++i) {
            const float t = i * glm::two_pi<float>() / 24;
            const vec3 next = pose * glm::vec4(radius * std::cos(t), .002f, radius * std::sin(t), 1);
            lines.addLine(previous, next, color, DebugLineDepth::Overlay);
            previous = next;
        }
    }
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

// One static aperture mask for the glass on every OLED. Only the emission
// texture changes with the guest, at exactly one texel per addressable cell.
ImageData oledGlass() {
    constexpr unsigned pitch = 8;
    ImageData mask{128 * pitch, 64 * pitch};
    mask.rgba8.resize(mask.width * mask.height * 4, 255);
    for (unsigned y = 0; y < mask.height; ++y)
        for (unsigned x = 0; x < mask.width; ++x)
            if (x % pitch == 0 || y % pitch == 0) mask.rgba8[(y * mask.width + x) * 4 + 3] = 115;
    return mask;
}

void decodeOled(std::span<const std::uint8_t> pages, bool scope, std::uint8_t* pixel) {
    for (unsigned y = 0; y < 64; ++y) {
        for (unsigned x = 0; x < 128; ++x) {
            const bool lit = (pages[(y / 8) * 128 + x] >> (y % 8)) & 1;
            const bool tick = scope && (x % 16 == 0 || y % 16 == 0);
            pixel[0] = pixel[1] = pixel[2] = lit ? 255 : tick ? 1 : 0;
            pixel[3] = 255;
            pixel += 4;
        }
    }
}

void decodePanel(std::span<const std::uint8_t> bytes, std::uint8_t* pixel) {
    // SPI sends the most significant byte first.
    for (std::size_t i = 0; i < bytes.size(); i += 2, pixel += 4) {
        const unsigned rgb = (unsigned(bytes[i]) << 8) | bytes[i + 1];
        pixel[0] = (rgb >> 11) * 255 / 31;
        pixel[1] = ((rgb >> 5) & 63) * 255 / 63;
        pixel[2] = (rgb & 31) * 255 / 31;
        pixel[3] = 255;
    }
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
    return {.mesh = renderer.createMesh(plane), .material = material, .castShadow = false};
}

struct Cable {
    vec3 a, b;
    vec3 exitA, exitB;
    float lane = 0;
    bool internal = false;
    vec3 bowDirection{0, 0, 1};
    bool operator==(const Cable&) const = default;
};

// Sweep the insulation using parallel-transported rings. Exit tangents follow
// each socket; the span droops under gravity between the two strain reliefs.
MeshData sweep(const Cable& cable, bool trace) {
    const auto& [a, b, exitA, exitB, lane, internal, bowDirection] = cable;
    const float span = glm::distance(a, b);
    const float rise = std::min(.24f, .026f + span * (.44f + lane * .07f));
    const float bow = std::min(.32f, span * .73f) * (1 - .22f * lane);
    const int steps = trace ? 1 : internal ? 16 : 48;
    const float radius = trace ? .0029f : internal ? .0037f : .008f;
    auto position = [&](float t) {
        if (trace) return glm::mix(a, b, t);
        const float arch = 4 * t * (1 - t);
        if (internal) {
            // Short insulated runs tuck beneath the PCB inside the housing.
            const vec3 side{a.z - b.z, 0, b.x - a.x};
            return glm::mix(a, b, glm::smoothstep(0.f, 1.f, t)) +
                   arch * (side * (.06f * lane) - up * (.018f + .006f * lane));
        }
        const float sag = span * .37f * (std::cosh(1.25f) - std::cosh(2.5f * (t - .5f)));
        const float bend = bowDirection.z < 0 ? glm::smoothstep(0.f, 1.f, arch) : arch * arch;
        vec3 p = glm::mix(a, b, glm::smoothstep(0.f, 1.f, t))
               + glm::mix(exitA, exitB, t) * arch * rise
               + bowDirection * bow * bend - up * sag * arch * arch;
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
    std::map<std::string, std::vector<vec3>> contacts;
    std::map<std::string, mat4> caseMount;
    vec3 cableOut{};
    SceneObject smoke;
    MeshHandle straight;
    MaterialHandle glass, smokedGlass, off, lit, flash, copper;
    std::array<MaterialHandle, 3> insulation;
    TextureHandle apertures;
    ImageData upload;
    enum class Display { Oled, Scope, Panel };
    struct Screen {
        TextureHandle texture;
        MaterialHandle material;
        std::vector<std::uint8_t> previous;
        Display style{};
        unsigned width = 0, height = 0;
    };
    std::map<std::string, Screen> screens;
    struct Lamp {
        std::uint64_t events = 0;
        std::uint64_t start = 0;
    };
    std::map<std::string, Lamp> lamps;

    struct Segment {
        Cable cable{};
        MeshHandle mesh;
    };
    std::vector<Segment> segments;
    std::size_t nextSegment = 0;

    Impl(Renderer& r, const std::filesystem::path& directory) : renderer(r) {
        auto load = [&](const std::string& id, bool component) {
            auto model = wyrm::assets::loadGlb(directory / (id + ".glb"));
            auto uploaded = wyrm::assets::uploadModel(r, model);
            auto anchor = [&](const char* name) {
                const auto node = uploaded.findNode(name);
                if (!node) throw std::runtime_error(model.source.string() + ": missing " + name);
                return uploaded.restNodeWorldMatrices.at(*node);
            };
            if (component) {
                // Cache the authored terminal centers once. Preview placement
                // and rotation then use the same transform as the model.
                auto& pins = contacts[id];
                for (std::size_t i = 0; i < uploaded.nodeNames.size(); ++i)
                    if (uploaded.nodeNames[i].starts_with("pin_"))
                        pins.emplace_back(uploaded.restNodeWorldMatrices.at(i)[3]);
            }
            if (id == "mat") smoke = vapor(r, std::move(model.primitives.at(0).mesh));
            if (id.ends_with("_case") || id.ends_with("_tray"))
                caseMount[id] = glm::inverse(anchor("board_mount"));
            if (id == "jumper") cableOut = vec3(anchor("cable_out")[3]);
            if (id == "oled") {
                // Custom kits need the display anchor, not a particular glass finish.
                for (std::size_t i = 0; i < uploaded.bindings.size(); ++i) {
                    const auto index = uploaded.bindings[i].material;
                    if (index < uploaded.materialNames.size() && uploaded.materialNames[index] == "OLED edge") {
                        off = uploaded.objects[i].material;
                        break;
                    }
                }
            }
            kit[id] = std::move(uploaded.objects);
        };
        // Only the built-in catalog, assembly components and bench props are
        // file names. Imported layouts merely select already uploaded models.
        for (const auto& item : sim::Circuit::supportedPartCatalog()) load(std::string(item.kind), true);
        for (auto id : {"m0_loom", "RF-TRX1", "rf_port", "card_slot", "terminal_display", "tft", "keyboard"})
            load(id, true);
        for (auto id : {"mat", "perfboard", "perfboard_36x24", "jumper", "probe", "solder", "iron",
                        "scope_case", "synth_case", "pet_case", "terminal_case", "radio_case", "motherboard_tray"})
            load(id, false);
        auto mat = r.createMaterial({.roughness = .94f, .baseColorTexture = r.createTexture(cuttingMat())});
        for (auto& part : kit.at("mat")) {
            part.material = mat;
            part.castShadow = false;
        }
        glass = r.createMaterial({.baseColor = {.25f, .65f, .74f, .18f}, .roughness = .23f,
                                  .alphaMode = AlphaMode::Blend, .doubleSided = false});
        smokedGlass = r.createMaterial({.baseColor = {.04f, .12f, .15f, .55f}, .roughness = .35f,
                                        .alphaMode = AlphaMode::Blend, .doubleSided = false});
        if (!off) off = r.createMaterial({.baseColor = {.004f, .009f, .012f, 1}, .roughness = .28f});
        lit = r.createMaterial({.baseColor = {.03f, .03f, .03f, 1}, .roughness = .22f,
                                .emissive = vec3(12.8f)});
        apertures = r.createTexture(oledGlass());
        flash = r.createMaterial({.emissive = {20, 8, 1.5f}});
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

    void wire(Cable cable, std::size_t color, const mat4& pose = mat4(1)) {
        if (glm::distance(cable.a, cable.b) < .001f) return;
        if (segments.size() == nextSegment) segments.emplace_back();
        auto& cached = segments[nextSegment++];
        if (!cached.mesh || cached.cable != cable)
            cached = {cable, renderer.createMesh(sweep(cable, false))};
        scene.objects.push_back({cached.mesh, insulation[color % insulation.size()], pose});
    }

    void plume(vec3 origin, float age, float size, float drift);
    void illuminate(SceneObject& draw, vec3 radiance);
    float driveLed(SceneObject& draw, const daemon::PartFrame& frame, bool powered,
                   std::uint64_t sampleIndex);
    MaterialHandle display(const daemon::PartFrame& frame, bool scope);
    void component(const ViewState& state, const sim::Part& part, bool preview);
    const wyrm::Scene& update(const ViewState& state);
};

void SceneView::Impl::illuminate(SceneObject& draw, vec3 radiance) {
    const float strength = std::max({radiance.r, radiance.g, radiance.b});
    if (strength <= 0) return;
    const auto color = radiance / strength;
    draw.material = lit;
    draw.emissiveMultiplier = radiance;
    scene.lighting.pointLights.push_back({vec3(draw.transform[3]), color, 17 * strength, .088f, .057f});
}

float SceneView::Impl::driveLed(SceneObject& draw, const daemon::PartFrame& frame, bool powered,
                                std::uint64_t sampleIndex) {
    auto& lamp = lamps[frame.id];
    vec3 radiance{};
    std::uint64_t events = 0;
    if (frame.rgbLed) {
        // The three dies share a cathode, not a fuse. Keep healthy channels
        // visible after the one-shot flash when another die burns out.
        const auto& rgb = *frame.rgbLed;
        for (int i = 0; i < 3; ++i) {
            if (rgb.faulted[i]) ++events;
            else radiance[i] = rgb.brightness[i];
        }
        if (events == 3) draw.material = off;
    } else {
        const auto& led = *frame.led;
        if (led.fault) draw.material = off;
        else if (led.lit) radiance = lensColor(frame.kind) * led.brightness;
        events = led.smoke_events;
    }
    if (events != lamp.events) {
        lamp.events = events;
        lamp.start = sampleIndex;
    }
    const float age = lamp.events && sampleIndex >= lamp.start
                          ? float(sampleIndex - lamp.start) / kSampleRateHz : 1.f;
    if (age < .09f) {
        draw.material = flash;
        scene.lighting.pointLights.push_back({vec3(draw.transform[3]), {1, .39f, .08f}, 16, .18f, .115f});
    } else if (powered) {
        illuminate(draw, radiance);
    }
    return age;
}

void SceneView::Impl::plume(vec3 origin, float age, float size, float drift) {
    const float height = (.045f + age * .08f) * size;
    const auto face = mat4(glm::transpose(glm::mat3(scene.camera.view())));
    auto& wisp = scene.objects.emplace_back(smoke);
    wisp.transform = glm::rotate(face, glm::half_pi<float>(), {1, 0, 0});
    const vec3 center = origin + vec3(face[1]) * (height * .5f + age * .045f * size)
                      + vec3(face[0]) * drift * age;
    wisp.transform[3] = glm::vec4(center, 1);
    wisp.transform = glm::scale(wisp.transform, {.078f * (1 - age) * size, 1, height});
}

MaterialHandle SceneView::Impl::display(const daemon::PartFrame& frame, bool scope) {
    std::span<const std::uint8_t> pixels;
    unsigned width = 128, height = 64;
    Display style = scope ? Display::Scope : Display::Oled;
    if (frame.panel) {
        const auto& panel = *frame.panel;
        if (!panel.frame_count) return off;
        pixels = panel.framebuffer;
        width = panel.width;
        height = panel.height;
        style = Display::Panel;
        if (!width || !height || std::max(width, height) > 320 || std::min(width, height) > 240 ||
            pixels.size() != 2 * width * height)
            throw std::invalid_argument("invalid RGB565 panel: " + panel.id);
    } else if (frame.display) {
        pixels = frame.display->framebuffer;
    } else return off;

    // A delta may have arrived while the board was hidden or off. Compare
    // against the actual upload, including a possible change of row stride.
    auto& screen = screens[frame.id];
    const bool replace = screen.style != style || screen.width != width || screen.height != height;
    if (!replace && std::ranges::equal(screen.previous, pixels)) return screen.material;
    upload.width = width;
    upload.height = height;
    upload.rgba8.resize(width * height * 4);
    if (frame.panel) decodePanel(pixels, upload.rgba8.data());
    else decodeOled(pixels, scope, upload.rgba8.data());
    if (replace) {
        upload.colorSpace = frame.panel ? ImageColorSpace::SRGB : ImageColorSpace::Linear;
        // At desk distance the RGB565 displays are smaller than their native
        // resolution; without mipmaps whole strokes of the terminal disappear.
        auto texture = renderer.createTexture(upload, {.filter = TextureFilter::Nearest,
                                                       .addressMode = TextureAddressMode::ClampToEdge,
                                                       .generateMipmaps = frame.panel.has_value()});
        MaterialDesc material;
        if (frame.panel) {
            material = {.baseColor = {.05f, .05f, .05f, 1}, .roughness = .62f,
                        .emissive = vec3(1.65f), .baseColorTexture = texture, .emissiveTexture = texture};
        } else {
            material = {.baseColor = {.001f, .003f, .005f, 1}, .roughness = .28f,
                        .emissive = scope ? vec3(.12f, 2.6f, 3.4f) : vec3(.4f, 2.2f, .92f),
                        .baseColorTexture = apertures, .emissiveTexture = texture, .alphaMode = AlphaMode::Blend};
        }
        screen = {texture, renderer.createMaterial(material), {}, style, width, height};
    } else {
        renderer.updateTexture(screen.texture, upload.rgba8);
    }
    screen.previous.assign(pixels.begin(), pixels.end());
    return screen.material;
}

void SceneView::Impl::component(const ViewState& state, const sim::Part& part, bool preview) {
    if (!contacts.contains(part.kind)) return;
    const auto& board = state.boards.at(part.board);
    const auto pose = board.pose * worldPose(part.transform);
    const auto live = state.parts.find(part.id);
    const auto* frame = !preview && live != state.parts.end() && live->second.kind == part.kind
                            ? &live->second : nullptr;
    const float setting = frame && frame->normalizedValue ? *frame->normalizedValue : part.normalizedValue;
    std::optional<vec3> smokeOrigin;
    float burnAge = 1;
    bool entangledGlow = false;
    for (auto& draw : place(part.kind, pose)) {
        // Mechanical positions persist even while the board has no power.
        if (draw.name == "ctrl_sw_0") {
            const bool on = setting >= .5f;
            if (part.kind == "regulator" && on) draw.transform[3] += pose[0] * .0244f;
            if (part.kind == "toggle")
                draw.transform = glm::rotate(draw.transform, glm::radians(on ? -18.f : 18.f), {0, 0, 1});
        } else if (draw.name == "ctrl_knob_0") {
            const float v = frame && frame->knob ? frame->knob->position : setting;
            const float degrees = part.kind == "encoder" ? -360.f * v : (.5f - v) * 270.f;
            draw.transform = glm::rotate(draw.transform, glm::radians(degrees), up);
        }
        if (preview) {
            draw.material = glass;
            draw.castShadow = false;
        } else if (draw.name == "display_0") {
            const bool scope = board.assembly == "scope_case";
            draw.material = board.powered && frame ? display(*frame, scope) : off;
            draw.castShadow = false;
        } else if (frame && frame->keyboard && draw.name.starts_with("ctrl_btn_")) {
            const auto* last = draw.name.data() + draw.name.size();
            unsigned key = 0;
            constexpr auto prefixSize = std::string_view("ctrl_btn_").size();
            const auto parsed = std::from_chars(draw.name.data() + prefixSize, last, key);
            const auto& keys = frame->keyboard->keys;
            if (parsed.ec == std::errc{} && parsed.ptr == last && key < keys.size() && keys[key])
                draw.transform[3] -= pose[1] * .005f;
        } else if (draw.name == "ctrl_btn_0" && frame && frame->button && frame->button->pressed) {
            draw.transform[3] -= pose[1] * .014f;
        } else if (draw.name == "led_0") {
            if (frame && (frame->led || frame->rgbLed)) {
                burnAge = driveLed(draw, *frame, board.powered, state.sampleIndex);
                if (burnAge < .99f) smokeOrigin = vec3(draw.transform[3]);
            } else if (!board.powered) {
                draw.material = off;
            } else if (part.kind == "ether_sense") {
                draw.material = off;
                if (frame && frame->etherSense) {
                    const float level = std::clamp(frame->etherSense->voltage / 3.3f, 0.f, 1.f);
                    illuminate(draw, vec3(.04f, 1, .88f) * level);
                }
            } else if (frame && frame->entangledPin) {
                const float level = std::clamp(frame->entangledPin->voltage / 3.3f, 0.f, 1.f);
                if (level < .05f) draw.material = off;
                if (!entangledGlow && level > 0) {
                    const float phase = glm::two_pi<float>() * (state.sampleIndex % kSampleRateHz) / kSampleRateHz;
                    const float pulse = level * (5 + 2 * std::sin(phase * 2));
                    scene.lighting.pointLights.push_back({vec3(draw.transform[3]), {.25f, .6f, 1}, pulse, .11f, .065f});
                    entangledGlow = true;
                }
            } else if (frame && frame->chrono) {
                const float angle = -glm::two_pi<float>() * (frame->chrono->elapsed_seconds % 60) / 60;
                draw.transform = glm::rotate(draw.transform, angle, up);
            } else if (frame && frame->echoCrystal) {
                const float level = std::abs(frame->echoCrystal->output_voltage - 1.65f);
                scene.lighting.pointLights.push_back({vec3(draw.transform[3]), {.16f, .45f, 1}, 1 + level, .14f, .09f});
            }
        }
        draw.name = part.id + "/" + draw.name;
    }
    // Appending here, not inside the loop, keeps the transient span from place() valid.
    if (smokeOrigin) {
        plume(*smokeOrigin, burnAge, 1.85f, -.06f);
        plume(*smokeOrigin, burnAge, 1.35f, .042f);
    }
}

const wyrm::Scene& SceneView::Impl::update(const ViewState& state) {
    scene.camera = state.camera;
    scene.objects.clear();
    scene.debugLines.clear();
    scene.lighting.pointLights = {
        {{.76f, .68f, -1.18f}, {.67f, .77f, 1}, 1.1f, 2.1f},
        {{-.45f, .76f, .88f}, {1, .75f, .58f}, .52f, 1.8f},
    };
    nextSegment = 0;

    std::erase_if(screens, [&](const auto& screen) { return !state.parts.contains(screen.first); });
    std::erase_if(lamps, [&](const auto& lamp) { return !state.parts.contains(lamp.first); });
    place("mat", glm::scale(mat4(1), vec3(10)));
    for (const auto& board : state.layout.boards) {
        const auto& view = state.boards.at(board.id);
        if (board.substrateAsset == "perfboard" || board.substrateAsset == "perfboard_36x24")
            place(board.substrateAsset, view.pose);
        if (view.caseMode == CaseMode::Off || !caseMount.contains(board.shellAsset)) continue;
        const auto pose = view.pose * worldPose(board.shellTransform) * caseMount.at(board.shellAsset);
        for (auto& draw : place(board.shellAsset, pose)) {
            if (view.caseMode == CaseMode::XRay) {
                draw.material = draw.name == "shell" ? glass : smokedGlass;
                draw.castShadow = false;
            }
            draw.name = board.id + "/" + draw.name;
        }
    }
    for (const auto& c : state.layout.parts) component(state, c, false);
    if (state.previewComponent) component(state, *state.previewComponent, true);

    auto padLocal = [&](const Pad& p, float y) {
        const auto& board = substrate(state, p.board);
        return worldUnits(sim::gridToBoardMeters(board, p.x, p.z)) + up * y;
    };
    auto padPose = [&](const Pad& p, float y) {
        return glm::translate(state.boards.at(p.board).pose, padLocal(p, y));
    };
    constexpr float bottom = -.016f;
    const auto underside = [&](const Pad& p) {
        return glm::rotate(padPose(p, bottom), glm::pi<float>(), vec3(1, 0, 0));
    };
    std::set<std::tuple<std::string, int, int>> joints;
    auto solder = [&](const Pad& p) {
        if (!joints.emplace(p.board, p.x, p.z).second) return;
        auto pose = underside(p);
        if (p == state.hotPad) pose = glm::scale(pose, vec3(1 - .72f * std::pow(state.heat, 6.f)));
        place("solder", pose);
    };
    for (const auto& joint : state.layout.solderPads) solder(joint.pad);
    if (state.hotPad && state.heat > .01f) {
        const auto joint = underside(*state.hotPad);
        const vec3 center = vec3(joint[3] + joint[1] * .016f);
        scene.lighting.pointLights.push_back({center, {1, .26f, .04f}, 8 * state.heat, .085f, .035f});
        plume(center, 1 - state.heat, 1, 0);
    }
    std::set<std::tuple<std::string, int, int>> sockets;
    auto wireEnd = [&](const Pad& p, std::size_t i) -> vec3 {
        const auto local = padLocal(p, 0);
        const auto header = std::ranges::find_if(state.layout.parts, [&](const sim::Part& c) {
            if (c.board != p.board || (c.kind != "header" && c.kind != "header_female")) return false;
            const vec3 relative = glm::inverse(worldPose(c.transform)) * glm::vec4(local, 1);
            return std::abs(relative.z) < .001f && std::abs(relative.x) < .026f;
        });
        if (header == state.layout.parts.end()) return padPose(p, 0)[3];
        const auto plug = padPose(p, header->kind == "header_female" ? .0883f : .094f);
        // Several leads can branch from one physical plug (scope + UART).
        if (sockets.emplace(p.board, p.x, p.z).second) {
            for (auto& draw : place("jumper", plug))
                if (draw.name == "sleeve") draw.material = insulation[i % insulation.size()];
        }
        return glm::translate(plug, cableOut)[3];
    };
    std::size_t patch = 0, internal = 0;
    for (const auto& link : state.layout.connections) {
        if (!link.a.pad || !link.b.pad) continue;
        const auto& from = *link.a.pad;
        const auto& to = *link.b.pad;
        if (link.kind == ConnectionKind::Solder) {
            solder(from);
            solder(to);
            trace(padPose(from, bottom)[3], padPose(to, bottom)[3]);
        } else if (from.board == to.board && caseMount.contains(state.boards.at(from.board).assembly)) {
            wire({padLocal(from, bottom), padLocal(to, bottom), {}, {}, float(internal % 3) - 1, true},
                 internal, state.boards.at(from.board).pose);
            ++internal;
        } else {
            Cable cable{wireEnd(from, patch), wireEnd(to, patch), state.boards.at(from.board).pose[1],
                        state.boards.at(to.board).pose[1], float(patch % 3) - 1};
            // Route outward from the header edge rather than through the glass.
            if (from.z == 0 && to.z == 0) {
                cable.bowDirection = {0, 0, -.57f};
            } else {
                const vec3 span = glm::abs(cable.b - cable.a);
                const auto& front = cable.a.z > cable.b.z ? from : to;
                const vec3 side{std::copysign(1.19f, padLocal(front, 0).x), 0, 0};
                cable.bowDirection = glm::mix(cable.bowDirection, side,
                                              glm::smoothstep(.02f, .2f, span.z - span.x));
            }
            wire(cable, patch);
            ++patch;
        }
    }
    if (state.start && state.cursor) {
        const Pad p = *state.start;
        if (state.tool == Tool::Iron)
            trace(padPose(p, bottom)[3], *state.cursor);
        else
            wire({wireEnd(p, 0), *state.cursor, state.boards.at(p.board).pose[1], up}, 0);
    }
    segments.resize(nextSegment);

    auto surface = [&](const Pad& p) {
        return state.boards.at(p.board).underside ? underside(p) : padPose(p, 0);
    };
    if (state.probe) place("probe", surface(*state.probe));
    if (state.hover && state.tool != Tool::Hand) {
        const Pad p = *state.hover;
        const auto pose = surface(p);
        const auto tip = glm::rotate(pose, -.94f, glm::normalize(vec3(-.5f, 0, 1)));
        if (state.tool == Tool::Iron && state.boards.at(p.board).underside) {
            place("iron", tip);
            scene.lighting.pointLights.push_back(
                {vec3(pose[3] + pose[1] * .019f), {1, .3f, .04f}, .85f, .055f, .019f});
        } else if (state.tool == Tool::Probe && state.probe != p) {
            for (auto& draw : place("probe", tip)) {
                draw.material = glass;
                draw.castShadow = false;
            }
        }
        if (state.tool == Tool::Place && state.previewComponent && contacts.contains(state.previewComponent->kind)) {
            const auto& part = *state.previewComponent;
            const auto& board = substrate(state, part.board);
            const auto local = worldPose(part.transform);
            const float pitch = 10 * board.pitchMeters;
            for (const auto& lead : contacts.at(part.kind)) {
                const auto foot = glm::translate(local, lead);
                const bool outside = std::abs(foot[3].x) >= board.gridWidth * pitch * .5f ||
                                     std::abs(foot[3].z) >= board.gridHeight * pitch * .5f;
                markPad(scene.debugLines, state.boards.at(part.board).pose * foot, outside);
            }
        } else {
            markPad(scene.debugLines, pose, state.tool == Tool::Wick);
        }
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
