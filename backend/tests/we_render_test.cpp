// SPDX-License-Identifier: GPL-2.0-or-later

// The Wallpaper Engine scene drawing (backend/daemon/we_render/) on scenes, shaders and textures
// written here, drawn offscreen and read back pixel by pixel; the still values, texture budget and
// block decoder it relies on (backend/daemon/we_compat/scene_values.*, texture_plan.*); and, with
// "real-items", every scene under WALLPAPERX_TEST_STEAMAPPS.

#include "daemon/we_render/scene_renderer.h"
#include "daemon/we_compat/scene_values.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include "support/gpu_readback.h"
#include "support/validation_grade.h"
#include "vulkan/device.h"
#include "vulkan/gpu_fault.h"
#include "vulkan/offscreen.h"
#include "vulkan/shader_module.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace wallpaperx::we;
using wallpaperx::Device;
using wallpaperx::OffscreenTarget;
using wallpaperx::OffscreenTargetManager;
using wallpaperx::Placement;
using wallpaperx::PositionMode;
using wallpaperx::UniqueFd;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::phaseSelected;

namespace {

fs::path scratchDir()
{
    static const fs::path dir = [] {
        std::error_code ec;
        const fs::path tmp = fs::temp_directory_path(ec);
        if (ec) return fs::path();
        std::string pattern = (tmp / "we_render.XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) return fs::path();
        return fs::path(pattern);
    }();
    return dir;
}

void u32(std::string& out, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) out += char((v >> (8 * i)) & 0xff);
}

void tag(std::string& out, const char* text)
{
    out += text;
    out += '\0';
}

using Files = std::vector<std::pair<std::string, std::string>>;

std::string packageBytes(const Files& files)
{
    std::string out;
    u32(out, 8);
    out += "PKGV0018";
    u32(out, std::uint32_t(files.size()));
    std::uint32_t offset = 0;
    for (const auto& [name, bytes] : files) {
        u32(out, std::uint32_t(name.size()));
        out += name;
        u32(out, offset);
        u32(out, std::uint32_t(bytes.size()));
        offset += std::uint32_t(bytes.size());
    }
    for (const auto& [name, bytes] : files) out += bytes;
    return out;
}

struct Rgba {
    std::uint8_t r, g, b, a;
};

// A one-level RGBA8 .tex of `w` x `h` pixels, rows top to bottom; flags 3: nearest filter, clamped.
std::string texture(std::uint32_t w, std::uint32_t h, const std::vector<Rgba>& pixels)
{
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (std::uint32_t v : {0u, 3u, w, h, w, h, 0xff000000u}) u32(out, v);
    tag(out, "TEXB0003");
    u32(out, 1);
    u32(out, std::uint32_t(-1));
    u32(out, 1);
    std::string data;
    for (const Rgba& p : pixels) data += {char(p.r), char(p.g), char(p.b), char(p.a)};
    for (std::uint32_t v : {w, h, 0u, std::uint32_t(data.size()), std::uint32_t(data.size())}) u32(out, v);
    return out + data;
}

// The vertex stage every shader here shares: the layer's quad through the player's matrix, and the
// clip position for a shader that reads the frame drawn so far.
constexpr const char* kVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec2 v_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = a_TexCoord;
    v_ScreenCoord = gl_Position.xyw;
}
)";

constexpr const char* kPlain = R"(
uniform sampler2D g_Texture0;
uniform float g_UserAlpha; // {"material":"Alpha","default":1}
varying vec2 v_TexCoord;
void main() {
    vec4 color = texSample2D(g_Texture0, v_TexCoord);
    color.a *= g_UserAlpha;
    gl_FragColor = color;
}
)";

// Multiplies the frame drawn so far by its texture, as a blend mode does.
constexpr const char* kMultiply = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture4; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
varying vec2 v_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    vec2 screenCoord = v_ScreenCoord.xy / v_ScreenCoord.z * vec2(0.5, 0.5) + 0.5;
    vec4 screen = texSample2D(g_Texture4, screenCoord);
    gl_FragColor = vec4(screen.rgb * texSample2D(g_Texture0, v_TexCoord).rgb, screen.a);
}
)";

// Samples a slot it names no texture for, so the placeholder fills it.
constexpr const char* kTwoSlots = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * texSample2D(g_Texture1, v_TexCoord);
}
)";

constexpr const char* kElsewhere = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord) + texSample2D(g_Texture1, v_TexCoord);
}
)";

constexpr Rgba kRed{255, 0, 0, 255}, kGreen{0, 255, 0, 255}, kBlue{0, 0, 255, 255}, kWhite{255, 255, 255, 255},
    kYellow{255, 255, 0, 255}, kGrey{128, 128, 128, 255};

// The shaders and textures every synthetic scene may use, and a model and material for each layer kind.
Files commonFiles()
{
    Files files = {
        {"shaders/plain.vert", kVertex},       {"shaders/plain.frag", kPlain},
        {"shaders/multiply.vert", kVertex},    {"shaders/multiply.frag", kMultiply},
        {"shaders/twoslots.vert", kVertex},    {"shaders/twoslots.frag", kTwoSlots},
        {"shaders/elsewhere.vert", kVertex},   {"shaders/elsewhere.frag", kElsewhere},
        {"materials/quadrants.tex", texture(2, 2, {kRed, kGreen, kBlue, kWhite})},
        {"materials/yellow.tex", texture(1, 1, {kYellow})},
        {"materials/white.tex", texture(1, 1, {kWhite})},
        {"materials/grey.tex", texture(1, 1, {kGrey})},
    };
    const auto layer = [&](const std::string& name, const std::string& material) {
        files.emplace_back("models/" + name + ".json", R"({"material": "materials/)" + name + R"(.json"})");
        files.emplace_back("materials/" + name + ".json", material);
    };
    layer("quadrants", R"({"passes": [{"shader": "plain", "blending": "translucent", "textures": ["quadrants"]}]})");
    layer("yellow", R"({"passes": [{"shader": "plain", "blending": "translucent", "textures": ["yellow"]}]})");
    layer("white", R"({"passes": [{"shader": "plain", "blending": "translucent", "textures": ["white"]}]})");
    layer("multiply", R"({"passes": [{"shader": "multiply", "blending": "translucent", "textures": ["grey"]}]})");
    layer("placeholder", R"({"passes": [{"shader": "twoslots", "blending": "normal", "textures": ["quadrants"]}]})");
    layer("elsewhere",
          R"({"passes": [{"shader": "elsewhere", "textures": ["yellow", "_rt_imageLayerComposite_1_a"]}]})");
    return files;
}

// A 100 x 50 canvas cleared to (0.1, 0.2, 0.3), with `objects` (a JSON list's insides).
std::string sceneJson(const std::string& objects)
{
    return R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
               "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50}},
               "objects": [)" +
           objects + "]}";
}

// The scene's package, with `extra` files beside the common ones. A package the test could not write
// is the harness's fault; one the package reader then refuses is the reader's.
std::optional<SceneFiles> sceneFiles(const std::string& scene, const Files& extra = {})
{
    static int made = 0;
    const fs::path root = scratchDir() / ("case" + std::to_string(made++));
    const fs::path path = root / "scene.pkg";
    Files files = commonFiles();
    files.insert(files.end(), extra.begin(), extra.end());
    files.emplace_back("scene.json", scene);
    const std::string bytes = packageBytes(files);
    std::error_code ec;
    fs::create_directories(root, ec);
    std::ofstream out(path, std::ios::binary);
    out << bytes;
    out.close();
    // Checked after close(): a short write shows only once the buffered bytes are flushed.
    if (ec || !out || fs::file_size(path, ec) != bytes.size() || ec) {
        harnessFailure("could not write the fixture package " + path.string());
        return std::nullopt;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        harnessFailure("could not open the fixture package " + path.string() + ": " + std::strerror(errno));
        return std::nullopt;
    }
    auto package = Package::open(UniqueFd(fd));
    check(package.has_value(), "the package reader opens a package of the documented layout");
    if (!package) {
        std::fprintf(stderr, "  %s\n", package.error().c_str());
        return std::nullopt;
    }
    return SceneFiles(std::move(*package), UniqueFd());
}

struct Gpu {
    Device device{true};
    OffscreenTargetManager targets{device};
    std::optional<ShaderCompiler> compiler;
};

// Set once a device exists, so main() grades validation only when something was drawn and never makes
// a device itself.
bool g_gpuMade = false;

// GOAL: a host with no usable Vulkan device ends the run red with the device's own error, and every
//       later phase finds the same answer without a second attempt.
// WHY-THIS-SHAPE: caught here, not left to guardedPhase: that would file it as a failed check of the
//       drawing, and the throw would escape main() on any call outside a phase. A fault, not
//       notVerified: these entries are the ones that must grade the drawing on the real GPU, and a
//       skip there would hide a lost device.
// CONTROL (test side): VK_ICD_FILENAMES pointed at a file that does not exist -> "FAIL (harness): no
//       usable Vulkan device", exit 1, no abort; see the T30a report.
Gpu* gpu()
{
    static std::unique_ptr<Gpu> made = [] {
        std::unique_ptr<Gpu> gpu;
        try {
            gpu = std::make_unique<Gpu>();
        } catch (const std::exception& e) {
            harnessFailure(std::string("no usable Vulkan device, so nothing was drawn: ") + e.what());
            return std::unique_ptr<Gpu>();
        }
        auto compiler = ShaderCompiler::create(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(scratchDir() / "cache"));
        if (!compiler) {
            harnessFailure("the shader compiler did not start: " + compiler.error());
            return std::unique_ptr<Gpu>();
        }
        gpu->compiler = std::move(*compiler);
        g_gpuMade = true;
        return gpu;
    }();
    return made.get();
}

struct Frame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<unsigned char> bgra;

    Rgba at(std::uint32_t x, std::uint32_t y) const
    {
        const unsigned char* p = bgra.data() + (std::size_t(y) * width + x) * 4;
        return {p[2], p[1], p[0], p[3]};
    }
};

bool near(Rgba got, Rgba want, int tolerance = 3)
{
    const auto close = [&](int a, int b) { return std::abs(a - b) <= tolerance; };
    return close(got.r, want.r) && close(got.g, want.g) && close(got.b, want.b) && close(got.a, want.a);
}

void checkPixel(const Frame& frame, std::uint32_t x, std::uint32_t y, Rgba want, const std::string& what)
{
    const Rgba got = frame.at(x, y);
    const bool ok = near(got, want);
    check(ok, what.c_str());
    if (!ok) {
        std::fprintf(stderr, "  at (%u, %u): got %d %d %d %d, wanted %d %d %d %d\n", x, y, got.r, got.g, got.b, got.a,
                     want.r, want.g, want.b, want.a);
    }
}

const Rgba kClear{26, 51, 77, 255};

struct Options {
    Placement placement{};
    // Shaders, textures, models and materials beside the common ones.
    Files extra{};
    // The shared compiler unless a phase counts what its own one stores.
    const ShaderCompiler* compiler = nullptr;
};

struct Drawn {
    Frame frame;
    std::vector<NotDrawn> notDrawn;
    std::uint32_t canvasWidth = 0;
    std::uint32_t canvasHeight = 0;

    Rgba at(std::uint32_t x, std::uint32_t y) const { return frame.at(x, y); }
    // The reason layer `id` was refused with, if it was.
    std::optional<std::string> refusal(std::int64_t id) const
    {
        for (const NotDrawn& item : notDrawn) {
            if (item.kind == NotDrawn::Kind::Layer && item.object == id) return item.what;
        }
        return std::nullopt;
    }
    int refusals() const
    {
        return int(std::ranges::count_if(notDrawn, [](const NotDrawn& item) { return item.kind == NotDrawn::Kind::Layer; }));
    }
};

// A scene the test wrote and the scene reader refuses is the reader's failure, not the fixture's.
std::optional<Scene> readFixture(const SceneFiles& files)
{
    auto read = readScene(files, "scene.json");
    check(read.has_value(), "readScene accepts a scene of the documented layout");
    if (!read) {
        std::fprintf(stderr, "  %s\n", read.error().c_str());
        return std::nullopt;
    }
    return std::move(*read);
}

// Builds the scene and draws one frame of `width` x `height`.
std::optional<Drawn> draw(const std::string& scene, std::uint32_t width, std::uint32_t height, const Options& options = {})
{
    Gpu* g = gpu();
    if (g == nullptr) return std::nullopt;
    auto files = sceneFiles(scene, options.extra);
    if (!files) return std::nullopt;
    const auto read = readFixture(*files);
    if (!read) return std::nullopt;
    SceneRenderer renderer(g->device, *read, *files, options.compiler ? *options.compiler : *g->compiler, {});
    renderer.place(options.placement);
    Drawn drawn;
    drawn.notDrawn = renderer.notDrawn();
    drawn.canvasWidth = renderer.canvasWidth();
    drawn.canvasHeight = renderer.canvasHeight();
    drawn.frame = {width, height, wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, width, height)};
    g->targets.destroy(0);
    return drawn;
}

void checkPixel(const Drawn& drawn, std::uint32_t x, std::uint32_t y, Rgba want, const std::string& what)
{
    checkPixel(drawn.frame, x, y, want, what);
}

const Rgba kBlack{0, 0, 0, 255};

std::string model(const std::string& name) { return R"({"material": "materials/)" + name + R"(.json"})"; }

// A model and a one-pass material named `name`, the pass written as `pass` (a JSON object's insides).
void addLayerKind(Files& files, const std::string& name, const std::string& pass)
{
    files.emplace_back("models/" + name + ".json", model(name));
    files.emplace_back("materials/" + name + ".json", R"({"passes": [{)" + pass + "}]}");
}

