// SPDX-License-Identifier: GPL-2.0-or-later

// The Wallpaper Engine scene drawing (backend/daemon/we_render/) on scenes, shaders and textures
// written here, drawn offscreen and read back pixel by pixel, still, over time and as settings
// change; the field values, texture budget and block decoder it relies on
// (backend/daemon/we_compat/scene_values.*, texture_plan.*); and, with "real-items", every scene
// under WALLPAPERX_TEST_STEAMAPPS.

#include "daemon/we_render/scene_renderer.h"
#include "daemon/we_compat/scene_values.h"
#include "tests/test_phase.h"
#include "wallpaper_manifest.h"
#include "we_project.h"
#include "tests/test_report.h"

#include "support/gpu_readback.h"
#include "support/validation_grade.h"
#include "vulkan/device.h"
#include "vulkan/gpu_fault.h"
#include "vulkan/offscreen.h"
#include "vulkan/shader_module.h"

// The test's own static copy of stb_image, for the previews Wallpaper Engine made (GIF, JPEG, PNG);
// static, so it cannot collide with the renderer's or the texture decoder's copies.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <stb_image.h>
#pragma GCC diagnostic pop

#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <expected>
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
#include <thread>
#include <tuple>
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

// The value checks below build plain fields; these read one as the renderer does, resolved against a
// copy of the settings first, so that a check stays one line. stillValue() is the value at second 0.
template <class T> auto valueAt(const Field<T>& field, const Moment& at)
{
    SettingValues settings = at.settings;
    const Resolved<T> resolved(field, settings);
    return wallpaperx::we::valueAt(resolved, Moment{settings, at.seconds, at.timing});
}

template <class T> std::optional<Change> changeAfter(const Field<T>& field, const Moment& at)
{
    SettingValues settings = at.settings;
    const Resolved<T> resolved(field, settings);
    return wallpaperx::we::nextChange(resolved, Moment{settings, at.seconds, at.timing});
}

template <class T> std::optional<double> nextChange(const Field<T>& field, const Moment& at)
{
    const auto change = changeAfter(field, at);
    return change ? std::optional(change->seconds) : std::nullopt;
}

template <class T> std::optional<double> pace(const Field<T>& field, const Moment& at)
{
    const auto change = changeAfter(field, at);
    return change ? std::optional(change->fps) : std::nullopt;
}

template <class T> auto stillValue(const Field<T>& field, std::span<const Setting> settings)
{
    const SettingValues values(settings);
    return valueAt(field, {values, 0});
}

Constant stillValue(const Field<Constant>& field, std::span<const Setting> settings)
{
    const SettingValues values(settings);
    const Numbers out = valueAt(field, {values, 0});
    return {out.values.begin(), out.values.begin() + out.count};
}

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

// A one-level RGBA8 .tex stored `w` x `h` pixels, rows top to bottom, whose picture is its top-left
// `pictureW` x `pictureH`. `flags` is the file's word: 3 nearest filter and clamped, 4 animated.
std::string pictureIn(std::uint32_t flags, std::uint32_t w, std::uint32_t h, std::uint32_t pictureW, std::uint32_t pictureH,
                      const std::vector<Rgba>& pixels)
{
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (std::uint32_t v : {0u, flags, w, h, pictureW, pictureH, 0xff000000u}) u32(out, v);
    tag(out, "TEXB0003");
    u32(out, 1);
    u32(out, std::uint32_t(-1));
    u32(out, 1);
    std::string data;
    for (const Rgba& p : pixels) data += {char(p.r), char(p.g), char(p.b), char(p.a)};
    for (std::uint32_t v : {w, h, 0u, std::uint32_t(data.size()), std::uint32_t(data.size())}) u32(out, v);
    return out + data;
}

// A one-level RGBA8 .tex of `w` x `h` pixels, all of it the picture; nearest filter, clamped.
std::string texture(std::uint32_t w, std::uint32_t h, const std::vector<Rgba>& pixels)
{
    return pictureIn(3, w, h, w, h, pixels);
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
// `assets` are written to a folder that stands for the Wallpaper Engine install.
std::optional<SceneFiles> sceneFiles(const std::string& scene, const Files& extra = {}, const Files& assets = {})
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
    UniqueFd install;
    if (!assets.empty()) {
        const fs::path dir = root / "assets";
        for (const auto& [name, bytes] : assets) {
            fs::create_directories((dir / name).parent_path(), ec);
            std::ofstream file(dir / name, std::ios::binary);
            file << bytes;
            file.close();
            if (ec || !file) {
                harnessFailure("could not write the fixture install file " + (dir / name).string());
                return std::nullopt;
            }
        }
        const int raw = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (raw < 0) {
            harnessFailure("could not open the fixture install folder " + dir.string() + ": " + std::strerror(errno));
            return std::nullopt;
        }
        install = UniqueFd(raw);
    }
    return SceneFiles(std::move(*package), std::move(install));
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

// The scene's package into `files` -- the caller's, since a renderer reads from it for as long as it
// lives -- and the scene read from it.
std::optional<Scene> fixtureScene(std::optional<SceneFiles>& files, const std::string& scene, const Files& extra,
                                  const Files& assets = {})
{
    files = sceneFiles(scene, extra, assets);
    if (!files) return std::nullopt;
    return readFixture(*files);
}

// Builds the scene and draws one frame of `width` x `height`.
std::optional<Drawn> draw(const std::string& scene, std::uint32_t width, std::uint32_t height, const Options& options = {})
{
    Gpu* g = gpu();
    if (g == nullptr) return std::nullopt;
    std::optional<SceneFiles> files;
    const auto read = fixtureScene(files, scene, options.extra);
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
    check(partlySupported(notDrawn) == "partly supported, not drawn yet: some pictures", "the refusal is named for a person");
}

// GOAL: a layer of each of the nine alignments covers exactly the target pixels its origin, size and
//       alignment give, in Cover (two sizes, and cropped), Fit, Centre and Stretch.
// WHY-THIS-SHAPE: the edge pixels on both sides of all four edges, from a table of offsets written
//       here; a pixel in the middle of each layer would pass with the layer a few pixels off or the
//       wrong size, and offsets taken from production's corners() would agree with any mistake in it.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, corners(): Alignment::TopRight moved from the
//       x0 = -w group to the centred one -> "FAIL: a topright layer lands on its exact pixels under
//       cover 200x100"; fillUniforms()'s `left = exact.x0` (the region record() now hands it) shifted by
//       one canvas unit, re-run 2026-12-09 (T32g), --phase '^(placement|alignments)$' -> red under every
//       mode: cover, fit, centre, stretch and both free cases, 49 lines.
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
void checkQuarters(const Frame& frame, int x0, int y0, int x1, int y1, const std::array<Rgba, 4>& want, const std::string& what)
{
    const int midX = (x0 + x1) / 2, midY = (y0 + y1) / 2;
    const int xs[2][2] = {{x0, midX - 1}, {midX, x1 - 1}};
    const int ys[2][2] = {{y0, midY - 1}, {midY, y1 - 1}};
    static const char* const names[] = {"top-left", "top-right", "bottom-left", "bottom-right"};
    for (int q = 0; q < 4; ++q) {
        for (int corner = 0; corner < 2; ++corner) {
            checkPixel(frame, std::uint32_t(xs[q % 2][corner]), std::uint32_t(ys[q / 2][corner]), want[q],
                       what + ": the " + names[q] + " quarter, point " + std::to_string(corner + 1));
        }
    }
}

void checkQuarters(const Drawn& drawn, int x0, int y0, int x1, int y1, const std::array<Rgba, 4>& want, const std::string& what)
{
    checkQuarters(drawn.frame, x0, y0, x1, y1, want, what);
}

// GOAL: two layers in a row that each read the frame drawn so far both see it at their own screen
//       position, also when the canvas is letterboxed (Fit) and when it is cropped (Cover on a square).
// WHY-THIS-SHAPE: the pixels on both sides of where the quarters meet; one pixel per quarter (as
//       blendMode has) passes with the copy read a few pixels off, which is what a copy taken from the
//       target's corner instead of the canvas's band gives under Fit. Two multiplies by half give a
//       quarter, so a second layer reading a stale copy (a half) shows.
// CONTROL: backend/daemon/we_render/scene_renderer.cpp, record(): copy.srcOffset = {0, 0, 0} -> the
//       "fit 100x100" lines red; the frame copied for the first reading layer only -> all three
//       "two readers in a row" groups red.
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
int g_pipelineCalls = 0;
int g_failuresInjected = 0;
// Blocking fence waits (a non-zero timeout) and images created, by anything in the process.
int g_fenceWaits = 0;
int g_imagesCreated = 0;
// Render passes begun, by anything in the process.
int g_renderPasses = 0;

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
// CONTROL (control_run.sh, we_render_cpu --phase values, backend/daemon/we_compat/scene_values.cpp):
//       bound() giving nothing for a binding without a condition -> "FAIL: a bound value takes its
//       setting"; bound() giving 0 for a setting with no value -> "FAIL: a value bound to a setting
//       the item lacks keeps its own"; between() answering the second keyframe at the first's frame
//       -> "FAIL: an animated value starts at its first keyframe".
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
// CONTROL (control_run.sh, we_render_cpu --phase stillValues,
//       backend/daemon/we_compat/scene_values.cpp, re-run on the valueAt() code): value()'s
//       `value_or(chain.written)` made an empty Numbers -> "FAIL: a fixed value is the value written";
//       bound() giving nothing for a binding without a condition -> "FAIL: a bound value takes its
//       setting"; fitted()'s one-fills-all test made false -> "FAIL: a slider bound to a constant
//       written as three numbers fills all three"; `anyCount &&` made false -> "FAIL: a constant
//       written as one number takes the three a colour gives"; ruling() stopping at a binding whose
//       numbers do not suit -> "FAIL: an outer binding with the wrong number count passes to the
//       inner binding"; conditionHolds()'s checkbox test made `*on` -> "FAIL: a checkbox condition
//       holds exactly when the checkbox matches"; its combo test made `!=` -> "FAIL: a combo
//       condition holds exactly on its value"; settingNumbers() not reading a text's numbers ->
//       "FAIL: a text setting \"1, 0, 0\" binds a three-number field"; ruling() stopping at a binding
//       that gives nothing -> "FAIL: a text setting \"1,,0\" is refused and passes inward";
//       between() answering the second keyframe at the first's frame -> "FAIL: an animated value
//       starts at its first keyframe"; animated()'s relative sum dropped -> "FAIL: a relative
//       animation adds its first keyframe"; ruling() not following a BoundAndAnimated's animation
//       -> "FAIL: a bound and animated value takes the animation".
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

    // GOAL (P4.150): a field finds its setting once, and that place stays good: a setting given only
    //       after the field was resolved is read from then on, and giving others does not move it.
    // WHY-THIS-SHAPE: read through a Resolved kept across set() calls, which the helpers above never
    //       do (they resolve afresh at each read and would pass with an index that goes stale).
    // CONTROL (control_run.sh, we_render_cpu --phase stillValues,
    //       backend/daemon/we_compat/scene_values.cpp): SettingValues::index() answering 0 for a name
    //       not held yet -> "FAIL: a field bound to a setting given only later keeps its own value
    //       until then and takes the setting after"; index() adding a new name at the front -> "FAIL:
    //       a setting keeps its index as more are given"; set()'s unchanged case answering true ->
    //       "FAIL: set() reports a change exactly when the value differs".
    SettingValues given(settings);
    const Resolved<double> late(Field<double>{0.75, bind("late")}, given);
    const std::size_t where = given.index("late");
    const bool before = wallpaperx::we::valueAt(late, {given, 0}) == 0.75;
    for (const char* name : {"a", "b", "c", "d"}) given.set(setting(name, Setting::Type::Slider, 1.0));
    const bool changed = given.set(setting("late", Setting::Type::Slider, 0.4));
    const bool again = given.set(setting("late", Setting::Type::Slider, 0.4));
    check(before && wallpaperx::we::valueAt(late, {given, 0}) == 0.4,
          "a field bound to a setting given only later keeps its own value until then and takes the setting after");
    check(given.index("late") == where && given.at(where).name == "late" && given.index("strength") == 0,
          "a setting keeps its index as more are given");
    check(changed && !again, "set() reports a change exactly when the value differs");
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

// GOAL: partlySupported() (backend/daemon/we_compat/scene.cpp) names what is missing in words a user
//       recognises, without counts, in a fixed order joined by commas: bloom (with or without HDR) as
//       "glow", folded with effects not drawn into "glow and some effects"; media as "the music player",
//       followed by "and other scripted parts" only when a script other than the media one is listed;
//       and notDrawn() lists bloom and HDR unless written plainly off; an unreadable value never refuses
//       the scene, while a malformed clearenabled still refuses it.
// WHY-THIS-SHAPE: the sentences are compared whole against text written here, since a word or a
//       joining mark in the wrong place is exactly what could be wrong.
// CONTROL: control_batch.sh, we_render_cpu --phase notDrawnText, backend/daemon/we_compat/scene.cpp
//       (T39a, 2026-12-11; each restored green): words(Effects)'s bloom branch returning "glow" whatever
//       the effects -> "FAIL: kinds are named in their fixed order, once each, without counts";
//       partOf(Hdr) returning Part::Unknown -> "FAIL: bloom and HDR are one word, glow"; plainlyOff()
//       always false -> "FAIL: bloom and HDR written plainly off are not listed"; plainlyOff()'s Fixed
//       test removed -> "FAIL: bloom bound to a setting is listed though written off"; an unreadable
//       bloom made a refusal -> "FAIL: a scene whose bloom is written as 3 still loads"; clearenabled's
//       refusal dropped -> "FAIL: a malformed clearenabled still refuses the scene". Not re-run, code
//       untouched (T34a): Particles moved before Text in `enum class Part` -> the fixed-order FAIL.
void notDrawnText()
{
    using Kind = NotDrawn::Kind;
    const auto item = [](Kind kind) { return NotDrawn{kind, std::nullopt, {}}; };
    const auto sentence = [&](std::initializer_list<Kind> kinds, const char* want, const char* what) {
        std::vector<NotDrawn> items;
        for (const Kind kind : kinds) items.push_back(item(kind));
        const std::string got = partlySupported(items);
        check(got == want, what);
        if (got != want) std::fprintf(stderr, "  got: %s\n", got.c_str());
    };
    check(partlySupported({}).empty(), "nothing left out gives no sentence");
    sentence({Kind::Particles, Kind::Text, Kind::SoundReactive, Kind::Script, Kind::Effect, Kind::Bloom, Kind::Particles},
             "partly supported, not drawn yet: glow and some effects, scripted parts, sound-reactive parts, text, particles",
             "kinds are named in their fixed order, once each, without counts");
    sentence({Kind::Sound, Kind::Puppet, Kind::Mesh, Kind::Layer, Kind::Unknown},
             "partly supported, not drawn yet: its own sound, puppet animation, 3D models, some pictures, parts of a kind "
             "WallpaperX does not know",
             "the rarer kinds are named in their fixed order");
    sentence({Kind::Effect}, "partly supported, not drawn yet: some effects", "effects alone are some effects");
    sentence({Kind::Hdr, Kind::Bloom}, "partly supported, not drawn yet: glow", "bloom and HDR are one word, glow");
    // GOAL (P4.292): the HdrGlow entry reads "HDR glow" and a lone Hdr entry "HDR lighting", each alone
    //       and each folded with effects into "... and some effects" (which entry the renderer leaves is
    //       sceneGlow's check, not this one's).
    // WHY-THIS-SHAPE: each word both with and without effects, since a branch that ignores the effects
    //       flag passes whichever one of the two it happens to return.
    // CONTROL: control_batch.sh, we_render_cpu --phase notDrawnText, backend/daemon/we_compat/scene.cpp
    //       words(Effects) (T39a, each restored green): HdrGlow branch always "HDR glow" -> "FAIL: HDR
    //       beside a glow drawn without it is HDR glow"; always "HDR glow and some effects" -> "FAIL: HDR
    //       glow alone is HDR glow"; Hdr branch giving "HDR glow" -> "FAIL: HDR with no glow is HDR
    //       lighting"; always "HDR lighting and some effects" -> "FAIL: HDR alone with no glow is HDR
    //       lighting"; partOf(HdrGlow) returning Part::Unknown -> the first two FAILs.
    sentence({Kind::HdrGlow, Kind::Effect}, "partly supported, not drawn yet: HDR glow and some effects",
             "HDR beside a glow drawn without it is HDR glow");
    sentence({Kind::HdrGlow}, "partly supported, not drawn yet: HDR glow", "HDR glow alone is HDR glow");
    sentence({Kind::Hdr, Kind::Effect}, "partly supported, not drawn yet: HDR lighting and some effects",
             "HDR with no glow is HDR lighting");
    sentence({Kind::Hdr}, "partly supported, not drawn yet: HDR lighting", "HDR alone with no glow is HDR lighting");

    // GOAL: media is "the music player", and "and other scripted parts" follows only for a script
    //       that is not the media one (same object and field).
    // WHY-THIS-SHAPE: one other script differs by object only, one by field only; checking only a
    //       different object would let a rule that ignores the field pass.
    // CONTROL: control_run.sh, we_render_cpu --phase notDrawnText, backend/daemon/we_compat/scene.cpp
    //       partlySupported() (T34a, 2026-12-10): words(Scripts) always "scripted parts" -> "FAIL: a media
    //       script alone is the music player"; `media.object == item.object` dropped -> "FAIL: another
    //       script beside the media one is named as other scripted parts"; `media.what == item.what`
    //       dropped -> "FAIL: another script on the same object, other field, is named as other scripted parts".
    const NotDrawn mediaScript{Kind::Script, 4, "origin"};
    const NotDrawn media{Kind::Media, 4, "origin"};
    check(partlySupported({mediaScript, media}) == "partly supported, not drawn yet: the music player",
          "a media script alone is the music player");
    check(partlySupported({mediaScript, media, NotDrawn{Kind::Script, 5, "origin"}}) ==
              "partly supported, not drawn yet: the music player and other scripted parts",
          "another script beside the media one is named as other scripted parts");
    check(partlySupported({mediaScript, media, NotDrawn{Kind::Script, 4, "alpha"}}) ==
              "partly supported, not drawn yet: the music player and other scripted parts",
          "another script on the same object, other field, is named as other scripted parts");

    // GOAL (P4.149): ignored animations are a clause of their own, after "; " when anything else is
    //       listed, and never among what is "not drawn yet".
    // CONTROL: control_run.sh, we_render_cpu --phase notDrawnText, backend/daemon/we_compat/scene.cpp
    //       partlySupported() (T34a, 2026-12-10): the LeftOut join "; " made ", " -> "FAIL: ignored
    //       animations follow the rest as their own clause"; the loop bound `< Part::LeftOut` made
    //       `<= Part::LeftOut` -> the same FAIL.
    sentence({Kind::Animation}, "partly supported: some animations are left out",
             "an ignored animation alone makes the sentence");
    sentence({Kind::Animation, Kind::Script, Kind::Animation, Kind::Effect},
             "partly supported, not drawn yet: some effects, scripted parts; some animations are left out",
             "ignored animations follow the rest as their own clause");

    const auto off = listedFor(R"(, "bloom": false, "hdr": false)");
    check(off.has_value(), "a scene with bloom and HDR written off loads");
    check(off && !lists(off, Kind::Bloom) && !lists(off, Kind::Hdr), "bloom and HDR written plainly off are not listed");
    const auto on = listedFor(R"(, "bloom": true, "hdr": true)");
    check(lists(on, Kind::Bloom) && lists(on, Kind::Hdr) && partlySupported(*on) == "partly supported, not drawn yet: glow",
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
            // GOAL (P4.293): an unreadable bloom is taken as off -- not listed, and the scene's glow
            //       carries "taken as off" as its reason, so the renderer logs why there is no glow --
            //       while an unreadable hdr is taken as on and listed.
            // WHY-THIS-SHAPE: "not listed" alone also holds for a scene the reader refused (nothing is
            //       listed), so the scene must have loaded; and it holds for a bloom silently dropped with
            //       no reason, which only the glow's own reason tells apart.
            // CONTROL: control_batch.sh, we_render_cpu --phase notDrawnText, backend/daemon/we_compat/scene.cpp
            //       Reader::scene() (T39a, each restored green): an unreadable bloom set to
            //       Field<bool>{.value = true} -> "FAIL: a scene whose bloom is written as 3 is not listed
            //       as not drawn" (and "yes", {"bogus": 1}); the `if (unreadableBloom)` glowPasses branch
            //       removed -> "FAIL: an unreadable bloom written as 3 gives the glow the reason \"taken as
            //       off\"" (all three forms); the unreadable bloom made a refusal -> "... still loads".
            check(unreadable && lists(unreadable, kind) == (kind == Kind::Hdr),
                  std::format("a scene whose {} is written as {} is {}listed as not drawn", key, form,
                              kind == Kind::Hdr ? "" : "not ").c_str());
            if (kind != Kind::Bloom) continue;
            const auto files = sceneFiles(R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
                "general": {"orthogonalprojection": {"width": 100, "height": 50}, "bloom": )" +
                                          std::string(form) + R"(}, "objects": []})");
            std::optional<Scene> scene;
            if (files) {
                if (auto read = readScene(*files, "scene.json")) scene = std::move(*read);
            }
            const bool reasoned = scene && !scene->glowPasses && scene->glowPasses.error().find("bloom") != std::string::npos &&
                                  scene->glowPasses.error().find("taken as off") != std::string::npos;
            check(reasoned, std::format("an unreadable bloom written as {} gives the glow the reason \"taken as off\"", form).c_str());
            if (scene && !reasoned) {
                std::fprintf(stderr, "  glow: %s\n", scene->glowPasses ? "passes read" : scene->glowPasses.error().c_str());
            }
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

// One renderer over a scene written here, drawn again and again onto one 200 x 100 target as its time
// and settings change.
struct Live {
    // The one target slot every Live draws on, so one is alive at a time.
    static constexpr int kSlot = 0;
    std::optional<SceneFiles> files;
    std::optional<SceneRenderer> renderer;
    const OffscreenTarget* target = nullptr;

    ~Live()
    {
        renderer.reset();
        if (target != nullptr) gpu()->targets.destroy(kSlot);
    }
    Frame at(double seconds)
    {
        renderer->setTime(seconds);
        return again();
    }
    Frame again()
    {
        Gpu* g = gpu();
        g->targets.render(*renderer, *target);
        return {target->width, target->height, wallpaperx::testing::reclaimAndReadback(g->device, g->targets, *target)};
    }
};

// CONTROL (test side, by hand): a second live() made in shaderTime while the first was alive ->
//       "FAIL (harness): live(): target slot 0 is still in use by another scene of this test".
std::unique_ptr<Live> live(const std::string& scene, const Files& extra = {}, std::span<const Setting> settings = {},
                           const Files& assets = {}, std::optional<SceneRenderer::FirstTarget> first = std::nullopt)
{
    Gpu* g = gpu();
    if (g == nullptr) return nullptr;
    if (g->targets.has(Live::kSlot)) {
        harnessFailure("live(): target slot 0 is still in use by another scene of this test");
        return nullptr;
    }
    auto made = std::make_unique<Live>();
    const auto read = fixtureScene(made->files, scene, extra, assets);
    if (!read) return nullptr;
    made->renderer.emplace(g->device, *read, *made->files, *g->compiler, settings, std::move(first));
    made->target = &g->targets.create(Live::kSlot, 200, 100);
    return made;
}

bool about(double got, double want) { return std::abs(got - want) < 1e-9; }

void checkAbout(double got, double want, const std::string& what)
{
    const bool ok = about(got, want);
    check(ok, what.c_str());
    if (!ok) std::fprintf(stderr, "  got %.12g, wanted %.12g\n", got, want);
}

template <class Got, class Want> void checkCount(Got got, Want want, const std::string& what)
{
    const auto g = static_cast<long long>(got), w = static_cast<long long>(want);
    check(g == w, what.c_str());
    if (g != w) std::fprintf(stderr, "  got %lld, wanted %lld\n", g, w);
}

// Nothing due is checked as that, the time that was due printed.
void checkNotDue(const std::optional<double>& next, const std::string& what)
{
    check(!next, what.c_str());
    if (next) std::fprintf(stderr, "  due at %.12g\n", *next);
}

// What is written to stderr while `run` runs, passed on afterwards: for a log line that is itself the
// behaviour graded.
template <class Run> std::optional<std::string> stderrOf(Run&& run)
{
    const fs::path path = scratchDir() / "stderr.txt";
    std::fflush(stderr);
    const int saved = ::dup(STDERR_FILENO);
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (saved < 0 || file < 0 || ::dup2(file, STDERR_FILENO) < 0) {
        if (saved >= 0) ::close(saved);
        if (file >= 0) ::close(file);
        harnessFailure("could not turn stderr into a file to read a log line from");
        return std::nullopt;
    }
    ::close(file);
    {
        struct Back {
            int saved;
            ~Back()
            {
                std::fflush(stderr);
                ::dup2(saved, STDERR_FILENO);
                ::close(saved);
            }
        } back{saved};
        run();
    }
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    std::fputs(text.str().c_str(), stderr);
    return text.str();
}

// A keyframe list's insides: "frame value" pairs, every handle disabled, so straight lines between.
std::string keys(std::initializer_list<std::pair<double, double>> list)
{
    std::string out;
    for (const auto& [frame, value] : list) {
        out += std::format(R"({}{{"frame": {}, "value": {}, "front": {{"enabled": false, "x": 0, "y": 0}},
                                 "back": {{"enabled": false, "x": 0, "y": 0}}}})",
                           out.empty() ? "" : ", ", frame, value);
    }
    return out;
}

const Rgba kHalfWhite{140, 153, 166, 255};