// GOAL: a layer lands where its origin, size and alignment put it on the canvas, upright, and the
//       canvas is laid on the target as the position mode says, the rest black.
void placement()
{
    const std::string scene = sceneJson(R"(
        {"id": 1, "image": "models/quadrants.json", "origin": "30 25 0", "size": "40 20"},
        {"id": 2, "image": "models/yellow.json", "origin": "60 45 0", "size": "20 10", "alignment": "topleft"})");
    const auto frame = draw(scene, 200, 100);
    if (!frame) return;
    // Canvas x 10..50, y 15..35 up from the bottom: target x 20..100, y 30..70.
    checkPixel(*frame, 40, 40, kRed, "the picture's top-left quarter is drawn at the layer's top left");
    checkPixel(*frame, 80, 40, kGreen, "the picture's top-right quarter is drawn at the layer's top right");
    checkPixel(*frame, 40, 60, kBlue, "the picture's bottom-left quarter is drawn at the layer's bottom left");
    checkPixel(*frame, 80, 60, kWhite, "the picture's bottom-right quarter is drawn at the layer's bottom right");
    checkPixel(*frame, 10, 50, kClear, "left of the layer is the clear colour");
    checkPixel(*frame, 60, 25, kClear, "above the layer is the clear colour");
    // Top-left aligned at (60, 45): canvas x 60..80, y 35..45, target x 120..160, y 10..30.
    checkPixel(*frame, 140, 20, kYellow, "a top-left aligned layer hangs right and down from its origin");
    checkPixel(*frame, 140, 35, kClear, "a top-left aligned layer ends its height below its origin");
    checkPixel(*frame, 115, 20, kClear, "a top-left aligned layer starts at its origin");

    const auto fit = draw(scene, 100, 100, {.placement = {PositionMode::Fit}});
    if (!fit) return;
    checkPixel(*fit, 50, 10, {0, 0, 0, 255}, "Fit leaves black above the canvas");
    checkPixel(*fit, 50, 90, {0, 0, 0, 255}, "Fit leaves black below the canvas");
    checkPixel(*fit, 5, 50, kClear, "Fit draws the canvas across the middle");
    checkPixel(*fit, 20, 45, kRed, "Fit scales the canvas into the band it draws");
}

// GOAL: a translucent layer mixes with what is under it by its alpha.
void alpha()
{
    const auto frame = draw(sceneJson(R"(
        {"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20", "alpha": 0.5})"),
                            200, 100);
    if (!frame) return;
    checkPixel(*frame, 100, 50, {140, 153, 166, 255}, "half-transparent white over the clear colour is their mean");
}

// GOAL: a layer whose shader reads the frame drawn so far sees it where it is, the right way up.
void blendMode()
{
    const auto frame = draw(sceneJson(R"(
        {"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "100 50"},
        {"id": 2, "image": "models/multiply.json", "origin": "50 25 0", "size": "100 50", "colorBlendMode": 2})"),
                            200, 100);
    if (!frame) return;
    checkPixel(*frame, 50, 25, {128, 0, 0, 255}, "the frame's top-left quarter is read under the top left");
    checkPixel(*frame, 150, 25, {0, 128, 0, 255}, "the frame's top-right quarter is read under the top right");
    checkPixel(*frame, 50, 75, {0, 0, 128, 255}, "the frame's bottom-left quarter is read under the bottom left");
    checkPixel(*frame, 150, 75, {128, 128, 128, 255}, "the frame's bottom-right quarter is read under the bottom right");
}

// GOAL: a slot the program samples but nothing names is filled with white, and a layer reading what
//       effects draw is refused, listed, and leaves the rest of the scene drawn.
void slots()
{
    const auto frame = draw(sceneJson(R"(
        {"id": 1, "image": "models/placeholder.json", "origin": "25 25 0", "size": "40 40"},
        {"id": 7, "image": "models/elsewhere.json", "origin": "75 25 0", "size": "40 40"})"),
                            200, 100);
    if (!frame) return;
    const std::vector<NotDrawn>& notDrawn = frame->notDrawn;
    checkPixel(*frame, 30, 30, kRed, "an unnamed slot multiplies by white");
    checkPixel(*frame, 150, 50, kClear, "a refused layer draws nothing");
    const bool listed = notDrawn.size() == 1 && notDrawn[0].kind == NotDrawn::Kind::Layer && notDrawn[0].object == 7;
    check(listed, "the refused layer is listed by its id");
    check(partlySupported(notDrawn) == "partly supported: 1 image layer not drawn yet", "the refusal is counted for a person");
}

// GOAL: a layer of each of the nine alignments covers exactly the target pixels its origin, size and
//       alignment give, in Cover (two sizes, and cropped), Fit, Centre and Stretch.
// WHY-THIS-SHAPE: the edge pixels on both sides of all four edges, from a table of offsets written
//       here; a pixel in the middle of each layer would pass with the layer a few pixels off or the
//       wrong size, and offsets taken from production's corners() would agree with any mistake in it.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, corners(): Alignment::TopRight moved from the
//       x0 = -w group to the centred one -> "FAIL: a topright layer lands on its exact pixels under
//       cover 200x100"; placedRegion's use in fillUniforms shifted by a canvas unit -> every mode red.
// COVERAGE-ASSERT: pixels compared are counted per mode: 72 where the whole canvas shows, at least 24
//       where Cover crops it.
void alignments()
{
    struct Rule {
        const char* name;
        int dx, dy;
    };
    // Where the layer's left and bottom edges sit from its origin, for a layer 8 wide and 6 high.
    static const Rule rules[] = {{"center", -4, -3}, {"left", 0, -3},     {"right", -8, -3},
                                 {"top", -4, -6},    {"bottom", -4, 0},   {"topleft", 0, -6},
                                 {"topright", -8, -6}, {"bottomleft", 0, 0}, {"bottomright", -8, 0}};
    std::string objects;
    for (int i = 0; i < 9; ++i) {
        objects += std::format(R"({}{{"id": {}, "image": "models/yellow.json", "origin": "{} {} 0", "size": "8 6", )"
                               R"("alignment": "{}"}})",
                               i ? "," : "", i + 1, 20 + 30 * (i % 3), 10 + 15 * (i / 3), rules[i].name);
    }
    // Target x = sx * canvas x + tx; target y = sy * (50 - canvas y) + ty.
    struct Mode {
        const char* name;
        Placement placement;
        int width, height, sx, tx, sy, ty, least;
    };
    const Mode modes[] = {
        {"cover 200x100", {PositionMode::Cover}, 200, 100, 2, 0, 2, 0, 72},
        {"cover 400x200", {PositionMode::Cover}, 400, 200, 4, 0, 4, 0, 72},
        {"cover 100x100 (cropped)", {PositionMode::Cover}, 100, 100, 2, -50, 2, 0, 24},
        {"fit 100x100", {PositionMode::Fit}, 100, 100, 1, 0, 1, 25, 72},
        {"centre 200x100", {PositionMode::Centre}, 200, 100, 1, 50, 1, 25, 72},
        {"stretch 100x100", {PositionMode::Stretch}, 100, 100, 1, 0, 2, 0, 72},
        // GOAL: Free mode scales the canvas by zoom times Cover's scale and moves its centre by the
        //       offset, a fraction of the target's side (placedRegion(), renderer/renderers/cover_crop.h):
        //       200x100, zoom 1.5, offset (0.1, -0.1) is scale 3, left 200*0.6 - 150, top 100*0.4 - 75.
        // CONTROL (control_batch.sh, we_render --phase alignments,
        //       renderer/renderers/cover_crop.h): `framing.zoom *`
        //       removed -> "FAIL: a center layer lands on its exact pixels under free zoom 1.5 offset
        //       0.1 -0.1"; `(0.5 + framing.x)` made 0.5 -> "FAIL: a right layer lands on its exact
        //       pixels under free zoom 1 offset -0.25 0" (that row's left column is off the target).
        {"free zoom 1.5 offset 0.1 -0.1", {PositionMode::Free, 1.5, 0.1, -0.1}, 200, 100, 3, -30, 3, -35, 24},
        {"free zoom 1 offset -0.25 0", {PositionMode::Free, 1.0, -0.25, 0.0}, 200, 100, 2, -50, 2, 0, 24},
    };
    for (const Mode& mode : modes) {
        const auto drawn = draw(sceneJson(objects), mode.width, mode.height, {.placement = mode.placement});
        if (!drawn) return;
        int compared = 0;
        for (int i = 0; i < 9; ++i) {
            const int x0 = 20 + 30 * (i % 3) + rules[i].dx;
            const int y0 = 10 + 15 * (i / 3) + rules[i].dy;
            const int left = mode.sx * x0 + mode.tx, right = mode.sx * (x0 + 8) + mode.tx;
            const int top = mode.sy * (50 - (y0 + 6)) + mode.ty, bottom = mode.sy * (50 - y0) + mode.ty;
            const int midX = (left + right) / 2, midY = (top + bottom) / 2;
            struct Point {
                int x, y;
                bool inside;
            };
            const Point points[] = {{left, midY, true},  {left - 1, midY, false}, {right - 1, midY, true}, {right, midY, false},
                                    {midX, top, true},   {midX, top - 1, false},  {midX, bottom - 1, true}, {midX, bottom, false}};
            bool exact = true;
            for (const Point& p : points) {
                if (p.x < 0 || p.y < 0 || p.x >= mode.width || p.y >= mode.height) continue;
                ++compared;
                const Rgba got = drawn->at(p.x, p.y);
                if (near(got, p.inside ? kYellow : kClear)) continue;
                exact = false;
                std::fprintf(stderr, "  %s, %s: (%d, %d) should be %s the layer, got %d %d %d %d\n", mode.name, rules[i].name,
                             p.x, p.y, p.inside ? "inside" : "outside", got.r, got.g, got.b, got.a);
            }
            check(exact, std::format("a {} layer lands on its exact pixels under {}", rules[i].name, mode.name).c_str());
        }
        check(compared >= mode.least, std::format("enough edge pixels were compared under {}", mode.name).c_str());
    }
}

// The four quarters of the rectangle (x0, y0)..(x1, y1): its corners and the four pixels where they meet.
void checkQuarters(const Drawn& drawn, int x0, int y0, int x1, int y1, const std::array<Rgba, 4>& want, const std::string& what)
{
    const int midX = (x0 + x1) / 2, midY = (y0 + y1) / 2;
    const int xs[2][2] = {{x0, midX - 1}, {midX, x1 - 1}};
    const int ys[2][2] = {{y0, midY - 1}, {midY, y1 - 1}};
    static const char* const names[] = {"top-left", "top-right", "bottom-left", "bottom-right"};
    for (int q = 0; q < 4; ++q) {
        for (int corner = 0; corner < 2; ++corner) {
            checkPixel(drawn, xs[q % 2][corner], ys[q / 2][corner], want[q],
                       what + ": the " + names[q] + " quarter, point " + std::to_string(corner + 1));
        }
    }
}

// GOAL: two layers in a row that each read the frame drawn so far both see it at their own screen
//       position, also when the canvas is letterboxed (Fit) and when it is cropped (Cover on a square).
// WHY-THIS-SHAPE: the pixels on both sides of where the quarters meet; one pixel per quarter (as
//       blendMode has) passes with the copy read a few pixels off, which is what a copy taken from the
//       target's corner instead of the canvas's band gives under Fit. Two multiplies by half give a
//       quarter, so a second layer reading a stale copy (a half) shows.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, record(): copy.srcOffset = {0, 0, 0} -> the
//       "fit 100x100" lines red; the split skipped for the second reading layer
//       (splits.push_back only when splits is empty) -> "two readers in a row" red.
void frameReads()
{
    const std::string scene = sceneJson(R"(
        {"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "100 50"},
        {"id": 2, "image": "models/multiply.json", "origin": "50 25 0", "size": "100 50"},
        {"id": 3, "image": "models/multiply.json", "origin": "50 25 0", "size": "100 50"})");
    const std::array<Rgba, 4> quarter{Rgba{64, 0, 0, 255}, Rgba{0, 64, 0, 255}, Rgba{0, 0, 64, 255}, Rgba{64, 64, 64, 255}};
    const auto whole = draw(scene, 200, 100);
    if (!whole) return;
    check(whole->refusals() == 0, "neither reading layer is refused");
    checkQuarters(*whole, 0, 0, 200, 100, quarter, "two readers in a row, cover 200x100");
    const auto fit = draw(scene, 100, 100, {.placement = {PositionMode::Fit}});
    if (!fit) return;
    checkQuarters(*fit, 0, 25, 100, 75, quarter, "two readers in a row, fit 100x100");
    checkPixel(*fit, 50, 24, kBlack, "fit 100x100: black just above the canvas");
    checkPixel(*fit, 50, 75, kBlack, "fit 100x100: black just below the canvas");
    const auto cropped = draw(scene, 100, 100);
    if (!cropped) return;
    checkQuarters(*cropped, 0, 0, 100, 100, quarter, "two readers in a row, cover 100x100 (cropped)");
}

// GOAL: a layer whose shader passes more between its stages than is allowed, and one whose shader
//       takes a vertex input only puppets and particles supply, are each listed once with their id and
//       that reason, and the third layer of the scene is drawn.
// WHY-THIS-SHAPE: the reason's words are checked, since a layer refused for any other reason is also
//       "listed". The varyings are one more than this device's own limit, but on both devices here
//       (32 locations) the translator's bound of 32 answers first, so the renderer's device-limit
//       branches in unsupported() are NOT reached by this or any scene on these devices; the first
//       line grades that such a layer is refused and listed, by either wording.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, layer(): the refuse() call dropped where a
//       pass is not prepared -> "FAIL: a shader past the limit between stages is refused for that";
//       unsupported(): `if (!supplied)` made `if (false)` -> "FAIL: a shader taking a puppet's vertex
//       input is refused for that".
void refusals()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(g->device.physicalDevice(), &properties);
    const std::uint32_t allowed =
        std::min(properties.limits.maxVertexOutputComponents, properties.limits.maxFragmentInputComponents) / 4;
    std::string declared, set, sum;
    for (std::uint32_t i = 0; i <= allowed; ++i) {
        declared += std::format("varying vec4 v_L{};\n", i);
        set += std::format("    v_L{} = vec4(a_TexCoord, 0.0, 1.0);\n", i);
        sum += std::format(" + v_L{}", i);
    }
    const std::string head = "uniform mat4 g_ModelViewProjectionMatrix;\nattribute vec3 a_Position;\nattribute vec2 a_TexCoord;\n";
    Files extra = {
        {"shaders/wide.vert", head + declared + "void main() {\n    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);\n" + set + "}\n"},
        {"shaders/wide.frag", "uniform sampler2D g_Texture0;\n" + declared + "void main() {\n    gl_FragColor = texSample2D(g_Texture0, v_L0.xy)" + sum + ";\n}\n"},
        {"shaders/puppet.vert", head + "attribute vec4 a_BlendIndices;\nvarying vec2 v_TexCoord;\nvoid main() {\n"
                                       "    gl_Position = mul(vec4(a_Position + a_BlendIndices.xyz * 0.0, 1.0), g_ModelViewProjectionMatrix);\n"
                                       "    v_TexCoord = a_TexCoord;\n}\n"},
        {"shaders/puppet.frag", kPlain},
    };
    addLayerKind(extra, "wide", R"("shader": "wide", "textures": ["yellow"])");
    addLayerKind(extra, "puppet", R"("shader": "puppet", "textures": ["yellow"])");
    const auto drawn = draw(sceneJson(R"(
        {"id": 1, "image": "models/wide.json", "origin": "20 25 0", "size": "20 20"},
        {"id": 2, "image": "models/puppet.json", "origin": "50 25 0", "size": "20 20"},
        {"id": 3, "image": "models/yellow.json", "origin": "80 25 0", "size": "20 20"})"),
                            200, 100, {.extra = extra});
    if (!drawn) return;
    const std::string wide = drawn->refusal(1).value_or("(not refused)");
    const std::string puppet = drawn->refusal(2).value_or("(not refused)");
    const bool wideOk = wide.find("locations between its stages") != std::string::npos;
    const bool puppetOk = puppet.find("a_BlendIndices") != std::string::npos &&
                          puppet.find("which only puppets and particles supply") != std::string::npos;
    check(wideOk, "a shader past the limit between stages is refused for that");
    check(puppetOk, "a shader taking a puppet's vertex input is refused for that");
    if (!wideOk || !puppetOk) std::fprintf(stderr, "  layer 1: %s\n  layer 2: %s\n", wide.c_str(), puppet.c_str());
    check(drawn->refusals() == 2 && !drawn->refusal(3), "each refused layer is listed once and the drawable one is not");
    checkPixel(*drawn, 40, 50, kClear, "the layer past the limit between stages draws nothing");
    checkPixel(*drawn, 100, 50, kClear, "the layer needing a puppet's input draws nothing");
    checkPixel(*drawn, 160, 50, kYellow, "the layer after two refused ones is drawn");
}

// GOAL: a layer with no size, whose model has none, and whose instance puts a 6x4 picture in slot 0
//       over the material's 2x2 one, is 6x4 canvas units; and a scene sized by its picture takes 6x4.
// WHY-THIS-SHAPE: the two pictures differ in both sides, so the edge pixels tell which one sized the
//       layer; the layer's centre is yellow either way.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, layerSize(): the slot-0 name taken from the
//       pass alone (slotTexture given an empty ImageObject) -> "FAIL: ... is as wide as its replacement
//       picture" and "FAIL: a scene sized by its picture takes the replacement's size".
void replacedSize()
{
    const Files extra = {{"materials/wide.tex", texture(6, 4, std::vector<Rgba>(24, kYellow))}};
    const char* layer = R"({"id": 1, "image": "models/quadrants.json", "origin": "%s 0", "instance": {"textures": ["wide"]}})";
    char object[256];
    std::snprintf(object, sizeof object, layer, "50 25");
    const auto drawn = draw(sceneJson(object), 200, 100, {.extra = extra});
    if (!drawn) return;
    // 6x4 units about (50, 25): target x 94..106, y 46..54. The material's 2x2 would be x 98..102, y 48..52.
    checkPixel(*drawn, 94, 50, kYellow, "a layer sized by its replacement picture is as wide as its replacement picture (left)");
    checkPixel(*drawn, 93, 50, kClear, "a layer sized by its replacement picture ends at its left edge");
    checkPixel(*drawn, 105, 50, kYellow, "a layer sized by its replacement picture is as wide as its replacement picture (right)");
    checkPixel(*drawn, 106, 50, kClear, "a layer sized by its replacement picture ends at its right edge");
    checkPixel(*drawn, 100, 46, kYellow, "a layer sized by its replacement picture is as high as its replacement picture (top)");
    checkPixel(*drawn, 100, 45, kClear, "a layer sized by its replacement picture ends at its top edge");
    checkPixel(*drawn, 100, 53, kYellow, "a layer sized by its replacement picture is as high as its replacement picture (bottom)");
    checkPixel(*drawn, 100, 54, kClear, "a layer sized by its replacement picture ends at its bottom edge");

    std::snprintf(object, sizeof object, layer, "3 2");
    const auto sized = draw(std::string(R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
               "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"auto": true}}, "objects": [)") +
                                object + "]}",
                            60, 40, {.extra = extra});
    if (!sized) return;
    check(sized->canvasWidth == 6 && sized->canvasHeight == 4, "a scene sized by its picture takes the replacement's size");
    checkPixel(*sized, 0, 0, kYellow, "the picture fills a canvas it sized (top left)");
    checkPixel(*sized, 59, 39, kYellow, "the picture fills a canvas it sized (bottom right)");
}

// Red: the model matrix times the inverse it was given is not the identity. Green: that inverse has a
// number in it that is not zero. Blue: the layer's texture, so a layer that was not drawn shows.
constexpr const char* kMatrices = R"(
uniform sampler2D g_Texture0;
uniform mat4 g_ModelMatrix;
uniform mat4 g_ModelMatrixInverse;
varying vec2 v_TexCoord;
void main() {
    mat4 p = g_ModelMatrix * g_ModelMatrixInverse;
    vec4 d = abs(p[0] - vec4(1.0, 0.0, 0.0, 0.0)) + abs(p[1] - vec4(0.0, 1.0, 0.0, 0.0)) +
             abs(p[2] - vec4(0.0, 0.0, 1.0, 0.0)) + abs(p[3] - vec4(0.0, 0.0, 0.0, 1.0));
    vec4 i = abs(g_ModelMatrixInverse[0]) + abs(g_ModelMatrixInverse[1]) + abs(g_ModelMatrixInverse[2]) +
             abs(g_ModelMatrixInverse[3]);
    gl_FragColor = vec4(step(0.001, d.x + d.y + d.z + d.w), step(0.001, i.x + i.y + i.z + i.w),
                        texSample2D(g_Texture0, v_TexCoord).b, 1.0);
}
)";

// GOAL: the inverse a shader is given for a moved, turned and scaled layer undoes that layer's matrix,
//       and a layer scaled by zero is given an inverse of all zeros.
// WHY-THIS-SHAPE: the renderer's Transform is private to backend/daemon/we_render/scene_renderer.cpp,
//       so the product is formed by a shader from the two uniforms the renderer fills, in 32-bit
//       floats: this grades the pairing and the order of the parts, not the 1e-12 the double-precision
//       product holds, which nothing outside that file can read. A translation, a turn and an unequal
//       scale do not commute, so a product of inverses in the wrong order is far from the identity.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp: Transform's operator* building the inverse as
//       *a.inverse * *b.inverse -> "FAIL: a moved, turned and scaled layer's inverse undoes its
//       matrix"; inverseColumns() returning the identity's columns for no inverse -> "FAIL: a layer
//       scaled by zero is given an all-zero inverse".
void transforms()
{
    Files extra = {{"shaders/matrices.vert", kVertex}, {"shaders/matrices.frag", kMatrices}};
    addLayerKind(extra, "matrices", R"("shader": "matrices", "textures": ["white"])");
    const auto drawn = draw(sceneJson(R"(
        {"id": 1, "image": "models/matrices.json", "origin": "30 25 0", "scale": "2 0.5 1", "angles": "0 0 0.5", "size": "10 10"},
        {"id": 2, "image": "models/matrices.json", "origin": "70 25 0", "scale": "1 1 0", "size": "10 10"})"),
                            200, 100, {.extra = extra});
    if (!drawn) return;
    check(drawn->refusals() == 0, "neither matrix layer is refused");
    checkPixel(*drawn, 60, 50, {0, 255, 255, 255}, "a moved, turned and scaled layer's inverse undoes its matrix");
    checkPixel(*drawn, 140, 50, {255, 0, 255, 255}, "a layer scaled by zero is given an all-zero inverse");
}

// GOAL: one renderer drawing two target sizes in turn, each batch handed over while the one before may
//       still be running, frees nothing the GPU is still using, and both sizes come out right.
// WHY-THIS-SHAPE: render() and reclaim() do not wait, so the batches of the earlier rounds are still
//       pending when the next size makes the renderer drop what it built; drawing through
//       renderReference waits after every frame and so can never catch a free in use. The validation
//       layer is the judge of "in use"; without it the pixels are still graded and the rest is said to
//       be ungraded. What the renderer holds per size is private, so that it stays bounded is not
//       graded here.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, framingFor(): the hasCompleted() test removed
//       so every other framing is released at once -> "FAIL: alternating two target sizes without
//       waiting raises no validation message".
void resize()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    auto files = sceneFiles(sceneJson(R"(
        {"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "100 50"},
        {"id": 2, "image": "models/multiply.json", "origin": "50 25 0", "size": "100 50"})"));
    if (!files) return;
    const auto read = readFixture(*files);
    if (!read) return;
    const int before = g->device.validationCounter()->load();
    {
        SceneRenderer renderer(g->device, *read, *files, *g->compiler, {});
        const OffscreenTarget& large = g->targets.create(0, 200, 100);
        const OffscreenTarget& small = g->targets.create(1, 100, 50);
        const int rounds = 6;
        for (int round = 0; round < rounds; ++round) {
            g->targets.render(renderer, large);
            g->targets.render(renderer, small);
            if (round + 1 == rounds) break;
            g->targets.reclaim(large);
            g->targets.reclaim(small);
        }
        const std::array<Rgba, 4> half{Rgba{128, 0, 0, 255}, Rgba{0, 128, 0, 255}, Rgba{0, 0, 128, 255}, Rgba{128, 128, 128, 255}};
        Drawn a, b;
        a.frame = {200, 100, wallpaperx::testing::reclaimAndReadback(g->device, g->targets, large)};
        b.frame = {100, 50, wallpaperx::testing::reclaimAndReadback(g->device, g->targets, small)};
        checkQuarters(a, 0, 0, 200, 100, half, "the larger size after alternating");
        checkQuarters(b, 0, 0, 100, 50, half, "the smaller size after alternating");
        g->device.waitForSubmissions();
        g->targets.destroy(0);
        g->targets.destroy(1);
    }
    if (g->device.validationLayerActive()) {
        check(g->device.validationCounter()->load() == before, "alternating two target sizes without waiting raises no validation message");
    } else {
        std::printf("we_render_test: resize: no validation layer, so whether anything was freed in use is not graded\n");
    }
}

// What the interposed Vulkan entry points at the end of this file do: fail with a result the test
// chose instead of reaching the driver, and count.
VkResult g_failShaderModule = VK_SUCCESS;
VkResult g_failPipelines = VK_SUCCESS;
int g_shaderModuleCalls = 0;
int g_failuresInjected = 0;

// GOAL: a ShaderModule made from an empty word list throws a plain std::runtime_error saying so, and
//       the empty module never reaches vkCreateShaderModule.
// WHY-THIS-SHAPE: the call count from this file's own vkCreateShaderModule, which answers an empty
//       module itself; "it threw a runtime_error" alone also holds when the empty module is handed to
//       the driver and refused, and letting a real driver see a zero-sized module can crash it.
// CONTROL: renderer/vulkan/shader_module.cpp: the `words.empty()` throw removed -> "FAIL: an empty
//       word list is refused before the driver sees it".
void shaderModule()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    const int before = g_shaderModuleCalls;
    std::string thrown = "nothing";
    try {
        const wallpaperx::ShaderModule empty(g->device.device(), std::vector<std::uint32_t>{}, "we_render_test");
    } catch (const wallpaperx::ResourceExhausted&) {
        thrown = "ResourceExhausted";
    } catch (const wallpaperx::GpuFailure&) {
        thrown = "GpuFailure";
    } catch (const std::runtime_error& e) {
        thrown = std::string("runtime_error: ") + e.what();
    }
    const bool ok = thrown.starts_with("runtime_error: ") && thrown.find("empty") != std::string::npos && g_shaderModuleCalls == before;
    check(ok, "an empty word list is refused before the driver sees it");
    if (!ok) std::fprintf(stderr, "  threw %s; %d call(s) to vkCreateShaderModule\n", thrown.c_str(), g_shaderModuleCalls - before);
}

// What building a one-layer scene throws when the driver answers a shader module or a pipeline with
// `shader` / `pipeline`; nullptr when the fixture could not be made.
const char* thrownUnder(VkResult shader, VkResult pipeline)
{
    Gpu* g = gpu();
    if (g == nullptr) return nullptr;
    auto files = sceneFiles(sceneJson(R"({"id": 1, "image": "models/yellow.json", "origin": "50 25 0", "size": "20 20"})"));
    if (!files) return nullptr;
    const auto read = readFixture(*files);
    if (!read) return nullptr;
    struct Reset {
        ~Reset() { g_failShaderModule = g_failPipelines = VK_SUCCESS; }
    } reset;
    g_failShaderModule = shader;
    g_failPipelines = pipeline;
    try {
        SceneRenderer renderer(g->device, *read, *files, *g->compiler, {});
    } catch (const wallpaperx::ResourceExhausted&) {
        return "ResourceExhausted";
    } catch (const wallpaperx::GpuFailure&) {
        return "GpuFailure";
    } catch (const wallpaperx::WallpaperContentError&) {
        return "WallpaperContentError";
    } catch (const std::runtime_error&) {
        return "runtime_error";
    } catch (const std::exception&) {
        return "another exception";
    }
    return "nothing";
}