// GOAL: a layer whose origin and alpha are keyframe-animated is drawn where and as its curves put it
//       at the time given: an animation that plays once stops at its end, one that loops with
//       wraploop runs from its last keyframe back to its first, and nextChange() names the next frame
//       of the animation while one plays and nothing once none does.
// WHY-THIS-SHAPE: read back from drawn frames, since the curve maths has its own phase
//       (keyframeValues) and what this adds is that the renderer feeds the time into every frame's
//       uniforms. Handles are disabled so each expected place is plain arithmetic. Each number asked
//       of nextChange() and motion() is its own check, printing what came back.
// CONTROL (control_batch.sh, we_render --phase keyframes; backend/daemon/we_render/scene_renderer.cpp):
//       pose() reading the origin half a second late -> the two "at the start" lines; pose() reading
//       it at second 0 -> "half way the layer is half way", "...has left its first place", "at its
//       length...", "long after...", "a single animation does not start over"; fillUniforms() reading
//       the alpha at second 0 -> "between its two keyframes...", "at its last keyframe...", "past its
//       last keyframe...", "a loop starts over..."; a quarter second late -> "a looping alpha starts
//       at its first keyframe"; nextChange() adding a second to a field's change -> "...is due its
//       next frame on the animation's fps" and "a loop is always due its next frame"; nextChange()
//       answering a second on when nothing is due -> "...is due nothing when it ends"; motion() not
//       counting a field -> "...is counted as keyframed"; motion() doubling the fps -> "...carries
//       the animation's fps"; motion() counting fields that do not change -> "...leaves the scene
//       still when it ends".
void keyframes()
{
    const std::string moving = std::format(R"(
        {{"id": 1, "image": "models/white.json", "size": "10 10",
          "origin": {{"animation": {{"c0": [{}], "options": {{"fps": 10, "length": 10, "mode": "single"}}}}, "value": "20 25 0"}}}})",
                                           keys({{0, 20}, {10, 80}}));
    if (auto scene = live(sceneJson(moving))) {
        checkAbout(scene->renderer->nextChange().value_or(-1), 0.1,
                   "a scene with a playing animation is due its next frame on the animation's fps");
        checkCount(scene->renderer->motion().keyframed, 1, "a layer with a playing animation is counted as keyframed");
        checkAbout(scene->renderer->motion().keyframeFps, 10, "the keyframed count carries the animation's fps");
        const Frame start = scene->at(0);
        checkPixel(start, 40, 50, kWhite, "at the start the layer is at its first keyframe");
        checkPixel(start, 100, 50, kClear, "at the start nothing is at the middle");
        const Frame middle = scene->at(0.5);
        checkPixel(middle, 100, 50, kWhite, "half way the layer is half way");
        checkPixel(middle, 40, 50, kClear, "half way the layer has left its first place");
        const Frame end = scene->at(1.0);
        checkPixel(end, 160, 50, kWhite, "at its length the layer is at its last keyframe");
        checkNotDue(scene->renderer->nextChange(), "an animation that plays once is due nothing when it ends");
        check(scene->renderer->motion().still(), "an animation that plays once leaves the scene still when it ends");
        const Frame after = scene->at(5.0);
        checkPixel(after, 160, 50, kWhite, "long after a single animation's end the layer stays at its last keyframe");
        checkPixel(after, 40, 50, kClear, "a single animation does not start over");
    }

    const std::string fading = std::format(R"(
        {{"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20",
          "alpha": {{"animation": {{"c0": [{}], "options": {{"fps": 20, "length": 20, "mode": "loop", "wraploop": true}}}}, "value": 1}}}})",
                                           keys({{0, 1}, {10, 0}}));
    // Every time read below is a whole frame of the animation's 20 a second, so the stepped value
    // (the default) is the curve's own there; 0.27 is between frames 5 and 6.
    if (auto scene = live(sceneJson(fading))) {
        checkPixel(scene->at(0), 100, 50, kWhite, "a looping alpha starts at its first keyframe");
        checkPixel(scene->at(0.25), 100, 50, kHalfWhite, "between its two keyframes the alpha is between their values");
        // GOAL: between two frames of its animation a drawn value holds (P4.141, drawn).
        // WHY-THIS-SHAPE: 0.27 s is frame 5.4; a renderer following the time itself draws alpha 0.46,
        //       9 levels darker than the 0.5 held since frame 5, outside checkPixel's 3.
        // CONTROL (control_run.sh, we_render_lavapipe --phase keyframes):
        //       backend/daemon/we_compat/scene_values.cpp playhead() taking `seconds * fps` whatever the
        //       timing -> "FAIL: between two frames of its animation the picture holds".
        checkPixel(scene->at(0.27), 100, 50, kHalfWhite, "between two frames of its animation the picture holds");
        checkPixel(scene->at(0.5), 100, 50, kClear, "at its last keyframe the alpha is that keyframe's");
        checkPixel(scene->at(0.75), 100, 50, kHalfWhite, "past its last keyframe a wrapping loop heads back to its first");
        checkPixel(scene->at(1.25), 100, 50, kHalfWhite, "a loop starts over after its length");
        checkAbout(scene->renderer->nextChange().value_or(-1), 1.3, "a loop is always due its next frame");
    }

    // GOAL (P4.162): a scene whose only animation is a stepped loop that can never leave its first
    //       frame (length 1) counts no keyframed layer and is due no frame.
    // WHY-THIS-SHAPE: asked of the renderer, since the value rule has its own check (P4.148) and what
    //       is added is that the renderer's count and its due time follow it; the keyframes differ, so
    //       a count taken from "has keyframes that differ" would be 1.
    // CONTROL (we_render --phase keyframes): backend/daemon/we_compat/scene_values.cpp, playhead():
    //       `held` made false -> both lines below.
    const std::string heldLoop = std::format(R"(
        {{"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20",
          "alpha": {{"animation": {{"c0": [{}], "options": {{"fps": 20, "length": 1, "mode": "loop"}}}}, "value": 1}}}})",
                                             keys({{0, 1}, {1, 0}}));
    if (auto scene = live(sceneJson(heldLoop))) {
        checkCount(scene->renderer->motion().keyframed, 0, "a stepped loop that never leaves its first frame is not counted as keyframed");
        checkNotDue(scene->renderer->nextChange(), "a stepped loop that never leaves its first frame makes no frame due");
    }
}

// A one-level RGBA8 .tex of a `w` x `h` atlas with a TEXS0003 frame table of `frameW` x `frameH` frames,
// each {image, seconds, x, y, ux, uy, vx, vy}; nearest filter, clamped.
std::string sheetTexture(std::uint32_t w, std::uint32_t h, const std::vector<Rgba>& pixels, std::uint32_t frameW,
                         std::uint32_t frameH, const std::vector<std::array<float, 8>>& frames)
{
    std::string out = pictureIn(7, w, h, w, h, pixels);
    tag(out, "TEXS0003");
    u32(out, std::uint32_t(frames.size()));
    u32(out, frameW);
    u32(out, frameH);
    for (const auto& frame : frames) {
        u32(out, std::uint32_t(frame[0]));
        for (std::size_t i = 1; i < 8; ++i) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &frame[i], 4);
            u32(out, bits);
        }
    }
    return out;
}

// The sprite-sheet placement the built-in image shaders make: the frame's corner and its two edges.
constexpr const char* kSheetVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
uniform vec4 g_Texture0Rotation;
uniform vec2 g_Texture0Translation;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec2 v_TexCoord;
void main() {
    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = g_Texture0Translation + a_TexCoord.x * g_Texture0Rotation.xy + a_TexCoord.y * g_Texture0Rotation.zw;
}
)";

// GOAL: a layer whose texture is a timed sprite sheet shows, at each time, the frame its table's
//       times give, starting over after the last; a frame stored a quarter turn round is read along
//       its turned edges; of a frame reaching past its picture only the part inside is drawn, the rest of the
//       layer left as it was; and nextChange() names the moment the frame shown gives way.
// WHY-THIS-SHAPE: one 4 x 2 atlas holds all four cases, every frame 2 x 2 texels with four different
//       colours, so a wrong frame, a wrong turn and an unclipped edge each put a different colour on
//       a quadrant that is checked. An untimed sheet is drawn too and read in every frame: read only
//       where the timed one is on its first frame, it would pass while stepping in time with it.
//       GOAL (P4.170): the same timed sheet on a program that cannot place a frame (no
//       g_Texture0Rotation) is drawn as its whole first image, still, and is not counted as moving.
// CONTROL (control_batch.sh, we_render --phase spriteFrames; backend/daemon/we_render/scene_renderer.cpp):
//       pose() leaving every sheet on frame 0 -> the "second", "quarter turn" and "inside its picture"
//       lines; Uploaded::frameAt() answering the frame after -> "at the start the first frame is
//       shown" and "after the last frame..."; pose() giving every sheet the first sheet's frame ->
//       the three "a sheet with no frame times is still on its first frame while..." lines;
//       uploadTexture() timing an untimed table -> "only the timed sheet on a program that places a
//       frame counts as moving" and "at the start a sheet with no frame times..."; fillUniforms()
//       dropping the frame's uy and vx -> "a frame stored a quarter turn round..."; geometry() never
//       cutting a quad -> "only the part of a frame inside its picture is drawn"; geometry() taking
//       any frame table for a sheet -> "only the timed sheet on a program..." (2) and "...draws its
//       whole first image while the timed sheet shows its clipped frame" (at the two earlier times
//       that break still draws the whole image; those lines went red only with every program
//       refused); Uploaded::nextFrame() answering a second on -> both "gives way" lines;
//       motion() doubling the rate -> "the moving sheet's rate..."; motion() counting a sheet as a
//       g_Time shader and as keyframed -> those two lines; Builder::unsupported() refusing every
//       program -> "the three sprite-sheet layers are drawn".
void spriteFrames()
{
    // Left half: red green / blue white. Right half: yellow grey / grey yellow.
    const std::vector<Rgba> atlas = {kRed, kGreen, kYellow, kGrey, kBlue, kWhite, kGrey, kYellow};
    const std::vector<std::array<float, 8>> table = {
        {0, 0.5f, 0, 0, 2, 0, 0, 2},  // the left half
        {0, 0.25f, 2, 0, 2, 0, 0, 2}, // the right half
        {0, 0.25f, 0, 2, 0, -2, 2, 0}, // the left half, stored a quarter turn round
        {0, 0.25f, 3, 0, 2, 0, 0, 2}, // its left column is the atlas's last; its right is past the edge
    };
    std::vector<std::array<float, 8>> untimed = table;
    for (auto& frame : untimed) frame[1] = 0;
    Files extra = {{"shaders/sheet.vert", kSheetVertex},
                   {"shaders/sheet.frag", kPlain},
                   {"materials/sheet.tex", sheetTexture(4, 2, atlas, 2, 2, table)},
                   {"materials/untimed.tex", sheetTexture(4, 2, atlas, 2, 2, untimed)}};
    addLayerKind(extra, "sheet", R"("shader": "sheet", "blending": "translucent", "textures": ["sheet"])");
    addLayerKind(extra, "untimed", R"("shader": "sheet", "blending": "translucent", "textures": ["untimed"])");
    addLayerKind(extra, "flat", R"("shader": "plain", "blending": "translucent", "textures": ["sheet"])");
    auto scene = live(sceneJson(R"(
        {"id": 1, "image": "models/sheet.json", "origin": "25 25 0", "size": "20 20"},
        {"id": 2, "image": "models/untimed.json", "origin": "75 25 0", "size": "20 20"},
        {"id": 3, "image": "models/flat.json", "origin": "50 25 0", "size": "20 10"})"),
                      extra);
    if (!scene) return;
    check(scene->renderer->notDrawn().empty(), "the three sprite-sheet layers are drawn");
    for (const NotDrawn& item : scene->renderer->notDrawn()) std::fprintf(stderr, "  %s\n", item.what.c_str());
    const SceneRenderer::Motion motion = scene->renderer->motion();
    checkCount(motion.spriteSheets, 1, "only the timed sheet on a program that places a frame counts as moving");
    checkAbout(motion.spriteFps, 4 / 1.25, "the moving sheet's rate is its frames over its length");
    checkCount(motion.keyframed, 0, "a sprite sheet is not counted as keyframed");
    checkCount(motion.timeShaders, 0, "a sprite sheet is not counted as a g_Time shader");
    checkAbout(scene->renderer->nextChange().value_or(-1), 0.5, "the first frame gives way when its time is up");

    // Layer 1 covers pixels 30..70 by 30..70, layer 2 130..170 by 30..70, layer 3 80..120 by 40..60:
    // there the atlas's eight texels are 10 pixels a side.
    const std::array<Rgba, 4> first = {kRed, kGreen, kBlue, kWhite};
    const char* const still = "a sheet with no frame times is still on its first frame while the timed one shows its ";
    const auto whole = [&](const Frame& frame, const std::string& when) {
        for (std::uint32_t texel = 0; texel < 8; ++texel) {
            checkPixel(frame, 85 + texel % 4 * 10, 45 + texel / 4 * 10, atlas[texel],
                       std::format("a frame table on a program that cannot place a frame draws its whole first image {} (texel {})", when, texel));
        }
    };
    const Frame start = scene->at(0.1);
    checkQuarters(start, 30, 30, 70, 70, first, "at the start the first frame is shown");
    checkQuarters(start, 130, 30, 170, 70, first, "at the start a sheet with no frame times shows its first frame");
    whole(start, "at the start");
    const Frame second = scene->at(0.6);
    checkQuarters(second, 30, 30, 70, 70, {kYellow, kGrey, kGrey, kYellow}, "after the first frame's time the second is shown");
    checkQuarters(second, 130, 30, 170, 70, first, std::string(still) + "second");
    whole(second, "while the timed sheet shows its second frame");
    checkAbout(scene->renderer->nextChange().value_or(-1), 0.75, "the second frame gives way after its own, shorter time");
    const Frame turned = scene->at(0.85);
    checkQuarters(turned, 30, 30, 70, 70, {kBlue, kRed, kWhite, kGreen}, "a frame stored a quarter turn round is read along its turned edges");
    checkQuarters(turned, 130, 30, 170, 70, first, std::string(still) + "turned frame");
    const Frame clipped = scene->at(1.1);
    checkQuarters(clipped, 30, 30, 70, 70, {kGrey, kClear, kYellow, kClear}, "only the part of a frame inside its picture is drawn");
    checkQuarters(clipped, 130, 30, 170, 70, first, std::string(still) + "clipped frame");
    // Read here too: taken for a sheet, this layer would be cut as the timed one's clipped frame is.
    whole(clipped, "while the timed sheet shows its clipped frame");
    const Frame again = scene->at(1.35);
    checkQuarters(again, 30, 30, 70, 70, first, "after the last frame the first is shown again");
    checkQuarters(again, 130, 30, 170, 70, first, "a sheet with no frame times stays on its first frame");
}

// Declares g_Texture0Rotation and leaves the texture coordinates alone, as the built-in image shaders
// do when they are not compiled for a sprite sheet.
constexpr const char* kUnusedRotation = R"(
uniform mat4 g_ModelViewProjectionMatrix;
uniform vec4 g_Texture0Rotation;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec2 v_TexCoord;
void main() {
    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = a_TexCoord + g_Texture0Rotation.xy * 0.0;
}
)";

// GOAL (P4.171..P4.173): a picture that fills only part of its stored texture is drawn alone, no
//       padding texel sampled, by each kind of program: a plain one; one that has g_Texture0Rotation
//       and is not compiled for a sprite sheet (the built-in shaders' case); one compiled for a
//       sprite sheet with the parameter, on a picture with no frame table; and one compiled for a
//       sprite sheet without the parameter.
// WHY-THIS-SHAPE: the stored texture is 4 x 2 with the picture its left 2 x 2, so a layer that
//       samples the padding shows the picture squeezed into its left half and yellow and grey on its
//       right: both points of the top-left quarter tell. "Compiled for a sprite sheet" is the
//       material's SPRITESHEET combo: the reader refuses an animated texture with no frame table, so
//       the texture's own flag cannot give this case. One scene, four layers, so one program's
//       fix cannot be checked on another's layer.
// CONTROL (control_batch.sh, we_render --phase paddedPictures;
//       backend/daemon/we_render/scene_renderer.cpp): compile() setting placesPicture from the
//       parameter alone -> the "has g_Texture0Rotation but is not a sprite sheet's" lines; from the
//       sprite-sheet define alone -> the "sprite-sheet program without g_Texture0Rotation" lines;
//       fillUniforms() giving a plain picture the whole texture as g_Texture0Rotation -> the
//       "sprite-sheet program with g_Texture0Rotation" lines; geometry() never scaling a quad to the
//       picture -> the "a plain program" lines.
void paddedPictures()
{
    const std::vector<Rgba> stored = {kRed, kGreen, kYellow, kGrey, kBlue, kWhite, kGrey, kYellow};
    Files extra = {{"shaders/unused.vert", kUnusedRotation},
                   {"shaders/unused.frag", kPlain},
                   {"shaders/sheet.vert", kSheetVertex},
                   {"shaders/sheet.frag", kPlain},
                   {"materials/padded.tex", pictureIn(3, 4, 2, 2, 2, stored)}};
    addLayerKind(extra, "pplain", R"("shader": "plain", "blending": "translucent", "textures": ["padded"])");
    addLayerKind(extra, "punused", R"("shader": "unused", "blending": "translucent", "textures": ["padded"])");
    addLayerKind(extra, "psheet", R"("shader": "sheet", "blending": "translucent", "textures": ["padded"], "combos": {"SPRITESHEET": 1})");
    addLayerKind(extra, "pbare", R"("shader": "plain", "blending": "translucent", "textures": ["padded"], "combos": {"SPRITESHEET": 1})");
    const auto drawn = draw(sceneJson(R"(
        {"id": 1, "image": "models/pplain.json", "origin": "13 25 0", "size": "20 20"},
        {"id": 2, "image": "models/punused.json", "origin": "38 25 0", "size": "20 20"},
        {"id": 3, "image": "models/psheet.json", "origin": "63 25 0", "size": "20 20"},
        {"id": 4, "image": "models/pbare.json", "origin": "88 25 0", "size": "20 20"})"),
                            200, 100, {.extra = extra});
    if (!drawn) return;
    for (const NotDrawn& item : drawn->notDrawn) std::fprintf(stderr, "  not drawn: %s\n", item.what.c_str());
    const std::array<Rgba, 4> picture = {kRed, kGreen, kBlue, kWhite};
    checkQuarters(*drawn, 6, 30, 46, 70, picture, "a plain program draws a padded picture alone");
    checkQuarters(*drawn, 56, 30, 96, 70, picture,
                  "a program that has g_Texture0Rotation but is not a sprite sheet's draws a padded picture alone");
    checkQuarters(*drawn, 106, 30, 146, 70, picture,
                  "a sprite-sheet program with g_Texture0Rotation draws a padded picture with no frame table alone");
    checkQuarters(*drawn, 156, 30, 196, 70, picture, "a sprite-sheet program without g_Texture0Rotation draws a padded picture alone");
}

// Moves with g_Time, one shade of red per second in tenths.
constexpr const char* kClock = R"(
uniform float g_Time;
void main() {
    gl_FragColor = vec4(g_Time * 0.1, 0.0, 0.0, 1.0);
}
)";

// GOAL: a shader that reads g_Time is given the scene's time in seconds, and its layer makes every
//       frame differ: nextChange() answers the time itself.
// WHY-THIS-SHAPE: the shader turns the seconds into a shade of red, so the value it was given is read
//       from a pixel; two times, since 0 is also what an unfilled uniform holds.
// CONTROL (control_batch.sh, we_render --phase shaderTime; backend/daemon/we_render/scene_renderer.cpp):
//       fillUniforms() giving g_Time five seconds more -> both pixel lines; nextChange() answering a
//       second on for a g_Time shader -> "...is due a frame at once, always"; motion() not counting
//       one -> "...is counted as a g_Time shader". The first re-run T36a: held (red 127 and 255).
void shaderTime()
{
    Files extra = {{"shaders/clock.vert", kVertex}, {"shaders/clock.frag", kClock}};
    addLayerKind(extra, "clock", R"("shader": "clock", "blending": "normal")");
    auto scene = live(sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "20 20"})"), extra);
    if (!scene) return;
    checkPixel(scene->at(0), 100, 50, {0, 0, 0, 255}, "g_Time is 0 at the scene's start");
    checkPixel(scene->at(5), 100, 50, {128, 0, 0, 255}, "g_Time is the seconds given");
    checkAbout(scene->renderer->nextChange().value_or(-1), 5.0, "a layer whose shader reads g_Time is due a frame at once, always");
    checkCount(scene->renderer->motion().timeShaders, 1, "a layer whose shader reads g_Time is counted as a g_Time shader");
}

// Tints its texture by a constant the material sets. The default is green: the written value is blue
// and the setting white, so the first frame tells the three apart.
constexpr const char* kTinted = R"(
uniform sampler2D g_Texture0;
uniform vec3 g_Tint; // {"material":"tint","default":"0 1 0"}
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(texSample2D(g_Texture0, v_TexCoord).rgb * g_Tint, 1.0);
}
)";

// GOAL: after apply(), the next frame drawn takes the new values of bound fields -- an alpha, a shader
//       constant, a layer shown by a checkbox and one shown by a combo's option, including a layer
//       hidden when the renderer was made -- with no shader module made for it; apply() says whether
//       anything changed, and a scene with nothing animated stays not due a frame.
//       GOAL (P4.163, P4.164): a layer hidden only by a setting is built when the renderer is made;
//       one written plainly hidden is not.
// WHY-THIS-SHAPE: one renderer kept across the changes, since a renderer made anew with the new
//       settings would pass with apply() doing nothing. vkCreateShaderModule and
//       vkCreateGraphicsPipelines are counted because "no rebuild" has no pixel to show for it; the
//       layer hidden at the start and the one written hidden each have a shader no other layer uses,
//       or their modules would be made for a shown layer anyway. The count at construction is exact
//       (three programs, one blend each: 6 modules, 3 pipelines), so building the hidden layer late
//       and building the plainly hidden one both show. Stillness is asked again after each apply().
// CONTROL (control_batch.sh, we_render --phase liveSettings; backend/daemon/we_render/scene_renderer.cpp):
//       the constructor taking no settings -> the four "before" pixel lines; apply() setting nothing
//       and answering true -> the four "next frame" lines and "apply() of the same values..."; apply()
//       answering false -> "apply() reports that values changed" and "apply() of one setting...";
//       apply() ignoring a list of one -> "a combo set back hides the layer again"; apply() of one
//       setting also putting opacity back to 1 -> "a setting apply() did not name keeps its value";
//       apply() making a pipeline -> "a setting change makes no shader module" and "...no pipeline";
//       canShow() also leaving out a layer a setting hides -> "making the renderer makes the shader
//       modules..." (4) and "...the pipelines..."; canShow() true for every layer -> the same two
//       (8, 4); nextChange() answering a second on when nothing is due -> the three "is due no frame"
//       lines; motion() counting fields that do not change -> the three "counts nothing as moving".
void liveSettings()
{
    Files extra = {{"shaders/tinted.vert", kVertex},
                   {"shaders/tinted.frag", kTinted},
                   {"shaders/late.vert", kVertex},
                   {"shaders/late.frag", kPlain},
                   {"shaders/never.vert", kVertex},
                   {"shaders/never.frag", kPlain}};
    addLayerKind(extra, "tinted",
                 R"("shader": "tinted", "textures": ["white"], "constantshadervalues": {"tint": {"user": "tint", "value": "0 0 1"}})");
    addLayerKind(extra, "late", R"("shader": "late", "blending": "translucent", "textures": ["yellow"])");
    addLayerKind(extra, "never", R"("shader": "never", "blending": "translucent", "textures": ["yellow"])");
    const int modulesBefore = g_shaderModuleCalls;
    const int pipelinesBefore = g_pipelineCalls;
    const Setting settings[] = {
        setting("opacity", Setting::Type::Slider, 1.0),
        setting("tint", Setting::Type::Color, Setting::Rgb{1, 1, 1}),
        setting("show", Setting::Type::Bool, true),
        setting("mode", Setting::Type::Combo, std::string("a")),
    };
    auto scene = live(sceneJson(R"(
        {"id": 1, "image": "models/white.json", "origin": "20 25 0", "size": "10 10", "alpha": {"user": "opacity", "value": 0.25}},
        {"id": 2, "image": "models/tinted.json", "origin": "40 25 0", "size": "10 10"},
        {"id": 3, "image": "models/yellow.json", "origin": "60 25 0", "size": "10 10", "visible": {"user": "show", "value": false}},
        {"id": 4, "image": "models/late.json", "origin": "80 25 0", "size": "10 10",
         "visible": {"user": {"name": "mode", "condition": "b"}, "value": true}},
        {"id": 5, "image": "models/never.json", "origin": "92 25 0", "size": "6 6", "visible": false})"),
                      extra, settings);
    if (!scene) return;
    checkCount(g_shaderModuleCalls - modulesBefore, 6,
               "making the renderer makes the shader modules of every layer a setting can show, and of no layer written hidden");
    checkCount(g_pipelineCalls - pipelinesBefore, 3,
               "making the renderer makes the pipelines of every layer a setting can show, and of no layer written hidden");
    const Frame before = scene->at(0);
    checkPixel(before, 40, 50, kWhite, "a bound alpha starts at its setting's value, not the written one");
    checkPixel(before, 80, 50, kWhite, "a bound constant starts at its setting's value, not the written one or the shader's default");
    checkPixel(before, 120, 50, kYellow, "a layer bound to a checkbox that is on is shown, whatever is written");
    checkPixel(before, 160, 50, kClear, "a layer bound to another option of a combo is hidden, whatever is written");
    checkNotDue(scene->renderer->nextChange(), "a scene of bound values alone is due no frame");
    check(scene->renderer->motion().still(), "a scene of bound values alone counts nothing as moving");

    const int modules = g_shaderModuleCalls;
    const int pipelines = g_pipelineCalls;
    const Setting changed[] = {
        setting("opacity", Setting::Type::Slider, 0.5),
        setting("tint", Setting::Type::Color, Setting::Rgb{1, 0, 0}),
        setting("show", Setting::Type::Bool, false),
        setting("mode", Setting::Type::Combo, std::string("b")),
    };
    check(scene->renderer->apply(changed), "apply() reports that values changed");
    check(!scene->renderer->apply(changed), "apply() of the same values reports no change");
    const Frame after = scene->again();
    checkPixel(after, 40, 50, kHalfWhite, "a changed slider changes the bound alpha in the next frame");
    checkPixel(after, 80, 50, kRed, "a changed colour changes the bound constant in the next frame");
    checkPixel(after, 120, 50, kClear, "a checkbox turned off hides its layer in the next frame");
    checkPixel(after, 160, 50, kYellow, "a combo set to a layer's option shows a layer hidden until then");
    checkCount(g_shaderModuleCalls - modules, 0, "a setting change makes no shader module");
    checkCount(g_pipelineCalls - pipelines, 0, "a setting change makes no pipeline");
    checkNotDue(scene->renderer->nextChange(), "a scene of bound values alone is due no frame after a setting shows another layer");
    check(scene->renderer->motion().still(), "a scene of bound values alone counts nothing as moving after a setting shows another layer");

    const Setting back[] = {setting("mode", Setting::Type::Combo, std::string("a"))};
    check(scene->renderer->apply(back), "apply() of one setting reports the change");
    const Frame last = scene->again();
    checkPixel(last, 160, 50, kClear, "a combo set back hides the layer again");
    checkPixel(last, 40, 50, kHalfWhite, "a setting apply() did not name keeps its value");
    checkNotDue(scene->renderer->nextChange(), "a scene of bound values alone is due no frame after a setting is put back");
    check(scene->renderer->motion().still(), "a scene of bound values alone counts nothing as moving after a setting is put back");
    scene.reset();

    // GOAL (P4.165): the animation of a layer a setting hides makes no frame due and is not counted;
    //       once apply() shows the layer it does and is, before any frame is drawn.
    // WHY-THIS-SHAPE: a frame is drawn while the layer is hidden and none between apply() and the
    //       questions, so an answer taken from what the last frame showed stays "hidden". The first
    //       two are asked before any frame for the same reason, the other way round.
    // CONTROL (we_render --phase liveSettings; backend/daemon/we_render/scene_renderer.cpp):
    //       eachSource() visiting a hidden layer's values -> the four "a layer a setting hides" lines;
    //       eachSource() not calling showNodes() -> "once a setting shows the layer its animation
    //       makes the next frame due" and "...it is counted as keyframed"; fillUniforms() reading the
    //       alpha at second 0 -> "a layer a setting has shown is drawn at its animation's value"; the
    //       constructor taking no settings -> "a layer a setting hides is not drawn"; apply()
    //       answering false -> "apply() showing a layer reports the change".
    const Setting off[] = {setting("show", Setting::Type::Bool, false)};
    auto hidden = live(sceneJson(std::format(R"(
        {{"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20", "visible": {{"user": "show", "value": true}},
          "alpha": {{"animation": {{"c0": [{}], "options": {{"fps": 20, "length": 20, "mode": "loop", "wraploop": true}}}}, "value": 1}}}})",
                                             keys({{0, 1}, {10, 0}}))),
                       {}, off);
    if (!hidden) return;
    checkNotDue(hidden->renderer->nextChange(), "a layer a setting hides makes no frame due by its animation, before any frame");
    checkCount(hidden->renderer->motion().keyframed, 0, "a layer a setting hides is not counted as keyframed, before any frame");
    checkPixel(hidden->at(0), 100, 50, kClear, "a layer a setting hides is not drawn");
    checkNotDue(hidden->renderer->nextChange(), "a layer a setting hides makes no frame due by its animation");
    checkCount(hidden->renderer->motion().keyframed, 0, "a layer a setting hides is not counted as keyframed");
    const Setting on[] = {setting("show", Setting::Type::Bool, true)};
    check(hidden->renderer->apply(on), "apply() showing a layer reports the change");
    checkAbout(hidden->renderer->nextChange().value_or(-1), 0.05, "once a setting shows the layer its animation makes the next frame due");
    checkCount(hidden->renderer->motion().keyframed, 1, "once a setting shows the layer it is counted as keyframed");
    checkPixel(hidden->at(0.25), 100, 50, kHalfWhite, "a layer a setting has shown is drawn at its animation's value");
}