// GOAL: vkCreateShaderModule or vkCreateGraphicsPipelines answering out of device or host memory makes
//       the scene's construction throw ResourceExhausted; answering anything else (initialisation
//       failed, device lost) makes it throw a std::runtime_error that is neither that nor GpuFailure.
// WHY-THIS-SHAPE: the two entry points are defined in this file and win the link over the Vulkan
//       loader's, so the driver's answer is forced with no hook in production; the exception's exact
//       type is told apart by catch order, since all three are runtime_errors.
// CONTROL: renderer/vulkan/shader_module.cpp: throwVkRejection replaced by throwVkFailure -> "FAIL:
//       vkCreateShaderModule failing for another reason throws a plain runtime_error (...)"; by a plain
//       throw std::runtime_error -> "FAIL: vkCreateShaderModule out of memory throws ResourceExhausted
//       (...)". backend/daemon/we_render/scene_renderer.cpp, pipelineFor(): the same two breaks -> the
//       two vkCreateGraphicsPipelines lines.
// COVERAGE-ASSERT: the eight answers must each have been given at least once, or the phase fails: a
//       build that never reaches the interposed call would otherwise throw nothing eight times.
void exhaustion()
{
    const int before = g_failuresInjected;
    struct Case {
        VkResult result;
        const char* name;
        const char* want;
    };
    const Case cases[] = {{VK_ERROR_OUT_OF_DEVICE_MEMORY, "VK_ERROR_OUT_OF_DEVICE_MEMORY", "ResourceExhausted"},
                          {VK_ERROR_OUT_OF_HOST_MEMORY, "VK_ERROR_OUT_OF_HOST_MEMORY", "ResourceExhausted"},
                          {VK_ERROR_INITIALIZATION_FAILED, "VK_ERROR_INITIALIZATION_FAILED", "runtime_error"},
                          {VK_ERROR_DEVICE_LOST, "VK_ERROR_DEVICE_LOST", "runtime_error"}};
    for (const bool pipeline : {false, true}) {
        for (const Case& c : cases) {
            const char* thrown = pipeline ? thrownUnder(VK_SUCCESS, c.result) : thrownUnder(c.result, VK_SUCCESS);
            if (thrown == nullptr) return;
            const bool memory = std::string_view(c.want) == "ResourceExhausted";
            const std::string what =
                std::format("{} {} ({})", pipeline ? "vkCreateGraphicsPipelines" : "vkCreateShaderModule",
                            memory ? "out of memory throws ResourceExhausted" : "failing for another reason throws a plain runtime_error",
                            c.name);
            const bool ok = std::string_view(thrown) == c.want;
            check(ok, what.c_str());
            if (!ok) std::fprintf(stderr, "  threw %s\n", thrown);
        }
    }
    check(g_failuresInjected - before >= 8, "every forced driver answer was actually given");
    check(std::string_view(thrownUnder(VK_SUCCESS, VK_SUCCESS) ? thrownUnder(VK_SUCCESS, VK_SUCCESS) : "") == "nothing",
          "the same scene builds once the driver answers again");
}

// GOAL: a request's identity (what the renderer keys its compiled programs by) is the same for a combo
//       written foo and written FOO with one value, and different when any one field differs, and a
//       combo named "A=1;B" does not read as combos A and B.
// WHY-THIS-SHAPE: the renderer's own count of programs is private, so "one program in memory" is
//       graded on the key it looks them up by; comboKeys below grades the same through a drawn scene
//       and the files the compiler stores.
// CONTROL: backend/daemon/we_compat/shader_program.cpp, requestIdentity(): writeRequest given true
//       (spellings written) -> "FAIL: foo and FOO with one value have one identity"; returning the
//       shader name alone -> the "differs" lines and the "A=1;B" line.
void identity()
{
    ProgramRequest lower, upper;
    lower.shader = upper.shader = "s";
    addCombos(lower.combos, {{"foo", 1}}, &lower.spellings);
    addCombos(upper.combos, {{"FOO", 1}}, &upper.spellings);
    check(!lower.spellings.empty() && upper.spellings.empty(), "only the lower-case spelling is kept");
    check(requestIdentity(lower) == requestIdentity(upper), "foo and FOO with one value have one identity");

    std::vector<std::pair<const char*, ProgramRequest>> others;
    const auto other = [&](const char* name, const std::function<void(ProgramRequest&)>& change) {
        ProgramRequest request = upper;
        change(request);
        others.emplace_back(name, std::move(request));
    };
    other("shader", [](ProgramRequest& r) { r.shader = "t"; });
    other("combo value", [](ProgramRequest& r) { r.combos["FOO"] = 2; });
    other("combo name", [](ProgramRequest& r) { r.combos = {{"BAR", 1}}; });
    other("extra combo", [](ProgramRequest& r) { r.combos["BAR"] = 1; });
    other("bound texture", [](ProgramRequest& r) { r.boundTextures[3] = true; });
    other("blend mode", [](ProgramRequest& r) { r.symbols.blendMode = 7; });
    other("texture format", [](ProgramRequest& r) { r.symbols.textureFormats[2] = TextureFormat::Bc1; });
    other("sprite sheet", [](ProgramRequest& r) { r.symbols.spriteSheet = !r.symbols.spriteSheet; });
    for (const auto& [name, request] : others) {
        check(requestIdentity(request) != requestIdentity(upper), std::format("a request with another {} differs", name).c_str());
    }
    ProgramRequest odd, pair;
    odd.shader = pair.shader = "s";
    odd.combos = {{"A=1;B", 2}};
    pair.combos = {{"A", 1}, {"B", 2}};
    check(requestIdentity(odd) != requestIdentity(pair), "a combo named \"A=1;B\" is not the combos A and B");
}

// White where FOO is set, black where it is not.
constexpr const char* kCombo = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() {
#if FOO
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord);
#else
    gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
#endif
}
)";

Files comboFiles()
{
    Files extra = {{"shaders/combo.vert", kVertex}, {"shaders/combo.frag", kCombo}};
    addLayerKind(extra, "combolow", R"("shader": "combo", "textures": ["yellow"], "combos": {"foo": 1})");
    addLayerKind(extra, "comboup", R"("shader": "combo", "textures": ["yellow"], "combos": {"FOO": 1})");
    addLayerKind(extra, "combotwo", R"("shader": "combo", "textures": ["yellow"], "combos": {"FOO": 2})");
    addLayerKind(extra, "comboodd", R"("shader": "combo", "textures": ["yellow"], "combos": {"A=1;B": 2})");
    addLayerKind(extra, "combopair", R"("shader": "combo", "textures": ["yellow"], "combos": {"A": 1, "B": 2})");
    addLayerKind(extra, "combobad", R"("shader": "combo", "textures": ["yellow"], "combos": {"a-b": 1})");
    return extra;
}

std::string comboLayer(int id, const char* kind, int x)
{
    return std::format(R"({{"id": {}, "image": "models/{}.json", "origin": "{} 25 0", "size": "20 20"}})", id, kind, x);
}

// How many files a compiler with an empty store of its own holds after each of the scenes, drawn one
// after another by a renderer each; nothing if it could not run.
std::optional<std::vector<int>> storedAfterEach(const std::vector<std::string>& scenes)
{
    const fs::path dir = scratchDir() / "combo-cache";
    auto compiler = ShaderCompiler::create(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(dir));
    if (!compiler) {
        harnessFailure("the shader compiler did not start: " + compiler.error());
        return std::nullopt;
    }
    std::vector<int> counts;
    for (const std::string& objects : scenes) {
        if (!draw(sceneJson(objects), 200, 100, {.extra = comboFiles(), .compiler = &*compiler})) return std::nullopt;
        int stored = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec)) ++stored;
        }
        if (ec) {
            harnessFailure("could not list " + dir.string() + ": " + ec.message());
            return std::nullopt;
        }
        counts.push_back(stored);
    }
    return counts;
}

// GOAL: a scene writing a combo as FOO, drawn after one writing it as foo with the same value, adds
//       nothing to the compiler's store; a layer whose combo is named "A=1;B" neither takes nor gives
//       the result of a layer with combos A and B, whichever is first; and a refused combo written
//       "a-b" is quoted as written.
// WHY-THIS-SHAPE: two scenes, a renderer each, on one store: with both layers in one scene the
//       renderer's own key already makes them one request, so the store's key was never asked twice
//       and that shape stayed green with the store's key broken (seen: the control below did not turn
//       it red). The count after a third scene with another value shows the count can grow. Both
//       orders of the "A=1;B" pair, since a shared key hands the second layer the first's result.
// CONTROL: backend/daemon/we_compat/shader_program.cpp, inputIdentity(): spellings written
//       (writeInput(input, true)) -> "FAIL: FOO after foo adds nothing to the store";
//       backend/daemon/we_render/scene_renderer.cpp, compile(): the key made of the shader name alone
//       -> the "A=1;B" lines; preparePass(): addCombos given no spellings -> "FAIL: a refused combo is
//       quoted as the item wrote it".
void comboKeys()
{
    const auto stored = storedAfterEach({comboLayer(1, "combolow", 25), comboLayer(1, "comboup", 25), comboLayer(1, "combotwo", 25)});
    if (!stored) return;
    const int one = (*stored)[0], both = (*stored)[1], two = (*stored)[2];
    check(one > 0 && both == one, "FOO after foo adds nothing to the store");
    check(two > both, "a combo with another value stores another program");
    if (both != one || two <= both) std::fprintf(stderr, "  stored files: after foo %d, after FOO %d, after another value %d\n", one, both, two);

    for (const bool oddFirst : {true, false}) {
        const std::string objects = oddFirst ? comboLayer(1, "comboodd", 25) + "," + comboLayer(2, "combopair", 75)
                                             : comboLayer(2, "combopair", 75) + "," + comboLayer(1, "comboodd", 25);
        const auto drawn = draw(sceneJson(objects), 200, 100, {.extra = comboFiles()});
        if (!drawn) return;
        const std::string order = oddFirst ? " (\"A=1;B\" first)" : " (A and B first)";
        const std::string reason = drawn->refusal(1).value_or("(not refused)");
        check(reason.find("A=1;B") != std::string::npos, ("the layer with a combo named \"A=1;B\" is refused for that name" + order).c_str());
        check(!drawn->refusal(2), ("the layer with combos A and B is not refused" + order).c_str());
        if (drawn->refusal(2) || reason.find("A=1;B") == std::string::npos) {
            std::fprintf(stderr, "  layer 1: %s\n  layer 2: %s\n", reason.c_str(), drawn->refusal(2).value_or("(not refused)").c_str());
        }
        checkPixel(*drawn, 150, 50, kBlack, "the layer with combos A and B is drawn" + order);
        checkPixel(*drawn, 50, 50, kClear, "the layer with a combo named \"A=1;B\" draws nothing" + order);
    }

    const auto bad = draw(sceneJson(comboLayer(1, "combobad", 50)), 200, 100, {.extra = comboFiles()});
    if (!bad) return;
    const std::string reason = bad->refusal(1).value_or("(not refused)");
    const bool quoted = reason.find("a-b") != std::string::npos && reason.find("A-B") == std::string::npos;
    check(quoted, "a refused combo is quoted as the item wrote it");
    if (!quoted) std::fprintf(stderr, "  layer 1: %s\n", reason.c_str());
}

Texture describe(TextureFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t levels)
{
    Texture texture;
    texture.format = format;
    texture.width = texture.pictureWidth = width;
    texture.height = texture.pictureHeight = height;
    TextureImage image;
    for (std::uint32_t i = 0; i < levels; ++i) image.levels.push_back({std::max(width >> i, 1u), std::max(height >> i, 1u)});
    texture.images.push_back(image);
    return texture;
}

// GOAL: the budget halves the largest texture first, by its stored levels while there are any, and a
//       block texture with none left until it is actually smaller.
void budget()
{
    const Texture large = describe(TextureFormat::Rgba8, 64, 64, 2);
    const Texture small = describe(TextureFormat::Rgba8, 16, 16, 1);
    const Texture* both[] = {&large, &small};
    const BudgetPlan plan = planBudget(both, true, 8192);
    check(plan.bytesBefore == 16384 + 4096 + 1024, "the plan counts every stored level");
    // Sizes the planner returns are part of what it could get wrong; indexing past them is not a report.
    const bool shaped = plan.shapes.size() == 2 && !plan.shapes[0].images.empty();
    check(shaped, "the plan holds one shape per texture, each with its image");
    if (!shaped) return;
    check(plan.fits && plan.shapes[0].halvings == 1 && plan.shapes[1].halvings == 0, "only the largest is halved");
    check(plan.shapes[0].images[0].firstLevel == 1 && plan.bytes == 4096 + 1024, "a halving drops the top level");

    const Texture blocks = describe(TextureFormat::Bc1, 64, 64, 1);
    const Texture* one[] = {&blocks};
    const BudgetPlan shrunk = planBudget(one, true, 1000);
    check(shrunk.shapes.size() == 1, "the plan for one texture holds one shape");
    if (shrunk.shapes.size() != 1) return;
    check(shrunk.fits && shrunk.shapes[0].format == TextureFormat::Rgba8 && shrunk.shapes[0].halvings == 3,
          "a single-level block texture is decoded and halved until it fits");
    check(!planBudget(one, true, 1).fits, "a texture that cannot shrink enough does not fit");
}

// GOAL: block pictures decode to the colours their endpoints and indices name.
void blocks()
{
    // Red and blue endpoints; every index 1 in the first row, 0 elsewhere.
    const std::vector<std::uint8_t> block{0x00, 0xf8, 0x1f, 0x00, 0x55, 0x00, 0x00, 0x00};
    const auto pixels = decodeBlocks(TextureFormat::Bc1, block, 4, 4);
    check(pixels.size() == 4 * 4 * 4, "a 4x4 block decodes to 64 bytes");
    if (pixels.size() != 64) return;
    check(pixels[0] == 0 && pixels[2] == 255 && pixels[3] == 255, "index 1 is the second endpoint");
    check(pixels[16] == 255 && pixels[18] == 0, "index 0 is the first endpoint");
}

// GOAL: a still frame takes a bound value from the item's setting, else the value written, and an
//       animated one from its first keyframe.
void values()
{
    Setting slider;
    slider.name = "strength";
    slider.type = Setting::Type::Slider;
    slider.value = 0.25;
    const Setting settings[] = {slider};
    Field<double> bound{0.75, Binding{"strength", {}}};
    check(stillValue(bound, settings) == 0.25, "a bound value takes its setting");
    Field<double> missing{0.75, Binding{"other", {}}};
    check(stillValue(missing, settings) == 0.75, "a value bound to a setting the item lacks keeps its own");
    Animation animation;
    animation.channels = {{Keyframe{0, 3.0}, Keyframe{10, 5.0}}};
    Field<double> animated{1.0, animation};
    check(stillValue(animated, settings) == 3.0, "an animated value starts at its first keyframe");
}

// A one-image, one-level raw .tex. `format` is the file's own number (0 RGBA8, 7 BC1, 6 BC2, 4 BC3:
// docs/phase4/spec_tex.md); flag 0x40 makes it a volume `depth` slices deep.
std::string rawTexture(std::uint32_t format, std::uint32_t flags, std::uint32_t w, std::uint32_t h, std::uint32_t depth,
                       const std::vector<std::uint8_t>& data)
{
    const bool volume = (flags & 0x40) != 0;
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (std::uint32_t v : {format, flags, w, h}) u32(out, v);
    if (volume) u32(out, 0);
    for (std::uint32_t v : {w, h, 0xff000000u}) u32(out, v);
    tag(out, "TEXB0003");
    for (std::uint32_t v : {1u, std::uint32_t(-1), 1u, w, h}) u32(out, v);
    if (volume) u32(out, depth);
    for (std::uint32_t v : {0u, std::uint32_t(data.size()), std::uint32_t(data.size())}) u32(out, v);
    out.append(data.begin(), data.end());
    return out;
}

std::vector<std::uint8_t> noise(std::size_t count, std::uint32_t seed)
{
    std::vector<std::uint8_t> bytes(count);
    for (std::uint8_t& b : bytes) {
        seed = seed * 1664525u + 1013904223u;
        b = std::uint8_t(seed >> 24);
    }
    return bytes;
}

// The sizes this test expects, written here from texture_plan.h's words rather than taken from
// textureLevelBytes() or textureShape(), which the planner itself uses.
std::uint64_t ownBytes(TextureFormat format, std::uint64_t w, std::uint64_t h)
{
    const std::uint64_t blocks = ((w + 3) / 4) * ((h + 3) / 4);
    switch (format) {
    case TextureFormat::Rgba8:
        return w * h * 4;
    case TextureFormat::Rg8:
        return w * h * 2;
    case TextureFormat::R8:
        return w * h;
    case TextureFormat::Bc1:
        return blocks * 8;
    case TextureFormat::Bc2:
    case TextureFormat::Bc3:
        return blocks * 16;
    }
    return 0;
}

struct Own {
    TextureFormat format;
    std::uint64_t bytes;
};

// A one-image texture after `halvings`: stored levels dropped from the top while one is left, then
// the last one halved per side and held alone, decoded if it was in blocks.
Own ownShape(const Texture& texture, bool blocksSampled, std::uint32_t halvings)
{
    const auto& levels = texture.images.front().levels;
    const auto stored = std::uint32_t(levels.size());
    const bool past = halvings > stored - 1;
    const bool block = texture.format == TextureFormat::Bc1 || texture.format == TextureFormat::Bc2 ||
                       texture.format == TextureFormat::Bc3;
    Own own{block && (!blocksSampled || past) ? TextureFormat::Rgba8 : texture.format, 0};
    if (!past) {
        for (std::uint32_t i = halvings; i < stored; ++i) own.bytes += ownBytes(own.format, levels[i].width, levels[i].height);
    } else {
        const std::uint32_t extra = std::min(halvings - (stored - 1), 31u);
        own.bytes = ownBytes(own.format, std::max(levels.back().width >> extra, 1u), std::max(levels.back().height >> extra, 1u));
    }
    return own;
}

// What a texture held just before the step that brought it to `halvings`; a step may pass over a
// count that would not have shrunk it, so the smallest larger size within three counts back.
std::uint64_t bytesBeforeLastStep(const Texture& texture, bool blocksSampled, std::uint32_t halvings)
{
    const std::uint64_t now = ownShape(texture, blocksSampled, halvings).bytes;
    std::uint64_t least = 0;
    for (std::uint32_t back = 1; back <= 3 && back <= halvings; ++back) {
        const std::uint64_t then = ownShape(texture, blocksSampled, halvings - back).bytes;
        if (then > now && (least == 0 || then < least)) least = then;
    }
    return least;
}

bool canShrink(const Texture& texture, bool blocksSampled, std::uint32_t halvings)
{
    const std::uint64_t now = ownShape(texture, blocksSampled, halvings).bytes;
    for (std::uint32_t more = 1; more <= 3; ++more) {
        if (ownShape(texture, blocksSampled, halvings + more).bytes < now) return true;
    }
    return false;
}

// GOAL: over many texture sets and budgets, planBudget (backend/daemon/we_compat/texture_plan.cpp)
//       leaves a set within its budget as stored; never calls a plan fitting while over budget; holds
//       exactly the bytes its shapes add up to; halves a texture only while no shrinkable one is
//       larger, and never once more than the budget needed; and gives the same plan when asked again.
// WHY-THIS-SHAPE: properties of the finished plan, judged with sizes computed here (ownShape), not a
//       second copy of the planner's loop compared step by step: a copy would repeat any mistake in
//       the rule it copies. The few exact cases after the loop pin what a property cannot (which of
//       two equal textures goes first, the double halving of a block texture).
// CONTROL (each control_batch.sh, we_render_cpu --phase planner, in
//       backend/daemon/we_compat/texture_plan.cpp):
//       `while (plan.bytes > budget)` made `>=` -> "FAIL: a set within its budget is left as stored";
//       `plan.fits = true` -> "FAIL: a plan fits exactly when it is within its budget";
//       the loop run to `budget / 2` -> "FAIL: no texture is halved once more than its budget needed";
//       the largest test `>` made `<` -> "FAIL: a texture is halved only while no shrinkable one is larger";
//       `plan.bytes -= ...` removed -> "FAIL: a plan's total is the sum of its shapes";
//       textureShape() keeping the block format when halved past its levels -> "FAIL: every shape
//       holds the bytes and format its halvings give"; the largest test alternating `>` and `>=` from
//       call to call -> "FAIL: planning the same set twice gives the same plan"; `>=` always ->
//       "FAIL: of two equal textures the first given is halved"; `more <= 3` made `more <= 1` ->
//       "FAIL: a block texture with one level is halved twice at once".
// COVERAGE-ASSERT: the plans that shrank something, that could not fit and that were within budget,
//       and the halved textures the two rules were applied to, are counted and each has a floor.
void planner()
{
    const Texture big = describe(TextureFormat::Rgba8, 256, 256, 3);
    const Texture small = describe(TextureFormat::Rgba8, 64, 64, 1);
    const Texture chain = describe(TextureFormat::Bc1, 128, 128, 2);
    const Texture single = describe(TextureFormat::Bc3, 64, 64, 1);
    const Texture odd = describe(TextureFormat::Rgba8, 5, 3, 1);
    const Texture mask = describe(TextureFormat::R8, 100, 60, 2);
    const Texture lone = describe(TextureFormat::Bc1, 64, 64, 1);
    const std::vector<std::vector<const Texture*>> sets = {
        {&big, &small, &chain, &single, &big}, {&lone}, {&mask, &odd}, {&single, &chain, &lone}};
    int shapeWrong = 0, sumWrong = 0, fitsWrong = 0, touched = 0, over = 0, notLargest = 0, unstable = 0;
    int shrunkPlans = 0, unfitPlans = 0, withinPlans = 0, halvedTextures = 0;
    for (std::size_t s = 0; s < sets.size(); ++s) {
        const auto& set = sets[s];
        for (const bool blocks : {true, false}) {
            std::uint64_t whole = 0;
            for (const Texture* texture : set) whole += ownShape(*texture, blocks, 0).bytes;
            for (const std::uint64_t budget : {whole + 1, whole, whole - 1, whole / 2, whole / 3, whole / 7, whole / 50,
                                               std::uint64_t(64), std::uint64_t(1), std::uint64_t(0)}) {
                const auto note = [&](const char* what) {
                    std::fprintf(stderr, "  set %zu, blocks %s, budget %llu of %llu: %s\n", s, blocks ? "sampled" : "decoded",
                                 (unsigned long long)budget, (unsigned long long)whole, what);
                };
                const BudgetPlan plan = planBudget(set, blocks, budget);
                if (plan.shapes.size() != set.size()) {
                    ++shapeWrong;
                    note("the plan does not hold one shape per texture");
                    continue;
                }
                std::uint64_t sum = 0;
                bool any = false;
                for (std::size_t i = 0; i < set.size(); ++i) {
                    const Own own = ownShape(*set[i], blocks, plan.shapes[i].halvings);
                    if (own.bytes != plan.shapes[i].bytes || own.format != plan.shapes[i].format) {
                        ++shapeWrong;
                        note("a shape's bytes or format are not what its halvings give");
                    }
                    sum += plan.shapes[i].bytes;
                    any = any || plan.shapes[i].halvings > 0;
                }
                if (sum != plan.bytes || plan.bytesBefore != whole) {
                    ++sumWrong;
                    note("the totals are not the sums");
                }
                if (plan.fits != (plan.bytes <= budget)) {
                    ++fitsWrong;
                    note("fits disagrees with the bytes held");
                }
                if (budget >= whole) {
                    ++withinPlans;
                    if (any || plan.bytes != whole || !plan.fits) {
                        ++touched;
                        note("a set within its budget was changed");
                    }
                }
                shrunkPlans += any;
                unfitPlans += !plan.fits;
                for (std::size_t i = 0; i < set.size(); ++i) {
                    if (plan.shapes[i].halvings == 0) continue;
                    ++halvedTextures;
                    const std::uint64_t before = bytesBeforeLastStep(*set[i], blocks, plan.shapes[i].halvings);
                    if (plan.bytes - plan.shapes[i].bytes + before <= budget) {
                        ++over;
                        note("a texture's last halving was not needed");
                    }
                    for (std::size_t j = 0; j < set.size(); ++j) {
                        if (j != i && canShrink(*set[j], blocks, plan.shapes[j].halvings) && plan.shapes[j].bytes > before) {
                            ++notLargest;
                            note("a texture was halved while a larger shrinkable one was left");
                        }
                    }
                }
                const BudgetPlan again = planBudget(set, blocks, budget);
                bool same = again.shapes.size() == plan.shapes.size() && again.bytes == plan.bytes;
                for (std::size_t i = 0; same && i < set.size(); ++i) same = again.shapes[i].halvings == plan.shapes[i].halvings;
                if (!same) {
                    ++unstable;
                    note("a second plan differs");
                }
            }
        }
    }
    check(shapeWrong == 0, "every shape holds the bytes and format its halvings give");
    check(sumWrong == 0, "a plan's total is the sum of its shapes");
    check(fitsWrong == 0, "a plan fits exactly when it is within its budget");
    check(touched == 0, "a set within its budget is left as stored");
    check(over == 0, "no texture is halved once more than its budget needed");
    check(notLargest == 0, "a texture is halved only while no shrinkable one is larger");
    check(unstable == 0, "planning the same set twice gives the same plan");
    const bool covered = shrunkPlans >= 40 && unfitPlans >= 16 && withinPlans == 16 && halvedTextures >= 100;
    check(covered, "enough plans shrank, failed to fit and stayed within budget for those rules to be judged");
    if (!covered) {
        std::fprintf(stderr, "  %d shrank, %d did not fit, %d within budget, %d halved textures\n", shrunkPlans, unfitPlans,
                     withinPlans, halvedTextures);
    }

    const Texture twin = describe(TextureFormat::Rgba8, 64, 64, 2);
    const Texture* twins[] = {&twin, &twin};
    const BudgetPlan first = planBudget(twins, true, 2 * (16384 + 4096) - 1);
    check(first.shapes.size() == 2 && first.fits && first.shapes[0].halvings == 1 && first.shapes[1].halvings == 0,
          "of two equal textures the first given is halved");

    // 64x64 in 16-byte blocks is 4096 bytes, and so is its decoded half (32x32x4): one halving saves nothing.
    const Texture* one[] = {&single};
    const BudgetPlan twice = planBudget(one, true, 4095);
    const bool twiceOk = twice.shapes.size() == 1 && twice.fits && twice.shapes[0].halvings == 2 &&
                         twice.shapes[0].format == TextureFormat::Rgba8 && twice.bytes == 16 * 16 * 4;
    check(twiceOk, "a block texture with one level is halved twice at once");
    if (!twiceOk && twice.shapes.size() == 1) {
        std::fprintf(stderr, "  halvings %u, %llu bytes, fits %d\n", twice.shapes[0].halvings, (unsigned long long)twice.bytes, twice.fits);
    }
}