// GOAL (P4.166): a second record() inside one submit() throws std::logic_error.
// WHY-THIS-SHAPE: a renderer of the test's own passes the target manager's one record() on twice, the
//       second for a target of another size, since production code never records twice and the
//       refusal has no other way to be reached. That the refusal comes before anything of the first
//       recording is released is NOT graded: the break that shows it frees what the batch still uses.
// CONTROL (control_batch.sh, we_render --phase recordOnce): backend/daemon/we_render/scene_renderer.cpp,
//       record(): the "recorded once in each submit()" throw removed -> "FAIL: a second record() in
//       one submit() throws".
void recordOnce()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    std::optional<SceneFiles> files;
    const auto read = fixtureScene(files, sceneJson(R"({"id": 1, "image": "models/yellow.json", "origin": "50 25 0", "size": "20 20"})"), {});
    if (!read) return;
    SceneRenderer renderer(g->device, *read, *files, *g->compiler, {});
    struct Twice : wallpaperx::IRenderer {
        Twice(SceneRenderer& inner, const OffscreenTarget& other) : inner(inner), other(other) {}
        VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override
        {
            const VkImageLayout layout = inner.record(cmd, target);
            try {
                (void)inner.record(cmd, other);
            } catch (const std::logic_error& e) {
                threw = true;
                std::printf("we_render_test: recordOnce: the second record() said: %s\n", e.what());
            }
            return layout;
        }
        void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override
        {
            inner.submit(device, recordBatch);
        }
        SceneRenderer& inner;
        const OffscreenTarget& other;
        bool threw = false;
    };
    const OffscreenTarget& large = g->targets.create(0, 200, 100);
    const OffscreenTarget& other = g->targets.create(1, 100, 50);
    Twice twice(renderer, other);
    g->targets.render(twice, large);
    g->targets.reclaim(large);
    g->device.waitForSubmissions();
    check(twice.threw, "a second record() in one submit() throws");
    g->targets.destroy(0);
    g->targets.destroy(1);
}

// GOAL (P4.167): building a scene with ignored animations writes exactly one log line for them,
//       naming the first (its object, field and reason) and counting the rest; a scene with none
//       writes no such line.
// WHY-THIS-SHAPE: the line is the behaviour, so stderr is read while the renderer is made and the
//       line compared whole. The scene with none has a refused layer (a volume texture), so a line
//       written for any entry of the not-drawn list, not only an animation's, would show.
// CONTROL (control_batch.sh, we_render --phase ignoredLog; backend/daemon/we_render/scene_renderer.cpp,
//       Builder::report()): the count of the others not less the first -> both "names the first"
//       lines; the line written twice -> both "writes one line" lines; every entry taken for an
//       ignored animation -> "a scene with no ignored animation writes no such line".
void ignoredLog()
{
    const auto layer = [](int id, int x, double fps) {
        return std::format(R"({{"id": {}, "image": "models/white.json", "origin": "{} 25 0", "size": "10 10",
          "alpha": {{"animation": {{"c0": [{}], "options": {{"fps": {}, "length": 10, "mode": "loop"}}}}, "value": 1}}}})",
                           id, x, keys({{0, 1}, {10, 0}}), fps);
    };
    const auto lines = [](const std::string& objects, const Files& extra) -> std::optional<std::vector<std::string>> {
        bool made = false;
        const auto text = stderrOf([&] { made = live(sceneJson(objects), extra) != nullptr; });
        if (!text || !made) return std::nullopt;
        std::vector<std::string> found;
        std::istringstream in(*text);
        for (std::string line; std::getline(in, line);) {
            if (line.find("an animation is ignored") != std::string::npos) found.push_back(line);
        }
        return found;
    };
    const auto graded = [&](const std::string& objects, const std::string& want, const std::string& what) {
        const auto found = lines(objects, {});
        if (!found) return;
        checkCount(found->size(), 1, "a scene with " + what + " writes one line for them");
        const bool same = found->size() == 1 && found->front() == want;
        check(same, ("the line for " + what + " names the first and counts the rest").c_str());
        if (!same) {
            std::fprintf(stderr, "  wanted: %s\n", want.c_str());
            for (const std::string& line : *found) std::fprintf(stderr, "  got:    %s\n", line.c_str());
        }
    };
    const std::string head = "SceneRenderer: an animation is ignored and its value stays as written: object 1, "
                             "\"alpha: fps is outside 0.001 to 1000\"";
    graded(layer(1, 20, 5000) + "," + layer(2, 50, 5000) + "," + layer(3, 80, 5000), head + ", and 2 more", "three ignored animations");
    graded(layer(1, 20, 5000), head, "one ignored animation");

    Files extra = {{"materials/vol.tex", rawTexture(0, 0x43, 2, 2, 2, std::vector<std::uint8_t>(32, 255))}};
    addLayerKind(extra, "vol", R"("shader": "plain", "blending": "translucent", "textures": ["vol"])");
    const auto none = lines(layer(1, 20, 20) + R"(, {"id": 2, "image": "models/vol.json", "origin": "75 25 0", "size": "20 20"})", extra);
    if (none) checkCount(none->size(), 0, "a scene with no ignored animation writes no such line");
}

// The scroll shader as the install holds it for this test: it moves with g_Time only as far as its
// scroll speeds are not 0. It reads one include.
constexpr const char* kScroll = R"(#include "scrollpart.h"
uniform sampler2D g_Texture0;
uniform float g_Time;
uniform float g_ScrollX; // {"material":"scrollx","default":0}
uniform float g_ScrollY; // {"material":"scrolly","default":0}
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord + vec2(g_ScrollX, g_ScrollY) * g_Time);
}
)";

// GOAL (P4.168): a layer on the installed `genericimage` shader with every scroll speed 0 is still;
//       with a speed set it is due a frame at once; and a `genericimage` the package ships itself, or
//       the installed one reading an include the package ships, is due a frame at once whatever its
//       speeds.
// WHY-THIS-SHAPE: the same shader text in all four cases, from a folder standing for the install, so
//       only where a file came from and the one constant differ. Asked at second 3, where "at once"
//       (3) and "never" cannot be taken for the scene's start.
// CONTROL (control_batch.sh, we_render --phase scrollShader; backend/daemon/we_render/scene_renderer.cpp):
//       compile() never keeping the scroll parameters -> the two "no scroll set ... due no frame" and
//       "does not count" lines of the installed one; Draw::movesWithTime() answering false for a
//       program with scroll parameters -> the installed one "with a scroll set" lines; compile() not
//       asking where the two stage files came from -> the "package's own genericimage" lines; not
//       asking where the includes came from -> the "package's own include" lines; Builder::
//       unsupported() refusing every program -> the four "is drawn" lines.
void scrollShader()
{
    const Files install = {{"shaders/genericimage.vert", kVertex},
                           {"shaders/genericimage.frag", kScroll},
                           {"shaders/scrollpart.h", "// the install's\n"}};
    struct Case {
        std::string name;
        const char* pass;
        Files shipped;
        bool moves;
    };
    const char* const unset = R"("shader": "genericimage", "textures": ["white"])";
    const char* const set = R"("shader": "genericimage", "textures": ["white"], "constantshadervalues": {"scrollx": 0.5})";
    const Case cases[] = {
        {"the installed genericimage with no scroll set", unset, {}, false},
        {"the installed genericimage with a scroll set", set, {}, true},
        {"a package's own genericimage with no scroll set", unset, {{"shaders/genericimage.vert", kVertex}, {"shaders/genericimage.frag", kScroll}}, true},
        {"the installed genericimage reading a package's own include, no scroll set", unset, {{"shaders/scrollpart.h", "// the package's\n"}}, true},
    };
    for (const Case& c : cases) {
        Files extra = c.shipped;
        addLayerKind(extra, "scroll", c.pass);
        auto scene = live(sceneJson(R"({"id": 1, "image": "models/scroll.json", "origin": "50 25 0", "size": "20 20"})"), extra, {}, install);
        if (!scene) continue;
        const bool drawn = scene->renderer->notDrawn().empty();
        check(drawn, (c.name + " is drawn").c_str());
        for (const NotDrawn& item : scene->renderer->notDrawn()) std::fprintf(stderr, "  %s\n", item.what.c_str());
        if (!drawn) continue;
        scene->renderer->setTime(3);
        if (c.moves) {
            checkAbout(scene->renderer->nextChange().value_or(-1), 3.0, c.name + " is due a frame at once");
            checkCount(scene->renderer->motion().timeShaders, 1, c.name + " counts as moving with g_Time");
        } else {
            checkNotDue(scene->renderer->nextChange(), c.name + " is due no frame");
            checkCount(scene->renderer->motion().timeShaders, 0, c.name + " does not count as moving with g_Time");
        }
    }
}

// GOAL: the curve rules of valueAt() (backend/daemon/we_compat/scene_values.cpp), one line each; see
//       the messages. The handle rule is the cubic Bezier through each keyframe's handle.
// WHY-THIS-SHAPE: fields built here and given to valueAt() directly, as stillValues does. The handle
//       case puts the handles a third of the way along, where the curve's frame runs evenly with
//       its parameter and the value has a closed form (7.25); a straight line would give 5.
//       Every curve's shape is read under Continuous timing (`smooth`), where a time between frames
//       reads the curve there; under Stepped (`at`, the default) the same time reads the frame
//       before, which is graded apart, so neither model can pass for the other.
// CONTROL (control_run.sh, we_render_cpu --phase keyframeValues,
//       backend/daemon/we_compat/scene_values.cpp, unless another file is named): see each block.
void keyframeValues()
{
    using enum KeyframeTiming;
    const SettingValues none;
    const auto at = [&](const Animation& animation, double seconds, double written = 100) {
        return valueAt(Field<double>{written, animation}, {none, seconds, Stepped});
    };
    const auto smooth = [&](const Animation& animation, double seconds, double written = 100) {
        return valueAt(Field<double>{written, animation}, {none, seconds, Continuous});
    };
    Animation line;
    line.channels = {{Keyframe{0, 0.0}, Keyframe{10, 10.0}}};
    line.fps = 10;
    line.length = 20;
    line.mode = Animation::Mode::Single;

    // GOAL (P4.141): unless told otherwise a moment steps: the value holds between whole frames.
    // CONTROL: backend/daemon/we_compat/scene_values.h kKeyframeTiming made Continuous -> "FAIL: a
    //       moment not told otherwise reads keyframes by whole frames".
    check(Moment{none, 0}.timing == Stepped && valueAt(Field<double>{100, line}, {none, 0.25}) == 2 && at(line, 0.29) == 2 &&
              at(line, 0.3) == 3,
          "a moment not told otherwise reads keyframes by whole frames");
    // CONTROL: playhead() stepping whatever the timing -> "FAIL: with no handles the value runs
    //       straight between keyframes", "FAIL: level handles ease the value in and out, evenly about
    //       the middle", "FAIL: a loop starts over after its length" and "FAIL: before its first
    //       keyframe a wrapping loop is on its way there from the last".
    //       channelAt() answering the first keyframe past the last -> "FAIL: past the last keyframe the
    //       last value stands"; reach() taking a disabled handle -> "FAIL: a disabled handle bends
    //       nothing"; playhead() ending a play-once animation at twice its length -> "FAIL: a keyframe
    //       past the length is never reached: the value stops at the length"; animated() reading
    //       channel 0 for every component -> "FAIL: each channel drives its own component, and one
    //       without a channel keeps the written value".
    check(about(smooth(line, 0.25), 2.5) && about(smooth(line, 1.0), 10), "with no handles the value runs straight between keyframes");
    check(about(at(line, 1.5), 10) && about(at(line, 99), 10), "past the last keyframe the last value stands");

    // CONTROL: cubic()'s second term weighted 2 -> "FAIL: enabled handles bend the value along the
    //       cubic Bezier curve through them".
    Animation curved = line;
    curved.channels[0][0].front = {true, 10.0 / 3, 6};
    curved.channels[0][1].back = {true, -10.0 / 3, 0};
    check(about(smooth(curved, 0.5), 7.25) && about(at(curved, 0.5), 7.25),
          "enabled handles bend the value along the cubic Bezier curve through them");
    Animation off = curved;
    off.channels[0][0].front.enabled = false;
    off.channels[0][1].back.enabled = false;
    check(about(smooth(off, 0.5), 5), "a disabled handle bends nothing");
    Animation eased = line;
    eased.channels[0][0].front = {true, 5, 0};
    eased.channels[0][1].back = {true, -5, 0};
    check(about(smooth(eased, 0.5), 5) && smooth(eased, 0.25) < 2.4 && about(smooth(eased, 0.25) + smooth(eased, 0.75), 10),
          "level handles ease the value in and out, evenly about the middle");
    Animation wide = line;
    wide.channels[0][0].front = {true, 500, 0};
    wide.channels[0][1].back = {true, -500, 0};
    double last = smooth(wide, 0);
    bool rising = true;
    for (int i = 1; i <= 100; ++i) {
        const double value = smooth(wide, i / 100.0);
        rising = rising && value >= last && value >= 0 && value <= 10;
        last = value;
    }
    check(rising && about(last, 10), "a handle longer than the gap between its keyframes still gives one rising value per frame");

    // GOAL (P4.146): a handle longer than the gap keeps its slope: it reads as the same handle cut
    //       short at the other keyframe.
    // WHY-THIS-SHAPE: compared with the cut handle written out (a third of x and of y), not with a
    //       number: both go through the same curve, so only the shortening is graded. `bends` keeps a
    //       reader that drops long handles altogether (a straight line for both) from passing.
    // CONTROL: reach() shortening x only, y kept -> "FAIL: a handle three times the gap reads as the
    //       same handle cut short at the other keyframe".
    Animation tall = line;
    tall.channels[0][0].front = {true, 30, 18};
    Animation cut = line;
    cut.channels[0][0].front = {true, 10, 6};
    bool sameCurve = true;
    bool bends = false;
    for (int i = 1; i < 10; ++i) {
        sameCurve = sameCurve && about(smooth(tall, i / 10.0 - 0.03), smooth(cut, i / 10.0 - 0.03));
        bends = bends || std::abs(smooth(tall, i / 10.0 - 0.03) - (i - 0.3)) > 0.5;
    }
    check(sameCurve && bends, "a handle three times the gap reads as the same handle cut short at the other keyframe");

    // GOAL (P4.147): handles lying on the straight line between two keyframes give exactly the line.
    // WHY-THIS-SHAPE: `==`, not about(): the search for the curve's parameter is good to about 1e-14
    //       and would pass a tolerance; exactly the line is the contract. Nine times, as one alone
    //       could match by luck.
    // CONTROL: between()'s on-the-line test removed -> "FAIL: handles on the straight line between
    //       two keyframes give exactly the line".
    Animation onLine = line;
    onLine.channels[0][0].front = {true, 2, 2};
    onLine.channels[0][1].back = {true, -3, -3};
    bool exact = true;
    for (int i = 1; i < 10; ++i) {
        const double seconds = i * 0.097;
        exact = exact && smooth(onLine, seconds) == seconds * 10.0;
    }
    check(exact, "handles on the straight line between two keyframes give exactly the line");

    // GOAL (P4.143): a value read on a keyframe's frame is that keyframe's exactly, handles or not, so
    //       a true/false value animated from 0 is false at the start.
    // WHY-THIS-SHAPE: `==` again; every keyframe here has an enabled handle with a slope, so the
    //       curve search, if it ran at the keyframe, would land a few 1e-14 off.
    // CONTROL: between()'s `if (!(x > 0)) return a.value` removed -> "FAIL: a value read on a
    //       keyframe is that keyframe's exactly, with handles enabled" and "FAIL: a true/false value
    //       animated from 0 is false at the start".
    Animation bent = line;
    bent.channels = {{Keyframe{0, 0.0, {true, 3, 6}, {}}, Keyframe{5, 7.3, {true, 2, -4}, {true, -2, 1}},
                      Keyframe{10, 10.0, {}, {true, -3, 2}}}};
    check(at(bent, 0) == 0 && at(bent, 0.5) == 7.3 && smooth(bent, 0.5) == 7.3 && at(bent, 1.0) == 10,
          "a value read on a keyframe is that keyframe's exactly, with handles enabled");
    Animation rise = line;
    rise.channels = {{Keyframe{0, 0.0, {true, 3, 0.5}, {}}, Keyframe{10, 1.0}}};
    check(!valueAt(Field<bool>{true, rise}, {none, 0}) && valueAt(Field<bool>{false, rise}, {none, 1.0}),
          "a true/false value animated from 0 is false at the start");

    Animation past = line;
    past.channels = {{Keyframe{0, 0.0}, Keyframe{8, 8.0}, Keyframe{12, 12.0}}};
    past.length = 10;
    check(about(at(past, 1.0), 10) && about(at(past, 50), 10), "a keyframe past the length is never reached: the value stops at the length");

    // CONTROL: playhead() not taking a loop's frame modulo its length -> "FAIL: a loop starts over
    //       after its length"; channelAt()'s `wraps` made false -> "FAIL: a loop with wraploop runs
    //       from its last keyframe to its first, one length later".
    Animation loop = line;
    loop.mode = Animation::Mode::Loop;
    loop.length = 20;
    check(about(smooth(loop, 2.25), 2.5) && at(loop, 2.25) == 2 && at(loop, 2.0) == 0, "a loop starts over after its length");
    check(about(at(loop, 1.5), 10), "a loop without wraploop holds its last keyframe until it starts over");
    loop.wrapLoop = true;
    check(about(at(loop, 1.5), 5), "a loop with wraploop runs from its last keyframe to its first, one length later");
    Animation late = loop;
    late.channels = {{Keyframe{5, 0.0}, Keyframe{15, 10.0}}};
    check(about(smooth(late, 0.25), 2.5), "before its first keyframe a wrapping loop is on its way there from the last");

    // GOAL (P4.145): a wrapping loop with a keyframe outside 0..length meets it one length earlier or
    //       later, and its value does not jump where the loop starts over.
    // WHY-THIS-SHAPE: the no-jump half reads a millionth of a second either side of the loop point
    //       under Continuous: Stepped has no "just before". 1e-3 is a hundred times the curve's own
    //       movement in that time, and far under the jump a wrong wrap makes (15 or 5).
    // CONTROL: `wraps` made false -> "FAIL: a wrapping loop meets a keyframe past its length one
    //       length earlier, without a jump where it starts over"; the wrap taken from frame 0, not
    //       from the first keyframe -> "FAIL: a wrapping loop meets a keyframe before frame 0 one
    //       length later, without a jump where it starts over".
    Animation beyond = loop;
    beyond.channels = {{Keyframe{5, 0.0}, Keyframe{22, 17.0}}};
    check(at(beyond, 0.2) == 17 && about(at(beyond, 0.3), 17 - 17.0 / 3) && about(smooth(beyond, 2.0), 15) &&
              std::abs(smooth(beyond, 2.0 - 1e-6) - smooth(beyond, 2.0)) < 1e-3,
          "a wrapping loop meets a keyframe past its length one length earlier, without a jump where it starts over");
    Animation early = loop;
    early.channels = {{Keyframe{-5, 0.0}, Keyframe{10, 15.0}}};
    check(at(early, 1.5) == 0 && at(early, 1.6) == 1 && about(at(early, 1.2), 9) && about(smooth(early, 2.0), 5) &&
              std::abs(smooth(early, 2.0 - 1e-6) - smooth(early, 2.0)) < 1e-3,
          "a wrapping loop meets a keyframe before frame 0 one length later, without a jump where it starts over");

    // CONTROL: animated()'s relative sum dropped -> "FAIL: a relative animation adds to the written
    //       value"; playhead()'s startPaused test removed -> "FAIL: an animation that starts paused
    //       stays on its first frame".
    Animation relative = line;
    relative.relative = true;
    check(about(at(relative, 0.5, 100), 105), "a relative animation adds to the written value");
    Animation paused = line;
    paused.startPaused = true;
    check(about(at(paused, 0.5), 0), "an animation that starts paused stays on its first frame");

    // GOAL (P4.144): keyframes sharing a frame are a step: the earlier one's value before the frame,
    //       the last one's at it and after, and at frame 0 the last one's from the start.
    // CONTROL: channelAt() finding the first keyframe on the frame (lower_bound) -> "FAIL: two
    //       keyframes on one frame are a step, taken at that frame" and "FAIL: keyframes sharing frame
    //       0 are a step too, the last one's value from the start".
    Animation step = line;
    step.channels = {{Keyframe{0, 1.0}, Keyframe{5, 1.0}, Keyframe{5, 9.0}, Keyframe{10, 9.0}}};
    check(at(step, 0.49) == 1 && at(step, 0.5) == 9 && smooth(step, 0.4999) == 1 && smooth(step, 0.5) == 9 && at(step, 0.6) == 9,
          "two keyframes on one frame are a step, taken at that frame");
    Animation zero = line;
    zero.channels = {{Keyframe{0, 1.0}, Keyframe{0, 9.0}, Keyframe{10, 9.0}}};
    check(at(zero, 0) == 9 && smooth(zero, 0) == 9, "keyframes sharing frame 0 are a step too, the last one's value from the start");

    // GOAL (P4.141): at an fps that does not divide evenly the value is the same from one named change
    //       up to the last moment before the next, and at the named moment it is the next frame's.
    // WHY-THIS-SHAPE: each next moment is the one nextChange() gives, not n / fps worked out here: the
    //       contract is that the two agree, and 1/49 * 49 is under 1 in doubles. A ramp of slope 1, so
    //       frame n reads exactly n.
    // CONTROL: framesPassed()'s `(n + 1) / fps <= seconds` line removed -> "FAIL: at the moment
    //       nextChange() names, a stepped value is the next frame's (fps 24, 30, 49)"; playhead()
    //       following the time whatever the timing -> "FAIL: between two frames of its animation a
    //       stepped value holds (fps 24, 30, 49)".
    // COVERAGE-ASSERT: the frames compared are counted, 60 at each fps; a walk that stops early fails.
    Animation ramp = line;
    ramp.channels = {{Keyframe{0, 0.0}, Keyframe{100, 100.0}}};
    ramp.length = 100;
    int compared = 0;
    bool holds = true;
    bool named = true;
    for (const double fps : {24.0, 30.0, 49.0}) {
        ramp.fps = fps;
        const Field<double> field{0.0, ramp};
        double now = 0;
        for (int n = 0; n < 60; ++n) {
            const auto next = nextChange(field, {none, now, Stepped});
            if (!next || !(*next > now)) break;
            for (const double seconds : {now, (now + *next) / 2, std::nextafter(*next, 0.0)}) {
                holds = holds && valueAt(field, {none, seconds, Stepped}) == n;
            }
            named = named && valueAt(field, {none, *next, Stepped}) == n + 1;
            now = *next;
            ++compared;
        }
    }
    check(holds, "between two frames of its animation a stepped value holds (fps 24, 30, 49)");
    check(named, "at the moment nextChange() names, a stepped value is the next frame's (fps 24, 30, 49)");
    check(compared == 180, "the stepping was compared over 60 frames at each of three fps");
    if (compared != 180) std::fprintf(stderr, "  %d compared\n", compared);

    // GOAL (P4.142): an animation that plays once ends exactly at length / fps, on its last frame's
    //       value, and is due nothing from then on -- also when that moment is not a whole frame.
    // CONTROL: playhead()'s `seconds >= lastSecond` made `>` -> "FAIL: an animation that plays once
    //       ends exactly at length / fps, on its last frame (fps 49, length 1)"; change() not capping
    //       the next moment at the end -> "FAIL: an animation whose length is not a whole frame ends at
    //       length / fps".
    Animation brief = line;
    brief.fps = 49;
    brief.length = 1;
    brief.channels = {{Keyframe{0, 1.0}, Keyframe{1, 1.0}, Keyframe{1, 9.0}}};
    const Field<double> once{0.0, brief};
    const double end = 1.0 / 49;
    check(at(brief, 0) == 1 && at(brief, std::nextafter(end, 0.0)) == 1 && nextChange(once, {none, 0}) == std::optional<double>(end) &&
              at(brief, end) == 9 && !nextChange(once, {none, end}),
          "an animation that plays once ends exactly at length / fps, on its last frame (fps 49, length 1)");
    Animation odd = line;
    odd.length = 15.5;
    const Field<double> oddField{0.0, odd};
    check(nextChange(oddField, {none, 1.5}) == std::optional<double>(15.5 / 10) && !nextChange(oddField, {none, 15.5 / 10}),
          "an animation whose length is not a whole frame ends at length / fps");

    // GOAL (P4.148): a stepped loop whose length one frame is a whole multiple of (1, 0.5, 0.25) never
    //       leaves its first frame and is due nothing; other lengths, and every length under
    //       Continuous, still move.
    // CONTROL: playhead()'s `held` made false -> "FAIL: a stepped loop whose length divides one frame
    //       (1, 0.5, 0.25) stays on its first frame and is due nothing"; made true for every stepped
    //       loop -> "FAIL: a stepped loop of length 2 or 0.3 still moves"; its Stepped test removed ->
    //       "FAIL: under Continuous a loop of any length is due at once".
    bool heldStill = true;
    bool othersMove = true;
    bool smoothMoves = true;
    for (const auto& [length, divides] : {std::pair{1.0, true}, std::pair{0.5, true}, std::pair{0.25, true}, std::pair{2.0, false}, std::pair{0.3, false}}) {
        Animation tiny = line;
        tiny.mode = Animation::Mode::Loop;
        tiny.length = length;
        tiny.channels = {{Keyframe{0, 2.0}, Keyframe{length * 0.8, 7.0}}};
        const Field<double> field{0.0, tiny};
        const bool due = nextChange(field, {none, 0, Stepped}).has_value();
        if (divides) {
            for (const double seconds : {0.0, 0.05, 0.1, 0.35, 7.7}) heldStill = heldStill && at(tiny, seconds) == 2;
            heldStill = heldStill && !due;
        } else {
            othersMove = othersMove && due && at(tiny, 0.1) != 2;
        }
        smoothMoves = smoothMoves && nextChange(field, {none, 0.05, Continuous}) == std::optional<double>(0.05);
    }
    check(heldStill, "a stepped loop whose length divides one frame (1, 0.5, 0.25) stays on its first frame and is due nothing");
    check(othersMove, "a stepped loop of length 2 or 0.3 still moves");
    check(smoothMoves, "under Continuous a loop of any length is due at once");

    Animation two = line;
    two.channels.push_back({Keyframe{0, 50.0}, Keyframe{10, 60.0}});
    const Vec3 vector = valueAt(Field<Vec3>{{1, 2, 3}, two}, {none, 0.5});
    check(about(vector[0], 5) && about(vector[1], 55) && vector[2] == 3,
          "each channel drives its own component, and one without a channel keeps the written value");

    const Setting settings[] = {setting("strength", Setting::Type::Slider, 0.25)};
    const SettingValues held(settings);
    const Field<double> both{1.0, BoundAndAnimated{Binding{"strength", {}}, line}};
    check(about(valueAt(both, {held, 0.5}), 5) && boundAndAnimated(both), "a bound and animated value follows its animation over time");

    // CONTROL: change() naming the frame after the next -> "FAIL: a playing animation's next change
    //       is its next frame, on its own fps"; playhead() never stopping a play-once animation ->
    //       "FAIL: an animation that plays once changes last at its length"; change() not answering
    //       the moment itself under Continuous -> "FAIL: under Continuous a playing animation is due at
    //       once, and nothing once it has played"; varies() always true -> "FAIL: a value whose
    //       keyframes are all alike, whose animation starts paused, or that has none never changes".
    const Field<double> field{0.0, line};
    check(about(nextChange(field, {none, 0}).value_or(-1), 0.1) && about(nextChange(field, {none, 0.25}).value_or(-1), 0.3) &&
              pace(field, {none, 0}) == std::optional<double>(10.0),
          "a playing animation's next change is its next frame, on its own fps");
    check(about(nextChange(field, {none, 1.95}).value_or(-1), 2.0) && !nextChange(field, {none, 2.0}) && !pace(field, {none, 2.0}),
          "an animation that plays once changes last at its length");
    check(nextChange(field, {none, 0.25, Continuous}) == std::optional<double>(0.25) &&
              pace(field, {none, 0.25, Continuous}) == std::optional<double>(10.0) && !nextChange(field, {none, 2.0, Continuous}),
          "under Continuous a playing animation is due at once, and nothing once it has played");
    check(nextChange(Field<double>{0.0, loop}, {none, 1e6}).has_value(), "a loop never stops changing");
    Animation flat = line;
    flat.channels = {{Keyframe{0, 3.0}, Keyframe{10, 3.0}}};
    check(!nextChange(Field<double>{0.0, flat}, {none, 0}) && !nextChange(Field<double>{0.0, paused}, {none, 0}) &&
              !nextChange(Field<double>{0.0, Fixed{}}, {none, 0}) && !nextChange(Field<double>{0.0, Binding{"strength", {}}}, {held, 0}),
          "a value whose keyframes are all alike, whose animation starts paused, or that has none never changes");
}