// One halving of a `w` x `h` RGBA picture, as the budget's processor path holds it.
std::optional<std::vector<std::uint8_t>> halvedOnce(std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba)
{
    auto file = TextureFile::parse(rawTexture(0, 3, w, h, 1, rgba));
    if (!file) {
        check(false, "the texture reader accepts a raw RGBA picture of the documented layout");
        std::fprintf(stderr, "  %ux%u: %s\n", w, h, file.error().c_str());
        return std::nullopt;
    }
    auto level = heldLevel(*file, textureShape(file->texture(), true, 1), 0, 0);
    if (!level) {
        check(false, "a one-level picture halved once is produced");
        std::fprintf(stderr, "  %ux%u: %s\n", w, h, level.error().c_str());
        return std::nullopt;
    }
    return std::move(*level);
}

// GOAL: halving a picture on the processor counts every source pixel once, odd sides included, with
//       the mean rounded to nearest; an even-sided picture gives the bytes of a 2x2 box average.
// WHY-THIS-SHAPE: through heldLevel() on a parsed file, the only way in: halve() is private to
//       backend/daemon/we_compat/texture_plan.cpp. One lit pixel at each of the nine places of a 3x3,
//       since a single gradient can hide a dropped row behind a compensating column.
// CONTROL (control_batch.sh, we_render_cpu --phase halving,
//       backend/daemon/we_compat/texture_plan.cpp): span() returning only
//       its first pixel -> "FAIL: a 3x3 picture's one pixel counts each of its nine" and, as a second
//       run, "FAIL: a 5x1 picture halves to two pixels, the last counting three"; halve()'s
//       `(sum + count / 2) / count` made `sum / count` -> "FAIL: an even-sided picture halves to the
//       bytes of a 2x2 box average" and, as a second run, "FAIL: a 1x2 picture halves to the rounded
//       mean of its two". The 1x1 line has no control: heldLevel() never calls halve() on a 1x1.
void halving()
{
    int counted = 0;
    for (int lit = 0; lit < 9; ++lit) {
        std::vector<std::uint8_t> rgba(9 * 4, 0);
        for (int c = 0; c < 4; ++c) rgba[std::size_t(lit) * 4 + c] = 255;
        const auto out = halvedOnce(3, 3, rgba);
        if (!out) return;
        // 255 / 9 = 28.3.
        counted += *out == std::vector<std::uint8_t>{28, 28, 28, 28};
    }
    check(counted == 9, "a 3x3 picture's one pixel counts each of its nine");

    std::vector<std::uint8_t> gradient(9 * 4, 0);
    for (std::size_t i = 0; i < 9; ++i) {
        gradient[i * 4] = std::uint8_t(i * 28); // sum 1008, mean 112
        gradient[i * 4 + 3] = 255;
    }
    gradient[8 * 4 + 1] = 5; // 5/9 rounds up to 1
    gradient[4 * 4 + 2] = 4; // 4/9 rounds down to 0
    if (const auto out = halvedOnce(3, 3, gradient)) {
        check(*out == std::vector<std::uint8_t>{112, 1, 0, 255}, "a 3x3 picture's one pixel is the rounded mean of all nine");
    }

    std::vector<std::uint8_t> row(5 * 4, 0);
    const std::uint8_t reds[] = {10, 20, 30, 60, 90};
    for (std::size_t i = 0; i < 5; ++i) {
        row[i * 4] = reds[i];
        row[i * 4 + 3] = 255;
    }
    if (const auto out = halvedOnce(5, 1, row)) {
        check(*out == std::vector<std::uint8_t>{15, 0, 0, 255, 60, 0, 0, 255},
              "a 5x1 picture halves to two pixels, the last counting three");
    }
    if (const auto out = halvedOnce(1, 2, {1, 0, 0, 255, 2, 0, 0, 255})) {
        check(*out == std::vector<std::uint8_t>{2, 0, 0, 255}, "a 1x2 picture halves to the rounded mean of its two");
    }
    if (const auto out = halvedOnce(1, 1, {7, 8, 9, 10})) {
        check(*out == std::vector<std::uint8_t>{7, 8, 9, 10}, "a 1x1 picture stays as it is");
    }

    const std::vector<std::uint8_t> even = noise(6 * 4 * 4, 7);
    std::vector<std::uint8_t> box(3 * 2 * 4);
    for (std::size_t y = 0; y < 2; ++y) {
        for (std::size_t x = 0; x < 3; ++x) {
            for (std::size_t c = 0; c < 4; ++c) {
                const auto at = [&](std::size_t px, std::size_t py) { return unsigned(even[(py * 6 + px) * 4 + c]); };
                box[(y * 3 + x) * 4 + c] =
                    std::uint8_t((at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) / 4);
            }
        }
    }
    if (const auto out = halvedOnce(6, 4, even)) {
        check(*out == box, "an even-sided picture halves to the bytes of a 2x2 box average");
    }
}

struct BlockModes {
    int four = 0, three = 0, transparent = 0, fourThoughOrdered = 0, alphaEight = 0, alphaSix = 0;
};

// The block layouts as docs/phase4/spec_tex.md names them (565 endpoints with 2-bit indices and 1-bit
// transparency; 64 bits of explicit 4-bit alpha before the colour block; two 8-bit alpha endpoints
// with 3-bit indices before it), decoded in real numbers with no rounding. Written for this test.
std::vector<double> referenceBlocks(TextureFormat format, const std::vector<std::uint8_t>& blocks, std::uint32_t w,
                                    std::uint32_t h, BlockModes& seen)
{
    const std::size_t blockBytes = format == TextureFormat::Bc1 ? 8 : 16;
    const std::size_t across = (w + 3) / 4;
    std::vector<double> out(std::size_t(w) * h * 4, -1000.0);
    for (std::size_t by = 0; by < (h + 3) / 4; ++by) {
        for (std::size_t bx = 0; bx < across; ++bx) {
            const std::uint8_t* b = blocks.data() + (by * across + bx) * blockBytes;
            const std::uint8_t* c = format == TextureFormat::Bc1 ? b : b + 8;
            const unsigned e0 = c[0] + 256u * c[1];
            const unsigned e1 = c[2] + 256u * c[3];
            const auto rgb = [](unsigned e) {
                return std::array<double, 3>{(e / 2048 % 32) * 255.0 / 31, (e / 32 % 64) * 255.0 / 63, (e % 32) * 255.0 / 31};
            };
            const auto p0 = rgb(e0), p1 = rgb(e1);
            // Only the colour-only layout has a three-colour mode with a transparent fourth entry.
            const bool four = format != TextureFormat::Bc1 || e0 > e1;
            (four ? seen.four : seen.three) += format == TextureFormat::Bc1;
            seen.fourThoughOrdered += format != TextureFormat::Bc1 && e0 <= e1;
            double colours[4][4];
            for (int k = 0; k < 3; ++k) {
                colours[0][k] = p0[k];
                colours[1][k] = p1[k];
                colours[2][k] = four ? (2 * p0[k] + p1[k]) / 3 : (p0[k] + p1[k]) / 2;
                colours[3][k] = four ? (p0[k] + 2 * p1[k]) / 3 : 0;
            }
            for (int k = 0; k < 4; ++k) colours[k][3] = 255;
            if (!four) colours[3][3] = 0;
            double alphas[8] = {};
            if (format == TextureFormat::Bc3) {
                const double a0 = b[0], a1 = b[1];
                alphas[0] = a0;
                alphas[1] = a1;
                if (b[0] > b[1]) {
                    ++seen.alphaEight;
                    for (int k = 2; k < 8; ++k) alphas[k] = ((8 - k) * a0 + (k - 1) * a1) / 7;
                } else {
                    ++seen.alphaSix;
                    for (int k = 2; k < 6; ++k) alphas[k] = ((6 - k) * a0 + (k - 1) * a1) / 5;
                    alphas[6] = 0;
                    alphas[7] = 255;
                }
            }
            for (std::size_t py = 0; py < 4; ++py) {
                for (std::size_t px = 0; px < 4; ++px) {
                    const std::size_t x = bx * 4 + px, y = by * 4 + py;
                    if (x >= w || y >= h) continue;
                    const std::size_t index = py * 4 + px;
                    const unsigned pick = (c[4 + py] >> (2 * px)) % 4;
                    double* pixel = out.data() + (y * w + x) * 4;
                    for (int k = 0; k < 4; ++k) pixel[k] = colours[pick][k];
                    seen.transparent += !four && pick == 3;
                    if (format == TextureFormat::Bc2) {
                        const unsigned nibble = index % 2 ? b[index / 2] / 16u : b[index / 2] % 16u;
                        pixel[3] = nibble * 255.0 / 15;
                    } else if (format == TextureFormat::Bc3) {
                        std::uint64_t bits = 0;
                        for (int k = 5; k >= 0; --k) bits = bits * 256 + b[2 + k];
                        pixel[3] = alphas[(bits >> (3 * index)) % 8];
                    }
                }
            }
        }
    }
    return out;
}

// How many bytes of `got` are more than one step from the reference; -1 if the sizes differ.
int blockMismatches(const std::vector<std::uint8_t>& got, const std::vector<double>& want, int& compared)
{
    if (got.size() != want.size()) return -1;
    int wrong = 0;
    for (std::size_t i = 0; i < got.size(); ++i) {
        ++compared;
        wrong += std::abs(double(got[i]) - want[i]) > 1.0;
    }
    return wrong;
}

// GOAL: decodeBlocks (backend/daemon/we_compat/texture_plan.cpp) gives, for BC1, BC2 and BC3 pictures
//       of whole and of partial blocks, the pixels the layouts in spec_tex.md define; and a block
//       texture planned for a device that cannot sample blocks is held as that decoded picture.
// WHY-THIS-SHAPE: against a decoder written here in real numbers, each byte within one step: the
//       layouts fix which endpoints and weights a pixel takes, not how a third is rounded, so an
//       exact-byte comparison would grade production's rounding against itself. Random blocks rather
//       than a few hand-made ones, because both colour modes, the transparent entry and both alpha
//       modes must all occur; that they did is counted.
// CONTROL (control_batch.sh, we_render_cpu --phase blockDecode,
//       backend/daemon/we_compat/texture_plan.cpp): the transparent
//       entry's alpha made 255 -> "FAIL: BC1 pictures of whole blocks decode as their layout says";
//       BC2's nibble order swapped -> "FAIL: BC2 pictures of whole blocks ..."; BC3's 3-bit indices
//       read from the far end -> "FAIL: BC3 pictures of whole blocks ..."; the three-colour mode let
//       into BC2/BC3 (`!oneBitAlpha ||` removed) -> the BC3 line again; `across` made width / 4 ->
//       "FAIL: BC1 pictures with sides that are not multiples of four ..."; heldLevel()'s decode of
//       a block level skipped -> "FAIL: a block texture for a device that cannot sample blocks is
//       held decoded".
// COVERAGE-ASSERT: the modes met by the reference and the bytes compared are counted and asserted.
void blockDecode()
{
    struct Format {
        TextureFormat format;
        const char* name;
        std::uint32_t number;
    };
    const Format formats[] = {{TextureFormat::Bc1, "BC1", 7}, {TextureFormat::Bc2, "BC2", 6}, {TextureFormat::Bc3, "BC3", 4}};
    const std::array<std::uint32_t, 2> wholeSizes[] = {{4, 4}, {8, 8}, {16, 12}};
    const std::array<std::uint32_t, 2> partSizes[] = {{1, 1}, {5, 7}, {13, 6}, {3, 9}};
    BlockModes seen;
    int compared = 0;
    std::uint32_t seed = 1;
    for (const Format& f : formats) {
        const auto wrongIn = [&](std::span<const std::array<std::uint32_t, 2>> sizes) {
            int wrong = 0;
            for (const auto& [w, h] : sizes) {
                const auto blocks = noise(std::size_t(ownBytes(f.format, w, h)), seed++);
                const int here = blockMismatches(decodeBlocks(f.format, blocks, w, h), referenceBlocks(f.format, blocks, w, h, seen), compared);
                if (here != 0) std::fprintf(stderr, "  %s %ux%u: %d bytes differ from the reference (-1: wrong size)\n", f.name, w, h, here);
                wrong += here != 0;
            }
            return wrong;
        };
        check(wrongIn(wholeSizes) == 0, std::format("{} pictures of whole blocks decode as their layout says", f.name).c_str());
        check(wrongIn(partSizes) == 0,
              std::format("{} pictures with sides that are not multiples of four decode as their layout says", f.name).c_str());

        const auto blocks = noise(std::size_t(ownBytes(f.format, 5, 7)), seed++);
        auto file = TextureFile::parse(rawTexture(f.number, 3, 5, 7, 1, blocks));
        check(file.has_value(), std::format("the texture reader accepts a {} picture of the documented layout", f.name).c_str());
        if (!file) continue;
        const auto decoded = heldLevel(*file, textureShape(file->texture(), false, 0), 0, 0);
        const auto native = heldLevel(*file, textureShape(file->texture(), true, 0), 0, 0);
        if (f.format == TextureFormat::Bc1) {
            check(decoded && blockMismatches(*decoded, referenceBlocks(f.format, blocks, 5, 7, seen), compared) == 0,
                  "a block texture for a device that cannot sample blocks is held decoded");
            check(native && *native == blocks, "a block texture for a device that samples blocks is held as stored");
        }
    }
    const bool covered = seen.four >= 5 && seen.three >= 5 && seen.transparent >= 20 && seen.fourThoughOrdered >= 5 &&
                         seen.alphaEight >= 5 && seen.alphaSix >= 5 && compared >= 3 * 4 * (16 + 64 + 192 + 1 + 35 + 78 + 27);
    check(covered, "both colour modes, transparent pixels and both alpha modes were among the blocks compared");
    if (!covered) {
        std::fprintf(stderr, "  four %d, three %d, transparent %d, ordered-but-four %d, alpha eight %d, six %d, bytes %d\n", seen.four,
                     seen.three, seen.transparent, seen.fourThoughOrdered, seen.alphaEight, seen.alphaSix, compared);
    }
}

Setting setting(const char* name, Setting::Type type, Setting::Value value)
{
    Setting made;
    made.name = name;
    made.type = type;
    made.value = std::move(value);
    return made;
}