// A one-channel animation's JSON from 0.2 at frame 0 to 0.8 at `last`; `options` is the inside of its
// options object.
std::string animationJson(const std::string& options, std::initializer_list<std::pair<double, double>> frames = {{0, 0.2}, {10, 0.8}})
{
    return std::format(R"({{"c0": [{}], "options": {{{}}}}})", keys(frames), options);
}

// The scene with `general`'s members (a JSON object's insides, not empty) and `objects`; nothing, and
// the reader's reason in `why`, when it is refused.
std::optional<Scene> sceneOf(const std::string& general, const std::string& objects, std::string* why = nullptr, const Files& extra = {})
{
    const auto files = sceneFiles(R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
        "general": {"orthogonalprojection": {"width": 100, "height": 50}, )" +
                                  general + R"(}, "objects": [)" + objects + "]}",
                                  extra);
    if (!files) return std::nullopt;
    auto scene = readScene(*files, "scene.json");
    if (!scene) {
        if (why) *why = scene.error();
        return std::nullopt;
    }
    return std::move(*scene);
}

constexpr const char* kPlainGeneral = R"("clearcolor": "0.1 0.2 0.3")";

// One white layer, id 1, whose alpha is written as `alpha`.
std::string alphaLayer(const std::string& alpha)
{
    return R"({"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20", "alpha": )" + alpha + "}";
}

const Field<double>* alphaOf(const std::optional<Scene>& scene)
{
    if (!scene || scene->objects.empty()) return nullptr;
    const auto* image = std::get_if<ImageObject>(&scene->objects.front().content);
    return image ? &image->alpha : nullptr;
}

// Whether the field reads `want` with the setting "glow" at 0.1 and at 0.9, at the start and later;
// `follows` instead: whether it reads the setting's own value each time.
bool readsAlways(const Field<double>* field, double want, bool follows = false)
{
    if (field == nullptr) return false;
    bool all = true;
    for (const double glow : {0.1, 0.9}) {
        const Setting settings[] = {setting("glow", Setting::Type::Slider, glow)};
        const SettingValues values(settings);
        for (const double seconds : {0.0, 0.35, 7.0}) all = all && valueAt(*field, {values, seconds}) == (follows ? glow : want);
    }
    return all;
}

std::string listText(const std::vector<NotDrawn>& items, bool animations = true)
{
    std::string out;
    for (const NotDrawn& item : items) {
        if (!animations && item.kind == NotDrawn::Kind::Animation) continue;
        out += std::format("{} {} {}\n", kindName(item.kind), item.object ? std::to_string(*item.object) : "-", item.what);
    }
    return out;
}

// GOAL: notDrawn() lists a script that registers audio buffers as sound-reactive and one using a
//       media hook as media, each beside its script with the same object and field, and project.json's
//       sound flag (Scene::reactsToSound) as sound-reactive for the whole scene.
// CONTROL: control_run.sh, we_render_cpu --phase musicAndSound, backend/daemon/we_compat/scene.cpp
//       notDrawn() (T34a, 2026-12-10): scripted()'s `if (media) out.push_back` removed -> "FAIL: a sound
//       script and a media script are listed beside their scripts"; the `scene.reactsToSound` push
//       removed -> "FAIL: project.json's sound flag is listed for the whole scene".
void musicAndSound()
{
    auto scene = sceneOf(kPlainGeneral, R"(
        {"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20",
         "alpha": {"script": "const a = engine.registerAudioBuffers(16);", "value": 1}},
        {"id": 2, "image": "models/white.json", "size": "20 20",
         "origin": {"script": "export function mediaPropertiesChanged(event) {}", "value": "50 25 0"}})");
    check(scene.has_value(), "a scene with a sound and a media script loads");
    if (!scene) return;
    const std::string want = "script 1 alpha\nsound-reactive 1 alpha\nscript 2 origin\nmedia 2 origin\n";
    check(listText(notDrawn(*scene)) == want, "a sound script and a media script are listed beside their scripts");
    if (listText(notDrawn(*scene)) != want) std::fprintf(stderr, "  got:\n%s", listText(notDrawn(*scene)).c_str());
    scene->reactsToSound = true;
    check(listText(notDrawn(*scene)).starts_with("sound-reactive - supportsaudioprocessing\n"),
          "project.json's sound flag is listed for the whole scene");
    check(partlySupported(notDrawn(*scene)) == "partly supported, not drawn yet: the music player and other scripted parts, "
                                               "sound-reactive parts",
          "the sentence names the music player, the other script and the sound-reactive parts");

    // GOAL: a layer's AUDIOPROCESSING switch makes it sound-reactive in whatever letter case it is
    //       written, the layer's own switch overriding its material's (the renderer's rule, addCombos),
    //       and a $media... system texture on its material lists it as media.
    // WHY-THIS-SHAPE: the material is edited in memory after loading, since the reader keeps a switch's
    //       spelling as written and the rule under test is notDrawn()'s, not the reader's. The plain
    //       layer is checked first to list neither, so the later lines are not true of any layer.
    // CONTROL: control_run.sh, we_render_cpu --phase musicAndSound, backend/daemon/we_compat/scene.cpp
    //       notDrawn() (T34a, 2026-12-10): the two addCombos lines replaced by an exact-case find in
    //       pass.combos -> "FAIL: a lower-case audioprocessing switch lists the layer as sound-reactive";
    //       the `if (image->instance) addCombos` line removed -> "FAIL: the layer's own switch off
    //       overrides its material's"; kMediaTexturePrefix made "$music" -> "FAIL: a \$media system
    //       texture lists the layer as media" (the last re-run T36a, held).
    auto plain = sceneOf(kPlainGeneral, R"(
        {"id": 7, "image": "models/white.json", "origin": "50 25 0", "size": "20 20"})");
    check(plain.has_value(), "a scene with one plain layer loads");
    if (!plain) return;
    check(listText(notDrawn(*plain)).empty(), "a plain layer lists nothing");
    const auto* image = std::get_if<ImageObject>(&plain->objects.at(0).content);
    check(image != nullptr, "the plain layer is an image");
    if (!image) return;
    MaterialPass& pass = plain->materials.at(plain->models.at(image->model).material).passes.at(0);
    pass.combos["audioprocessing"] = 1;
    check(listText(notDrawn(*plain)) == "sound-reactive 7 AUDIOPROCESSING\n",
          "a lower-case audioprocessing switch lists the layer as sound-reactive");
    pass.combos = {{"AUDIOPROCESSING", 1}};
    std::get<ImageObject>(plain->objects.at(0).content).instance = Instance{{{"AUDIOPROCESSING", 0}}, {}};
    check(listText(notDrawn(*plain)).empty(), "the layer's own switch off overrides its material's");
    pass.combos.clear();
    pass.userTextures = {std::monostate{}, SystemTexture{"$mediaThumbnail"}};
    check(listText(notDrawn(*plain)) == "media 7 $mediaThumbnail\n", "a $media system texture lists the layer as media");

    // GOAL (P4.263): an effect's material is read for what is not drawn as the layer's own is: its
    //       scripted constant, its $media texture and its sound switch list the layer.
    // WHY-THIS-SHAPE: the layer's own material is plain, so every line can only come from the effect's
    //       material, read through readScene() from the effect file.
    // CONTROL (control_batch.sh, we_render_cpu --phase musicAndSound, T36a, restored green):
    //       backend/daemon/we_compat/scene.cpp notDrawn(): the read effect's material loop run over no
    //       passes -> the line below; kMediaTexturePrefix made "$music" (T36a) -> "FAIL: an
    //       effect material's script, media texture and sound switch are listed under its layer".
    Files effectParts = {{"effects/m/effect.json", R"({"passes": [{"material": "materials/effects/m.json"}]})"},
                         {"materials/effects/m.json",
                          R"({"passes": [{"shader": "plain", "constantshadervalues": {"speed": {"script": "s", "value": 1}},
                                          "usertextures": [{"name": "$mediaThumbnail"}], "combos": {"AUDIOPROCESSING": 1}}]})"}};
    std::string why;
    auto withEffect = sceneOf(kPlainGeneral, R"({"id": 3, "image": "models/white.json", "size": "20 20",
                                                 "effects": [{"file": "effects/m/effect.json"}]})", &why, effectParts);
    check(withEffect.has_value(), "a scene whose layer has an effect with a scripted, media and sound material loads");
    if (!withEffect) {
        std::fprintf(stderr, "  %s\n", why.c_str());
        return;
    }
    const std::string wantEffect = "script 3 effect constant speed\nmedia 3 $mediaThumbnail\nsound-reactive 3 AUDIOPROCESSING\n";
    check(listText(notDrawn(*withEffect)) == wantEffect,
          "an effect material's script, media texture and sound switch are listed under its layer");
    if (listText(notDrawn(*withEffect)) != wantEffect) std::fprintf(stderr, "  got:\n%s", listText(notDrawn(*withEffect)).c_str());
}

// GOAL (P4.151-P4.159): an animation outside the reader's limits (fps 0.001 to 1000, length and
//       keyframes within 1e9 frames) is ignored, not refused: the field reads its written value at
//       every time and setting, the binding written beside it and whatever is written inside it do
//       not apply, a binding written outside it does; the limits themselves are kept; a malformed
//       binding or animation still refuses; and notDrawn() lists each such field once, as "field:
//       reason", a shared material's constant once.
// WHY-THIS-SHAPE: read through readScene() from scene.json text, since the rule is the reader's; the
//       written value (0.5) differs from the animation's first keyframe (0.2) and from both setting
//       values (0.1, 0.9), so each wrong source reads a different number. Lists are compared whole,
//       as text, because an entry in the wrong place or twice is what could be wrong.
// CONTROL (control_run.sh, we_render_cpu --phase ignoredAnimations,
//       backend/daemon/we_compat/scene.cpp): see each block.
void ignoredAnimations()
{
    using Kind = NotDrawn::Kind;
    const char* const kFpsReason = "fps is outside 0.001 to 1000";
    const char* const kLengthReason = "length is more than 1000000000 frames";
    const char* const kFrameReason = "keyframe in c0 is further than 1000000000 frames from the start";
    const std::string good = animationJson(R"("fps": 10, "length": 10, "mode": "loop")");
    const std::string bad = animationJson(R"("fps": 1000.5, "length": 10, "mode": "loop")");
    const std::string badLength = animationJson(R"("fps": 10, "length": 1000000001, "mode": "loop")");
    const std::string badFrame = animationJson(R"("fps": 10, "length": 10, "mode": "loop")", {{0, 0.2}, {1000000001, 0.8}});
    const auto bound = [](const std::string& animation) { return R"({"user": "glow", "animation": )" + animation + R"(, "value": 0.5})"; };

    // CONTROL: readLayer() refusing an animation out of range -> "FAIL: an animation with <each of the
    //       four> does not refuse the scene"; readAnimation()'s three limit tests removed (one break,
    //       each line red by its own limit) -> "FAIL: a bound field whose animation has
    //       <each of the four> reads its written value whatever the setting and the time"; readLayer()
    //       keeping the binding beside an ignored animation -> the same four lines; the three reason
    //       texts reworded (the frame limit printed with {} as 1e+09) -> "FAIL: an animation with <each>
    //       is ignored for its own reason"; each limit test made to take the limit itself (`>=`, `<=`)
    //       -> "FAIL: an animation with <each of the four limits> is kept".
    struct Case {
        const char* name;
        std::string animation;
        const char* reason;
    };
    const Case outside[] = {{"fps 1000.5", bad, kFpsReason},
                            {"fps 0.0009", animationJson(R"("fps": 0.0009, "length": 10, "mode": "loop")"), kFpsReason},
                            {"a length of 1000000001 frames", badLength, kLengthReason},
                            {"a keyframe at frame 1000000001", badFrame, kFrameReason}};
    for (const Case& given : outside) {
        std::string why;
        const auto scene = sceneOf(kPlainGeneral, alphaLayer(bound(given.animation)), &why);
        const Field<double>* alpha = alphaOf(scene);
        check(alpha != nullptr, std::format("an animation with {} does not refuse the scene", given.name).c_str());
        if (alpha == nullptr) {
            std::fprintf(stderr, "  %s\n", why.c_str());
            continue;
        }
        check(readsAlways(alpha, 0.5) && fixed(*alpha),
              std::format("a bound field whose animation has {} reads its written value whatever the setting and the time", given.name).c_str());
        check(alpha->ignoredAnimation == given.reason, std::format("an animation with {} is ignored for its own reason", given.name).c_str());
        if (alpha->ignoredAnimation != given.reason) std::fprintf(stderr, "  got: %s\n", alpha->ignoredAnimation.c_str());
    }
    const Case inside[] = {{"fps 1000", animationJson(R"("fps": 1000, "length": 10, "mode": "loop")"), ""},
                           {"fps 0.001", animationJson(R"("fps": 0.001, "length": 10, "mode": "loop")"), ""},
                           {"a length of 1000000000 frames", animationJson(R"("fps": 10, "length": 1000000000, "mode": "loop")"), ""},
                           {"a keyframe at frame 1000000000",
                            animationJson(R"("fps": 10, "length": 10, "mode": "loop")", {{0, 0.2}, {1000000000, 0.8}}), ""}};
    for (const Case& given : inside) {
        const Field<double>* alpha = nullptr;
        const auto scene = sceneOf(kPlainGeneral, alphaLayer(bound(given.animation)));
        alpha = alphaOf(scene);
        check(alpha != nullptr && std::holds_alternative<BoundAndAnimated>(alpha->source) && alpha->ignoredAnimation.empty(),
              std::format("an animation with {} is kept", given.name).c_str());
    }

    // CONTROL: readField() not making what is written inside an ignored animation Fixed -> "FAIL:
    //       <each of the three> written inside an ignored animation does not apply"; readField()
    //       making the field's own source Fixed when a layer inside it has an ignored animation ->
    //       "FAIL: a binding written outside an ignored animation still applies".
    const std::pair<const char*, std::string> inner[] = {
        {"a binding", R"({"user": "glow", "value": 0.5})"},
        {"an animation", R"({"animation": )" + good + R"(, "value": 0.5})"},
        {"a binding and an animation", bound(good)}};
    for (const auto& [name, value] : inner) {
        const auto scene = sceneOf(kPlainGeneral, alphaLayer(R"({"animation": )" + bad + R"(, "value": )" + value + "}"));
        const Field<double>* alpha = alphaOf(scene);
        check(readsAlways(alpha, 0.5) && fixed(*alpha), std::format("{} written inside an ignored animation does not apply", name).c_str());
    }
    {
        const auto scene = sceneOf(kPlainGeneral, alphaLayer(R"({"user": "glow", "value": {"animation": )" + bad + R"(, "value": 0.5}})"));
        check(readsAlways(alphaOf(scene), 0, true), "a binding written outside an ignored animation still applies");
    }

    // CONTROL: readLayer() taking a malformed binding as none -> "FAIL: a malformed binding beside an
    //       ignored animation still refuses the scene" and "... inside an ignored animation ...";
    //       readLayer() taking a malformed animation as an ignored one -> "FAIL: a malformed animation
    //       inside an ignored one still refuses the scene"; readAnimation() answering at the first limit
    //       passed, before the rest is read -> "FAIL: an animation out of range and with <each of the
    //       three> still refuses the scene"; its `fps <= 0` refusal removed -> "FAIL: an animation with
    //       fps 0 or under still refuses the scene".
    const auto refused = [](const std::string& alpha, const std::string& what) {
        std::string why;
        const auto scene = sceneOf(kPlainGeneral, alphaLayer(alpha), &why);
        // Refused by the reader, about this field: not a fixture that could not be written.
        const bool is = !scene && why.find("alpha") != std::string::npos;
        check(is, what.c_str());
        if (!is) std::fprintf(stderr, "  %s\n", scene ? "the scene loaded" : why.c_str());
    };
    refused(R"({"user": 5, "animation": )" + bad + R"(, "value": 0.5})", "a malformed binding beside an ignored animation still refuses the scene");
    refused(R"({"animation": )" + bad + R"(, "value": {"user": 5, "value": 0.5}})",
            "a malformed binding inside an ignored animation still refuses the scene");
    refused(R"({"animation": )" + bad + R"(, "value": {"animation": )" + animationJson(R"("fps": 10, "length": 10, "mode": "bogus")") +
                R"(, "value": 0.5}})",
            "a malformed animation inside an ignored one still refuses the scene");
    const std::pair<const char*, std::string> both[] = {
        {"an unknown mode", animationJson(R"("fps": 1000.5, "length": 10, "mode": "bogus")")},
        {"an fps that is not a number", animationJson(R"("fps": "fast", "length": 10, "mode": "loop")", {{2000000000, 0.2}, {2000000001, 0.8}})},
        {"keyframes in falling order", animationJson(R"("fps": 10, "length": 10, "mode": "loop")", {{2000000000, 0.2}, {0, 0.8}})}};
    for (const auto& [name, animation] : both) {
        refused(bound(animation), std::format("an animation out of range and with {} still refuses the scene", name));
    }
    for (const char* fps : {"0", "-1"}) {
        refused(bound(animationJson(std::format(R"("fps": {}, "length": 10, "mode": "loop")", fps))),
                "an animation with fps 0 or under still refuses the scene");
    }

    // CONTROL: notDrawn() putting an animation entry at the front of the list, and taking the
    //       innermost reason -> each "FAIL: notDrawn() lists one animation entry per field whose
    //       animation is ignored, as field: reason, after the field's script"; its `listed` made false
    //       -> "FAIL: a material constant's ignored animation is listed once, under the first layer,
    //       though three layers over two models share the material"; readLayer() keeping the binding
    //       beside an ignored animation -> "FAIL: bloom written off, bound, with an ignored animation
    //       is not listed as bloom"; a field with an ignored animation not listing its script ->
    //       "FAIL: ignored animations leave every other entry of notDrawn() in its place".
    const auto animated = [](const std::string& animation, const char* value) {
        return R"({"animation": )" + animation + R"(, "value": )" + value + "}";
    };
    Files extra;
    addLayerKind(extra, "ticking",
                 R"("shader": "plain", "blending": "translucent", "textures": ["white"], "constantshadervalues": {"speed": )" +
                     animated(bad, "2") + "}");
    extra.emplace_back("models/ticking2.json", model("ticking"));
    const std::string objects =
        R"({"id": 7, "image": "models/ticking.json", "origin": )" + animated(bad, R"("50 25 0")") + R"(, "scale": )" +
        animated(bad, R"("1 1 1")") + R"(, "angles": )" + animated(bad, R"("0 0 0")") + R"(, "visible": )" + animated(bad, "true") +
        R"(, "size": )" + animated(bad, R"("20 20")") + R"(, "alpha": {"script": "s", "animation": )" + badFrame +
        R"(, "value": 0.5}, "color": )" + animated(bad, animated(badLength, R"("1 1 1")").c_str()) +
        R"(, "brightness": {"script": "s", "value": )" + animated(bad, "1") + R"(}},
           {"id": 8, "image": "models/ticking.json", "origin": "50 25 0"},
           {"id": 9, "image": "models/ticking2.json", "origin": "50 25 0"})";
    const std::string general = R"("clearcolor": )" + animated(bad, R"("0.1 0.2 0.3")") + R"(, "bloom": )" +
                                R"({"user": "glow", "animation": )" + bad + R"(, "value": false}, "hdr": )" + animated(badLength, "false");
    std::string why;
    const auto scene = sceneOf(general, objects, &why, extra);
    check(scene.has_value(), "a scene with an ignored animation on every kind of field loads");
    if (!scene) {
        std::fprintf(stderr, "  %s\n", why.c_str());
    } else {
        const std::vector<NotDrawn> list = notDrawn(*scene);
        const std::string want = std::format("animation - clearcolor: {0}\nanimation - bloom: {0}\nanimation - hdr: {1}\n"
                                             "animation 7 origin: {0}\nanimation 7 scale: {0}\nanimation 7 angles: {0}\n"
                                             "animation 7 visible: {0}\nanimation 7 size: {0}\nscript 7 alpha\nanimation 7 alpha: {2}\n"
                                             "animation 7 color: {0}\nscript 7 brightness\nanimation 7 brightness: {0}\n"
                                             "animation 7 constant speed: {0}\n",
                                             kFpsReason, kLengthReason, kFrameReason);
        check(listText(list) == want,
              "notDrawn() lists one animation entry per field whose animation is ignored, as field: reason, after the field's script");
        if (listText(list) != want) std::fprintf(stderr, "  got:\n%s", listText(list).c_str());
        const auto constants = std::ranges::count_if(list, [](const NotDrawn& item) { return item.what.starts_with("constant "); });
        const auto first = std::ranges::find_if(list, [](const NotDrawn& item) { return item.what.starts_with("constant "); });
        check(scene->objects.size() == 3 && constants == 1 && first->object == std::optional<std::int64_t>(7),
              "a material constant's ignored animation is listed once, under the first layer, though three layers over two models share the material");
        check(!lists(list, Kind::Bloom) && !lists(list, Kind::Hdr) && listText(list).find("animation - bloom: ") != std::string::npos,
              "bloom written off, bound, with an ignored animation is not listed as bloom");
        const std::string sentence = partlySupported(list);
        const char* wantSentence = "partly supported, not drawn yet: scripted parts; some animations are left out";
        check(sentence == wantSentence, "the sentence for a real list names its ignored animations apart");
        if (sentence != wantSentence) std::fprintf(stderr, "  got: %s\n", sentence.c_str());
    }

    const auto others = [&](bool withAnimations) {
        const auto maybe = [&](const char* value) { return withAnimations ? animated(bad, value) : std::string(value); };
        return sceneOf(R"("bloom": true, "clearcolor": )" + maybe(R"("0.1 0.2 0.3")"),
                       R"({"id": 7, "image": "models/white.json", "origin": "50 25 0", "alpha": {"script": "s", )" +
                           (withAnimations ? R"("animation": )" + bad + ", " : std::string()) +
                           R"("value": 0.5}, "brightness": {"script": "s", "value": 1}},
                          {"id": 8, "image": "models/white.json", "visible": {"script": "s", "value": true}, "color": )" +
                           maybe(R"("1 1 1")") + "}");
    };
    const auto plain = others(false);
    const auto with = others(true);
    check(plain && with, "the same scene with and without ignored animations loads");
    if (plain && with) {
        const std::string base = listText(notDrawn(*plain));
        check(base == "bloom - bloom\nscript 7 alpha\nscript 7 brightness\nscript 8 visible\n" && listText(notDrawn(*with), false) == base &&
                  std::ranges::count(notDrawn(*with), Kind::Animation, &NotDrawn::kind) == 3,
              "ignored animations leave every other entry of notDrawn() in its place");
        if (listText(notDrawn(*with), false) != base) std::fprintf(stderr, "  without:\n%s  with:\n%s", base.c_str(), listText(notDrawn(*with)).c_str());
    }
}