// GOAL: the still-value rules of backend/daemon/we_compat/scene_values.cpp, one line each; see the
//       messages. Bound-and-animated takes the animation (the user's decision), not the setting.
// WHY-THIS-SHAPE: fields built here and given to stillValue() directly; through a drawn scene each
//       rule would be one value among many inside a shader, and a wrong one could still draw the
//       expected pixel. Every expected value differs from both the written one and the other source's,
//       so "took the wrong source" cannot pass.
// CONTROL (control_batch.sh, we_render_cpu --phase stillValues,
//       backend/daemon/we_compat/scene_values.cpp): still()'s last
//       `return written` made zeros -> "FAIL: a fixed value is the value written"; bound() always
//       nothing -> "FAIL: a bound value takes its setting"; fitted()'s one-fills-all line removed ->
//       "FAIL: a slider bound to a constant written as three numbers fills all three"; `anyCount &&`
//       made false -> "FAIL: a constant written as one number takes the three a colour gives";
//       still() returning the written value when a binding's numbers do not suit -> "FAIL: an outer
//       binding with the wrong number count passes to the inner binding"; the checkbox test made
//       `*on` -> "FAIL: a checkbox condition holds exactly when the checkbox matches"; the combo test
//       made `!=` -> "FAIL: a combo condition holds exactly on its value"; a text setting's numbers
//       not read -> "FAIL: a text setting \"1, 0, 0\" binds a three-number field"; still() returning
//       the written value when a binding gives nothing -> "FAIL: a text setting \"1,,0\" is refused
//       and passes inward"; front() made back() -> "FAIL: an animated value starts at its first
//       keyframe"; the relative sum dropped -> "FAIL: a relative animation adds its first keyframe";
//       BoundAndAnimated resolved through its binding -> "FAIL: a bound and animated value takes
//       the animation".
void stillValues()
{
    const Setting settings[] = {
        setting("strength", Setting::Type::Slider, 0.25),
        setting("tint", Setting::Type::Color, Setting::Rgb{0.1, 0.2, 0.3}),
        setting("on", Setting::Type::Bool, true),
        setting("off", Setting::Type::Bool, false),
        setting("mode", Setting::Type::Combo, std::string("b")),
        setting("triple", Setting::Type::TextInput, std::string("1, 0, 0")),
        setting("broken", Setting::Type::TextInput, std::string("1,,0")),
    };
    const auto bind = [](const char* name) { return Binding{name, {}}; };
    const auto when = [](const char* name, const char* condition) { return Binding{name, std::string(condition)}; };
    const std::vector<FieldLayer> inner = {FieldLayer{bind("strength"), {}}};

    check(stillValue(Field<double>{0.75, Fixed{}}, settings) == 0.75 &&
              stillValue(Field<Vec3>{{1, 2, 3}, Fixed{}}, settings) == Vec3{1, 2, 3},
          "a fixed value is the value written");
    check(stillValue(Field<double>{0.75, bind("strength")}, settings) == 0.25, "a bound value takes its setting");
    check(stillValue(Field<Constant>{{1, 2, 3}, bind("strength")}, settings) == Constant{0.25, 0.25, 0.25},
          "a slider bound to a constant written as three numbers fills all three");
    check(stillValue(Field<Constant>{{9}, bind("tint")}, settings) == Constant{0.1, 0.2, 0.3},
          "a constant written as one number takes the three a colour gives");
    check(stillValue(Field<Vec2>{{7, 8}, bind("tint"), {}, inner}, settings) == Vec2{0.25, 0.25} &&
              stillValue(Field<Vec2>{{7, 8}, bind("tint")}, settings) == Vec2{7, 8},
          "an outer binding with the wrong number count passes to the inner binding");
    const auto flag = [&](bool written, const char* name, const char* condition) {
        return stillValue(Field<bool>{written, when(name, condition)}, settings);
    };
    check(flag(false, "on", "true") && !flag(true, "on", "false") && !flag(true, "off", "true") && flag(false, "off", "false"),
          "a checkbox condition holds exactly when the checkbox matches");
    check(flag(false, "mode", "b") && !flag(true, "mode", "a"), "a combo condition holds exactly on its value");
    check(stillValue(Field<Vec3>{{9, 9, 9}, bind("triple")}, settings) == Vec3{1, 0, 0},
          "a text setting \"1, 0, 0\" binds a three-number field");
    check(stillValue(Field<Vec3>{{9, 9, 9}, bind("broken"), {}, inner}, settings) == Vec3{0.25, 0.25, 0.25} &&
              stillValue(Field<Vec3>{{9, 9, 9}, bind("broken")}, settings) == Vec3{9, 9, 9},
          "a text setting \"1,,0\" is refused and passes inward");

    Animation animation;
    animation.channels = {{Keyframe{0, 3.0}, Keyframe{10, 5.0}}};
    check(stillValue(Field<double>{1.0, animation}, settings) == 3.0, "an animated value starts at its first keyframe");
    Animation relative = animation;
    relative.relative = true;
    check(stillValue(Field<double>{1.0, relative}, settings) == 4.0, "a relative animation adds its first keyframe");
    check(stillValue(Field<double>{1.0, BoundAndAnimated{bind("strength"), animation}}, settings) == 3.0,
          "a bound and animated value takes the animation");
}

// What notDrawn() lists for a scene with no objects whose "general" also holds `members`; nothing if
// the scene reader refuses it, with its reason in `why`.
std::optional<std::vector<NotDrawn>> listedFor(const std::string& members, std::string* why = nullptr)
{
    const auto files = sceneFiles(R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
        "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50})" +
                                  members + R"(}, "objects": []})");
    if (!files) return std::nullopt;
    const auto scene = readScene(*files, "scene.json");
    if (!scene) {
        if (why) *why = scene.error();
        return std::nullopt;
    }
    return notDrawn(*scene);
}

bool lists(const std::optional<std::vector<NotDrawn>>& items, NotDrawn::Kind kind)
{
    return items && std::ranges::any_of(*items, [kind](const NotDrawn& item) { return item.kind == kind; });
}

// GOAL: partlySupported() (backend/daemon/we_compat/scene.cpp) names every kind with its own noun, one
//       and many, joins mixed kinds as "a, b and c", and names bloom and HDR without a count; and
//       notDrawn() lists bloom and HDR unless written plainly off, also when the value is unreadable,
//       which never refuses the scene, while a malformed clearenabled still does.
// WHY-THIS-SHAPE: the sentences are compared whole against text written here, since a count or a
//       joining word in the wrong place is exactly what could be wrong. That a kind WITHOUT a noun
//       cannot ship is a build check, not one made here: noun()'s switch has no default and the
//       library builds with -Werror=switch; seen once, by removing a case (the build failed).
// CONTROL (control_batch.sh, we_render_cpu --phase notDrawnText,
//       backend/daemon/we_compat/scene.cpp): "3D models" made "3D
//       model" -> "FAIL: two of kind 3 are counted with their plural noun"; the " and "/", " choice
//       swapped -> "FAIL: mixed kinds are joined with commas and a final and"; bloom given a plural
//       -> "FAIL: bloom and HDR are named without a count"; notDrawn()'s `if (!plainlyOff)` made
//       always -> "FAIL: bloom and HDR written plainly off are not listed"; its Fixed test removed
//       -> "FAIL: bloom bound to a setting is listed though written off"; the reader's unreadable
//       bloom taken as off -> "FAIL: a scene whose bloom is written as \"yes\" lists it as not
//       drawn"; taken as a refusal -> "FAIL: a scene whose bloom is written as \"yes\" still loads";
//       clearenabled's refusal dropped -> "FAIL: a malformed clearenabled still refuses the scene".
void notDrawnText()
{
    using Kind = NotDrawn::Kind;
    struct Noun {
        Kind kind;
        const char* one;
        const char* many;
    };
    const Noun nouns[] = {{Kind::Particles, "particle system", "particle systems"},
                          {Kind::Text, "text layer", "text layers"},
                          {Kind::Sound, "sound", "sounds"},
                          {Kind::Mesh, "3D model", "3D models"},
                          {Kind::Effect, "effect", "effects"},
                          {Kind::Script, "script", "scripts"},
                          {Kind::Puppet, "puppet animation", "puppet animations"},
                          {Kind::Unknown, "object of an unknown kind", "objects of an unknown kind"},
                          {Kind::Layer, "image layer", "image layers"}};
    const auto item = [](Kind kind) { return NotDrawn{kind, std::nullopt, {}}; };
    for (const Noun& noun : nouns) {
        check(partlySupported({item(noun.kind)}) == std::format("partly supported: 1 {} not drawn yet", noun.one),
              std::format("one of kind {} is counted with its noun", int(noun.kind)).c_str());
        check(partlySupported({item(noun.kind), item(noun.kind)}) == std::format("partly supported: 2 {} not drawn yet", noun.many),
              std::format("two of kind {} are counted with their plural noun", int(noun.kind)).c_str());
    }
    check(partlySupported({}).empty(), "nothing left out gives no sentence");
    const std::string mixed = partlySupported({item(Kind::Sound), item(Kind::Particles), item(Kind::Effect), item(Kind::Particles)});
    check(mixed == "partly supported: 2 particle systems, 1 sound and 1 effect not drawn yet" &&
              partlySupported({item(Kind::Script), item(Kind::Text)}) == "partly supported: 1 text layer and 1 script not drawn yet",
          "mixed kinds are joined with commas and a final and");
    if (mixed.find("1 sound and 1 effect") == std::string::npos) std::fprintf(stderr, "  got: %s\n", mixed.c_str());
    const std::string wide = partlySupported({item(Kind::Hdr), item(Kind::Bloom), item(Kind::Bloom), item(Kind::Sound)});
    check(wide == "partly supported: 1 sound, bloom and HDR not drawn yet", "bloom and HDR are named without a count");
    if (wide != "partly supported: 1 sound, bloom and HDR not drawn yet") std::fprintf(stderr, "  got: %s\n", wide.c_str());

    const auto off = listedFor(R"(, "bloom": false, "hdr": false)");
    check(off.has_value(), "a scene with bloom and HDR written off loads");
    check(off && !lists(off, Kind::Bloom) && !lists(off, Kind::Hdr), "bloom and HDR written plainly off are not listed");
    const auto on = listedFor(R"(, "bloom": true, "hdr": true)");
    check(lists(on, Kind::Bloom) && lists(on, Kind::Hdr) && partlySupported(*on) == "partly supported: bloom and HDR not drawn yet",
          "bloom and HDR written on are listed, and alone make the sentence");
    const auto bound = listedFor(R"(, "bloom": {"user": "glow", "value": false}, "hdr": false)");
    check(lists(bound, Kind::Bloom) && !lists(bound, Kind::Hdr), "bloom bound to a setting is listed though written off");
    for (const char* key : {"bloom", "hdr"}) {
        const Kind kind = std::string_view(key) == "bloom" ? Kind::Bloom : Kind::Hdr;
        for (const char* form : {"3", R"("yes")", R"({"bogus": 1})"}) {
            std::string why;
            const auto unreadable = listedFor(std::format(R"(, "{}": {})", key, form), &why);
            check(unreadable.has_value(), std::format("a scene whose {} is written as {} still loads", key, form).c_str());
            if (!unreadable) std::fprintf(stderr, "  %s\n", why.c_str());
            check(lists(unreadable, kind), std::format("a scene whose {} is written as {} lists it as not drawn", key, form).c_str());
        }
    }
    std::string why;
    const auto malformed = listedFor(R"(, "clearenabled": [1, 2])", &why);
    const bool refused = !malformed && why.find("clearenabled") != std::string::npos;
    check(refused, "a malformed clearenabled still refuses the scene");
    if (!refused) std::fprintf(stderr, "  %s\n", malformed ? "the scene loaded" : why.c_str());
}

// GOAL: a block texture the GPU samples itself shows the pixels the processor decoder gives, so a
//       device without block sampling (which uploads the decoder's output) would draw the same.
// WHY-THIS-SHAPE: the nearest comparison possible: no device here lacks textureCompressionBC and
//       nothing but a production hook could turn it off, so the decoded upload itself is not drawn.
//       Within 3 of 255: drivers round a block's two mixed colours differently.
// CONTROL (control_batch.sh, we_render --phase blockTexture):
//       backend/daemon/we_compat/texture_plan.cpp, decodeBlocks() reading its colour indices transposed -> "FAIL: a block
//       texture the GPU samples itself shows the pixels the processor decoder gives".
void blockTexture()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    if (!g->device.textureCompressionBC()) {
        wallpaperx::testing::notVerified("the GPU's own block decoding against the processor's",
                                         "this device does not sample block textures, so both would be the processor's");
        return;
    }
    // Red and blue endpoints, four-colour mode; rows of indices 3 2 1 0 / 0 1 2 3 / 3 3 0 0 / 1 2 1 2.
    const std::vector<std::uint8_t> block{0x00, 0xf8, 0x1f, 0x00, 0x1b, 0xe4, 0x0f, 0x99};
    Files extra = {{"materials/bc.tex", rawTexture(7, 3, 4, 4, 1, block)}};
    addLayerKind(extra, "bc", R"("shader": "plain", "blending": "translucent", "textures": ["bc"])");
    const auto drawn = draw(sceneJson(R"({"id": 1, "image": "models/bc.json", "origin": "50 25 0", "size": "40 40"})"), 200, 100,
                            {.extra = extra});
    if (!drawn) return;
    const auto decoded = decodeBlocks(TextureFormat::Bc1, block, 4, 4);
    if (decoded.size() != 64) {
        check(false, "a 4x4 block decodes to 64 bytes");
        return;
    }
    int same = 0;
    for (std::uint32_t ty = 0; ty < 4; ++ty) {
        for (std::uint32_t tx = 0; tx < 4; ++tx) {
            const std::uint8_t* p = decoded.data() + (ty * 4 + tx) * 4;
            // The layer covers target x 60..140, y 10..90: 20 pixels a texel.
            const Rgba got = drawn->at(70 + 20 * tx, 20 + 20 * ty);
            if (near(got, {p[0], p[1], p[2], p[3]})) {
                ++same;
            } else {
                std::fprintf(stderr, "  texel (%u, %u): drawn %d %d %d %d, decoded %d %d %d %d\n", tx, ty, got.r, got.g, got.b, got.a,
                             p[0], p[1], p[2], p[3]);
            }
        }
    }
    check(same == 16, "a block texture the GPU samples itself shows the pixels the processor decoder gives");
}