// ---- effects -------------------------------------------------------------------------------------

// Effect passes, each drawn over the whole of the canvas it is given.
constexpr const char* kInvert = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord);
    gl_FragColor = vec4(vec3(1.0) - c.rgb, c.a);
}
)";

constexpr const char* kTintEffect = R"(
uniform sampler2D g_Texture0;
uniform vec3 g_Tint; // {"material":"tint","default":"1 1 1"}
varying vec2 v_TexCoord;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord);
    gl_FragColor = vec4(c.rgb * g_Tint, c.a);
}
)";

// Red: slot 0's width in pixels over 255. Green: slot 0's green. Blue: slot 1's blue.
constexpr const char* kMeasure = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
uniform vec4 g_Texture0Resolution;
varying vec2 v_TexCoord;
void main() {
    vec4 small = texSample2D(g_Texture0, v_TexCoord);
    vec4 before = texSample2D(g_Texture1, v_TexCoord);
    gl_FragColor = vec4(g_Texture0Resolution.x / 255.0, small.g, before.b, 1.0);
}
)";

// Moves with the clock.
constexpr const char* kPulseEffect = R"(
uniform sampler2D g_Texture0;
uniform float g_Time;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * (0.5 + 0.5 * sin(g_Time));
}
)";

// Not GLSL.
constexpr const char* kBroken = "void main() { this is not a shader }\n";

// The install's layer shader, standing in for the one that lays an effect's result into the scene.
const Files kComposeAssets = {{"shaders/genericimage2.vert", kVertex}, {"shaders/genericimage2.frag", kPlain}};

// An effect folder `name` whose passes are `passes` (a JSON list's insides) and fbos `fbos`, and a
// one-pass material materials/effects/<shader>.json for every shader named.
Files effectFiles(const std::string& name, const std::string& passes, const std::string& fbos = "",
                  std::initializer_list<std::pair<const char*, const char*>> shaders = {})
{
    Files files = {{"effects/" + name + "/effect.json",
                    R"({"passes": [)" + passes + "]" + (fbos.empty() ? "" : R"(, "fbos": [)" + fbos + "]") + "}"}};
    for (const auto& [shader, fragment] : shaders) {
        files.emplace_back(std::string("shaders/effects/") + shader + ".vert", kVertex);
        files.emplace_back(std::string("shaders/effects/") + shader + ".frag", fragment);
        files.emplace_back(std::string("materials/effects/") + shader + ".json",
                           std::string(R"({"passes": [{"shader": "effects/)") + shader + R"(", "blending": "normal"}]})");
    }
    return files;
}

Files joined(std::initializer_list<Files> parts)
{
    Files out;
    for (const Files& part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

// The quadrants layer 40 x 20 in the middle of the canvas, with `effects` (a JSON list's insides):
// on the 200 x 100 target, its red quarter is around (80, 40) and its white one around (120, 60).
std::string effectLayer(const std::string& effects, int id = 1, const char* origin = "50 25 0", const char* size = "40 20")
{
    return std::format(R"({{"id": {}, "image": "models/quadrants.json", "origin": "{}", "size": "{}", "effects": [{}]}})", id,
                       origin, size, effects);
}

std::size_t effectsNotDrawn(const SceneRenderer& renderer)
{
    return std::size_t(std::ranges::count(renderer.notDrawn(), NotDrawn::Kind::Effect, &NotDrawn::kind));
}

// GOAL: an effect's passes run over the layer's own picture and the result is laid where the layer
//       is: a pass drawing into a target declared at scale 2 draws into one half the layer's width,
//       a later pass reads that target and "previous" (the picture before the effect) through its
//       binds; a copy command puts one target's picture into another; a swap makes each target's name
//       the other's for the passes after it.
// WHY-THIS-SHAPE: each result pixel is one only that path makes: red is the bound target's width,
//       green the inverted picture only the half target holds, blue the untouched picture only
//       "previous" holds; without the copy or the swap the last pass reads a cleared target and the
//       layer lays nothing in, leaving the clear colour.
// CONTROL (control_batch.sh, we_render --phase effectPasses, T36a; each restored green), all in
//       backend/daemon/we_render/scene_renderer.cpp effect(): a target's `size / scale` made `size` (re-run
//       T37b at its current site, the effect's own canvases in the plan: red on the same line)
//       -> "FAIL: a pass reads a half-size target and the picture before the effect" (got red 40, not
//       20); the copy step not emitted -> "FAIL: the copied target holds the inverted picture"; the
//       std::swap of the two names removed -> "FAIL: the swapped target holds the inverted picture".
//       "previous" no longer recognised -> "FAIL: the two-pass effect is drawn" and the half-size line
//       (got 255 0 0). "previous" made the current parity was NOT red here: the first pass draws into
//       _rt_Half, so current is still previous; the copy-from-previous check below catches that one.
void effectPasses()
{
    const Files half = effectFiles("half",
                                   R"({"material": "materials/effects/invert.json", "target": "_rt_Half"},
                                      {"material": "materials/effects/measure.json",
                                       "bind": [{"name": "_rt_Half", "index": 0}, {"name": "previous", "index": 1}]})",
                                   R"({"name": "_rt_Half", "scale": 2, "format": "rgba_backbuffer"})",
                                   {{"invert", kInvert}, {"measure", kMeasure}});
    {
        auto scene = live(sceneJson(effectLayer(R"({"file": "effects/half/effect.json"})")), half, {}, kComposeAssets);
        if (!scene) return;
        check(scene->renderer->effectsDrawn() == 1 && effectsNotDrawn(*scene->renderer) == 0, "the two-pass effect is drawn");
        const Frame frame = scene->at(0);
        // The red quarter: inverted (0, 255, 255) in the half target, red (255, 0, 0) before.
        checkPixel(frame, 80, 40, {20, 255, 0, 255}, "a pass reads a half-size target and the picture before the effect");
        checkPixel(frame, 40, 40, kClear, "the effect's result covers only the layer");
    }

    const Files copied = effectFiles("copied",
                                     R"({"material": "materials/effects/invert.json", "target": "_rt_A"},
                                        {"command": "copy", "source": "_rt_A", "target": "_rt_B"},
                                        {"material": "materials/effects/plain.json", "bind": [{"name": "_rt_B", "index": 0}]})",
                                     R"({"name": "_rt_A"}, {"name": "_rt_B"})", {{"invert", kInvert}, {"plain", kPlain}});
    const Files swapped = effectFiles("swapped",
                                      R"({"material": "materials/effects/invert.json", "target": "_rt_X"},
                                         {"command": "swap", "source": "_rt_X", "target": "_rt_Y"},
                                         {"material": "materials/effects/plain.json", "bind": [{"name": "_rt_Y", "index": 0}]})",
                                      R"({"name": "_rt_X"}, {"name": "_rt_Y"})", {{"invert", kInvert}, {"plain", kPlain}});
    // A copy or swap of a target onto itself is planned as nothing: the picture passes through it.
    const Files itself = effectFiles("itself",
                                     R"({"material": "materials/effects/invert.json", "target": "_rt_S"},
                                        {"command": "copy", "source": "_rt_S", "target": "_rt_S"},
                                        {"command": "swap", "source": "_rt_S", "target": "_rt_S"},
                                        {"material": "materials/effects/plain.json", "bind": [{"name": "_rt_S", "index": 0}]})",
                                     R"({"name": "_rt_S"})", {{"invert", kInvert}, {"plain", kPlain}});
    for (const auto& [name, files] : {std::pair{"copied", copied}, std::pair{"swapped", swapped}, std::pair{"itself", itself}}) {
        auto scene = live(sceneJson(effectLayer(std::format(R"({{"file": "effects/{}/effect.json"}})", name))), files, {},
                          kComposeAssets);
        if (!scene) return;
        checkPixel(scene->at(0), 80, 40, {0, 255, 255, 255}, std::format("the {} target holds the inverted picture", name));
    }
    // GOAL: a copy from "previous" puts the picture before the effect into a target: after an inverting
    //       pass, the copied target still holds red where the layer is red.
    // CONTROL (control_batch.sh, we_render --phase effectPasses, T36a, restored green):
    //       backend/daemon/we_render/scene_renderer.cpp effect(): the `previous` source made the current
    //       parity -> "FAIL: a copy from previous holds the picture before the effect" (got 0 255 255).
    //       The self-copy skip removed -> "FAIL: the drawing raised no Vulkan validation message" (8
    //       warnings; the pixel stays right). The self-swap skip has no control: swapping a name with
    //       itself changes nothing, so its `continue` is unobservable.
    const Files fromPrevious = effectFiles("fromprevious",
                                           R"({"material": "materials/effects/invert.json"},
                                              {"command": "copy", "source": "previous", "target": "_rt_P"},
                                              {"material": "materials/effects/plain.json", "bind": [{"name": "_rt_P", "index": 0}]})",
                                           R"({"name": "_rt_P"})", {{"invert", kInvert}, {"plain", kPlain}});
    auto scene = live(sceneJson(effectLayer(R"({"file": "effects/fromprevious/effect.json"})")), fromPrevious, {}, kComposeAssets);
    if (!scene) return;
    checkPixel(scene->at(0), 80, 40, kRed, "a copy from previous holds the picture before the effect");
}

// GOAL: a value an effect's pass takes from a setting follows the setting live, with nothing rebuilt;
//       an effect whose visibility a setting turns off leaves the layer drawn as it is; an effect that
//       uses the clock makes the scene move.
// CONTROL (control_batch.sh, we_render --phase effectSettings, T36a; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: showNodes() taking every effect as shown ->
//       "FAIL: an effect turned off by its setting leaves the layer as it is"; compile() setting
//       readsTime false -> "FAIL: an effect that uses the clock is due a frame at every moment".
//       apply() returning false -> "FAIL: apply() reports the effect's setting changed" and "... the
//       switch changed". eachSource() not visiting draw constants was NOT red: apply() reports a
//       change from the settings alone. Not controlled: "a changed setting changes the effect's value in the next
//       frame" (no break found that freezes a bound effect value and leaves its first value right).
void effectSettings()
{
    const Files files = joined({effectFiles("tint", R"({"material": "materials/effects/tint.json"})", "", {{"tint", kTintEffect}}),
                                effectFiles("pulse", R"({"material": "materials/effects/pulse.json"})", "", {{"pulse", kPulseEffect}})});
    const Setting settings[] = {setting("fxtint", Setting::Type::Color, Setting::Rgb{0, 1, 1}),
                                setting("fxon", Setting::Type::Bool, true)};
    auto scene = live(sceneJson(effectLayer(
                          R"({"file": "effects/tint/effect.json", "visible": {"user": "fxon", "value": true},
                              "passes": [{"constantshadervalues": {"tint": {"user": "fxtint", "value": "1 1 1"}}}]})")),
                      files, settings, kComposeAssets);
    if (!scene) return;
    checkPixel(scene->at(0), 120, 60, {0, 255, 255, 255}, "a bound effect value starts at its setting's value");
    checkNotDue(scene->renderer->nextChange(), "an effect with no clock leaves a still scene still");
    const int modules = g_shaderModuleCalls;
    const int pipelines = g_pipelineCalls;
    check(scene->renderer->apply(std::array{setting("fxtint", Setting::Type::Color, Setting::Rgb{1, 0, 0})}),
          "apply() reports the effect's setting changed");
    checkPixel(scene->again(), 120, 60, kRed, "a changed setting changes the effect's value in the next frame");
    check(scene->renderer->apply(std::array{setting("fxon", Setting::Type::Bool, false)}), "apply() reports the switch changed");
    checkPixel(scene->again(), 120, 60, kWhite, "an effect turned off by its setting leaves the layer as it is");
    checkCount(g_shaderModuleCalls - modules, 0, "changing an effect's settings makes no shader module");
    checkCount(g_pipelineCalls - pipelines, 0, "changing an effect's settings makes no pipeline");
    scene.reset();

    auto moving = live(sceneJson(effectLayer(R"({"file": "effects/pulse/effect.json"})")), files, {}, kComposeAssets);
    if (!moving) return;
    const auto due = moving->renderer->nextChange();
    check(due && *due == moving->renderer->time() && moving->renderer->motion().timeShaders >= 1,
          "an effect that uses the clock is due a frame at every moment");
}

// GOAL: an effect that does not build is left out alone, listed by its file, and the layer is drawn
//       with the effects that do; the scene's sentence names some effects.
// CONTROL (control_batch.sh, we_render --phase effectFailure, T36a; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp effects(): a failed effect dropping all the
//       layer's effects -> "FAIL: the effect that builds is drawn beside those that do not" (and
//       the list stopped at broken); its dropEffect() call removed -> "FAIL: each effect that does
//       not build is listed alone, by its file: " and "FAIL: the sentence names some effects".
void effectFailure()
{
    const Files files = joined({effectFiles("broken", R"({"material": "materials/effects/broken.json"})", "", {{"broken", kBroken}}),
                                effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                                effectFiles("unknown", R"({"material": "materials/effects/invert.json",
                                                         "bind": [{"name": "_rt_Nowhere", "index": 1}]})")});
    auto scene = live(sceneJson(effectLayer(R"({"file": "effects/broken/effect.json"}, {"file": "effects/missing/effect.json"},
                                               {"file": "effects/invert/effect.json"}, {"file": "effects/unknown/effect.json"})")),
                      files, {}, kComposeAssets);
    if (!scene) return;
    checkPixel(scene->at(0), 80, 40, {0, 255, 255, 255}, "the effect that builds is drawn beside those that do not");
    std::string listed;
    for (const NotDrawn& item : scene->renderer->notDrawn()) {
        if (item.kind == NotDrawn::Kind::Effect) listed += item.what.substr(0, item.what.find(':')) + ";";
    }
    check(scene->renderer->effectsDrawn() == 1 &&
              listed == "\"effects/broken/effect.json\";\"effects/missing/effect.json\";\"effects/unknown/effect.json\";",
          ("each effect that does not build is listed alone, by its file: " + listed).c_str());
    check(partlySupported(scene->renderer->notDrawn()) == "partly supported, not drawn yet: some effects",
          "the sentence names some effects");
}

// GOAL: the canvases are one block every layer's take in turn, so a second, smaller layer with effects
//       adds nothing to it; canvases past the budget on their own cost the layer its effects, which is
//       drawn without them, and the scene still draws.
// CONTROL (control_batch.sh, we_render --phase effectCanvases, T37a; restored green), in
//       backend/daemon/we_render/scene_renderer.cpp makeSharedCanvases(): the block summing each
//       canvas instead of taking the furthest end -> "FAIL: a second, smaller layer with effects
//       takes no canvas memory of its own". The budget line is NOT controlled now: the T36a break,
//       budget() accepting a plan whose canvases alone pass the budget (`canvases <= budget` test
//       dropped), was NOT red at T37a.
void effectCanvases()
{
    const Files files = effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}});
    const std::string effect = R"({"file": "effects/invert/effect.json"})";
    std::uint64_t one = 0;
    {
        auto scene = live(sceneJson(effectLayer(effect)), files, {}, kComposeAssets);
        if (!scene) return;
        one = scene->renderer->canvasBytes();
    }
    {
        auto scene = live(sceneJson(effectLayer(effect) + "," + effectLayer(effect, 2, "20 10 0", "20 10")), files, {}, kComposeAssets);
        if (!scene) return;
        check(scene->renderer->effectsDrawn() == 2 && one > 0 && scene->renderer->canvasBytes() == one,
              "a second, smaller layer with effects takes no canvas memory of its own");
        if (scene->renderer->canvasBytes() != one) {
            std::fprintf(stderr, "  one layer %llu bytes, two %llu\n", (unsigned long long)one,
                         (unsigned long long)scene->renderer->canvasBytes());
        }
        const Frame frame = scene->at(0);
        checkPixel(frame, 80, 40, {0, 255, 255, 255}, "the larger layer's effect is drawn");
        checkPixel(frame, 35, 75, {0, 255, 255, 255}, "the smaller layer's effect is drawn over the same memory");
    }
    {
        // Two 8192 x 8192 pictures are 512 MiB, past the 384 MiB budget whatever the textures take.
        auto scene = live(sceneJson(effectLayer(effect, 1, "50 25 0", "8192 8192")), files, {}, kComposeAssets);
        if (!scene) return;
        const auto& notDrawn = scene->renderer->notDrawn();
        const auto effect = std::ranges::find(notDrawn, NotDrawn::Kind::Effect, &NotDrawn::kind);
        const bool dropped = effectsNotDrawn(*scene->renderer) == 1 && scene->renderer->effectsDrawn() == 0 &&
                             effect->what.find("budget") != std::string::npos;
        check(dropped && scene->renderer->canvasBytes() == 0, "canvases past the budget cost the layer its effects");
        // Left of and above the middle of a layer far larger than the canvas: its red quarter.
        checkPixel(scene->at(0), 60, 30, kRed, "the layer is drawn without its effects");
    }
}

// Adds a fifth of white, alpha included, to whatever it is drawn onto.
constexpr const char* kAddFifth = R"(
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(0.2, 0.2, 0.2, 0.2);
}
)";

// Slot 0's alpha as an opaque grey, times g_Tint.
constexpr const char* kShowAlpha = R"(
uniform sampler2D g_Texture0;
uniform vec3 g_Tint; // {"material":"tint","default":"1 1 1"}
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(vec3(texSample2D(g_Texture0, v_TexCoord).a) * g_Tint, 1.0);
}
)";

// GOAL (P4.263): a target an effect keeps ("unique") carries its picture from one scene time to the
//       next: a blending first draw onto it starts from the picture as the last time left it, so each
//       new scene time adds one step (0.2, 0.4, 0.6 of alpha); a redraw at the same time adds none; a
//       setting change on a paused scene shows without a step; and its memory, its own two pictures,
//       is counted in keptCanvasBytes().
// WHY-THIS-SHAPE: the kept target's alpha is laid in as an opaque grey, so the pixel reads the
//       accumulated alpha directly (51, 102, 153) rather than through the laying-in's blend; exact
//       values, not "increasing", so two steps a time or a missed first step each fail. The tint
//       changed and returned on a paused scene must reproduce the frame before it, which holds only if
//       neither redraw stepped.
// CONTROL: see each check.
// An effect "trail" that adds a fifth of alpha to a target it keeps, then shows that target's alpha as
// grey, times g_Tint.
Files trailFiles()
{
    Files files = {{"effects/trail/effect.json",
                    R"({"passes": [{"material": "materials/effects/addfifth.json", "target": "_rt_Trail"},
                                   {"material": "materials/effects/showalpha.json", "bind": [{"name": "_rt_Trail", "index": 0}]}],
                        "fbos": [{"name": "_rt_Trail", "unique": true}]})"},
                   {"materials/effects/addfifth.json", R"({"passes": [{"shader": "effects/addfifth", "blending": "additive"}]})"}};
    for (Files more = effectFiles("unused", "", "", {{"addfifth", kAddFifth}, {"showalpha", kShowAlpha}}); const auto& file : more) {
        if (!file.first.starts_with("effects/") && file.first != "materials/effects/addfifth.json") files.push_back(file);
    }
    return files;
}

void keptCanvas()
{
    const Files files = trailFiles();
    const Setting settings[] = {setting("trailtint", Setting::Type::Color, Setting::Rgb{1, 1, 1})};
    auto scene = live(sceneJson(effectLayer(R"({"file": "effects/trail/effect.json",
                                                "passes": [{}, {"constantshadervalues": {"tint": {"user": "trailtint", "value": "1 1 1"}}}]})")),
                      files, settings, kComposeAssets);
    if (!scene) return;
    const bool drawn = scene->renderer->effectsDrawn() == 1 && effectsNotDrawn(*scene->renderer) == 0;
    check(drawn, "an effect blending onto a target it keeps is drawn");
    if (!drawn) {
        std::fprintf(stderr, "  %s", listText(scene->renderer->notDrawn()).c_str());
        return;
    }
    // The layer is 40 x 20 scene units, so its canvas is 40 x 20 pixels, and the kept target two of them.
    // CONTROL (control_batch.sh, we_render --phase keptCanvas, T37a, restored green):
    //       backend/daemon/we_render/scene_renderer.cpp, where construction adds to m_keptCanvasBytes:
    //       `2 *` made `1 *` -> "FAIL: a kept target's two pictures are counted as its memory".
    const std::uint64_t kept = scene->renderer->keptCanvasBytes();
    check(kept == 2 * 40 * 20 * 4, "a kept target's two pictures are counted as its memory");
    if (kept != 2 * 40 * 20 * 4) std::fprintf(stderr, "  kept %llu bytes\n", (unsigned long long)kept);

    const Frame t0 = scene->at(0);
    const Frame t1 = scene->at(1);
    const Frame t1again = scene->again();
    const Frame t2 = scene->at(2);
    const auto grey = [](const Frame& f) { return int(f.at(80, 40).r); };
    std::printf("we_render_test: keptCanvas: grey at times 0, 1, 1 again, 2: %d %d %d %d\n", grey(t0), grey(t1), grey(t1again),
                grey(t2));
    // CONTROL (control_batch.sh, we_render --phase keptCanvas, T36a, re-run T37b, restored green):
    //       backend/daemon/we_render/scene_renderer.cpp effect(): the Copy step before a blending first
    //       draw onto a kept target removed -> "FAIL: each new scene time adds one fifth of alpha ...".
    const bool stepped = std::abs(grey(t0) - 51) <= 3 && std::abs(grey(t1) - 102) <= 3 && std::abs(grey(t2) - 153) <= 3;
    check(stepped, "each new scene time adds one fifth of alpha to a kept target: 0.2, 0.4, 0.6");
    // CONTROL: same file, Applied::drawnInto() stepping at every frame (`steppedTo == seconds` test
    //       dropped) -> "FAIL: a redraw at the same scene time is identical" and "FAIL: a setting changed
    //       and changed back on a paused scene draws no step".
    check(t1again.bgra == t1.bgra, "a redraw at the same scene time is identical");

    // GOAL: a setting change on a paused scene shows at once, without a step.
    // CONTROL: the "shows" line has none of its own (eachSource() not visiting constants was NOT red);
    //       the "changed back" line is controlled by the drawnInto() break above.
    check(scene->renderer->apply(std::array{setting("trailtint", Setting::Type::Color, Setting::Rgb{0, 0, 0})}),
          "apply() reports the trail's tint changed");
    const Frame dark = scene->again();
    checkPixel(dark, 80, 40, {0, 0, 0, 255}, "a setting change on a paused kept-canvas scene shows");
    scene->renderer->apply(std::array{setting("trailtint", Setting::Type::Color, Setting::Rgb{1, 1, 1})});
    const Frame back = scene->again();
    check(back.bgra == t2.bgra, "a setting changed and changed back on a paused scene draws no step");
}

// Red: slot 0's width over 1023, green its height from g_TexelSize, blue one less the picture's blue
// times g_TextureReductionScale.
constexpr const char* kMeasureWide = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Texture0Resolution;
uniform vec2 g_TexelSize;
uniform float g_TextureReductionScale;
varying vec2 v_TexCoord;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord);
    gl_FragColor = vec4(g_Texture0Resolution.x / 1023.0, 1.0 / (g_TexelSize.y * 1023.0),
                        (1.0 - c.b) * g_TextureReductionScale, 1.0);
}
)";

// A 640 x 320 quadrants layer scaled by an eighth, so 80 x 40 of the 100 x 50 canvas: 160 x 80 pixels
// on the 200 x 100 target at Cover, a quarter of its own size; its red quarter is around (60, 30) and
// its white one around (140, 70).
std::string bigLayer(const std::string& effects)
{
    return std::format(R"({{"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "640 320",
                           "scale": "0.125 0.125 1", "effects": [{}]}})",
                       effects);
}

// GOAL: a layer's effect canvases are made at the size it covers on the target, not its own: a 640 x
// 320 layer covering 160 x 80 pixels gets canvases a sixteenth of its own area once that view is kept,
// prepare() alone never shrinking them; prepare() for a Free-mode zoom that makes it cover more grows
// them before any keep(), four steps (a quarter of a doubling) past it, and keep() alone never grows
// them; keeping Cover again shrinks them only when they were made for more than twice what it asks; a
// view with the scene wholly off its target asks nothing. The effect's shader is told
// the layer's own size all the same, through g_Texture0Resolution and g_TexelSize, with
// g_TextureReductionScale 1, and the picture is laid where it was, also after the kept view's sets
// were rewritten for remade canvases.
// WHY-THIS-SHAPE: the shader writes the sizes it is given into the pixel, so a size reported as the
//       smaller canvas's (160, 80) reads 40 and 20 rather than 160 and 80, and a reduction scale of 0
//       (no default in the shader) blanks the blue; canvasBytes() is read between the steps, as the
//       block is what the change is meant to shrink. Cover asks 2 target pixels a scene unit, step 16;
//       a zoom of 2 asks step 32 and is made for 36, which a zoom of 2.35 (step 35.7, rounded up to 36)
//       fits and Cover's 16 is past a doubling under; a zoom of 1.65 (27.6, so 28) is made for 32,
//       exactly a doubling over Cover, the edge the shrink must not cross; a zoom of 4 is past it.
// CONTROL (control_batch.sh, we_render --phase canvasFootprint, T37a; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: canvasExtent() ignoring the scale -> "FAIL: a
//       layer covering a quarter ..."; prepare() fitting (shrinking) instead of growCanvases() -> "FAIL:
//       prepare() leaves canvases made for more ..."; prepare()'s growth skipped -> "FAIL: prepare() for
//       a Free-mode zoom of 2 ..."; keep() fitting to any other need -> "FAIL: keep() alone leaves ...";
//       kGrowHeadroom 0 -> "FAIL: a zoom of 2.35 ..."; keep() counting a view asking nothing as the
//       least -> "FAIL: a view with the scene wholly off ..."; shrink past two doublings -> "FAIL: Cover
//       shown after a zoom of 2 ..."; `>=` a doubling -> "FAIL: ... zoom of 1.65 ..."; shrinks of more
//       than two doublings skipped -> "FAIL: ... zoom of 4 ..."; g_TextureReductionScale 0, or the
//       canvas slot's resolution() giving the made size -> "FAIL: ... told the layer's own size";
//       remakeCanvases() not calling writeSets() -> "FAIL: the effect draws the same after ...".
void canvasFootprint()
{
    const Files files = effectFiles("measurewide", R"({"material": "materials/effects/measurewide.json"})", "",
                                    {{"measurewide", kMeasureWide}});
    auto scene = live(sceneJson(bigLayer(R"({"file": "effects/measurewide/effect.json"})")), files, {}, kComposeAssets);
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    constexpr std::uint64_t own = 2ull * 640 * 320 * 4;
    constexpr std::uint64_t covered = 2ull * 160 * 80 * 4;
    const auto keepOnly = [&](const Placement& placement) {
        renderer.place(placement);
        const SceneRenderer::View view = renderer.viewFor(200, 100, placement);
        renderer.keep(std::span(&view, 1));
        return renderer.canvasBytes();
    };
    // As the daemon draws a screen: prepared, then kept.
    const auto show = [&](const Placement& placement) {
        renderer.place(placement);
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        return keepOnly(placement);
    };
    const std::uint64_t unsized = renderer.canvasBytes();
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    check(renderer.canvasBytes() == unsized, "prepare() leaves canvases made for more than its view asks as they are");
    const std::uint64_t atCover = show(Placement{});
    std::printf("we_render_test: canvasFootprint: canvas block %llu bytes with no target, %llu at Cover\n",
                (unsigned long long)unsized, (unsigned long long)atCover);
    // The block is each image's memory, which a device may pad, so sixteen times fewer pixels are not
    // sixteen times fewer bytes.
    check(unsized >= own && atCover >= covered && atCover <= unsized / 8,
          "a layer covering a quarter of its own size has canvases of that size once its view is kept");
    const Frame frame = scene->at(0);
    // 640 and 320 over 1023, as bytes.
    checkPixel(frame, 60, 30, {160, 80, 255, 255}, "an effect on smaller canvases is told the layer's own size");
    checkPixel(frame, 140, 70, {160, 80, 0, 255}, "the layer's picture is laid where it was on smaller canvases");

    const std::uint64_t notGrown = keepOnly(Placement{PositionMode::Free, 2.0, 0, 0});
    check(notGrown == atCover, "keep() alone leaves the canvases as they are for a view asking more");
    renderer.place(Placement{PositionMode::Free, 2.0, 0, 0});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const std::uint64_t zoomed = renderer.canvasBytes();
    check(zoomed >= 4 * covered && zoomed > 2 * atCover && zoomed <= unsized / 2,
          "prepare() for a Free-mode zoom of 2 makes the canvases at least twice as large each way, before keep()");
    check(keepOnly(Placement{PositionMode::Free, 2.0, 0, 0}) == zoomed, "keeping the zoom of 2 prepared leaves them so");
    const std::uint64_t ahead = show(Placement{PositionMode::Free, 2.35, 0, 0});
    check(ahead == zoomed, "a zoom of 2.35 shown after one of 2 fits the headroom the canvases grew with");
    const std::uint64_t offTarget = show(Placement{PositionMode::Free, 1.0, 5.0, 0});
    check(offTarget == zoomed, "a view with the scene wholly off its target leaves the canvases as they are");
    const std::uint64_t pastHeadroom = show(Placement{});
    check(pastHeadroom == atCover, "Cover shown after a zoom of 2 makes the canvases Cover's size again: 2 and "
                                   "its headroom are past a doubling");
    const std::uint64_t edge = show(Placement{PositionMode::Free, 1.65, 0, 0});
    const std::uint64_t within = show(Placement{});
    check(edge > atCover && within == edge,
          "Cover shown after a zoom of 1.65 leaves the canvases made for it: with its headroom, exactly a doubling");
    show(Placement{PositionMode::Free, 4.0, 0, 0});
    const std::uint64_t back = show(Placement{});
    check(back == atCover, "Cover shown after a zoom of 4 makes the canvases Cover's size again: past a doubling");
    if (notGrown != atCover || ahead != zoomed || offTarget != zoomed || pastHeadroom != atCover || within != edge ||
        back != atCover || zoomed < 4 * covered) {
        std::fprintf(stderr,
                     "  kept unprepared %llu, zoomed %llu bytes, 2.35 after it %llu, off the target %llu, Cover after "
                     "it %llu, 1.65 %llu, Cover after it %llu, Cover after 4 %llu\n",
                     (unsigned long long)notGrown, (unsigned long long)zoomed, (unsigned long long)ahead, (unsigned long long)offTarget,
                     (unsigned long long)pastHeadroom, (unsigned long long)edge, (unsigned long long)within,
                     (unsigned long long)back);
    }
    checkPixel(scene->again(), 60, 30, {160, 80, 255, 255}, "the effect draws the same after its canvases are made again");
}

// GOAL: a target an effect keeps stays at its layer's own size while the other canvases are made
// smaller and larger, and its picture carries on through both: each new scene time still adds one
// fifth of alpha.
// WHY-THIS-SHAPE: a kept target made anew starts transparent, so the step after the change would read
//       51 rather than 102 or 153; the other canvases' block is read to show a remake happened.
// CONTROL (control_batch.sh, we_render --phase keptCanvasResize, T37a; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: canvasExtent() ignoring the scale -> "FAIL: the
//       canvases not kept are made smaller, then larger"; kept canvases sized like the others
//       (canvasExtent()'s kept branch and remakeCanvases()'s kept skip removed) -> "FAIL: a kept
//       target's picture carries on ..."; construction counting one picture per kept canvas into
//       m_keptCanvasBytes -> "FAIL: the kept target stays at its layer's own size". No resize can move
//       that figure: it is fixed at construction, so the line guards the count, not a resize.
void keptCanvasResize()
{
    auto scene = live(sceneJson(bigLayer(R"({"file": "effects/trail/effect.json"})")), trailFiles(), {}, kComposeAssets);
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    // As the daemon draws a screen: prepared, then kept.
    const auto show = [&](const Placement& placement) {
        renderer.place(placement);
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        const SceneRenderer::View view = renderer.viewFor(200, 100, placement);
        renderer.keep(std::span(&view, 1));
    };
    const auto grey = [](const Frame& f) { return int(f.at(100, 50).r); };
    const int first = grey(scene->at(0));
    const std::uint64_t unsized = renderer.canvasBytes();
    show(Placement{});
    const std::uint64_t shrunk = renderer.canvasBytes();
    const std::uint64_t keptShrunk = renderer.keptCanvasBytes();
    const int second = grey(scene->at(1));
    show(Placement{PositionMode::Free, 4.0, 0, 0});
    const std::uint64_t grown = renderer.canvasBytes();
    const std::uint64_t keptGrown = renderer.keptCanvasBytes();
    const int third = grey(scene->at(2));
    std::printf("we_render_test: keptCanvasResize: block %llu, %llu, %llu; kept %llu, %llu; grey %d %d %d\n",
                (unsigned long long)unsized, (unsigned long long)shrunk, (unsigned long long)grown,
                (unsigned long long)keptShrunk, (unsigned long long)keptGrown, first, second, third);
    check(shrunk < unsized && grown > shrunk, "the canvases not kept are made smaller, then larger");
    check(keptShrunk == 2ull * 640 * 320 * 4 && keptGrown == keptShrunk, "the kept target stays at its layer's own size");
    check(std::abs(first - 51) <= 3 && std::abs(second - 102) <= 3 && std::abs(third - 153) <= 3,
          "a kept target's picture carries on while the other canvases change size");
}

// GOAL: prepare() has no default shortfall policy, so every caller says what a failed growth does.
// WHY-THIS-SHAPE: a default argument is not part of the function type, so a type trait on &prepare
//       cannot see it; a call expression in a concept can. A concept, not a bare requires-expression,
//       since outside a template an invalid call there is a hard error rather than false.
// CONTROL (by hand, T37a): `= CanvasShortfall::Throw` added to prepare()'s last parameter in
//       backend/daemon/we_render/scene_renderer.h -> the build stops at this static_assert ("prepare()
//       takes no default shortfall policy"); restored, builds.
template <class R> concept PreparesWithoutPolicy = requires(R& r) { r.prepare(1u, 1u); };
static_assert(!PreparesWithoutPolicy<SceneRenderer>, "prepare() takes no default shortfall policy");

// GOAL: canvases made again while a frame drawn with the old ones may still be running free nothing
//       the GPU still reads, and keep() returns with no old canvas block held.
// WHY-THIS-SHAPE: targets.render() and reclaim() do not wait, so each prepare() growing the canvases
//       for a zoom of 4 remakes them with the frame just submitted possibly pending; Live::again()
//       waits after every frame and could never catch a free in use. Whether a frame is still pending
//       is the GPU's timing, so a block held before keep() is counted and printed, not asserted (a
//       round count catching none says the property went unexercised); after keep() none may be held,
//       every round. The validation layer judges "in use", as in resize.
// CONTROL: see the checks below; each patched backend/daemon/we_render/scene_renderer.cpp.
// COVERAGE-ASSERT: every round must remake the canvases (control: prepare()'s growth skipped -> "FAIL:
//       each prepare() for a zoom of 4 ..."), so the loop cannot go quiet without a remake to judge.
void deferredFree()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    const Files files = effectFiles("measurewide", R"({"material": "materials/effects/measurewide.json"})", "",
                                    {{"measurewide", kMeasureWide}});
    auto scene = live(sceneJson(bigLayer(R"({"file": "effects/measurewide/effect.json"})")), files, {}, kComposeAssets);
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    const int before = g->device.validationCounter()->load();
    const auto keepView = [&](const Placement& placement) {
        const SceneRenderer::View view = renderer.viewFor(200, 100, placement);
        renderer.keep(std::span(&view, 1));
    };
    const Placement near{PositionMode::Free, 1.0, 0, 0};
    const Placement far{PositionMode::Free, 4.0, 0, 0};
    const int rounds = 24;
    int heldBeforeKeep = 0;
    int heldAfterKeep = 0;
    int remade = 0;
    for (int round = 0; round < rounds; ++round) {
        renderer.place(near);
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        keepView(near);
        if (renderer.holdsRetired()) ++heldAfterKeep;
        const std::uint64_t small = renderer.canvasBytes();
        // Several frames queued, so the last is more often still pending at the remake.
        for (int frame = 0; frame < 3; ++frame) {
            g->targets.render(renderer, *scene->target);
            g->targets.reclaim(*scene->target);
        }
        renderer.place(far);
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        if (renderer.canvasBytes() > small) ++remade;
        if (renderer.holdsRetired()) ++heldBeforeKeep;
        g->targets.render(renderer, *scene->target);
        g->targets.reclaim(*scene->target);
        keepView(far);
        if (renderer.holdsRetired()) ++heldAfterKeep;
    }
    g->device.waitForSubmissions();
    std::printf("we_render_test: deferredFree: %d of %d growths remade the canvases, %d with a frame still pending\n",
                remade, rounds, heldBeforeKeep);
    check(remade == rounds, "each prepare() for a zoom of 4 after keeping a zoom of 1 makes the canvases again");
    // CONTROL (control_batch.sh, we_render --phase deferredFree, T37a, restored green):
    //       backend/daemon/we_render/scene_renderer.cpp keep(): both dropRetired() calls removed, and
    //       freeRetired() freeing nothing -> "FAIL: keep() returns with no old canvas block held".
    //       keep()'s dropRetired() calls removed alone were NOT red: on NVIDIA the frames had finished,
    //       so remakeCanvases()'s own freeRetired() freed the blocks before keep() returned.
    check(heldAfterKeep == 0, "keep() returns with no old canvas block held");
    // Not gated on heldBeforeKeep: a remake that frees at once never holds a block, so that count is
    // itself what the break below zeroes.
    if (heldBeforeKeep == 0) {
        std::printf("we_render_test: deferredFree: no growth found a frame still pending; keep()'s shrinks may still remake under one\n");
    }
    if (g->device.validationLayerActive()) {
        // CONTROL (control_batch.sh, we_render --phase deferredFree, T37a, restored green):
        //       backend/daemon/we_render/scene_renderer.cpp remakeCanvases(): pending frames no longer
        //       recorded in Retired::readBy, so freeRetired() frees the old block at once
        //       -> "FAIL: canvases made again with a frame in flight free nothing it reads".
        check(g->device.validationCounter()->load() == before, "canvases made again with a frame in flight free nothing it reads");
    } else {
        std::printf("we_render_test: deferredFree: no validation layer, so freeing in use is not graded\n");
    }
}

// GOAL (P4.286): a scene first built wholly off its screen has its effect canvases made at the least
//       scale, no larger than a build in view makes them, and the first prepare() with the scene moved
//       into view grows them to at least what a build in view makes.
// WHY-THIS-SHAPE: two screen sizes, because the least canvas side (64 pixels) hides the growth on a
//       small one. On the in-process manager test's 64 x 24 screen the layer asks 0.08 of its own size
//       each way, under the floor of 64 / 320 = 0.2, so built off screen, built in view and moved into
//       view all make 128 x 64 canvases and the move creates no image. On 200 x 100 it asks 0.25
//       (160 x 80), past the floor, so the off-screen build is smaller and the move grows it.
// CONTROL (control_batch.sh, --phase offScreenFirst, T38a; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: the off-screen build's m_canvasScale set to
//       kMostScale -> "FAIL: on a 64 x 24 screen ... alike" (off 1966080 against in 65536); set to the
//       in-view scale -> "FAIL: a scene built wholly off its 200 x 100 screen ..." (163840); prepare()'s
//       growCanvases() call removed -> "FAIL: the first prepare() with the scene moved into view ...".
void offScreenFirst()
{
    const Files files = effectFiles("measurewide", R"({"material": "materials/effects/measurewide.json"})", "",
                                    {{"measurewide", kMeasureWide}});
    const Placement off{PositionMode::Free, 1.0, 8.0, 0};
    const Placement in{PositionMode::Free, 1.0, 0, 0};
    // The canvas block as built for a first target of w x h laid out as `first`, then after prepare()
    // with the scene in view on it.
    const auto measure = [&](std::uint32_t w, std::uint32_t h, const Placement& first) -> std::optional<std::array<std::uint64_t, 2>> {
        auto scene = live(sceneJson(bigLayer(R"({"file": "effects/measurewide/effect.json"})")), files, {}, kComposeAssets,
                          SceneRenderer::FirstTarget{w, h, first, {{w, h}}});
        if (!scene) return std::nullopt;
        const std::uint64_t built = scene->renderer->canvasBytes();
        scene->renderer->place(in);
        scene->renderer->prepare(w, h, CanvasShortfall::Throw);
        return std::array{built, scene->renderer->canvasBytes()};
    };
    const auto smallOff = measure(64, 24, off);
    const auto smallIn = measure(64, 24, in);
    const auto largeOff = measure(200, 100, off);
    const auto largeIn = measure(200, 100, in);
    if (!smallOff || !smallIn || !largeOff || !largeIn) return;
    std::printf("we_render_test: offScreenFirst: canvas block built then in view, bytes: 64 x 24 off %llu %llu, in "
                "%llu %llu; 200 x 100 off %llu %llu, in %llu %llu\n",
                (unsigned long long)(*smallOff)[0], (unsigned long long)(*smallOff)[1], (unsigned long long)(*smallIn)[0],
                (unsigned long long)(*smallIn)[1], (unsigned long long)(*largeOff)[0], (unsigned long long)(*largeOff)[1],
                (unsigned long long)(*largeIn)[0], (unsigned long long)(*largeIn)[1]);
    constexpr std::uint64_t least = 2ull * 128 * 64 * 4;
    constexpr std::uint64_t covered = 2ull * 160 * 80 * 4;
    check((*smallOff)[0] == (*smallIn)[0] && (*smallOff)[1] == (*smallOff)[0] && (*smallIn)[1] == (*smallIn)[0],
          "on a 64 x 24 screen the least canvas side covers what the layer asks: built off it, in view and moved "
          "into view alike");
    check((*largeOff)[0] == (*smallOff)[0] && (*largeOff)[0] >= least && (*largeOff)[0] < covered,
          "a scene built wholly off its 200 x 100 screen has its canvases made at the least scale");
    check((*largeIn)[0] >= covered && (*largeOff)[1] >= (*largeIn)[0],
          "the first prepare() with the scene moved into view grows its canvases to what a build in view makes");
}

// A Free-mode zoom dragged 0.5 -> 3 -> 0.5 a thirty-second of a doubling a step, each in-between zoom a
// quarter step off so no need lands on a whole step: 82 up, 3, 82 down, 0.5.
std::vector<double> dragZooms()
{
    std::vector<double> out;
    for (int k = 1; k <= 82; ++k) out.push_back(0.5 * std::exp2((k + 0.25) / 32));
    out.push_back(3.0);
    for (int k = 82; k >= 1; --k) out.push_back(0.5 * std::exp2((k + 0.25) / 32));
    out.push_back(0.5);
    return out;
}

// The bigLayer() quadrants under an invert effect, built for Free zoom `zoom` on the 200 x 100 target,
// prepared, kept and drawn: its frame and its canvas block.
std::optional<std::pair<Frame, std::uint64_t>> builtAt(const Files& files, double zoom)
{
    const Placement at{PositionMode::Free, zoom, 0, 0};
    auto scene = live(sceneJson(bigLayer(R"({"file": "effects/invert/effect.json"})")), files, {}, kComposeAssets,
                      SceneRenderer::FirstTarget{200, 100, at, {{200, 100}}});
    if (!scene) return std::nullopt;
    scene->renderer->place(at);
    scene->renderer->prepare(200, 100, CanvasShortfall::Throw);
    const SceneRenderer::View view = scene->renderer->viewFor(200, 100, at);
    scene->renderer->keep(std::span(&view, 1));
    Frame frame = scene->again();
    return std::pair{std::move(frame), scene->renderer->canvasBytes()};
}

// GOAL (P4.287-P4.290): a Free-mode zoom dragged 0.5 -> 3 -> 0.5, each step placed, prepared, drawn and
//       kept as the daemon's render pass does, (a) remakes the effect canvases at most 7 times going up and
//       2 coming down; (b) never waits for the GPU in prepare(), nor in keep() on a step that remade
//       nothing; (c) draws at zoom 3 what a renderer built at zoom 3 draws; (d) ends with the canvas
//       block a build at the last shrink's need has.
// WHY-THIS-SHAPE: the counts follow the step rule (scene_renderer.cpp): need = ceil(16 log2(2 zoom)),
//       growth to need + 4, shrink to the need once made for more than 16 steps over it, the layer's
//       scale floored at 64 / 320 = 0.2. Worked through every step (t38a model.py), sizes change at needs
//       11, 16, 21, 26, 31, 36, 41 going up (7) and at 28 and 11 coming down (2); the first 10 steps sit on
//       the floor. A remake is counted from images created (an interposed vkCreateImage), not from
//       canvasBytes(), which padding can leave equal across two sizes. Waits are counted at the
//       interposed vkWaitForFences, not timed: a wall-clock bound would grade the machine's load. keep()
//       on a remake step waits for frames drawn with the old block by contract (P4.283), so those waits
//       are printed. The end state is the need-11 build, not the start's: 11 is under a doubling over 0,
//       so the drag ends on 129 x 64 canvases where it began on 128 x 64.
// CONTROL: each check below names its break in backend/daemon/we_render/scene_renderer.cpp; all run
//       through control_batch.sh, --phase zoomDrag, T38a, each restored green.
// COVERAGE-ASSERT: all 166 steps run and at least one remake seen, so a drag that stops early or
//       never remakes cannot pass (a) and (b) on nothing. Red under prepare()'s growth removed ("0
//       remakes up, 0 down").
void zoomDrag()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    const Files files = effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}});
    const Placement start{PositionMode::Free, 0.5, 0, 0};
    const std::vector<double> zooms = dragZooms();
    std::uint64_t before = 0;
    std::uint64_t after = 0;
    std::optional<Frame> dragged;
    int steps = 0, grows = 0, shrinks = 0, prepareWaits = 0, quietKeepWaits = 0, remakeKeepWaits = 0;
    std::vector<double> quietMs, remakeMs;
    {
        auto scene = live(sceneJson(bigLayer(R"({"file": "effects/invert/effect.json"})")), files, {}, kComposeAssets,
                          SceneRenderer::FirstTarget{200, 100, start, {{200, 100}}});
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        before = renderer.canvasBytes();
        using Clock = std::chrono::steady_clock;
        for (const double zoom : zooms) {
            const Placement at{PositionMode::Free, zoom, 0, 0};
            const int images0 = g_imagesCreated;
            const int waits0 = g_fenceWaits;
            const auto t0 = Clock::now();
            renderer.place(at);
            renderer.prepare(200, 100, CanvasShortfall::Throw);
            const auto t1 = Clock::now();
            const int prepared = g_fenceWaits - waits0;
            const bool grew = g_imagesCreated != images0;
            g->targets.render(renderer, *scene->target);
            g->targets.reclaim(*scene->target);
            const int images1 = g_imagesCreated;
            const int waits1 = g_fenceWaits;
            const auto t2 = Clock::now();
            const SceneRenderer::View view = renderer.viewFor(200, 100, at);
            renderer.keep(std::span(&view, 1));
            const auto t3 = Clock::now();
            const bool shrank = g_imagesCreated != images1;
            const int kept = g_fenceWaits - waits1;
            ++steps;
            grows += grew;
            shrinks += shrank;
            prepareWaits += prepared;
            (grew || shrank ? remakeKeepWaits : quietKeepWaits) += kept;
            (grew || shrank ? remakeMs : quietMs)
                .push_back(std::chrono::duration<double, std::milli>((t1 - t0) + (t3 - t2)).count());
            if (zoom == 3.0) dragged = scene->again();
        }
        after = renderer.canvasBytes();
    }
    const auto quantile = [](std::vector<double> v, double q) {
        if (v.empty()) return 0.0;
        std::ranges::sort(v);
        return v[std::size_t(q * double(v.size() - 1))];
    };
    std::printf("we_render_test: zoomDrag: %d steps, %d remakes up, %d down; fence waits: prepare %d, keep on quiet steps %d, "
                "keep on remake steps %d; prepare+keep ms quiet median %.3f max %.3f, remake median %.3f max %.3f; "
                "canvas block %llu bytes before, %llu after\n",
                steps, grows, shrinks, prepareWaits, quietKeepWaits, remakeKeepWaits, quantile(quietMs, 0.5),
                quantile(quietMs, 1.0), quantile(remakeMs, 0.5), quantile(remakeMs, 1.0), (unsigned long long)before,
                (unsigned long long)after);
    check(steps == int(zooms.size()) && grows + shrinks > 0 && dragged.has_value(),
          "the zoom drag ran every step and remade the canvases at least once");
    // CONTROL: kGrowHeadroom 0 -> "FAIL: a zoom dragged 0.5 -> 3 remakes ...".
    check(grows <= 7, "a zoom dragged 0.5 -> 3 remakes the canvases at most 7 times");
    // CONTROL: keep()'s shrink taken past 4 steps instead of 16 -> "FAIL: ... back to 0.5 remakes ..." (7 down).
    check(shrinks <= 2, "a zoom dragged 3 -> back to 0.5 remakes the canvases at most 2 times");
    // CONTROL: prepare() starting with m_device.waitForSubmissions() -> "FAIL: prepare() never waits ..."
    //       (161 waits): red only where the last step's frame is still pending, which one just submitted is.
    check(prepareWaits == 0, "prepare() never waits for the GPU during a zoom drag");
    // CONTROL: keep() starting with m_device.waitForSubmissions() -> "FAIL: keep() on a step that remade
    //       nothing ..." (156 waits).
    check(quietKeepWaits == 0, "keep() on a step that remade nothing never waits for the GPU");

    const auto direct = builtAt(files, 3.0);
    // The need-11 build: 0.79 asks 16 log2(1.58) = 10.6, so 11.
    const auto endState = builtAt(files, 0.79);
    if (!direct || !endState || !dragged) return;
    int differing = 0;
    int worst = 0;
    for (std::uint32_t y = 0; y < 100; ++y) {
        for (std::uint32_t x = 0; x < 200; ++x) {
            const Rgba a = dragged->at(x, y);
            const Rgba b = direct->first.at(x, y);
            const int d = std::max({std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)});
            worst = std::max(worst, d);
            differing += d > 3;
        }
    }
    std::printf("we_render_test: zoomDrag: at zoom 3, %d of 20000 pixels differ from a build at 3 by more than 3 (worst %d); "
                "need-11 build's block %llu bytes\n",
                differing, worst, (unsigned long long)endState->second);
    // At zoom 3 the quadrants' edges cross the target through its middle: 100 rows and 200 columns.
    // Two pixels per crossing allow the canvases' differing sizes to put an edge a pixel apart; canvases
    // left at 0.5's 128 x 64 are stretched 3.75 times and blur each edge over about 7 pixels.
    // CONTROL: prepare()'s growCanvases() call removed -> "FAIL: at zoom 3 the dragged renderer draws
    //       ..." (1184 pixels, worst 118; 200, worst 18, restored).
    check(differing <= 600, "at zoom 3 the dragged renderer draws what a renderer built at zoom 3 draws");
    // Bytes, so padding can hide a size change of a few pixels: a break must move the block a step.
    // CONTROL: keep()'s shrink to the need + 8 steps -> "FAIL: after the drag back to 0.5 ..."
    //       (65536 against 73728).
    check(after == endState->second, "after the drag back to 0.5 the canvas block is what a build at the last shrink's need makes");
}

// GOAL (P4.263): an effect whose conditions test a switch that one of its passes' programs holds at
//       another value than the effect was planned with is refused alone, by a message naming which
//       source set it -- the pass's material, or the scene's value for that pass -- and the layer is
//       still drawn.
// WHY-THIS-SHAPE: two passes set MODE 1 then 0, so the effect is planned with the later 0 while the
//       first pass's program holds 1; the second pass's own condition is what makes MODE tested. The
//       same effect with the 1 moved from the material to the scene's entry must name the scene
//       instead, so a message that always names one source fails one of the two.
// CONTROL (control_batch.sh, we_render --phase effectConditions, T36a, each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: effect()'s conditionsMisread() call removed ->
//       both "FAIL: ... is refused, naming ..." lines (and the layer drawn inverted); conditionsMisread()
//       naming the material where the scene's value set it -> "FAIL: ... naming the scene's value".
void effectConditions()
{
    const auto files = [](const char* firstCombos) {
        Files out = effectFiles("split", R"({"material": "materials/effects/modeon.json"},
                                           {"material": "materials/effects/modeoff.json", "conditions": [{"MODE": 1}]})");
        out.insert(out.end(), {{"shaders/effects/invert.vert", kVertex},
                               {"shaders/effects/invert.frag", kInvert},
                               {"materials/effects/modeon.json",
                                std::string(R"({"passes": [{"shader": "effects/invert", "blending": "normal", "combos": {)") + firstCombos + "}}]}"},
                               {"materials/effects/modeoff.json",
                                R"({"passes": [{"shader": "effects/invert", "blending": "normal", "combos": {"MODE": 0}}]})"}});
        return out;
    };
    const struct {
        const char* name;
        const char* materialCombos;
        const char* sceneEntry;
        const char* source;
    } cases[] = {{"its material", R"("MODE": 1)", R"({"file": "effects/split/effect.json"})", "its material \"materials/effects/modeon.json\""},
                 {"the scene's value", "",
                  R"({"file": "effects/split/effect.json", "passes": [{"combos": {"MODE": 1}}]})", "the scene's value for that pass"}};
    for (const auto& given : cases) {
        auto scene = live(sceneJson(effectLayer(given.sceneEntry)), files(given.materialCombos), {}, kComposeAssets);
        if (!scene) return;
        std::string what;
        for (const NotDrawn& item : scene->renderer->notDrawn()) {
            if (item.kind == NotDrawn::Kind::Effect) what += item.what;
        }
        const bool named = what.find("switch \"MODE\"") != std::string::npos && what.find(given.source) != std::string::npos &&
                           what.find("sets to 1 where it was read as 0") != std::string::npos;
        check(scene->renderer->effectsDrawn() == 0 && effectsNotDrawn(*scene->renderer) == 1 && named,
              std::format("an effect whose passes set a tested switch differently is refused, naming {}", given.name).c_str());
        if (!named) std::fprintf(stderr, "  listed: %s\n", what.c_str());
        checkPixel(scene->at(0), 80, 40, kRed, std::format("the layer whose effect {} set is drawn without it", given.name));
    }
}