// GOAL: a layer whose texture is a volume is refused by name and the rest of the scene draws. This is
//       the one kind of file the texture reader accepts whose level holds more bytes than width x
//       height gives, so it is what keeps the upload's "decodes level N to X bytes, not Y" refusal
//       (P4.128) from being reachable.
// WHY-THIS-SHAPE: P4.128 itself has no file that reaches it: TextureFile::parse() refuses a raw level
//       whose stored or expanded size is not its format's, decode() returns exactly that many bytes or
//       an error, and the planner sizes halved levels by the same halving heldLevel() applies. So the
//       check is on the guard, and its control is what shows the P4.128 refusal working.
// CONTROL (control_batch.sh, we_render --phase volumeTexture):
//       backend/daemon/we_render/scene_renderer.cpp, the `if (texture.volume()) return std::unexpected(...)` line removed ->
//       "FAIL: volumeTexture: unexpected exception: SceneRenderer: the texture ... decodes level 0 to
//       32 bytes, not 16"; the refusal's text made "its texture is of a kind not drawn" -> "FAIL: a
//       layer whose texture is a volume is refused naming the texture".
void volumeTexture()
{
    std::vector<std::uint8_t> yellow;
    for (int i = 0; i < 8; ++i) yellow.insert(yellow.end(), {255, 255, 0, 255});
    Files extra = {{"materials/vol.tex", rawTexture(0, 0x43, 2, 2, 2, yellow)}};
    addLayerKind(extra, "vol", R"("shader": "plain", "blending": "translucent", "textures": ["vol"])");
    const auto drawn = draw(sceneJson(R"(
        {"id": 1, "image": "models/vol.json", "origin": "25 25 0", "size": "20 20"},
        {"id": 2, "image": "models/yellow.json", "origin": "75 25 0", "size": "20 20"})"),
                            200, 100, {.extra = extra});
    if (!drawn) return;
    const std::string reason = drawn->refusal(1).value_or("(not refused)");
    const bool named = reason.find("vol") != std::string::npos && reason.find("volume") != std::string::npos;
    check(named && drawn->refusals() == 1, "a layer whose texture is a volume is refused naming the texture");
    if (!named) std::fprintf(stderr, "  layer 1: %s\n", reason.c_str());
    checkPixel(*drawn, 50, 50, kClear, "the layer with a volume texture draws nothing");
    checkPixel(*drawn, 150, 50, kYellow, "the layer after it is drawn");
}

// CONTROL (test side): set to 71 with 70 scenes present -> "FAIL: at least the 70 scenes this library
//       held are found"; set back.
constexpr int kRealSceneFloor = 70;

// GOAL: every one of the user's scenes (at least the 70 the library held) is read, built and drawn to
//       a picture, with no scene and no image layer refused.
void realItems()
{
    const char* root = std::getenv("WALLPAPERX_TEST_STEAMAPPS");
    const fs::path workshop = root ? fs::path(root) / "workshop/content/431960" : fs::path();
    const fs::path assets = root ? fs::path(root) / "common/wallpaper_engine/assets" : fs::path();
    std::error_code ec;
    if (!root || !*root || !fs::is_directory(workshop, ec) || !fs::is_directory(assets, ec)) {
        wallpaperx::testing::notVerified("the real-item phase",
                                         "WALLPAPERX_TEST_STEAMAPPS names no steamapps folder with Wallpaper Engine items");
        return;
    }
    // Opened once and checked: SceneFiles reads an empty descriptor as "no install", which would turn
    // the test's failed open into layers the renderer refuses.
    const int assetsRaw = ::open(assets.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (assetsRaw < 0) {
        harnessFailure(assets.string() + " could not be opened by the test: " + std::strerror(errno));
        return;
    }
    const UniqueFd assetsFd(assetsRaw);
    Gpu* g = gpu();
    if (g == nullptr) return;
    int scenes = 0;
    int refused = 0;
    int refusedLayers = 0;
    int flat = 0;
    // Its own error code: a walk that ends early must not look like a walk that finished.
    std::error_code walkEc;
    for (fs::directory_iterator it(workshop, walkEc), end; !walkEc && it != end; it.increment(walkEc)) {
        for (const char* stem : {"scene", "gifscene"}) {
            const fs::path pkg = it->path() / (std::string(stem) + ".pkg");
            std::error_code statEc;
            if (!fs::is_regular_file(pkg, statEc)) {
                if (statEc && statEc != std::errc::no_such_file_or_directory && statEc != std::errc::not_a_directory) {
                    harnessFailure(pkg.string() + " could not be examined: " + statEc.message());
                }
                continue;
            }
            const int raw = ::open(pkg.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
            const int assetsCopy = raw < 0 ? -1 : ::fcntl(assetsFd.get(), F_DUPFD_CLOEXEC, 0);
            if (raw < 0 || assetsCopy < 0) {
                harnessFailure(pkg.string() + " could not be opened by the test: " + std::strerror(errno));
                if (raw >= 0) ::close(raw);
                continue;
            }
            // From here on the package is the user's and every refusal is production's: reading the
            // scene is part of drawing it.
            ++scenes;
            auto package = Package::open(UniqueFd(raw));
            if (!package) {
                ++refused;
                ::close(assetsCopy);
                std::fprintf(stderr, "  %s refused: the package does not open: %s\n", pkg.c_str(), package.error().c_str());
                continue;
            }
            const SceneFiles files(std::move(*package), UniqueFd(assetsCopy));
            const auto scene = readScene(files, std::string(stem) + ".json");
            if (!scene) {
                ++refused;
                std::fprintf(stderr, "  %s refused: the scene is not read: %s\n", pkg.c_str(), scene.error().c_str());
                continue;
            }
            try {
                SceneRenderer renderer(g->device, *scene, files, *g->compiler, {});
                const auto pixels = wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, 640, 360);
                g->targets.destroy(0);
                bool oneColour = pixels.size() >= 4;
                for (std::size_t at = 4; oneColour && at + 4 <= pixels.size(); at += 4) {
                    oneColour = std::equal(pixels.begin(), pixels.begin() + 4, pixels.begin() + std::ptrdiff_t(at));
                }
                if (oneColour || pixels.size() != 640u * 360u * 4u) {
                    ++flat;
                    std::fprintf(stderr, "  %s: the frame is one flat colour or the wrong size (%zu bytes)\n", pkg.c_str(), pixels.size());
                }
                for (const NotDrawn& item : renderer.notDrawn()) {
                    if (item.kind != NotDrawn::Kind::Layer) continue;
                    ++refusedLayers;
                    std::fprintf(stderr, "  %s: layer %lld refused: %s\n", pkg.c_str(), (long long)item.object.value_or(-1),
                                 item.what.c_str());
                }
            } catch (const std::exception& e) {
                ++refused;
                std::fprintf(stderr, "  %s refused: %s\n", pkg.c_str(), e.what());
                if (g->targets.has(0)) g->targets.destroy(0);
            }
        }
    }
    std::printf("we_render_test: real items: %d scenes, %d refused, %d layers refused, %d drawn as one flat colour\n", scenes,
                refused, refusedLayers, flat);
    std::fflush(stdout);
    if (walkEc) {
        harnessFailure("could not list " + workshop.string() + " to its end: " + walkEc.message());
        return;
    }
    if (scenes == 0) {
        wallpaperx::testing::notVerified("the real-item phase", "the steamapps folder holds no scene packages");
        return;
    }
    // CONTROL (all four, control_run.sh on the working tree, we_render_real_items): backend/daemon/
    //       we_render/scene_renderer.cpp -- canvas() throwing for every scene -> "every real scene
    //       draws"; unsupported() refusing every program -> "no real scene's image layer is refused";
    //       record()'s vkCmdDraw removed -> "every real scene draws a picture"; and
    //       backend/daemon/we_compat/scene.cpp, readScene refusing a scene with over 40 objects ->
    //       "every real scene draws" with "the scene is not read" lines, not a harness fault.
    check(refused == 0, "every real scene draws");
    check(refusedLayers == 0, "no real scene's image layer is refused");
    // WHY-THIS-SHAPE: read back, since "did not throw" is all a submitted frame says otherwise. A scene
    //       that really is one colour would fail this; the package is named above so it can be judged.
    check(flat == 0, "every real scene draws a picture, not one flat colour");
    // The floor: this library held 70 scenes when the drawing was accepted, all drawn. Fewer found
    // means the walk or the readers lost some, which the counts above cannot show.
    check(scenes >= kRealSceneFloor, "at least the 70 scenes this library held are found");
}

} // namespace

namespace {
template <typename Fn> Fn realSymbol(const char* name)
{
    const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
    if (real == nullptr) harnessFailure(std::string("cannot resolve the Vulkan loader's ") + name);
    return real;
}
} // namespace

// Defined here so they win the link over the Vulkan loader's: production's calls land on these, which
// answer as a phase asked or pass the call on.
extern "C" VkResult vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info,
                                         const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
    using Fn = VkResult (*)(VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule*);
    static const Fn real = realSymbol<Fn>("vkCreateShaderModule");
    ++g_shaderModuleCalls;
    // No driver is handed a module of no words: some crash on one.
    if (real == nullptr || info == nullptr || info->codeSize == 0) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_failShaderModule != VK_SUCCESS) {
        ++g_failuresInjected;
        return g_failShaderModule;
    }
    return real(device, info, allocator, module);
}

extern "C" VkResult vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                              const VkGraphicsPipelineCreateInfo* infos,
                                              const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
    using Fn = VkResult (*)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*,
                            const VkAllocationCallbacks*, VkPipeline*);
    static const Fn real = realSymbol<Fn>("vkCreateGraphicsPipelines");
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_failPipelines != VK_SUCCESS) {
        ++g_failuresInjected;
        for (uint32_t i = 0; i < count; ++i) pipelines[i] = VK_NULL_HANDLE;
        return g_failPipelines;
    }
    return real(device, cache, count, infos, allocator, pipelines);
}

// No argument: the synthetic phases on the device. "cpu": the parts that need none. "real-items": the
// user's items alone.
int main(int argc, char** argv)
{
    wallpaperx::testing::g_testName = "we_render_test";
    using Phase = std::pair<const char*, void (*)()>;
    const std::vector<Phase> gpuPhases = {
        {"placement", placement},     {"alignments", alignments},     {"alpha", alpha},           {"blendMode", blendMode},
        {"frameReads", frameReads},   {"slots", slots},               {"refusals", refusals},     {"replacedSize", replacedSize},
        {"transforms", transforms},   {"resize", resize},             {"shaderModule", shaderModule},
        {"exhaustion", exhaustion},   {"identity", identity},         {"comboKeys", comboKeys},
        {"blockTexture", blockTexture}, {"volumeTexture", volumeTexture}};
    const std::vector<Phase> cpuPhases = {{"budget", budget},           {"blocks", blocks},           {"values", values},
                                          {"planner", planner},         {"halving", halving},         {"blockDecode", blockDecode},
                                          {"stillValues", stillValues}, {"notDrawnText", notDrawnText}};
    const std::vector<Phase> real = {{"realItems", realItems}};
    const std::string_view mode = argc > 1 ? argv[1] : "";
    // CONTROL (test side): run with the argument "real_items" -> "FAIL (harness): unknown mode", exit 1
    //       and no phase run; before, the synthetic phases ran and the run passed.
    const std::vector<Phase>* phases = argc <= 1                          ? &gpuPhases
                                       : argc == 2 && mode == "cpu"        ? &cpuPhases
                                       : argc == 2 && mode == "real-items" ? &real
                                                                           : nullptr;
    if (phases == nullptr) {
        harnessFailure("unknown mode '" + std::string(mode) + "'; expected no argument, 'cpu' or 'real-items'; no phase was run");
    } else if (scratchDir().empty()) {
        harnessFailure("could not make a scratch folder under the temporary directory; no phase was run");
    } else {
        for (const auto& [name, run] : *phases) {
            if (phaseSelected(name)) guardedPhase(name, run);
        }
        // GOAL: nothing the phases drew raised a Vulkan validation message; a layer that is installed
        //       but did not load is a failure, and a host without the layer still reports its pixels.
        // WHY-THIS-SHAPE: the shared ValidationGrade, not a count read here: a hand-written "layer not
        //       active -> not verified" turned every passing pixel check into a ctest skip. Only when a
        //       phase made the device, so a run that drew nothing makes none.
        // CONTROL: backend/daemon/we_render/scene_renderer.cpp, record(): the frame copy left in
        //       TRANSFER_DST_OPTIMAL by the `after` barrier, so it is sampled in the wrong layout ->
        //       "FAIL: the drawing raised no Vulkan validation message", --phase blendMode.
        if (g_gpuMade) {
            int validationFailures = 0;
            int ungraded = 0;
            {
                wallpaperx::testing::ValidationGrade grade("we_render_test", validationFailures);
                grade.reportUngradedTo(ungraded);
                grade.adopt(gpu()->device.validationCounter(), gpu()->device.validationLayerActive());
            }
            check(validationFailures == 0, "the drawing raised no Vulkan validation message");
            if (ungraded > 0) {
                std::printf("we_render_test: the validation grade could not be made; the phases themselves are still judged\n");
            }
        }
        std::error_code ec;
        fs::remove_all(scratchDir(), ec);
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in we_render_test's own fixtures or the host's files, not in the code under test")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