// The glow's built-in materials with stand-in shaders written here: the first pass keeps what is over
// the threshold, times the strength; the blurs copy; the last adds the result to the frame.
Files glowAssets()
{
    constexpr const char* clipVertex = R"(
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec2 v_TexCoord;
void main() {
    gl_Position = vec4(a_Position, 1.0);
    v_TexCoord = a_TexCoord;
}
)";
    constexpr const char* bright = R"(
uniform sampler2D g_Texture0;
uniform float g_BloomStrength; // {"material":"bloomstrength","default":1}
uniform float g_BloomThreshold; // {"material":"bloomthreshold","default":0.5}
varying vec2 v_TexCoord;
void main() {
    vec3 c = texSample2D(g_Texture0, v_TexCoord).rgb;
    gl_FragColor = vec4(max(c - vec3(g_BloomThreshold, g_BloomThreshold, g_BloomThreshold), vec3(0.0, 0.0, 0.0)) * g_BloomStrength, 1.0);
}
)";
    constexpr const char* add = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(texSample2D(g_Texture0, v_TexCoord).rgb + texSample2D(g_Texture1, v_TexCoord).rgb, 1.0);
}
)";
    constexpr const char* copy = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord);
}
)";
    Files files = {{"shaders/glowbright.vert", clipVertex}, {"shaders/glowbright.frag", bright},
                   {"shaders/glowcopy.vert", clipVertex},   {"shaders/glowcopy.frag", copy},
                   {"shaders/glowadd.vert", clipVertex},    {"shaders/glowadd.frag", add}};
    const std::pair<const char*, const char*> passes[] = {{"glowbright", R"("_rt_FullFrameBuffer")"},
                                                          {"glowcopy", R"("_rt_4FrameBuffer")"},
                                                          {"glowcopy", R"("_rt_8FrameBuffer")"},
                                                          {"glowadd", R"("_rt_FullFrameBuffer", "_rt_Bloom")"}};
    for (std::size_t i = 0; i < kGlowMaterials.size(); ++i) {
        files.emplace_back(std::string(kGlowMaterials[i]),
                           std::format(R"({{"passes": [{{"shader": "{}", "textures": [{}]}}]}})", passes[i].first, passes[i].second));
    }
    return files;
}

// A 100 x 50 scene whose general block also holds `general`, its left half a grey (128) layer, the right
// its clear colour, every channel of which is under 0.3.
std::string glowScene(const std::string& general)
{
    return R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
               "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50})" +
           general + R"(}, "objects": [{"id": 1, "image": "models/greylayer.json", "origin": "25 25 0", "size": "50 50"}]})";
}

// The glow's built-in materials as a package of its own could ship them: no pass reads the frame. The
// first draws a constant, the blurs copy, the last lays the glow's result over the whole frame.
Files framelessGlowAssets()
{
    Files files = glowAssets();
    files.emplace_back("shaders/glowflat.vert", R"(
attribute vec3 a_Position;
void main() {
    gl_Position = vec4(a_Position, 1.0);
}
)");
    files.emplace_back("shaders/glowflat.frag", R"(
void main() {
    gl_FragColor = vec4(0.2, 0.4, 0.6, 1.0);
}
)");
    const std::pair<const char*, const char*> passes[] = {{"glowflat", ""},
                                                          {"glowcopy", R"("_rt_4FrameBuffer")"},
                                                          {"glowcopy", R"("_rt_8FrameBuffer")"},
                                                          {"glowcopy", R"("_rt_Bloom")"}};
    for (std::size_t i = 0; i < kGlowMaterials.size(); ++i) {
        std::erase_if(files, [&](const auto& file) { return file.first == kGlowMaterials[i]; });
        files.emplace_back(std::string(kGlowMaterials[i]),
                           std::format(R"({{"passes": [{{"shader": "{}", "textures": [{}]}}]}})", passes[i].first, passes[i].second));
    }
    return files;
}

bool listsKind(const std::vector<NotDrawn>& items, NotDrawn::Kind kind)
{
    return std::ranges::contains(items, kind, &NotDrawn::kind);
}

// GOAL (P4.294): the scene-wide glow runs over the finished frame through its four built-in materials, fed
//       the general block's bloom values: it brightens what is over the threshold by the strength and
//       leaves the rest; a strength bound to a setting follows it live with no new shader module or
//       pipeline; bloom a setting turns off runs none of the glow's passes and leaves the frame as it is;
//       a still glow scene is due no frame.
// WHY-THIS-SHAPE: stand-in shaders with exact arithmetic, so the expected pixels are worked out here:
//       grey 0.5 over threshold 0.3 at strength 1 adds 0.2 (128 -> 179), at 0.5 adds 0.1 (-> 154); the
//       clear colour's channels are all under the threshold. Pixels deep inside each half, where the
//       quarter and eighth pictures' filtering cannot reach across the edge. "No glow pass" is counted
//       as render passes begun (the glow adds exactly four: three pictures and the reopened target),
//       measured on the steady glow-on frame, not the first, which may set things up.
// CONTROL: control_batch.sh, we_render --phase sceneGlow, backend/daemon/we_render/scene_renderer.cpp
//       (T39a, NVIDIA with validation, each restored green): record()'s glow block (and its split count)
//       made `false && ...` -> "FAIL: the glow brightens what is over the threshold by the strength";
//       glowDraws() giving the last pass Blend::Add -> "FAIL: the glow leaves what is under the threshold
//       as it is"; eachSource() taking a glow draw as moving with time -> "FAIL: a glow leaves a still
//       scene still"; apply() not storing Slider settings (still answering true) -> "FAIL: a glow strength
//       bound to a setting follows it in the next frame"; record() running the glow's three picture
//       passes whatever `shown`, only the combine kept to it -> "FAIL: a glow a setting turns off runs
//       none of its four passes" alone (the pixel stayed grey); apply() calling vkCreateShaderModule ->
//       "FAIL: changing the glow's settings makes no shader module"; glow() keeping Bloom once built ->
//       "FAIL: a glow that builds is not listed as not drawn". Not controlled: "...makes no pipeline" (no
//       break found that makes a pipeline from apply() without a device handle there).
void sceneGlow()
{
    Files extra;
    addLayerKind(extra, "greylayer", R"("shader": "plain", "blending": "translucent", "textures": ["grey"])");
    const Setting settings[] = {setting("glowon", Setting::Type::Bool, true), setting("glowstrength", Setting::Type::Slider, 1.0)};
    {
        auto scene = live(glowScene(R"(, "bloom": {"user": "glowon", "value": false}, "bloomthreshold": 0.3,
                                      "bloomstrength": {"user": "glowstrength", "value": 0.25})"),
                          extra, settings, joined({kComposeAssets, glowAssets()}));
        if (!scene) return;
        check(!listsKind(scene->renderer->notDrawn(), NotDrawn::Kind::Bloom), "a glow that builds is not listed as not drawn");
        const Frame on = scene->at(0);
        checkPixel(on, 40, 50, {179, 179, 179, 255}, "the glow brightens what is over the threshold by the strength");
        checkPixel(on, 160, 50, kClear, "the glow leaves what is under the threshold as it is");
        checkNotDue(scene->renderer->nextChange(), "a glow leaves a still scene still");
        const int modules = g_shaderModuleCalls;
        const int pipelines = g_pipelineCalls;
        check(scene->renderer->apply(std::array{setting("glowstrength", Setting::Type::Slider, 0.5)}),
              "apply() reports the glow's strength changed");
        const int passesOn0 = g_renderPasses;
        checkPixel(scene->again(), 40, 50, {154, 154, 154, 255}, "a glow strength bound to a setting follows it in the next frame");
        const int passesOn = g_renderPasses - passesOn0;
        check(scene->renderer->apply(std::array{setting("glowon", Setting::Type::Bool, false)}), "apply() reports the glow switched off");
        const int passesOff0 = g_renderPasses;
        checkPixel(scene->again(), 40, 50, kGrey, "a glow a setting turns off leaves the frame as it is");
        checkCount(passesOn - (g_renderPasses - passesOff0), 4, "a glow a setting turns off runs none of its four passes");
        checkCount(g_shaderModuleCalls - modules, 0, "changing the glow's settings makes no shader module");
        checkCount(g_pipelineCalls - pipelines, 0, "changing the glow's settings makes no pipeline");
    }
    // GOAL (P4.295): with hdr on, a glow that builds turns the Hdr entry into HdrGlow ("HDR glow") and
    //       drops Bloom; the same scene whose glow cannot build keeps Hdr and Bloom and reads "glow".
    // WHY-THIS-SHAPE: through a renderer, since the rewrite is the renderer's (notDrawnText hands the
    //       sentence a list made by hand and so never reaches it); both sides, since a rewrite done
    //       whether or not the glow built passes the first alone.
    // CONTROL: control_batch.sh, we_render --phase sceneGlow, backend/daemon/we_render/scene_renderer.cpp
    //       glow() (T39a, each restored green): the Hdr -> HdrGlow loop removed -> "FAIL: an HDR scene
    //       whose glow builds lists HDR glow, not HDR or the glow" and "... reads HDR glow"; the loop moved
    //       before the `if (!draws)` return -> "FAIL: a glow that does not build stays listed, its HDR not
    //       made HDR glow".
    {
        auto hdr = live(glowScene(R"(, "bloom": true, "hdr": true, "bloomthreshold": 0.3)"), extra, {},
                        joined({kComposeAssets, glowAssets()}));
        if (!hdr) return;
        const std::vector<NotDrawn> listed = hdr->renderer->notDrawn();
        check(listsKind(listed, NotDrawn::Kind::HdrGlow) && !listsKind(listed, NotDrawn::Kind::Hdr) &&
                  !listsKind(listed, NotDrawn::Kind::Bloom),
              "an HDR scene whose glow builds lists HDR glow, not HDR or the glow");
        check(partlySupported(listed) == "partly supported, not drawn yet: HDR glow", "an HDR scene whose glow builds reads HDR glow");
    }
    // GOAL (P4.296): a glow whose materials never read the frame (as a package's own could) still gets
    //       the frame copy and pictures it draws through: it records with no validation message and draws.
    // WHY-THIS-SHAPE: the reader accepts such a glow -- glowDraws() refuses only an unknown picture, one
    //       read before it is drawn, or a texture file -- so the renderer's forced frame copy is the only
    //       thing that makes its pictures; the pixel is the constant the stand-ins carry (0.2 0.4 0.6).
    //       Validation is graded by the harness after every phase.
    // CONTROL: control_batch.sh, we_render --phase sceneGlow, backend/daemon/we_render/scene_renderer.cpp
    //       (T39a, restored green): the builder's `r.m_readsFrame = true;` removed -> the validation layer
    //       stops the run at "[vulkan] vkCmdPipelineBarrier(): pImageMemoryBarriers[1].image is
    //       VK_NULL_HANDLE" before the pixel is read; so the forced flag is not redundant.
    {
        auto frameless = live(glowScene(R"(, "bloom": true)"), extra, {}, joined({kComposeAssets, framelessGlowAssets()}));
        if (!frameless) return;
        check(!listsKind(frameless->renderer->notDrawn(), NotDrawn::Kind::Bloom), "a glow that never reads the frame builds");
        checkPixel(frameless->at(0), 40, 50, {51, 102, 153, 255}, "a glow whose materials never read the frame draws");
    }
    // GOAL (P4.297): a scene whose glow materials are missing still draws, without the glow, and lists it.
    // CONTROL: control_batch.sh, we_render --phase sceneGlow, backend/daemon/we_render/scene_renderer.cpp
    //       glow() (T39a, each restored green): Bloom erased before the `if (!draws)` return -> "FAIL: a glow
    //       that does not build stays listed, its HDR not made HDR glow"; the return made a throw ->
    //       "FAIL: sceneGlow: unexpected exception: SceneRenderer: the glow does not build" (the scene is
    //       never drawn, so the red is the phase's, not the pixel line's).
    auto missing = live(glowScene(R"(, "bloom": true, "hdr": true)"), extra, {}, kComposeAssets);
    if (!missing) return;
    checkPixel(missing->at(0), 40, 50, kGrey, "a scene whose glow materials are missing draws without the glow");
    const std::vector<NotDrawn> listed = missing->renderer->notDrawn();
    check(listsKind(listed, NotDrawn::Kind::Bloom) && listsKind(listed, NotDrawn::Kind::Hdr) &&
              !listsKind(listed, NotDrawn::Kind::HdrGlow) && partlySupported(listed) == "partly supported, not drawn yet: glow",
          "a glow that does not build stays listed, its HDR not made HDR glow");
}

// CONTROL (test side): set to 71 with 70 scenes present -> "FAIL: at least the 70 scenes this library
//       held are found"; set back.
constexpr int kRealSceneFloor = 70;
// Not a whole number of any likely frame or loop time.
constexpr double kRealLaterSeconds = 2.37;

// `item`'s project.json read as the daemon reads it, or nothing when it has none; one that does not open
// for another reason is a harness fault.
std::optional<std::expected<Project, std::string>> projectOf(const fs::path& item)
{
    const fs::path file = item / kProjectName;
    const int raw = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (raw < 0) {
        if (errno != ENOENT && errno != ENOTDIR) harnessFailure(file.string() + " could not be opened by the test: " + std::strerror(errno));
        return std::nullopt;
    }
    const UniqueFd fd(raw);
    auto bytes = wallpaperx::manifest::readToEnd(fd.get(), kMaxProjectBytes);
    if (!bytes) return std::unexpected(std::string("it is not read: ") + std::strerror(bytes.error()));
    return parseProject(*bytes);
}

// The user's library under WALLPAPERX_TEST_STEAMAPPS: its workshop folder and the install's assets,
// opened once and checked, since SceneFiles reads an empty descriptor as "no install", which would
// turn the test's failed open into layers the renderer refuses. Nothing when the phase cannot run,
// having said why.
struct RealLibrary {
    fs::path workshop;
    fs::path assets;
    UniqueFd assetsFd;
};

std::optional<RealLibrary> realLibrary(const char* phase)
{
    const char* root = std::getenv("WALLPAPERX_TEST_STEAMAPPS");
    RealLibrary library;
    library.workshop = root ? fs::path(root) / "workshop/content/431960" : fs::path();
    library.assets = root ? fs::path(root) / "common/wallpaper_engine/assets" : fs::path();
    std::error_code ec;
    if (!root || !*root || !fs::is_directory(library.workshop, ec) || !fs::is_directory(library.assets, ec)) {
        wallpaperx::testing::notVerified(phase, "WALLPAPERX_TEST_STEAMAPPS names no steamapps folder with Wallpaper Engine items");
        return std::nullopt;
    }
    const int assetsRaw = ::open(library.assets.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (assetsRaw < 0) {
        harnessFailure(library.assets.string() + " could not be opened by the test: " + std::strerror(errno));
        return std::nullopt;
    }
    library.assetsFd = UniqueFd(assetsRaw);
    return library;
}

// One of the user's items opened as the daemon opens it (backend/daemon/scene_wallpaper.cpp
// openSceneItem()): its project.json names the scene's file, and the package is found by the shared
// rule. Built with the project.json settings at their own values: what the daemon builds a scene
// with when no screen has set any.
struct RealScene {
    fs::path pkg;
    std::optional<Project> project;
    std::optional<SceneFiles> files;
    std::optional<Scene> scene;
    std::vector<Setting> settings;
};

// NotScene: no scene at all. Refused: a scene production would not set, with the reason printed.
// Fault: the test's own failure, reported as a harness fault.
enum class RealOpen { NotScene, Refused, Fault, Opened };

RealOpen openRealScene(const fs::path& item, const RealLibrary& library, RealScene& out)
{
    // GOAL: P4.248 -- an item holding a scene package whose project.json is missing or does not parse is
    //       counted as a refused scene: the daemon would refuse to set it.
    // WHY-THIS-SHAPE: skipping it, as an item that is no scene, would let a stricter project.json rule
    //       shrink the denominator instead of failing the "no scene refused" line.
    // CONTROL (test side): a scratch steamapps holding scene.pkg beside a project.json of "{", scene.pkg
    //       alone, and a third item below, run by hand 2026-12-09 (T33b) -> "real items: 3 scenes, 2
    //       refused" and "FAIL: every real scene draws".
    const auto project = projectOf(item);
    if (!project || !*project) {
        std::error_code pkgEc;
        if (fs::exists(item / "scene.pkg", pkgEc) || fs::exists(item / "gifscene.pkg", pkgEc)) {
            std::fprintf(stderr, "  %s refused: it holds a scene package but its project.json is %s\n", item.c_str(),
                         project ? ("not read: " + project->error()).c_str() : "missing");
            return RealOpen::Refused;
        }
        if (project) {
            std::fprintf(stderr, "  %s: its project.json is not read, so it is not taken as a scene: %s\n", item.c_str(),
                         project->error().c_str());
        }
        return RealOpen::NotScene;
    }
    if ((*project)->kind != Project::Kind::Scene) return RealOpen::NotScene;
    // From here on the item is the user's scene and every refusal is production's: reading the
    // scene is part of drawing it.
    const auto offered = sceneWallpaper(**project);
    if (!offered) {
        std::fprintf(stderr, "  %s refused: %s\n", item.c_str(), offered.error().c_str());
        return RealOpen::Refused;
    }
    // What a client offers of the settings, for the log: a setting left out keeps its own value.
    for (const std::string& why : offered->leftOut) std::fprintf(stderr, "  %s: %s\n", item.c_str(), why.c_str());
    out.pkg = item / offered->wallpaper.assetName;
    const int raw = ::open(out.pkg.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    // GOAL: P4.248 -- only a package that is not there is the scene's refusal; any other open failure
    //       (descriptors run out, permission) is the test's, reported as a harness fault.
    // CONTROL (test side): an item whose scene.pkg is mode 000, run by hand 2026-12-09 (T33b) ->
    //       "FAIL (harness): .../scene.pkg could not be opened by the test: Permission denied".
    if (raw < 0) {
        if (errno != ENOENT && errno != ENOTDIR) {
            harnessFailure(out.pkg.string() + " could not be opened by the test: " + std::strerror(errno));
            return RealOpen::Fault;
        }
        std::fprintf(stderr, "  %s refused: the package does not open: %s\n", out.pkg.c_str(), std::strerror(errno));
        return RealOpen::Refused;
    }
    const int assetsCopy = ::fcntl(library.assetsFd.get(), F_DUPFD_CLOEXEC, 0);
    if (assetsCopy < 0) {
        harnessFailure(library.assets.string() + " could not be opened again by the test: " + std::strerror(errno));
        ::close(raw);
        return RealOpen::Fault;
    }
    auto package = Package::open(UniqueFd(raw));
    if (!package) {
        ::close(assetsCopy);
        std::fprintf(stderr, "  %s refused: the package does not open: %s\n", out.pkg.c_str(), package.error().c_str());
        return RealOpen::Refused;
    }
    out.files.emplace(std::move(*package), UniqueFd(assetsCopy));
    auto scene = readScene(*out.files, (*project)->file);
    if (!scene) {
        std::fprintf(stderr, "  %s refused: the scene is not read: %s\n", out.pkg.c_str(), scene.error().c_str());
        return RealOpen::Refused;
    }
    out.scene = std::move(*scene);
    for (const Setting& setting : (*project)->settings) {
        if (holdsValue(setting.type)) out.settings.push_back(setting);
    }
    out.project = **project;
    return RealOpen::Opened;
}

// GOAL: every one of the user's scenes (at least the 70 the library held) is read, built with its
//       project.json settings and drawn to a picture, with no scene and no image layer refused.
void realItems()
{
    const auto library = realLibrary("the real-item phase");
    if (!library) return;
    Gpu* g = gpu();
    if (g == nullptr) return;
    int scenes = 0;
    int refused = 0;
    int refusedLayers = 0;
    int flat = 0;
    // Scenes due another frame at their start, and those of them whose later picture differs.
    int moving = 0;
    int movedOn = 0;
    // Its own error code: a walk that ends early must not look like a walk that finished.
    std::error_code walkEc;
    for (fs::directory_iterator it(library->workshop, walkEc), end; !walkEc && it != end; it.increment(walkEc)) {
        RealScene real;
        const RealOpen opened = openRealScene(it->path(), *library, real);
        if (opened == RealOpen::NotScene) continue;
        ++scenes;
        if (opened != RealOpen::Opened) {
            refused += opened == RealOpen::Refused;
            continue;
        }
        const fs::path& pkg = real.pkg;
        const Scene* scene = &*real.scene;
        const SceneFiles& files = *real.files;
        const std::vector<Setting>& settings = real.settings;
        try {
            const auto started = std::chrono::steady_clock::now();
            SceneRenderer renderer(g->device, *scene, files, *g->compiler, settings);
            const auto pixels = wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, 640, 360);
            const double firstFrame = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            g->targets.destroy(0);
            // For the report: what of the scene's effects is drawn, and the memory it holds.
            const std::size_t dropped = effectsNotDrawn(renderer);
            if (renderer.effectsDrawn() + dropped > 0) {
                std::printf("we_render_test: effects %s: %zu drawn, %zu not; canvases %.1f MiB, kept %.1f MiB, textures %.1f MiB "
                            "(of %.1f), first frame %.2f s\n",
                            it->path().filename().c_str(), renderer.effectsDrawn(), dropped, double(renderer.canvasBytes()) / (1 << 20),
                            double(renderer.keptCanvasBytes()) / (1 << 20), double(renderer.textureMemory().held) / (1 << 20),
                            double(renderer.textureMemory().before) / (1 << 20), firstFrame);
                for (const NotDrawn& item : renderer.notDrawn()) {
                    if (item.kind == NotDrawn::Kind::Effect) std::printf("we_render_test:   not drawn: %s\n", item.what.c_str());
                }
            }
            // Drawn again later in its own time; a throw there counts the scene as refused.
            const bool due = renderer.nextChange().has_value();
            renderer.setTime(kRealLaterSeconds);
            const auto later = wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, 640, 360);
            g->targets.destroy(0);
            moving += due;
            movedOn += due && later != pixels;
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
    std::printf("we_render_test: real items: %d scenes, %d refused, %d layers refused, %d drawn as one flat colour\n", scenes,
                refused, refusedLayers, flat);
    std::fflush(stdout);
    if (walkEc) {
        harnessFailure("could not list " + library->workshop.string() + " to its end: " + walkEc.message());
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
    // GOAL (P4.169): every real scene is also drawn at a later time of its own clock, and the time
    //       reaches the picture: of the scenes that say a frame is due, at least one draws a different
    //       picture later.
    // WHY-THIS-SHAPE: "at least one", not "each": a scene may rightly look the same 2.37 s on (a long
    //       first frame, a change off the canvas). This library held 8 such scenes; with none found
    //       the line fails rather than passing on nothing compared. A later frame that throws is
    //       counted by "every real scene draws". Each scene is built with its project.json settings
    //       at their own values, as the daemon builds one no screen has set values for.
    // CONTROL (control_batch.sh, we_render_real_items; backend/daemon/we_render/scene_renderer.cpp):
    //       setTime() keeping second 0 -> "FAIL: a real scene that is due a frame draws a different
    //       picture later"; pose() throwing after second 0 -> "FAIL: every real scene draws".
    std::printf("we_render_test: real items: %d scenes due a frame at their start, %d of them differ %.2f s on\n", moving, movedOn,
                kRealLaterSeconds);
    check(movedOn >= 1, "a real scene that is due a frame draws a different picture later");
}

// Luminance on a small grid, each cell the mean of the pixels under it: previews are small, resampled
// and colour-reduced (a GIF has 256 colours), so only coarse structure and brightness compare fairly.
struct Grid {
    int width = 0;
    int height = 0;
    std::vector<float> lum;
};

constexpr int kGridWidth = 64;

// `pixels` RGBA (alpha laid over black) or, with `bgra`, the renderer's opaque BGRA; rows top first.
Grid gridOf(const unsigned char* pixels, int w, int h, bool bgra, int gridHeight)
{
    Grid grid{kGridWidth, gridHeight, std::vector<float>(std::size_t(kGridWidth) * gridHeight, 0.0f)};
    for (int gy = 0; gy < gridHeight; ++gy) {
        const int y0 = gy * h / gridHeight, y1 = std::max(y0 + 1, (gy + 1) * h / gridHeight);
        for (int gx = 0; gx < kGridWidth; ++gx) {
            const int x0 = gx * w / kGridWidth, x1 = std::max(x0 + 1, (gx + 1) * w / kGridWidth);
            double sum = 0;
            for (int y = y0; y < y1; ++y) {
                const unsigned char* p = pixels + (std::size_t(y) * w + x0) * 4;
                for (int x = x0; x < x1; ++x, p += 4) {
                    const int r = bgra ? p[2] : p[0], b = bgra ? p[0] : p[2];
                    const double a = bgra ? 1.0 : p[3] / 255.0;
                    sum += a * (0.299 * r + 0.587 * p[1] + 0.114 * b);
                }
            }
            grid.lum[std::size_t(gy) * kGridWidth + gx] = float(sum / double((y1 - y0) * (x1 - x0)));
        }
    }
    return grid;
}

double meanAbsDiff(const Grid& a, const Grid& b)
{
    double sum = 0;
    for (std::size_t i = 0; i < a.lum.size(); ++i) sum += std::abs(double(a.lum[i]) - b.lum[i]);
    return sum / double(a.lum.size());
}

// Zero-mean normalised correlation, -1..1; 0 when either grid is flat, where it means nothing.
double correlation(const Grid& a, const Grid& b)
{
    const double n = double(a.lum.size());
    double ma = 0, mb = 0;
    for (std::size_t i = 0; i < a.lum.size(); ++i) ma += a.lum[i], mb += b.lum[i];
    ma /= n, mb /= n;
    double ab = 0, aa = 0, bb = 0;
    for (std::size_t i = 0; i < a.lum.size(); ++i) {
        const double da = a.lum[i] - ma, db = b.lum[i] - mb;
        ab += da * db, aa += da * da, bb += db * db;
    }
    return aa < 1e-6 || bb < 1e-6 ? 0.0 : ab / std::sqrt(aa * bb);
}

Grid upsideDown(const Grid& g)
{
    Grid out = g;
    for (int y = 0; y < g.height; ++y) {
        std::copy_n(g.lum.begin() + std::ptrdiff_t(y) * g.width, g.width,
                    out.lum.begin() + std::ptrdiff_t(g.height - 1 - y) * g.width);
    }
    return out;
}

// Wallpaper Engine's own picture of the item: still, or a GIF's frames (at most 60, evenly spread).
struct Preview {
    fs::path file;
    int width = 0;
    int height = 0;
    int framesInFile = 0;
    std::vector<Grid> frames;
};

constexpr std::uintmax_t kMaxPreviewBytes = 64u << 20;
constexpr int kMaxPreviewFrames = 60;

// Nothing when the item has no preview; an error when its preview does not decode.
std::optional<std::expected<Preview, std::string>> previewOf(const fs::path& item)
{
    for (const char* name : {"preview.gif", "preview.jpg", "preview.jpeg", "preview.png"}) {
        const fs::path file = item / name;
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) continue;
        const std::uintmax_t size = fs::file_size(file, ec);
        if (ec || size == 0 || size > kMaxPreviewBytes) return std::unexpected(file.string() + " is empty, unsized or over 64 MiB");
        std::string bytes(size, '\0');
        std::ifstream in(file, std::ios::binary);
        in.read(bytes.data(), std::streamsize(size));
        if (!in) return std::unexpected(file.string() + " could not be read to its end");
        const auto* data = reinterpret_cast<const stbi_uc*>(bytes.data());
        int w = 0, h = 0, channels = 0, frames = 1;
        int* delays = nullptr;
        stbi_uc* raw = file.extension() == ".gif"
                           ? stbi_load_gif_from_memory(data, int(size), &delays, &w, &h, &frames, &channels, 4)
                           : stbi_load_from_memory(data, int(size), &w, &h, &channels, 4);
        const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(raw, &stbi_image_free);
        stbi_image_free(delays);
        if (!pixels || w <= 0 || h <= 0 || frames <= 0) {
            const char* why = stbi_failure_reason();
            return std::unexpected(file.string() + " does not decode: " + (why ? why : "no reason given"));
        }
        Preview preview{file, w, h, frames, {}};
        const int gridHeight = std::max(1, int(std::lround(double(kGridWidth) * h / w)));
        const int take = std::min(frames, kMaxPreviewFrames);
        for (int i = 0; i < take; ++i) {
            const std::size_t frame = std::size_t(std::int64_t(i) * frames / take);
            preview.frames.push_back(gridOf(pixels.get() + frame * std::size_t(w) * h * 4, w, h, false, gridHeight));
        }
        return preview;
    }
    return std::nullopt;
}

// The scene times drawn: a GIF's start is unknown, so every one is tried against every frame.
constexpr std::array kPreviewTimes{0.0, 1.0, 2.37, 4.0, 6.5};
constexpr int kMaxRenderSide = 1024;
// The asserted bound, on mean absolute luminance difference (0..255) over the grid. The eight graded
// scenes of this library measured 0.8 to 51.8 (2026-12-11), so the bound is the worst plus a margin:
// it catches a picture grossly wrong (upside down, layers missing), not a subtly wrong effect.
constexpr double kStillThreshold = 60.0;
// The fully supported scenes with a still preview this library held when the bound was set.
constexpr int kStillFloor = 8;

struct PreviewRow {
    std::string id;
    bool animated = false;
    std::string partly;
    double mad = 1e9;
    double ncc = 0;
    double flippedMad = 0;
    int frame = 0;
    double seconds = 0;
    Grid ours;
    Grid theirs;
};

// Writes |ours - theirs| x2, four times the grid's size, as a PGM: a derived picture, not the preview.
void writeDiff(const fs::path& dir, const PreviewRow& row)
{
    const int scale = 4, w = row.ours.width * scale, h = row.ours.height * scale;
    std::ofstream out(dir / (row.id + "_diff.pgm"), std::ios::binary);
    out << "P5\n" << w << ' ' << h << "\n255\n";
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = std::size_t(y / scale) * row.ours.width + std::size_t(x / scale);
            out.put(char(std::min(255.0, 2.0 * std::abs(double(row.ours.lum[i]) - row.theirs.lum[i]))));
        }
    }
    if (!out) std::fprintf(stderr, "  the diff picture for %s could not be written to %s\n", row.id.c_str(), dir.c_str());
}

// GOAL: P4.273-P4.276 -- each of the user's scenes with a Wallpaper Engine preview is drawn at the
//       preview's shape and scored against it; a fully supported scene with a still preview comes
//       within the bound of Wallpaper Engine's own picture of it.
void previewComparison()
{
    const auto library = realLibrary("the preview comparison");
    if (!library) return;
    Gpu* g = gpu();
    if (g == nullptr) return;
    const char* diffs = std::getenv("WALLPAPERX_TEST_PREVIEW_DIFFS");
    int withPreview = 0, undecoded = 0, notOpened = 0, notDrawn = 0;
    std::vector<PreviewRow> rows;
    std::error_code walkEc;
    for (fs::directory_iterator it(library->workshop, walkEc), end; !walkEc && it != end; it.increment(walkEc)) {
        RealScene real;
        const RealOpen opened = openRealScene(it->path(), *library, real);
        if (opened == RealOpen::NotScene) continue;
        const auto preview = previewOf(it->path());
        if (!preview) continue;
        ++withPreview;
        if (!*preview) {
            ++undecoded;
            std::fprintf(stderr, "  %s\n", preview->error().c_str());
            continue;
        }
        // A scene production refuses is graded by we_render_real_items; here it has nothing to compare.
        if (opened != RealOpen::Opened) {
            ++notOpened;
            continue;
        }
        const Preview& seen = **preview;
        PreviewRow row;
        row.id = it->path().filename().string();
        row.animated = seen.frames.size() > 1;
        const double shrink = std::min(1.0, double(kMaxRenderSide) / std::max(seen.width, seen.height));
        const auto rw = std::uint32_t(std::max(16L, std::lround(seen.width * shrink)));
        const auto rh = std::uint32_t(std::max(16L, std::lround(seen.height * shrink)));
        try {
            // As the daemon builds it, so the effects run on canvases of the size they cover here.
            SceneRenderer renderer(g->device, *real.scene, *real.files, *g->compiler, real.settings,
                                   SceneRenderer::FirstTarget{rw, rh, Placement{}});
            row.partly = partlySupported(renderer.notDrawn());
            const bool moves = renderer.nextChange().has_value();
            for (const double seconds : kPreviewTimes) {
                if (seconds > 0 && !moves) break;
                renderer.setTime(seconds);
                const auto pixels = wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, rw, rh);
                g->targets.destroy(0);
                if (pixels.size() != std::size_t(rw) * rh * 4) throw std::runtime_error("the read-back frame is the wrong size");
                const Grid ours = gridOf(pixels.data(), int(rw), int(rh), true, seen.frames[0].height);
                for (std::size_t f = 0; f < seen.frames.size(); ++f) {
                    const double mad = meanAbsDiff(ours, seen.frames[f]);
                    if (mad < row.mad) row.mad = mad, row.frame = int(f), row.seconds = seconds, row.ours = ours, row.theirs = seen.frames[f];
                }
            }
        } catch (const std::exception& e) {
            ++notDrawn;
            std::fprintf(stderr, "  %s: not drawn for the comparison: %s\n", row.id.c_str(), e.what());
            if (g->targets.has(0)) g->targets.destroy(0);
            continue;
        }
        row.ncc = correlation(row.ours, row.theirs);
        row.flippedMad = meanAbsDiff(upsideDown(row.ours), row.theirs);
        rows.push_back(std::move(row));
    }
    if (walkEc) {
        harnessFailure("could not list " + library->workshop.string() + " to its end: " + walkEc.message());
        return;
    }
    std::ranges::sort(rows, {}, &PreviewRow::mad);
    std::printf("we_render_test: previews: rank, item, preview, difference (0-255, lower is closer), correlation, "
                "upside-down difference, best GIF frame / scene second, support\n");
    int stillAsserted = 0, stillOver = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const PreviewRow& r = rows[i];
        const bool asserted = !r.animated && r.partly.empty();
        stillAsserted += asserted;
        stillOver += asserted && r.mad > kStillThreshold;
        std::printf("we_render_test: previews: %2zu %-11s %-5s %6.1f %5.2f %6.1f %3d/%4.2f s %s%s\n", i + 1, r.id.c_str(),
                    r.animated ? "gif" : "still", r.mad, r.ncc, r.flippedMad, r.frame, r.seconds,
                    asserted ? "fully supported, graded" : r.partly.empty() ? "fully supported" : "partly supported",
                    asserted && r.mad > kStillThreshold ? "  <-- over the bound" : "");
        if (i + 10 >= rows.size() && !r.partly.empty()) std::printf("we_render_test: previews:      %s\n", r.partly.c_str());
    }
    std::printf("we_render_test: previews: %d scenes with a preview, %zu compared, %d previews not decoded, %d scenes not "
                "opened, %d not drawn; %d graded against the bound %.0f, %d over it\n",
                withPreview, rows.size(), undecoded, notOpened, notDrawn, stillAsserted, kStillThreshold, stillOver);
    std::fflush(stdout);
    if (diffs != nullptr && *diffs != '\0') {
        std::error_code ec;
        fs::create_directories(diffs, ec);
        for (std::size_t i = rows.size() > 10 ? rows.size() - 10 : 0; i < rows.size(); ++i) writeDiff(diffs, rows[i]);
    }
    if (withPreview == 0) {
        wallpaperx::testing::notVerified("the preview comparison", "no scene in the library has a preview");
        return;
    }
    // GOAL: P4.276 -- a library whose previews are there but none decodes is the test's failure to read
    //       them, not a pass with nothing compared.
    // CONTROL (test side, by hand, T36b): a scratch steamapps whose one scene item has a preview.jpg of
    //       text -> "FAIL (harness): none of the 1 previews decoded", exit 1; unset WALLPAPERX_TEST_STEAMAPPS
    //       -> "NOT VERIFIED", exit 77.
    if (undecoded == withPreview) {
        harnessFailure(std::format("none of the {} previews decoded, so no scene was compared", withPreview));
        return;
    }
    // GOAL: P4.275 -- every fully supported scene with a still preview comes within kStillThreshold of
    //       Wallpaper Engine's picture of it at its best scene time.
    // WHY-THIS-SHAPE: only these are graded: an animated preview's frames may come from a stretch the
    //       times drawn here miss, and a partly supported scene lacks parts by design, so both are printed
    //       and not asserted. Mean absolute luminance difference on a 64-cell-wide grid, not per-pixel or
    //       colour equality: previews are resampled, compressed or palette-reduced.
    // CONTROL (control_batch.sh, --phase previewComparison, T36b, each restored green):
    //       backend/daemon/we_render/scene_renderer.cpp, the final viewport made negative-height (the
    //       picture upside down) -> 2 of 8 over the bound (64.3, 79.6); the colour attachment's dstColorBlendFactor ONE
    //       for every blend (translucent drawn additive) -> 5 of 8 over it (129.5 to 169.6).
    // COVERAGE-ASSERT: at least kStillFloor scenes graded, so a rule that quietly sends them all to the
    //       "partly supported" or "not drawn" rows fails instead of passing on none. CONTROL (control_run.sh,
    //       T36b): backend/daemon/we_compat/scene.cpp partlySupported() returning a sentence always -> "0
    //       graded" and "FAIL: at least the 8 fully supported scenes ... are graded"; restored green.
    check(stillOver == 0, "every fully supported scene with a still preview comes within the bound of Wallpaper Engine's picture");
    check(stillAsserted >= kStillFloor, "at least the 8 fully supported scenes with a still preview are graded");
}

// The scene's record() between two GPU timestamps in the same command buffer: its passes, effects and
// copies, not the hand-over barriers around it.
class TimedScene final : public wallpaperx::IRenderer {
public:
    TimedScene(SceneRenderer& scene, VkQueryPool pool) : m_scene(scene), m_pool(pool) {}
    VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override
    {
        vkCmdResetQueryPool(cmd, m_pool, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_pool, 0);
        const VkImageLayout layout = m_scene.record(cmd, target);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_pool, 1);
        return layout;
    }
    void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override { m_scene.submit(device, recordBatch); }

private:
    SceneRenderer& m_scene;
    VkQueryPool m_pool;
};

double medianOf(std::vector<double> v)
{
    if (v.empty()) return 0;
    std::ranges::sort(v);
    const std::size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

// item -> median GPU ms, from a baseline file of "item,effects_drawn,gpu_ms_median" rows.
std::optional<std::vector<std::pair<std::string, double>>> readBaseline(const fs::path& file)
{
    std::ifstream in(file);
    if (!in) return std::nullopt;
    std::vector<std::pair<std::string, double>> out;
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
        const auto a = line.find(',');
        const auto b = line.rfind(',');
        if (a == std::string::npos || b == a) return std::nullopt;
        char* end = nullptr;
        const double ms = std::strtod(line.c_str() + b + 1, &end);
        if (end == line.c_str() + b + 1 || !(ms > 0)) return std::nullopt;
        out.emplace_back(line.substr(0, a), ms);
    }
    return out;
}

constexpr std::uint32_t kCostWidth = 2560;
constexpr std::uint32_t kCostHeight = 1440;
constexpr int kCostWarmup = 30;
constexpr int kCostFrames = 120;
constexpr double kCostPeriod = 1.0 / 60;
// The median across effect scenes may be this much over the baseline's before the run fails.
constexpr double kCostAllowance = 1.25;

// GOAL (P4.291): drawn at 2560 x 1440 as the daemon builds a scene for one screen, the median across the
//       user's effect scenes of each one's median GPU time per frame is not more than 25% over the
//       baseline recorded at 7b04c8c; a baseline that is missing or unreadable answers nothing.
// WHY-THIS-SHAPE: GPU timestamps around record() (TimedScene), not CPU time around submit-to-fence,
//       which carries the queue hand-over, the fence wake-up and scheduling. Paced at 60 frames a second
//       like the M3a measurement, each waited to completion, so the clocks are the ones a wallpaper gets;
//       a benchmark loop would drive them to boost and measure another machine state. One median across
//       scenes graded, per-scene ratios printed: single scenes move by +-30% run to run (M3a), the median
//       did not. Effect scenes only: the 17 without effects cost ~0.1 ms and cannot move the median.
//       Writing the baseline compares nothing, so it ends NOT VERIFIED.
// CONTROL: at the check below.
// COVERAGE-ASSERT: every baseline scene must be measured today, so a scene that stops drawing (or a
//       library that changed) cannot drop out of the median silently.
void gpuCost()
{
    const auto library = realLibrary("the GPU cost phase");
    if (!library) return;
    const char* baselineEnv = std::getenv("WALLPAPERX_GPU_BASELINE");
    const char* writeEnv = std::getenv("WALLPAPERX_GPU_BASELINE_WRITE");
    const bool writing = writeEnv != nullptr && std::string_view(writeEnv) == "1";
    if (baselineEnv == nullptr || *baselineEnv == '\0') {
        wallpaperx::testing::notVerified("the GPU cost phase", "WALLPAPERX_GPU_BASELINE names no baseline file");
        return;
    }
    std::optional<std::vector<std::pair<std::string, double>>> baseline;
    if (!writing) {
        baseline = readBaseline(baselineEnv);
        if (!baseline || baseline->empty()) {
            wallpaperx::testing::notVerified("the GPU cost phase",
                                             std::string(baselineEnv) + " is missing or unreadable; write one with WALLPAPERX_GPU_BASELINE_WRITE=1");
            return;
        }
    }
    // Its own device without validation: the layer's CPU cost would change the pacing and the clocks.
    Device device(false);
    OffscreenTargetManager targets(device);
    auto compiler = ShaderCompiler::create(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(scratchDir() / "cost-cache"));
    if (!compiler) {
        harnessFailure("the shader compiler did not start: " + compiler.error());
        return;
    }
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(device.physicalDevice(), &props);
    std::uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device.physicalDevice(), &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(device.physicalDevice(), &familyCount, families.data());
    const std::uint32_t validBits = families.at(device.graphicsQueueFamily()).timestampValidBits;
    std::printf("we_render_test: gpuCost: %s, timestamp period %.3f ns, %u valid bits\n", device.info().gpuName.c_str(),
                props.limits.timestampPeriod, validBits);
    if (validBits == 0) {
        wallpaperx::testing::notVerified("the GPU cost phase", "the graphics queue has no timestamps");
        return;
    }
    VkQueryPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    poolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    poolInfo.queryCount = 2;
    VkQueryPool pool = VK_NULL_HANDLE;
    if (vkCreateQueryPool(device.device(), &poolInfo, nullptr, &pool) != VK_SUCCESS) {
        harnessFailure("could not make a timestamp query pool");
        return;
    }
    struct PoolGuard {
        Device& device;
        VkQueryPool pool;
        ~PoolGuard()
        {
            try {
                device.waitForSubmissions();
            } catch (const std::exception&) {
            }
            vkDestroyQueryPool(device.device(), pool, nullptr);
        }
    } poolGuard{device, pool};
    const std::uint64_t mask = validBits >= 64 ? ~0ull : ((1ull << validBits) - 1);

    std::vector<fs::path> items;
    std::error_code walkEc;
    for (fs::directory_iterator it(library->workshop, walkEc), end; !walkEc && it != end; it.increment(walkEc)) items.push_back(it->path());
    if (walkEc) {
        harnessFailure("the workshop folder could not be listed: " + walkEc.message());
        return;
    }
    std::ranges::sort(items);
    std::vector<std::tuple<std::string, std::size_t, double>> measured;
    int failed = 0;
    using Clock = std::chrono::steady_clock;
    for (const fs::path& item : items) {
        RealScene real;
        const RealOpen opened = openRealScene(item, *library, real);
        if (opened != RealOpen::Opened) continue;
        const std::string id = item.filename().string();
        try {
            const Placement cover;
            SceneRenderer renderer(device, *real.scene, *real.files, *compiler, real.settings,
                                   SceneRenderer::FirstTarget{kCostWidth, kCostHeight, cover, {{kCostWidth, kCostHeight}}});
            if (renderer.effectsDrawn() == 0) continue;
            renderer.place(cover);
            renderer.prepare(kCostWidth, kCostHeight, CanvasShortfall::Throw);
            const SceneRenderer::View view = renderer.viewFor(kCostWidth, kCostHeight, cover);
            renderer.keep(std::span(&view, 1));
            const OffscreenTarget& target = targets.create(0, kCostWidth, kCostHeight, 1);
            TimedScene timed(renderer, pool);
            std::vector<double> ms;
            auto slot = Clock::now();
            for (int f = 0; f < kCostWarmup + kCostFrames; ++f) {
                slot += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(kCostPeriod));
                std::this_thread::sleep_until(slot);
                renderer.setTime(double(f) * kCostPeriod);
                targets.render(timed, target);
                // Bounded: a stalled frame throws here and the scene counts as failed.
                device.waitForSubmissions();
                std::uint64_t stamps[2]{};
                const VkResult got = vkGetQueryPoolResults(device.device(), pool, 0, 2, sizeof stamps, stamps, sizeof(std::uint64_t),
                                                           VK_QUERY_RESULT_64_BIT);
                if (got != VK_SUCCESS) throw std::runtime_error(std::format("timestamps not available after the frame: {}", int(got)));
                if (f >= kCostWarmup) ms.push_back(double((stamps[1] - stamps[0]) & mask) * props.limits.timestampPeriod / 1e6);
            }
            targets.destroy(0);
            measured.emplace_back(id, renderer.effectsDrawn(), medianOf(ms));
            std::printf("we_render_test: gpuCost: %s: %zu effects, median %.3f ms over %zu frames\n", id.c_str(),
                        renderer.effectsDrawn(), medianOf(ms), ms.size());
        } catch (const std::exception& e) {
            if (targets.has(0)) targets.destroy(0);
            ++failed;
            std::fprintf(stderr, "  %s: not measured: %s\n", id.c_str(), e.what());
        }
    }
    std::vector<double> todayMs;
    for (const auto& [id, effects, ms] : measured) todayMs.push_back(ms);
    std::printf("we_render_test: gpuCost: %zu effect scenes measured, %d failed, median across them %.3f ms\n", measured.size(),
                failed, medianOf(todayMs));
    if (const char* csv = std::getenv("WALLPAPERX_GPU_COST_CSV"); csv != nullptr && *csv != '\0') {
        std::ofstream out(csv);
        out << "item,effects_drawn,gpu_ms_median\n";
        for (const auto& [id, effects, ms] : measured) out << id << ',' << effects << ',' << ms << '\n';
        if (!out) harnessFailure(std::string("could not write ") + csv);
    }
    check(failed == 0, "every effect scene draws its frames at 2560 x 1440");
    if (writing) {
        std::ofstream out(baselineEnv);
        out << "item,effects_drawn,gpu_ms_median\n";
        for (const auto& [id, effects, ms] : measured) out << id << ',' << effects << ',' << ms << '\n';
        if (!out) {
            harnessFailure(std::string("could not write the baseline ") + baselineEnv);
            return;
        }
        wallpaperx::testing::notVerified("the GPU cost phase", std::format("baseline written to {} ({} scenes, median {:.3f} ms); "
                                                                           "nothing compared",
                                                                           baselineEnv, measured.size(), medianOf(todayMs)));
        return;
    }
    std::vector<double> now, then;
    std::vector<std::string> missing;
    for (const auto& [id, was] : *baseline) {
        const auto found = std::ranges::find_if(measured, [&](const auto& m) { return std::get<0>(m) == id; });
        if (found == measured.end()) {
            missing.push_back(id);
            continue;
        }
        now.push_back(std::get<2>(*found));
        then.push_back(was);
        std::printf("we_render_test: gpuCost: %s: %.3f ms, baseline %.3f, ratio %.2f\n", id.c_str(), std::get<2>(*found), was,
                    std::get<2>(*found) / was);
    }
    const double ratio = then.empty() ? 0 : medianOf(now) / medianOf(then);
    std::printf("we_render_test: gpuCost: median across %zu scenes %.3f ms, baseline %.3f ms, ratio %.3f (allowed %.2f)\n",
                now.size(), medianOf(now), medianOf(then), ratio, kCostAllowance);
    for (const std::string& id : missing) std::fprintf(stderr, "  baseline scene %s was not measured today\n", id.c_str());
    // CONTROL: not yet run (T38a ran out of time) -- a baseline row naming an item that does not exist
    //       should give "FAIL: every scene in the baseline is measured today".
    check(missing.empty() && !now.empty(), "every scene in the baseline is measured today");
    // CONTROL (control_run.sh, --phase gpuCost, T38a): backend/daemon/we_render/scene_renderer.cpp
    //       canvasExtent() making every canvas at its layer's own size -> "FAIL: the median GPU time ..."
    //       (ratio 1.590); restored green (1.096).
    check(ratio <= kCostAllowance, "the median GPU time across effect scenes is not more than 25% over the baseline's");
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

extern "C" VkResult vkWaitForFences(VkDevice device, uint32_t count, const VkFence* fences, VkBool32 waitAll, uint64_t timeout)
{
    using Fn = VkResult (*)(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t);
    static const Fn real = realSymbol<Fn>("vkWaitForFences");
    if (timeout != 0) ++g_fenceWaits;
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    return real(device, count, fences, waitAll, timeout);
}

extern "C" void vkCmdBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
{
    using Fn = void (*)(VkCommandBuffer, const VkRenderPassBeginInfo*, VkSubpassContents);
    static const Fn real = realSymbol<Fn>("vkCmdBeginRenderPass");
    ++g_renderPasses;
    if (real != nullptr) real(cmd, info, contents);
}

extern "C" VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator,
                                  VkImage* image)
{
    using Fn = VkResult (*)(VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage*);
    static const Fn real = realSymbol<Fn>("vkCreateImage");
    ++g_imagesCreated;
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    return real(device, info, allocator, image);
}

extern "C" VkResult vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                              const VkGraphicsPipelineCreateInfo* infos,
                                              const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
    using Fn = VkResult (*)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*,
                            const VkAllocationCallbacks*, VkPipeline*);
    static const Fn real = realSymbol<Fn>("vkCreateGraphicsPipelines");
    ++g_pipelineCalls;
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
        {"blockTexture", blockTexture}, {"volumeTexture", volumeTexture}, {"keyframes", keyframes},
        {"spriteFrames", spriteFrames}, {"paddedPictures", paddedPictures}, {"shaderTime", shaderTime},
        {"liveSettings", liveSettings}, {"recordOnce", recordOnce},     {"ignoredLog", ignoredLog},
        {"scrollShader", scrollShader}, {"effectPasses", effectPasses}, {"effectSettings", effectSettings},
        {"effectFailure", effectFailure}, {"effectCanvases", effectCanvases}, {"keptCanvas", keptCanvas},
        {"canvasFootprint", canvasFootprint}, {"keptCanvasResize", keptCanvasResize}, {"deferredFree", deferredFree}, {"offScreenFirst", offScreenFirst},
        {"effectConditions", effectConditions}, {"zoomDrag", zoomDrag}, {"sceneGlow", sceneGlow}};
    const std::vector<Phase> cpuPhases = {{"budget", budget},           {"blocks", blocks},           {"values", values},
                                          {"planner", planner},         {"halving", halving},         {"blockDecode", blockDecode},
                                          {"stillValues", stillValues}, {"notDrawnText", notDrawnText},
                                          {"musicAndSound", musicAndSound},
                                          {"keyframeValues", keyframeValues}, {"ignoredAnimations", ignoredAnimations}};
    const std::vector<Phase> real = {{"realItems", realItems}};
    const std::vector<Phase> previews = {{"previewComparison", previewComparison}};
    const std::vector<Phase> cost = {{"gpuCost", gpuCost}};
    const std::string_view mode = argc > 1 ? argv[1] : "";
    // CONTROL (test side): run with the argument "real_items" -> "FAIL (harness): unknown mode", exit 1
    //       and no phase run; before, the synthetic phases ran and the run passed.
    const std::vector<Phase>* phases = argc <= 1                          ? &gpuPhases
                                       : argc == 2 && mode == "cpu"        ? &cpuPhases
                                       : argc == 2 && mode == "real-items" ? &real
                                       : argc == 2 && mode == "previews"   ? &previews
                                       : argc == 2 && mode == "gpu-cost"   ? &cost
                                                                           : nullptr;
    if (phases == nullptr) {
        harnessFailure("unknown mode '" + std::string(mode) +
                       "'; expected no argument, 'cpu', 'real-items', 'previews' or 'gpu-cost'; no phase was run");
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
        //       "FAIL: the drawing raised no Vulkan validation message", --phase blendMode (re-run T36a
        //       after record()'s restructuring, held).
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
