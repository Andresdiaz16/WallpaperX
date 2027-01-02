// SPDX-License-Identifier: GPL-3.0-or-later

// The Wallpaper Engine scene drawing (backend/daemon/we_render/) on scenes, shaders and textures
// written here, drawn offscreen and read back pixel by pixel, still, over time and as settings
// change; the field values, texture budget and block decoder it relies on
// (backend/daemon/we_compat/scene_values.*, texture_plan.*); and, with "real-items", every scene
// under WALLPAPERX_TEST_STEAMAPPS.

#include "daemon/we_render/scene_renderer.h"
#include "daemon/we_render/text_picture.h"
#include "daemon/we_scripts/script_members.h"
#include "daemon/we_compat/scene_values.h"
#include "display_text.h"
#include "resource_shortage.h"
#include "tests/block_font.h"
#include "tests/glow_assets.h"
#include "tests/known_real_items.h"
#include "tests/started_compiler.h"
#include "tests/system_fonts.h"
#include "tests/test_phase.h"
#include "wallpaper_manifest.h"
#include "we_project.h"
#include "we_settings_page.h"
#include "we_unmet.h"
#include "tests/puppet_file.h"
#include "tests/test_report.h"

#include "support/decoder_message_id.h"
#include "support/gpu_readback.h"
#include "support/test_image.h"
#include "support/validation_grade.h"
#include "renderers/static_renderer.h"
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

#include <vk_mem_alloc.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace wallpaperx::we;
using wallpaperx::Device;
using wallpaperx::OffscreenTarget;
using wallpaperx::OffscreenTargetManager;
using wallpaperx::Placement;
using wallpaperx::PositionMode;
using wallpaperx::UniqueFd;
using wallpaperx::testing::blockFont;
using wallpaperx::testing::glowAssets;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::KnownFailures;
using wallpaperx::testing::Refused;
using wallpaperx::testing::phaseSelected;
using namespace wallpaperx::testing::puppet_file;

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
        auto compiler = wallpaperx::testing::startedCompiler(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(scratchDir() / "cache"));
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

// GOAL: a slot the program samples but nothing names is filled with white, and a layer whose own material
//       reads that layer's own finished picture is refused, listed, and leaves the rest of the scene drawn.
// CONTROL: control_batch.sh 2026-12-26 (T81a), restored green, Lavapipe, --phase slots: backend/daemon/we_render/scene_renderer.cpp
//       refuse() listing nothing for such a layer (t_slots) -> "FAIL: the refused layer is listed by its id"; --phase gapsSaid
//       (t_said) -> "FAIL: told: pictures, and how others look".
void slots()
{
    const auto frame = draw(sceneJson(R"(
        {"id": 7, "image": "models/placeholder.json", "origin": "25 25 0", "size": "40 40"},
        {"id": 1, "image": "models/elsewhere.json", "origin": "75 25 0", "size": "40 40"})"),
                            200, 100);
    if (!frame) return;
    const std::vector<NotDrawn>& notDrawn = frame->notDrawn;
    checkPixel(*frame, 30, 30, kRed, "an unnamed slot multiplies by white");
    checkPixel(*frame, 150, 50, kClear, "a refused layer draws nothing");
    const bool listed = notDrawn.size() == 1 && notDrawn[0].kind == NotDrawn::Kind::Layer && notDrawn[0].object == 1;
    check(listed, "the refused layer is listed by its id");
    check(partlySupported(notDrawn) == "partly supported, not drawn yet: some pictures", "the refusal is named for a person");
}

// GOAL: a layer of each of the nine alignments covers exactly the target pixels its origin, size and
//       alignment give, in Cover (two sizes, and cropped), Fit, Centre and Stretch.
// WHY-THIS-SHAPE: the edge pixels on both sides of all four edges, from a table of offsets written
//       here; a pixel in the middle of each layer would pass with the layer a few pixels off or the
//       wrong size, and offsets taken from production's corners() would agree with any mistake in it.
// CONTROL: backend/daemon/we_compat/scene.cpp, placeNamed(): Alignment::TopRight not among those on the
//       right (2026-12-27, T84) -> "FAIL: a topright layer lands on its exact pixels under cover 200x100";
//       backend/daemon/we_render/scene_renderer.cpp, fillUniforms()'s `left = exact.x0` (the region record() now hands it) shifted by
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
// CONTROL: control_batch.sh (T81b, 2026-12-26, Lavapipe, each restored green), --phase frameReads, backend/daemon/we_render/scene_renderer.cpp, record():
//       copyFrame() with copy.srcOffset = {0, 0, 0} -> "FAIL: two readers in a row, fit 100x100: ..."; onTarget() not taking the copy for out of date
//       once something is drawn, so that only the first reading layer has one (again 2026-12-28, T87, Lavapipe) -> "FAIL: two readers in a row, cover 200x100: ...".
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
// Made and not destroyed yet, memory behind them or not.
int g_liveBuffers = 0;
int g_liveImages = 0;
// The card the process is told it has, where a phase asks for one: its kind and its memory heaps.
struct FakeCard {
    VkPhysicalDeviceType type;
    std::vector<VkMemoryHeap> heaps;
};
std::optional<FakeCard> g_fakeCard;
// The pixels of every living image made to be drawn onto.
std::unordered_map<VkImage, std::uint64_t> g_drawnOnto;
// Every image made to be drawn onto, in order, as width and height. While g_refuseAttachments, each
// such creation is refused as the card being out of memory instead, and counted.
std::vector<std::array<std::uint32_t, 2>> g_attachmentsMade;
bool g_refuseAttachments = false;
int g_attachmentsRefused = 0;
// Render passes begun, by anything in the process.
int g_renderPasses = 0;

// What gpuCost() counts of a scene. Pictures: every image filled from a buffer, so textures and drawn
// words. Canvases: every other byte the scene allocates, so also the frame's copy, the glow's pictures
// and the buffers.
enum Counted : std::size_t { Passes, Draws, Copies, PixelsShaded, PixelsCopied, PictureBytes, CanvasBytes, kCounted };
using Counts = std::array<std::uint64_t, kCounted>;

// Filled by the entry points at the end of this file; idle unless `wanted`.
struct Work {
    struct Image {
        std::uint64_t bytes = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        bool filled = false;
    };
    bool wanted = false;
    // The device was made with statistics queries.
    bool enabled = false;
    // A scene is being recorded: only its own commands count.
    bool counting = false;
    Counts frame{};
    std::map<VkImage, Image> images;
} g_work;
// The indices of each draw, one after another, while a scene is being recorded.
std::vector<std::uint32_t> g_indexCounts;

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

// Gives way as a daemon's pass does, and gives the build up at break number `at`, with a batch of somebody
// else's the newest on the queue and not finished until a while later.
class GivenUpAt final : public wallpaperx::GiveWay {
public:
    struct GaveUp {
        int liveBuffers;
    };
    GivenUpAt(Device& device, int at) : m_device(device), m_at(at)
    {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        if (vkCreateSemaphore(device.device(), &info, nullptr, &m_finish) != VK_SUCCESS) throw std::runtime_error("no semaphore");
    }
    ~GivenUpAt() override
    {
        m_later = {};
        // Behind the other batch, so the semaphore is nobody's once this returns.
        m_device.immediateSubmit([](VkCommandBuffer) {});
        vkDestroySemaphore(m_device.device(), m_finish, nullptr);
    }
    void step() override { pass(); }
    void await(const std::function<void(std::stop_token)>& work) override
    {
        pass();
        work({});
        pass();
    }

private:
    void pass()
    {
        if (m_seen++ != m_at) return;
        Device::SubmitScope scope;
        scope.timelineWait.emplace_back(m_finish, uint64_t{1}, VkPipelineStageFlags(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT));
        m_device.submit([](VkCommandBuffer) {}, scope);
        m_later = std::jthread([this] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            signal.semaphore = m_finish;
            signal.value = 1;
            vkSignalSemaphore(m_device.device(), &signal);
        });
        throw GaveUp{g_liveBuffers};
    }

    Device& m_device;
    const int m_at;
    int m_seen = 0;
    VkSemaphore m_finish = VK_NULL_HANDLE;
    std::jthread m_later;
};

// GOAL (P4.381): a scene or a still given up at any of its breaks, while another screen's batch is on the GPU,
//       leaves no buffer and no image behind, and raises no validation message (graded at the run's end).
// WHY-THIS-SHAPE: every break in turn until one build gets through, counted on the driver's own calls: a buffer
//       left behind says nothing by itself, as the Device then only leaves itself undestroyed. The other batch
//       waits for a semaphore signalled 100 ms later, or it would mostly have finished by the time the upload
//       buffer's guard asks, and a guard that asks after the wrong batch would pass.
// CONTROL: control_batch.sh, --phase givenUp, each restored green: renderer/vulkan/staging_guard.h the guard
//       asking for the newest batch whether or not its upload was submitted (newest_scene, newest_still) ->
//       "FAIL: a scene given up at any break leaves no buffer and no image" and the still's line;
//       renderer/renderers/static_renderer.cpp StillImage's constructor without its cleanup() (texture_left) ->
//       the still's line.
// COVERAGE-ASSERT: at least one break of each must come while the upload buffer exists.
void givenUp()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    std::optional<SceneFiles> files;
    const auto scene = fixtureScene(files, sceneJson(R"(
        {"id": 1, "image": "models/quadrants.json", "origin": "30 25 0", "size": "40 20"},
        {"id": 2, "image": "models/yellow.json", "origin": "60 45 0", "size": "20 10"})"), {});
    if (!scene) return;
    const std::string still = wallpaperx::testing::writeSolidPng((scratchDir() / "givenup.png").string(), 64, 64, {9, 9, 9, 255});
    const std::pair<const char*, std::function<void(wallpaperx::GiveWay&)>> builds[] = {
        {"scene", [&](wallpaperx::GiveWay& giveWay) { SceneRenderer renderer(g->device, *scene, *files, *g->compiler, {}, std::nullopt, giveWay); }},
        {"still", [&](wallpaperx::GiveWay& giveWay) { wallpaperx::StillImage::load(g->device, still, nullptr, giveWay); }}};
    for (const auto& [what, build] : builds) {
        int given = 0, left = 0, uploading = 0;
        bool through = false;
        for (int at = 0; at < 200 && !through; ++at) {
            const int buffers = g_liveBuffers, images = g_liveImages;
            {
                GivenUpAt giveWay(g->device, at);
                try {
                    build(giveWay);
                    through = true;
                } catch (const GivenUpAt::GaveUp& gave) {
                    ++given;
                    if (gave.liveBuffers > buffers) ++uploading;
                }
            }
            if (g_liveBuffers != buffers || g_liveImages != images) {
                ++left;
                std::fprintf(stderr, "  %s given up at break %d left %d buffer(s) and %d image(s)\n", what, at, g_liveBuffers - buffers, g_liveImages - images);
            }
        }
        check(through && given >= 5 && uploading >= 1, std::format("a {} is given up at each of its breaks, its upload buffer there at some, and then built", what).c_str());
        check(left == 0, std::format("a {} given up at any break leaves no buffer and no image", what).c_str());
        std::printf("  %s: given up at %d breaks, %d of them with the upload buffer there\n", what, given, uploading);
    }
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
    auto compiler = wallpaperx::testing::startedCompiler(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(dir));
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

// GOAL (P4.391): the limit of one scene is a sixteenth of the card's memory, not under 320 nor over 768 MiB,
//       and 384 MiB without memory of its own.
// CONTROL: (control_batch.sh, T46a, each restored green, we_render_cpu --phase memoryLimit) in backend/daemon/we_compat/texture_plan.h
//       sceneMemoryLimit(): a fifteenth -> "FAIL: a card of 8192 MiB ..."; the least made 256 -> "... of 4096 MiB
//       ..."; the most made 1024 -> "... of 24576 MiB ..."; 320 for no memory -> "... of no memory of its own ...".
void memoryLimit()
{
    constexpr std::uint64_t kMiB = 1ull << 20;
    const std::pair<std::optional<std::uint64_t>, std::uint64_t> cards[] = {
        {std::nullopt, 384 * kMiB},      {0, 320 * kMiB},                     {4096 * kMiB, 320 * kMiB},   {5120 * kMiB, 320 * kMiB},
        {5136 * kMiB, 321 * kMiB},       {6144 * kMiB, 384 * kMiB},           {8192 * kMiB, 512 * kMiB},   {8188 * kMiB + 16, 511 * kMiB + 3 * kMiB / 4 + 1},
        {12272 * kMiB, 767 * kMiB},      {12288 * kMiB, 768 * kMiB},          {24576 * kMiB, 768 * kMiB}};
    for (const auto& [card, want] : cards) {
        const std::uint64_t got = wallpaperx::we::sceneMemoryLimit(card);
        check(got == want, std::format("a card of {} gives one scene {} MiB", card ? std::format("{} MiB", *card / kMiB) : "no memory of its own",
                                       want / kMiB).c_str());
        if (got != want) std::fprintf(stderr, "  got %llu bytes, wanted %llu\n", (unsigned long long)got, (unsigned long long)want);
    }
}

// GOAL: the budget halves the largest texture first, once, by its stored levels when there are any, and
//       leaves a block texture with none whole.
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
    check(plan.bytes <= 8192 && plan.shapes[0].halved && !plan.shapes[1].halved, "only the largest is halved");
    check(plan.shapes[0].images[0].firstLevel == 1 && plan.bytes == 4096 + 1024, "a halving drops the top level");

    const Texture blocks = describe(TextureFormat::Bc1, 64, 64, 1);
    const Texture* one[] = {&blocks};
    const BudgetPlan shrunk = planBudget(one, true, 1000);
    check(shrunk.shapes.size() == 1, "the plan for one texture holds one shape");
    if (shrunk.shapes.size() != 1) return;
    check(shrunk.shapes[0].format == TextureFormat::Bc1 && !shrunk.shapes[0].halved && shrunk.bytes == 64 * 64 / 2,
          "a single-level block texture is left whole");
    const Texture* deep[] = {&large};
    const BudgetPlan once = planBudget(deep, true, 1);
    check(once.shapes.size() == 1 && once.shapes[0].halved && once.bytes == 32 * 32 * 4, "a texture still over the budget is halved once only");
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

// A one-image texture whole or `halved`: its top stored level dropped, or the only one halved per side,
// decoded if it was in blocks.
Own ownShape(const Texture& texture, bool blocksSampled, bool halved)
{
    const auto& levels = texture.images.front().levels;
    const auto stored = std::uint32_t(levels.size());
    const bool past = halved && stored == 1;
    const bool block = texture.format == TextureFormat::Bc1 || texture.format == TextureFormat::Bc2 ||
                       texture.format == TextureFormat::Bc3;
    Own own{block && (!blocksSampled || past) ? TextureFormat::Rgba8 : texture.format, 0};
    if (!past) {
        for (std::uint32_t i = halved ? 1 : 0; i < stored; ++i) own.bytes += ownBytes(own.format, levels[i].width, levels[i].height);
    } else {
        own.bytes = ownBytes(own.format, std::max(levels.back().width / 2, 1u), std::max(levels.back().height / 2, 1u));
    }
    return own;
}

bool canShrink(const Texture& texture, bool blocksSampled, bool halved)
{
    return !halved && ownShape(texture, blocksSampled, true).bytes < ownShape(texture, blocksSampled, false).bytes;
}

// GOAL: over many texture sets and budgets, planBudget (backend/daemon/we_compat/texture_plan.cpp)
//       leaves a set within its budget as stored; holds exactly the bytes its shapes add up to; halves a
//       texture only while no shrinkable one is larger, only as the budget needed and only to a gain; and
//       gives the same plan when asked again.
// WHY-THIS-SHAPE: properties of the finished plan, judged with sizes computed here (ownShape), not a
//       second copy of the planner's loop compared step by step: a copy would repeat any mistake in
//       the rule it copies. The few exact cases after the loop pin what a property cannot (which of
//       two equal textures goes first, a block texture its half would not shrink).
// CONTROL (control_batch.sh, we_render_cpu --phase planner, T46a, each restored green), in
//       backend/daemon/we_compat/texture_plan.cpp planBudget(): stopping at `<` the budget, not `<=` -> "FAIL: a
//       set within its budget is left as stored"; stopping at half the budget -> "FAIL: no texture is halved once
//       more than its budget needed"; the smallest first -> "FAIL: a texture is halved only while no shrinkable
//       one is larger"; `plan.bytes -= ...` removed -> "FAIL: a plan's total is the sum of its shapes"; the order
//       reversed before the sort, in every call -> "FAIL: of two equal textures the first given is halved", in
//       every other -> "FAIL: planning the same set twice gives the same plan"; a halving that gains nothing
//       taken -> "FAIL: a block texture with one level is left whole". textureShape() keeping the block format
//       when the processor halves, or dropping every stored level but the last -> "FAIL: every shape holds the
//       bytes and format its halving gives".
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
    int shapeWrong = 0, sumWrong = 0, touched = 0, over = 0, notLargest = 0, unstable = 0;
    int shrunkPlans = 0, unfitPlans = 0, withinPlans = 0, halvedTextures = 0;
    for (std::size_t s = 0; s < sets.size(); ++s) {
        const auto& set = sets[s];
        for (const bool blocks : {true, false}) {
            std::uint64_t whole = 0;
            for (const Texture* texture : set) whole += ownShape(*texture, blocks, false).bytes;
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
                    const Own own = ownShape(*set[i], blocks, plan.shapes[i].halved);
                    if (own.bytes != plan.shapes[i].bytes || own.format != plan.shapes[i].format) {
                        ++shapeWrong;
                        note("a shape's bytes or format are not what its halving gives");
                    }
                    sum += plan.shapes[i].bytes;
                    any = any || plan.shapes[i].halved;
                }
                if (sum != plan.bytes || plan.bytesBefore != whole) {
                    ++sumWrong;
                    note("the totals are not the sums");
                }
                if (budget >= whole) {
                    ++withinPlans;
                    if (any || plan.bytes != whole) {
                        ++touched;
                        note("a set within its budget was changed");
                    }
                }
                shrunkPlans += any;
                unfitPlans += plan.bytes > budget;
                for (std::size_t i = 0; i < set.size(); ++i) {
                    if (!plan.shapes[i].halved) continue;
                    ++halvedTextures;
                    if (!canShrink(*set[i], blocks, false)) {
                        ++over;
                        note("a texture was halved to no gain");
                    }
                    const std::uint64_t before = ownShape(*set[i], blocks, false).bytes;
                    if (plan.bytes - plan.shapes[i].bytes + before <= budget) {
                        ++over;
                        note("a texture's halving was not needed");
                    }
                    for (std::size_t j = 0; j < set.size(); ++j) {
                        if (j != i && canShrink(*set[j], blocks, plan.shapes[j].halved) && plan.shapes[j].bytes > before) {
                            ++notLargest;
                            note("a texture was halved while a larger shrinkable one was left");
                        }
                    }
                }
                const BudgetPlan again = planBudget(set, blocks, budget);
                bool same = again.shapes.size() == plan.shapes.size() && again.bytes == plan.bytes;
                for (std::size_t i = 0; same && i < set.size(); ++i) same = again.shapes[i].halved == plan.shapes[i].halved;
                if (!same) {
                    ++unstable;
                    note("a second plan differs");
                }
            }
        }
    }
    check(shapeWrong == 0, "every shape holds the bytes and format its halving gives");
    check(sumWrong == 0, "a plan's total is the sum of its shapes");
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
    check(first.shapes.size() == 2 && first.shapes[0].halved && !first.shapes[1].halved,
          "of two equal textures the first given is halved");

    // 64x64 in 16-byte blocks is 4096 bytes, and so is its decoded half (32x32x4): one halving saves nothing.
    const Texture* one[] = {&single};
    const BudgetPlan whole = planBudget(one, true, 4095);
    const bool wholeOk = whole.shapes.size() == 1 && !whole.shapes[0].halved &&
                         whole.shapes[0].format == TextureFormat::Bc3 && whole.bytes == 4096;
    check(wholeOk, "a block texture with one level is left whole");
    if (!wholeOk && whole.shapes.size() == 1) {
        std::fprintf(stderr, "  halved %d, %llu bytes\n", whole.shapes[0].halved, (unsigned long long)whole.bytes);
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
    auto level = heldLevel(*file, textureShape(file->texture(), true, true), 0, 0);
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
// CONTROL (control_batch.sh, we_render_cpu --phase halving, T46a, each restored green), in
//       backend/daemon/we_compat/texture_plan.cpp: span() returning only its first pixel -> "FAIL: a 3x3
//       picture's one pixel counts each of its nine" and, as a second run, "FAIL: a 5x1 picture halves to two
//       pixels, the last counting three"; halve()'s `(sum + count / 2) / count` made `sum / count` -> "FAIL: an
//       even-sided picture halves to the bytes of a 2x2 box average" and, as a second run, "FAIL: a 1x2 picture
//       halves to the rounded mean of its two"; halve() returning a 1x1 blank -> "FAIL: a 1x1 picture stays as it
//       is" (a budget never asks that of it: a 1x1 gains nothing).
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
// CONTROL (control_batch.sh, we_render_cpu --phase blockDecode; BC2, both BC3 and `across` again 2026-12-24, T75b,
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
//       refusal dropped -> "FAIL: a malformed clearenabled still refuses the scene". control_batch.sh 2026-12-26 (T82c):
//       Particles moved before Text in `enum class Part` (n_order) -> the fixed-order FAIL. T70b:
//       backend/daemon/we_compat/scene.cpp
//       partlySupported() writing "particles" where some are drawn (nd_some) -> the fixed-order FAIL.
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
    // GOAL (P4.312): text that does not read is "text"; stand-in fonts are named once each, three at most,
    //       then "and others", in a clause after the animations'.
    // WHY-THIS-SHAPE: three fonts and four, as either alone lets the limit be off by one.
    // CONTROL: control_batch.sh, we_render_cpu --phase notDrawnText, backend/daemon/we_compat/scene.cpp
    //       partlySupported(), each restored green. T40a: a font repeated -> "FAIL: a font stood in for is named once";
    //       "and others" from three on -> "FAIL: up to three fonts are all named"; never given -> "FAIL: past three
    //       fonts the rest are others ...". 2026-12-26 (T82c): Fonts before LeftOut in the list of the clauses after ";
    //       " -> the same FAIL.
    check(partlySupported({}).empty(), "nothing left out gives no sentence");
    sentence({Kind::Particles, Kind::Text, Kind::SoundReactive, Kind::Script, Kind::Effect, Kind::Bloom, Kind::Particles},
             "partly supported, not drawn yet: glow and some effects, scripted parts, sound-reactive parts, text, some particles",
             "kinds are named in their fixed order, once each, without counts");
    check(partlySupported({{Kind::Font, 1, "Cambria in Caladea"}, {Kind::Font, 2, "Cambria in Caladea"}}) ==
              "partly supported: some text is shown in another font (Cambria in Caladea)",
          "a font stood in for is named once");
    const auto font = [](const char* name) { return NotDrawn{Kind::Font, std::nullopt, name}; };
    check(partlySupported({font("a"), font("b"), font("c")}) == "partly supported: some text is shown in another font (a, b, c)",
          "up to three fonts are all named");
    // GOAL: a sound that cannot be played is told as that and as nothing left to draw, and one with a place of its own as "where its
    //       sounds come from", among what is not drawn yet: that a scene has sound at all is no longer told.
    // CONTROL: control_batch.sh 2026-12-26 (T82a), we_render_cpu --phase notDrawnText, each restored green, backend/daemon/we_compat/scene.cpp
    //       partOf(): Sound among what is not drawn yet, in SoundPlace's place -> "FAIL: past three fonts ..."; SoundPlace in Sound's -> that
    //       and "FAIL: the rarer kinds are named in their fixed order".
    const std::string full = partlySupported({font("a"), font("b"), item(Kind::Animation), font("c"), font("d"), item(Kind::Sound), item(Kind::SoundPlace)});
    check(full == "partly supported, not drawn yet: where its sounds come from; some of its sounds cannot be played; some animations are left out; some text is shown in another font (a, b, c and others)",
          ("past three fonts the rest are others, in a clause after the animations': " + full).c_str());
    sentence({Kind::SoundPlace, Kind::Puppet, Kind::Mesh, Kind::Layer, Kind::Unknown},
             "partly supported, not drawn yet: where its sounds come from, puppet animation, 3D models, some pictures, parts of a kind "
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
    //       that does not show the music (NotDrawn::music).
    // WHY-THIS-SHAPE: the last two are the same field of the same object as the media entry, one with the flag and one
    //       without, so a rule that went by object and field again would call both the music player's.
    // CONTROL: control_batch.sh 2026-12-24 (T76a), --phase notDrawnText, backend/daemon/we_compat/scene.cpp
    //       partlySupported(), each restored green: words(Scripts) always "scripted parts" (t_alone) -> "FAIL: a media
    //       script alone is the music player"; no script another one (t_beside) -> "FAIL: another script beside the
    //       media one ..."; the old rule, by object and field (t_field, t_flag) -> "FAIL: a script elsewhere that shows
    //       the music ..." and "FAIL: a script that does not show the music is another one ...".
    const NotDrawn mediaScript{.kind = Kind::Script, .object = 4, .what = "origin", .music = true};
    const NotDrawn media{Kind::Media, 4, "origin"};
    check(partlySupported({mediaScript, media}) == "partly supported, not drawn yet: the music player",
          "a media script alone is the music player");
    check(partlySupported({mediaScript, media, NotDrawn{Kind::Script, 5, "origin"}}) ==
              "partly supported, not drawn yet: the music player and other scripted parts",
          "another script beside the media one is named as other scripted parts");
    check(partlySupported({mediaScript, media, NotDrawn{.kind = Kind::Script, .object = 9, .what = "alpha", .music = true}}) ==
              "partly supported, not drawn yet: the music player",
          "a script elsewhere that shows the music is the music player's too");
    check(partlySupported({media, NotDrawn{Kind::Script, 4, "origin"}}) ==
              "partly supported, not drawn yet: the music player and other scripted parts",
          "a script that does not show the music is another one, whatever its object and field");

    // GOAL (P4.149): ignored animations are a clause of their own, after "; " when anything else is
    //       listed, and never among what is "not drawn yet".
    // CONTROL: control_batch.sh 2026-12-26 (T82c), we_render_cpu --phase notDrawnText, each restored green,
    //       backend/daemon/we_compat/scene.cpp partlySupported(): the join "; " made ", ", and the first loop's bound `<
    //       Part::Reach` made `<= Part::LeftOut` -> "FAIL: ignored animations follow the rest as their own clause".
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

// One renderer over a scene written here, drawn again and again onto one target, 200 x 100 unless asked
// otherwise, as its time and settings change.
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

// The limit live() gives a scene on any device, which the room phases below are worked out for, with the texture
// resolution that counts the pictures in it too.
constexpr std::uint64_t kLiveLimit = 384ull << 20;

// CONTROL (test side, by hand): a second live() made in shaderTime while the first was alive ->
//       "FAIL (harness): live(): target slot 0 is still in use by another scene of this test".
std::unique_ptr<Live> live(const std::string& scene, const Files& extra = {}, std::span<const Setting> settings = {},
                           const Files& assets = {}, std::optional<SceneRenderer::FirstTarget> first = std::nullopt,
                           std::uint32_t width = 200, std::uint32_t height = 100,
                           const wallpaperx::we::SceneMemory& memory = {kLiveLimit, wallpaperx::TextureResolution::Automatic})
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
    made->renderer.emplace(g->device, *read, *made->files, *g->compiler, settings, std::move(first), wallpaperx::GiveWay::inPlace(),
                           memory);
    made->target = &g->targets.create(Live::kSlot, width, height);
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
//       it at second 0 (again 2026-12-27, T84) -> "half way the layer is half way", "...has left its first place", "at its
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
        // CONTROL: control_batch.sh 2026-12-16 (T60a), NVIDIA, green in the run after, --phase keyframes,
        //       backend/daemon/we_compat/playback.h playhead(): `passed` taking its Continuous branch whatever the timing
        //       (k_holds) -> "FAIL: between two frames of its animation the picture holds".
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
    // CONTROL: control_batch.sh 2026-12-16 (T60a), NVIDIA, green in the run after, --phase keyframes,
    //       backend/daemon/we_compat/playback.h playhead(): the Stepped branch of `out.moving` made true (k_moves) -> both
    //       lines below.
    const std::string heldLoop = std::format(R"(
        {{"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "20 20",
          "alpha": {{"animation": {{"c0": [{}], "options": {{"fps": 20, "length": 1, "mode": "loop"}}}}, "value": 1}}}})",
                                             keys({{0, 1}, {1, 0}}));
    if (auto scene = live(sceneJson(heldLoop))) {
        checkCount(scene->renderer->motion().keyframed, 0, "a stepped loop that never leaves its first frame is not counted as keyframed");
        checkNotDue(scene->renderer->nextChange(), "a stepped loop that never leaves its first frame makes no frame due");
    }
}

// A made-up particle program: each corner set off from the particle by its half width, and a fragment stage that swaps red and
// blue, so a particle drawn by anything but the item's own shader shows its own colour, not the swapped one.
constexpr const char* kDotVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec4 a_TexCoordVec4;
attribute vec4 a_Color;
varying vec2 v_TexCoord;
varying vec4 v_Color;
void main() {
    vec3 p = a_Position + vec3((a_TexCoordVec4.x * 2.0 - 1.0) * a_TexCoordVec4.w, (a_TexCoordVec4.y * 2.0 - 1.0) * a_TexCoordVec4.w, 0.0);
    gl_Position = mul(vec4(p, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = a_TexCoordVec4.xy;
    v_Color = a_Color;
}
)";
constexpr const char* kDotFragment = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
varying vec4 v_Color;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord) * v_Color;
    gl_FragColor = vec4(c.b, c.g, c.r, c.a);
}
)";

// The same for a sprite sheet: the frame at the particle's place in the sheet, g_RenderVar1 giving a frame's shares of the picture and
// how many there are; the whole picture where not told of a sheet.
constexpr const char* kSheetDotVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
uniform vec4 g_RenderVar1;
attribute vec3 a_Position;
attribute vec4 a_TexCoordVec4;
attribute vec4 a_Color;
#if THICKFORMAT
attribute vec4 a_TexCoordVec4C1;
#endif
varying vec2 v_TexCoord;
varying vec4 v_Color;
void main() {
    vec3 p = a_Position + vec3((a_TexCoordVec4.x * 2.0 - 1.0) * a_TexCoordVec4.w, (a_TexCoordVec4.y * 2.0 - 1.0) * a_TexCoordVec4.w, 0.0);
    gl_Position = mul(vec4(p, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = a_TexCoordVec4.xy;
#if THICKFORMAT
    v_TexCoord = vec2((floor(a_TexCoordVec4C1.w * g_RenderVar1.z) + v_TexCoord.x) * g_RenderVar1.x, v_TexCoord.y * g_RenderVar1.y);
#endif
    v_Color = a_Color;
}
)";
constexpr const char* kSheetDotFragment = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
varying vec4 v_Color;
void main() { gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * v_Color; }
)";
std::string sheetTexture(std::uint32_t w, std::uint32_t h, const std::vector<Rgba>& pixels, std::uint32_t frameW, std::uint32_t frameH,
                         const std::vector<std::array<float, 8>>& frames);

// One particle, red, 20 units wide, given off at once `at` from its layer's middle and living 100 s; `more` goes after its
// initializers, `operators` is its operator list's insides.
std::string dotFile(const std::string& at = "0 0 0", const std::string& more = "", const std::string& operators = "",
                    const std::string& material = "materials/dot.json")
{
    return std::format(R"({{"material": "{}", "maxcount": 10, "emitter": [{{"name": "sphererandom", "rate": 0, "instantaneous": 1,
        "distancemin": 0, "distancemax": 0, "origin": "{}"}}], "initializer": [{{"name": "lifetimerandom", "min": 100, "max": 100}},
        {{"name": "sizerandom", "min": 20, "max": 20}}, {{"name": "colorrandom", "min": "255 0 0", "max": "255 0 0"}}{}],
        "operator": [{}], "renderer": [{{"name": "sprite"}}]}})",
                       material, at, more, operators);
}

Files particleFiles(Files more = {})
{
    Files files = {{"shaders/dot.vert", kDotVertex},
                   {"shaders/dot.frag", kDotFragment},
                   {"materials/dot.json", R"({"passes": [{"shader": "dot", "blending": "translucent", "textures": ["white"]}]})"},
                   {"materials/bend.json", R"({"passes": [{"shader": "dot", "blending": "translucent", "textures": ["white"], "combos": {"REFRACT": 1}}]})"}};
    files.insert(files.end(), more.begin(), more.end());
    return files;
}

const Rgba kParticleBlue{0, 0, 255, 255};

// GOAL (P4.532): a particle is drawn where its system puts it, at its size, through the item's own shader, over the layer before
//       it and under the layer after it.
// WHY-THIS-SHAPE: the emitter is set off from the layer's middle, up and right, so a particle drawn at the layer's origin or with y
//       flipped misses (130, 30); edges are read 3 px inside and outside the 20-unit (40 px) width, so a quad of the whole size
//       as its half width, or of half, fails one side; the shader swaps red and blue, so a built-in particle program draws red.
// CONTROL: control_batch.sh 2026-12-21 (T70b), and again but for pd_width and pd_exponent 2026-12-22 (T71b), --phase particleDrawing, each held and restored green; files in
//       backend/daemon/we_render/scene_renderer.cpp unless named backend/daemon/we_compat/particle_motion.cpp; named below.
// GOAL (P4.533): the layer's colour, brightness and alpha (its instanceoverride) reach the particle; oscillatealpha and an
//       initializer's exponent shape what is drawn.
// GOAL (P4.534): a hidden layer and one at alpha 0 draw nothing, while a shown one beside them does.
void particleDrawing()
{
    {
        const std::string scene = sceneJson(R"({"id": 1, "image": "models/yellow.json", "origin": "70 35 0", "size": "30 20"},
            {"id": 2, "particle": "particles/dot.json", "origin": "50 25 0"},
            {"id": 3, "image": "models/white.json", "origin": "75 35 0", "size": "4 4"})");
        auto drawn = live(scene, particleFiles({{"particles/dot.json", dotFile("20 10 0")}}));
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        // CONTROL: fillParticles() writing the particle at the layer's middle (pd_place) -> this line.
        checkPixel(f, 130, 30, kParticleBlue, "a particle is drawn where its system puts it, through the item's own shader");
        // CONTROL: control_batch.sh 2026-12-22 (T70e), NVIDIA and Lavapipe, restored green, --phase particleDrawing: build() moving the particle layers' plans after all others (o_later) ->
        //       this line.
        checkPixel(f, 150, 30, kWhite, "the layer after a particle layer is drawn over its particles");
        checkPixel(f, 123, 30, kParticleBlue, "a particle reaches its full width to the left");
        checkPixel(f, 140, 13, kParticleBlue, "a particle reaches its full width upwards");
        // CONTROL: particle_motion.cpp look() giving the whole size as the half width (pd_width) -> these two lines.
        checkPixel(f, 117, 30, kYellow, "a particle ends at its width, over the layer before it");
        checkPixel(f, 163, 30, kYellow, "a particle ends at its width to the right");
    }
    {
        // Green at half brightness and half alpha, over the clear colour: 0.5 * (0, 127.5, 0) + 0.5 * (26, 51, 77).
        const std::string scene = sceneJson(R"({"id": 2, "particle": "particles/dot.json", "origin": "50 25 0",
            "instanceoverride": {"colorn": "0 1 0", "brightness": 0.5, "alpha": 0.5}})");
        auto drawn = live(scene, particleFiles({{"particles/dot.json", dotFile()}}));
        if (!drawn) return;
        // CONTROL: ParticleLayer::Values::at() not reading colorn (pd_color), fillParticles() not passing the brightness
        //       (pd_bright), at() not reading alpha (pd_alpha) -> this line each.
        checkPixel(drawn->at(0.5), 100, 50, {13, 89, 38, 255}, "the layer's colour, brightness and alpha reach its particles");
    }
    {
        // An alpha swinging once in 2 s from its height (at 0.5 s), which each particle draws between the two scales, over half of that
        // (at 1 s) to none (at 1.5 s); an alpha drawn as r^1000, nearly 0, and r^0.001,
        // nearly 1, whatever r the particle draws.
        const std::string swing = R"({"name": "oscillatealpha", "frequencymin": 3.14159265358979, "frequencymax": 3.14159265358979,
            "scalemin": 0, "scalemax": 1, "phasemin": 0, "phasemax": 0})";
        const std::string scene = sceneJson(R"({"id": 1, "particle": "particles/swing.json", "origin": "20 25 0"},
            {"id": 2, "particle": "particles/faint.json", "origin": "50 25 0"},
            {"id": 3, "particle": "particles/full.json", "origin": "80 25 0"})");
        auto drawn = live(scene, particleFiles({{"particles/swing.json", dotFile("0 0 0", "", swing)},
                                                {"particles/faint.json", dotFile("0 0 0", R"(, {"name": "alpharandom", "min": 0, "max": 1, "exponent": 1000})")},
                                                {"particles/full.json", dotFile("0 0 0", R"(, {"name": "alpharandom", "min": 0, "max": 1, "exponent": 0.001})")}}));
        if (!drawn) return;
        const Frame high = drawn->at(0.5);
        const Frame mid = drawn->at(1.0);
        const Frame low = drawn->at(1.5);
        // GOAL (P4.533): oscillatealpha takes a particle from a height of its own down to the lesser scale and through half the way.
        // WHY-THIS-SHAPE: the height is the particle's chance, so it is read from the first picture and the second is held to half of it;
        //       a fixed colour would be of one seed. Read in blue, 77 of the clear colour to 255 of the particle.
        // CONTROL: control_batch.sh 2026-12-22 (T71b), Lavapipe with the validation layer off (it then warned there of particle draws), restored green, --phase particleDrawing: backend/daemon/we_compat/particle_motion.cpp look()
        //       leaving the alpha be (pd_swing) -> this line.
        const auto opaque = [](const Frame& f) { return (f.at(40, 50).b - 77) / 178.0; };
        const bool swings = opaque(high) > 0.1 && std::abs(opaque(mid) - opaque(high) / 2) < 0.02 && near(low.at(40, 50), kClear);
        check(swings, "oscillatealpha shows a particle at its height, then at half of it, then not at all");
        if (!swings) std::fprintf(stderr, "  %.3f, %.3f and %.3f of full\n", opaque(high), opaque(mid), opaque(low));
        // CONTROL: the initializer's exponent ignored (pd_exponent, particle_motion.cpp) -> one of these two.
        checkPixel(high, 100, 50, kClear, "an alpha drawn with a large exponent is nearly none");
        checkPixel(high, 160, 50, kParticleBlue, "an alpha drawn with a small exponent is nearly full");
    }
    {
        const std::string scene = sceneJson(R"({"id": 1, "particle": "particles/dot.json", "origin": "15 25 0", "visible": false},
            {"id": 2, "particle": "particles/dot.json", "origin": "40 25 0", "instanceoverride": {"alpha": 0}},
            {"id": 4, "particle": "particles/dot.json", "origin": "90 25 0"})");
        auto drawn = live(scene, particleFiles({{"particles/dot.json", dotFile()}}));
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        checkPixel(f, 180, 50, kParticleBlue, "a shown particle layer beside hidden ones is drawn");
        // CONTROL: control_batch.sh 2026-12-22 (T70e), NVIDIA and Lavapipe, restored green, --phase particleDrawing: canShow() ignoring `visible` together with showNodes() doing so (h_both, again 2026-12-28, T87)
        //       -> this line. Each keeps a layer hidden for good hidden by itself: canShow() alone, NOT RED (T70b).
        //       The alpha-0 line went red under pd_alpha.
        checkPixel(f, 30, 50, kClear, "a hidden particle layer draws nothing");
        checkPixel(f, 80, 50, kClear, "a particle layer at alpha 0 draws nothing");
    }
    {
        const std::string scene = sceneJson(R"({"id": 1, "particle": "particles/plays.json", "origin": "20 25 0"},
            {"id": 2, "particle": "particles/keeps.json", "origin": "50 25 0"})");
        const auto file = [](const std::string& mode) {
            std::string out = dotFile("0 0 0", "", "", "materials/sheetdot.json");
            for (int i = 0; i < 2; ++i) out.replace(out.find("255 0 0"), 7, "255 255 255");
            return out.insert(1, "\"animationmode\": \"" + mode + "\", ");
        };
        // Four frames side by side, each of one colour.
        const std::array<Rgba, 4> frames = {kRed, kGreen, kYellow, kWhite};
        std::vector<Rgba> texels;
        for (int i = 0; i < 16; ++i) texels.push_back(frames[std::size_t(i % 8 / 2)]);
        const std::vector<std::array<float, 8>> table = {{0, 1, 0, 0, 2, 0, 0, 2}, {0, 1, 2, 0, 2, 0, 0, 2}, {0, 1, 4, 0, 2, 0, 0, 2}, {0, 1, 6, 0, 2, 0, 0, 2}};
        auto drawn = live(scene, particleFiles({{"shaders/sheetdot.vert", kSheetDotVertex}, {"shaders/sheetdot.frag", kSheetDotFragment},
                                                {"materials/sheet.tex", sheetTexture(8, 2, texels, 2, 2, table)},
                                                {"materials/sheetdot.json", R"({"passes": [{"shader": "sheetdot", "blending": "translucent", "textures": ["sheet"]}]})"},
                                                {"particles/plays.json", file("sequence")}, {"particles/keeps.json", file("randomframe")}}));
        if (!drawn) return;
        const Frame early = drawn->at(10);
        const Frame late = drawn->at(60);
        // GOAL (P4.532): a particle of a sprite sheet shows the frame it is at: the sheet plays once over its life, or it keeps a random
        //       one for good.
        // WHY-THIS-SHAPE: a particle living 100 s is at its first frame at 10 s and at its third at 60 s; one colour a frame, so the whole
        //       sheet drawn at once, or another frame, shows another colour at its middle.
        // CONTROL: control_batch.sh 2026-12-22 (T70e), NVIDIA and Lavapipe, restored green, --phase particleDrawing: backend/daemon/we_compat/particle_motion.cpp look() leaving a sequence at 0
        //       (s_still) -> "... shows its third frame"; backend/daemon/we_render/scene_renderer.cpp particlePass() not giving THICKFORMAT
        //       (s_untold) -> "... shows its first frame"; look() taking a random frame for a sequence (s_random) -> "... keeps that one".
        checkPixel(early, 40, 50, kRed, "a sprite sheet's particle shows its first frame as it begins to live");
        checkPixel(late, 40, 50, kYellow, "a sprite sheet's particle shows its third frame past the middle of its life");
        const bool whole = std::ranges::any_of(frames, [&](const Rgba& frame) { return near(early.at(100, 50), frame); });
        check(whole && near(early.at(100, 50), late.at(100, 50)), "a particle given a random frame keeps that one");
    }
    {
        // GOAL: a scene without particles makes no buffer for any.
        // WHY-THIS-SHAPE: against the same scene with a particle layer, which makes two more (the particles' corners and the order they
        //       are drawn in): a count of its own would change with every other buffer a scene takes.
        // CONTROL: control_batch.sh 2026-12-22 (T70e), NVIDIA and Lavapipe, restored green, --phase particleDrawing: backend/daemon/we_render/scene_renderer.cpp particleIndices()
        //       making its buffer for no particles too (n_index) -> this line (got 1).
        const auto buffersOf = [](const std::string& more) -> std::optional<int> {
            const int before = g_liveBuffers;
            auto drawn = live(sceneJson(R"({"id": 1, "image": "models/yellow.json", "origin": "50 25 0", "size": "30 20"})" + more),
                              particleFiles({{"particles/dot.json", dotFile()}}));
            if (!drawn) return std::nullopt;
            checkPixel(drawn->at(0.5), 100, 50, kYellow, "the layer beside the particles, or without them, is drawn");
            return g_liveBuffers - before;
        };
        const auto without = buffersOf(""), with = buffersOf(R"(, {"id": 2, "particle": "particles/dot.json", "origin": "10 5 0"})");
        if (!without || !with) return;
        checkCount(*with - *without, 2, "a scene without particles makes neither of the buffers particles take");
    }
}

// GOAL (P4.543): a renderer built again without one of a layer's particle systems lets the layer report finished once those left have
//       ended, so that its script can play it again.
// WHY-THIS-SHAPE: the layer's own system gives off one particle living half a second and its child's lives on, so with both running the
//       layer does not finish, which is seen first. The next build finds the child drawn by a renderer not known, so not at all, as an item changed
//       on disk or a program that no longer builds leaves it. The script plays the layer again once isPlaying() says it is over:
//       the particle there again is the layer having reported it.
// CONTROL: control_batch.sh 2026-12-22 (T70e, f_kept and f_any again 2026-12-23, T73b, f_kept again 2026-12-30, T89b), restored green, --phase particleFinished: backend/daemon/we_render/scene_renderer.cpp build() keeping the systems the
//       renderer before ran beside its own in SceneParticles (f_kept) -> "FAIL: a layer built again ...".
void particleFinished()
{
    const auto shortLived = [](std::string file, const std::string& after) {
        const std::string life = R"("min": 100, "max": 100)";
        file.replace(file.find(life), life.size(), R"("min": 0.5, "max": 0.5)");
        return file.insert(file.size() - 1, after);
    };
    const std::string scene = sceneJson(R"({"id": 1, "name": "burst", "particle": "particles/burst.json", "origin": "50 25 0"},
        {"id": 2, "name": "asks", "image": "models/white.json", "origin": "5 5 0", "size": "4 4", "alpha": {"value": 1, "script":
         "export function update() { const burst = thisScene.getLayer('burst'); if (!burst.isPlaying()) burst.play(); }"}})");
    const Files both = particleFiles({{"particles/burst.json", shortLived(dotFile(), R"(, "children": [{"name": "particles/child.json"}])")},
                                      {"particles/child.json", dotFile("-30 0 0")}});
    Files one = both;
    std::string& child = one.back().second;
    child.replace(child.find(R"("sprite")"), 8, R"("beam")");
    auto drawn = live(scene, both);
    if (!drawn) return;
    Gpu* g = gpu();
    std::array<std::optional<SceneFiles>, 2> files;
    const auto first = fixtureScene(files[0], scene, both), second = fixtureScene(files[1], scene, one);
    if (!first || !second) return;
    SceneScripting scripting;
    scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
    scripting.wait = std::chrono::seconds(10);
    const auto build = [&](const Scene& from, const SceneFiles& with) {
        drawn->renderer.reset();
        drawn->renderer.emplace(g->device, from, with, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                                wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
    };
    // As the daemon's clock has it: the scripts, then the frame they made.
    const auto shows = [&](double seconds) {
        scripting.scripts->update(seconds, std::chrono::seconds(10));
        return near(drawn->at(seconds).at(100, 50), kParticleBlue);
    };
    build(*first, *files[0]);
    if (!scripting.scripts) return harnessFailure("the scene's script was not started");
    if (!shows(0) || !shows(0.25)) return harnessFailure("the layer's own particle is not drawn at its start");
    bool playsOn = false;
    for (const double seconds : {1.0, 1.2, 1.4}) playsOn = shows(seconds) || playsOn;
    // CONTROL: as above, backend/daemon/we_scripts/scene_scripts.cpp withFinished() telling of a layer once any system of it ended
    //       (f_any) -> this line.
    check(!playsOn, "a layer one of whose systems still runs is not reported finished");
    build(*second, *files[1]);
    bool again = false;
    for (const double seconds : {1.6, 1.8, 2.0}) again = shows(seconds) || again;
    if (scripting.scripts->ended() || scripting.scripts->pending()) return harnessFailure("the scene's script did not answer");
    check(again, "a layer built again without the system that still ran reports finished, and its script plays it again");
}

// Those it runs, null for a scene that draws none.
std::shared_ptr<SceneParticles> particlesOf(const SceneRenderer& renderer)
{
    SceneScripting to;
    renderer.handOn(to);
    return to.particles;
}

// GOAL (P4.535): the renderer itself shares the scene's particles: past the limit a small system keeps all of its own and the
//       others hold even shares, none empty, the scene within the limit; a scene that fits is untouched.
// WHY-THIS-SHAPE: read from the systems the renderer ran (particlesOf()), after drawing, so it is its own stepParticles() that
//       is graded, not a copy; five bursts of 16,384 and one of 10 are past 65,536 by 16,394, which an uncut scene or one cut
//       evenly with the small one would fail. The target is 8 x 8 to keep the card's memory small.
// CONTROL: control_batch.sh 2026-12-21 (T70b), again 2026-12-23 (T73b, NVIDIA), --phase particleSharing, backend/daemon/we_render/scene_renderer.cpp stepParticles() and running(), named
//       below. 2026-12-30 (T89b), Lavapipe: ps_fresh again, and handOn() leaving the particles behind (h_particles) -> "FAIL: a renderer built again goes on with the systems ..." and "FAIL: the renderer runs every system of the scene".
// GOAL (P4.536): a renderer built again as the scene plays (as for a new texture resolution) goes on with the same running
//       systems, and draws the particles where they were.
// WHY-THIS-SHAPE: the systems' own objects are compared, not only pixels: a system started afresh shows the same particles, as
//       the time alone decides them (P4.524), so pixels alone would pass a renderer that dropped them.
void particleSharing()
{
    const auto burst = [](std::uint32_t n) {
        return std::format(R"({{"material": "materials/dot.json", "maxcount": 16384, "emitter": [{{"name": "boxrandom", "rate": 0,
            "instantaneous": {}, "distancemax": "40 20 0"}}], "initializer": [{{"name": "lifetimerandom", "min": 100, "max": 100}},
            {{"name": "sizerandom", "min": 1, "max": 1}}], "renderer": [{{"name": "sprite"}}]}})",
                           n);
    };
    const auto aliveOf = [](const SceneRenderer& renderer) {
        std::vector<std::size_t> out;
        if (const auto shared = particlesOf(renderer)) {
            for (const auto& each : shared->systems) out.push_back(each->motion.alive());
        }
        return out;
    };
    {
        std::string objects = R"({"id": 1, "particle": "particles/small.json", "origin": "50 25 0"})";
        for (int id = 2; id <= 6; ++id) objects += std::format(R"(, {{"id": {}, "particle": "particles/big.json", "origin": "50 25 0"}})", id);
        auto drawn = live(sceneJson(objects), particleFiles({{"particles/small.json", burst(10)}, {"particles/big.json", burst(16384)}}), {}, {},
                          std::nullopt, 8, 8);
        if (!drawn) return;
        drawn->at(0.5);
        const std::vector<std::size_t> alive = aliveOf(*drawn->renderer);
        checkCount(alive.size(), 6, "the renderer runs every system of the scene");
        if (alive.size() == 6) {
            const auto [least, most] = std::ranges::minmax(alive | std::views::drop(1));
            const std::size_t sum = std::ranges::fold_left(alive, std::size_t(0), std::plus<>());
            // CONTROL: share made unbounded (ps_noshare) -> "holds no more than it"; the limit divided by the system count, the
            //       small one too (ps_even) -> "uses the room it has".
            check(sum <= kMaxSceneParticles, "a scene past the limit holds no more than it");
            check(sum + 6 * 2 >= kMaxSceneParticles, "a scene past the limit uses the room it has");
            // CONTROL: control_batch.sh 2026-12-22 (T70e), NVIDIA and Lavapipe, restored green, --phase particleSharing: stepParticles() cutting every system by the same part (p_shares) ->
            //       this line (got 7).
            checkCount(alive[0], 10, "a small system past the limit keeps all of its own");
            check(least > 0 && most - least <= 1, "the large systems past the limit hold even shares");
            if (sum > kMaxSceneParticles || most - least > 1) std::fprintf(stderr, "  held %zu in all, %zu to %zu each\n", sum, least, most);
        }
    }
    {
        std::string objects = R"({"id": 1, "particle": "particles/big.json", "origin": "50 25 0"})";
        for (int id = 2; id <= 3; ++id) objects += std::format(R"(, {{"id": {}, "particle": "particles/big.json", "origin": "50 25 0"}})", id);
        auto drawn = live(sceneJson(objects), particleFiles({{"particles/big.json", burst(16384)}}), {}, {}, std::nullopt, 8, 8);
        if (!drawn) return;
        drawn->at(0.5);
        // CONTROL: stepParticles() handing out a share of 1,000 whatever the count (ps_cut2) -> this line.
        check(aliveOf(*drawn->renderer) == std::vector<std::size_t>(3, 16384), "a scene that fits keeps every particle");
    }

    Gpu* g = gpu();
    if (g == nullptr) return;
    // A particle moving right at 40 units a second from the layer's middle.
    const std::string moving = dotFile("0 0 0", R"(, {"name": "velocityrandom", "min": "40 0 0", "max": "40 0 0"})", R"({"name": "movement"})");
    auto drawn = live(sceneJson(R"({"id": 1, "particle": "particles/dot.json", "origin": "30 25 0"})"),
                      particleFiles({{"particles/dot.json", moving}}));
    if (!drawn) return;
    std::optional<SceneFiles> files;
    const auto read = fixtureScene(files, sceneJson(R"({"id": 1, "particle": "particles/dot.json", "origin": "30 25 0"})"),
                                   particleFiles({{"particles/dot.json", moving}}));
    if (!read) return;
    SceneScripting scripting;
    drawn->renderer.reset();
    drawn->renderer.emplace(g->device, *read, *files, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                  wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
    const Frame before = drawn->at(1.0);
    const auto running = scripting.particles ? scripting.particles->systems : std::vector<std::shared_ptr<SceneParticles::Running>>{};
    drawn->renderer.reset();
    drawn->renderer.emplace(g->device, *read, *files, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                            wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::HighPerformance}, &scripting);
    const Frame after = drawn->again();
    const auto shared = particlesOf(*drawn->renderer);
    // CONTROL: the builder's running() starting a system afresh whatever the renderer before ran (ps_fresh) -> this line and
    //       "a renderer built again draws the particle where it was".
    check(running.size() == 1 && shared && shared->systems == running,
          "a renderer built again goes on with the systems the one before ran");
    checkPixel(before, 140, 50, kParticleBlue, "a moving particle is drawn where its speed has taken it");
    checkPixel(after, 140, 50, kParticleBlue, "a renderer built again draws the particle where it was");
}

// The figure every puppet phase draws, on the layer at canvas (50, 25), target (100, 50), two target pixels a unit:
// part A, red, on bone 0, units x -20..-10; part B, green, on bone 1, x 10..20; both y -5..5. Bone 0 stands at x -15 and
// bone 1 at x 15 from it, so bone 1 turns B about the layer's middle: by a quarter turn B lies at x -5..5, y 10..20.
// Bind places that are not the identity make the shader's skin matrices take the inverse of the place at rest.
constexpr std::uint32_t kPartA[2] = {70, 50}, kPartB[2] = {130, 50}, kTurnedB[2] = {100, 20}, kEighthB[2] = {121, 29},
                        kApartB[2] = {170, 50};

Files puppetFiles(const std::string& mdl)
{
    Files files = {{"shaders/puppet.vert", kSkinnedVertex}, {"shaders/puppet.frag", kPlain}, {"models/p.mdl", mdl},
                   {"models/puppet.json", R"({"material": "materials/puppet.json", "puppet": "models/p.mdl"})"}};
    files.emplace_back("materials/puppet.json", R"({"passes": [{"shader": "puppet", "blending": "translucent", "textures": ["quadrants"]}]})");
    return files;
}

// The puppet layer (id 1) playing `animationLayers` (a JSON list's insides), and `more` objects after it.
std::string puppetScene(const std::string& animationLayers, const std::string& more = "")
{
    return sceneJson(R"({"id": 1, "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40", "animationlayers": [)" +
                     animationLayers + "]}" + more);
}

// GOAL (P4.507, P4.508, P4.513): a puppet is drawn bent by its bones: at rest as its picture, with bone 1 turned the part it
//       carries is moved and the other is not; between two keyframes it is posed between them (continuous), while an
//       ordinary keyframed layer beside it holds its frame (stepped); a layer pinned to the attachment on bone 1 follows it.
// WHY-THIS-SHAPE: pixels at places only one pose covers, so a wrong pose cannot pass by overlap: at a quarter frame (45°)
//       B's centre lies outside where both neighbouring keyframes (0° and 90°) put it. Two frames within one keyframe
//       interval must differ as a whole; a stepped puppet draws them alike. Bind places are not the identity, so a skin
//       matrix missing the inverse of the place at rest moves part A at rest.
// CONTROL: control_batch.sh 2026-12-20 (T66b), again but for p_ordinary 2026-12-22 (T71b) and 2026-12-30 (T89b, Lavapipe), --phase puppetBending, each held and restored green; all in
//       backend/daemon/we_render/scene_renderer.cpp unless named: posePuppet() skipping every animation layer (p_noanim) ->
//       "FAIL: a turned bone moves the part it carries"; skin without PuppetBone::unbound (p_unbound) -> "FAIL: a puppet at
//       rest is drawn as its picture"; posePuppet() reading its playhead stepped (p_stepped) -> "FAIL: a puppet between
//       two keyframes is posed between them"; backend/daemon/we_compat/playback.h playhead() Continuous for every timing
//       (p_ordinary) -> "FAIL: an ordinary keyframed layer beside a puppet holds its frame"; pose() pinning to the
//       attachment's place without its bone (p_pin, again 2026-12-27, T84) -> "FAIL: a layer pinned to a puppet's attachment follows the bone";
//       posePuppet() giving bone 0 bone 1's skin (p_moveA) -> "FAIL: a turned bone leaves the part on its parent where it
//       was".
void puppetBending()
{
    const float quarter = float(std::numbers::pi / 2);
    const std::string mdl = puppetFile(kFigureBones, figureSquares(), {turning(5, 2, 2, [&](std::uint32_t f) { return f * quarter; })},
                                       {{"A", 1, {15, 0}}});
    // Stepped, the ordinary layer is at x 10 for frames 0..1 of its 2 a second, target x 16..24; continuous it would have
    // left by a quarter second.
    const std::string ordinary = std::format(R"(, {{"id": 3, "image": "models/white.json", "size": "4 4",
          "origin": {{"animation": {{"c0": [{}], "options": {{"fps": 2, "length": 2, "mode": "loop"}}}}, "value": "10 45 0"}}}})",
                                             keys({{0, 10}, {2, 30}}));
    if (auto scene = live(puppetScene(R"({"animation": 5, "visible": true, "blend": 1, "rate": 1})", ordinary), puppetFiles(mdl))) {
        const Frame rest = scene->at(0);
        const bool restOk = near(rest.at(kPartA[0], kPartA[1]), kRed) && near(rest.at(kPartB[0], kPartB[1]), kGreen) &&
                            near(rest.at(kTurnedB[0], kTurnedB[1]), kClear);
        check(restOk, "a puppet at rest is drawn as its picture");
        const Frame turned = scene->at(0.5);
        check(near(turned.at(kTurnedB[0], kTurnedB[1]), kGreen) && near(turned.at(kPartB[0], kPartB[1]), kClear),
              "a turned bone moves the part it carries");
        checkPixel(turned, kPartA[0], kPartA[1], kRed, "a turned bone leaves the part on its parent where it was");
        const Frame eighth = scene->at(0.25);
        const Frame later = scene->at(0.3);
        check(near(eighth.at(kEighthB[0], kEighthB[1]), kGreen) && near(eighth.at(kPartB[0], kPartB[1]), kClear) &&
                  eighth.bgra != later.bgra,
              "a puppet between two keyframes is posed between them");
        check(near(eighth.at(20, 10), kWhite) && near(later.at(20, 10), kWhite), "an ordinary keyframed layer beside a puppet holds its frame");
        if (!restOk || !near(eighth.at(kEighthB[0], kEighthB[1]), kGreen)) {
            for (const auto* f : {&rest, &turned, &eighth}) {
                const Rgba a = f->at(kPartA[0], kPartA[1]), b = f->at(kPartB[0], kPartB[1]), t = f->at(kTurnedB[0], kTurnedB[1]),
                           e = f->at(kEighthB[0], kEighthB[1]);
                std::fprintf(stderr, "  A %d %d %d, B %d %d %d, turned %d %d %d, eighth %d %d %d\n", a.r, a.g, a.b, b.r, b.g, b.b, t.r,
                             t.g, t.b, e.r, e.g, e.b);
            }
        }
    }

    const std::string pinned = R"(, {"id": 2, "image": "models/white.json", "parent": 1, "attachment": "A", "origin": "0 0 0", "size": "4 4"})";
    if (auto scene = live(puppetScene(R"({"animation": 5, "visible": true, "blend": 1, "rate": 1})", pinned), puppetFiles(mdl))) {
        const Frame rest = scene->at(0);
        const Frame turned = scene->at(0.5);
        const bool ok = near(rest.at(kPartB[0], kPartB[1]), kWhite) && near(turned.at(kTurnedB[0], kTurnedB[1]), kWhite) &&
                        near(turned.at(kPartB[0], kPartB[1]), kClear);
        check(ok, "a layer pinned to a puppet's attachment follows the bone");
        if (!ok) {
            const Rgba r = rest.at(kPartB[0], kPartB[1]), t = turned.at(kTurnedB[0], kTurnedB[1]), b = turned.at(kPartB[0], kPartB[1]);
            std::fprintf(stderr, "  at rest on B %d %d %d; turned: on turned B %d %d %d, on B's rest %d %d %d\n", r.r, r.g, r.b, t.r,
                         t.g, t.b, b.r, b.g, b.b);
        }
    }
}

// GOAL (P4.509): the skeleton's second matrix set places the figure before any animation: a mesh laid down with part B
//       apart from A (x 30..40) draws assembled (x 10..20), and nothing where it was laid.
// CONTROL: control_batch.sh 2026-12-20 (T66b), again 2026-12-30 (T89b, Lavapipe), --phase puppetPosed, held and restored green:
//       backend/daemon/we_render/scene_renderer.cpp puppetLayer() starting each bone from PuppetBone::bind, not posed
//       (p_posed) -> "FAIL: a puppet whose start pose puts it together is drawn assembled".
void puppetPosed()
{
    // Bone 1 at rest at x 25 in the mesh; its start pose puts it at x 5, which moves B by -20.
    const std::string mdl = puppetFile({{-1, {-15, 0}, {{-15, 0}}}, {0, {40, 0}, {{20, 0}}}}, figureSquares(30, 40), {}, {});
    if (auto scene = live(puppetScene(""), puppetFiles(mdl))) {
        const Frame frame = scene->at(0);
        const bool ok = near(frame.at(kPartB[0], kPartB[1]), kGreen) && near(frame.at(kApartB[0], kApartB[1]), kClear) &&
                        near(frame.at(kPartA[0], kPartA[1]), kRed);
        check(ok, "a puppet whose start pose puts it together is drawn assembled");
        if (!ok) {
            const Rgba b = frame.at(kPartB[0], kPartB[1]), apart = frame.at(kApartB[0], kApartB[1]);
            std::fprintf(stderr, "  assembled place %d %d %d, apart place %d %d %d\n", b.r, b.g, b.b, apart.r, apart.g, apart.b);
        }
    }
}

// GOAL (P4.751, P4.752): of two animations on one figure, the one that leaves a bone alone does not wipe what the other does with it, whichever comes first, though its own keys hold that bone still;
//       and a model of version 12, whose frames a second are whole numbers, plays at its pace.
// WHY-THIS-SHAPE: one animation holds bone 1 a quarter turn round, the other lowers bone 0 by 10 units and leaves bone 1 alone: only both together put part B below the middle. The second row has the turning
//       one last and additive: nothing before it moves bone 1, so it has to place it; one that counted the figure as placed would add only its movement, which is none.
// CONTROL: control_batch.sh 2026-12-30 (T89b), each restored green, Lavapipe, --phase puppetLayered; backend/daemon/we_render/scene_renderer.cpp posePuppet() moving every bone (l_all) -> "FAIL: a second animation that leaves a bone alone ...", one mark for the whole figure (l_placed) ->
//       "FAIL: an additive animation places a bone ..."; backend/daemon/we_compat/puppet.cpp refusing version 12 (l_old), or reading its frames a second as version 13 has them (l_fps) -> "FAIL: a model of version 12 is drawn ...".
void puppetLayered()
{
    const float quarter = float(std::numbers::pi / 2);
    const MdlAnimation lowers{6, 2, 2, [](std::uint32_t, std::size_t bone) { return bone == 0 ? MdlKey{-15, -10, 0} : MdlKey{15, 0, 0}; }, {1}};
    const std::string both = puppetFile(kFigureBones, figureSquares(), {turning(5, 2, 2, [&](std::uint32_t) { return quarter; }), lowers}, {});
    const std::string turns = R"({"animation": 5, "visible": true, "blend": 1, "rate": 1)", lowered = R"({"animation": 6, "visible": true, "blend": 1, "rate": 1})";
    for (const auto& [layers, what] : {std::pair{turns + "}, " + lowered, "a second animation that leaves a bone alone leaves it as the first turned it"},
                                       std::pair{lowered + ", " + turns + R"(, "additive": true})", "an additive animation places a bone that the one before leaves alone"}}) {
        auto scene = live(puppetScene(layers), puppetFiles(both));
        if (!scene) continue;
        const Frame f = scene->at(0.25);
        const bool ok = near(f.at(70, 70), kRed) && near(f.at(100, 40), kGreen) && near(f.at(130, 70), kClear);
        check(ok, what);
        if (!ok) {
            const Rgba a = f.at(70, 70), b = f.at(100, 40), still = f.at(130, 70);
            std::fprintf(stderr, "  A lowered %d %d %d, B turned %d %d %d, B not turned %d %d %d\n", a.r, a.g, a.b, b.r, b.g, b.b, still.r, still.g, still.b);
        }
    }
    const std::string old = puppetFile(kFigureBones, figureSquares(), {turning(5, 2, 2, [&](std::uint32_t f) { return f * quarter; })}, {}, {.mesh = "MDLV0012"});
    if (auto scene = live(puppetScene(turns + "}"), puppetFiles(old))) {
        const Frame rest = scene->at(0), turned = scene->at(0.5);
        check(near(rest.at(kPartA[0], kPartA[1]), kRed) && near(rest.at(kPartB[0], kPartB[1]), kGreen) && near(turned.at(kTurnedB[0], kTurnedB[1]), kGreen) && near(turned.at(kPartB[0], kPartB[1]), kClear),
              "a model of version 12 is drawn and plays at its pace");
    }
}

// GOAL (P4.510): a keyframed blend takes effect at its keys and is not clamped at 1 (blend 2 turns the bone twice as far as
//       the animation does); a keyframed rate is summed over the scene's time, so a renderer built and first drawn at 1.5 s
//       poses exactly as one drawn from 0 and as the sum says (0.9 s of play by 1 s, then rate 2: 1.9 s, frame 19).
// WHY-THIS-SHAPE: the rate is checked against an absolute pose (frame 19 is the one quarter turn) and against the run from
//       0 as whole frames; equality alone would pass if both ignored the rate. A rate read once and multiplied by the time
//       (the P4-39F bug) gives frame 30, and ignoring it frame 15, each turned well away from the quarter.
// CONTROL: control_batch.sh 2026-12-20 (T66b), p_clamp and p_blend0 again 2026-12-22 (T71b) and 2026-12-30 (T89b, Lavapipe), --phase puppetTiming, each held and restored green;
//       backend/daemon/we_render/scene_renderer.cpp: blend clamped to 1 in posePuppet() (p_clamp) -> "FAIL: a keyframed
//       blend of 2 turns the bone twice as far"; blend taken as 0 (p_blend0) -> "FAIL: a keyframed blend of 1 poses the
//       bone as its animation"; followsOf() always Taken (p_taken) -> "FAIL: a renderer built at 1.5 s
//       poses as one run from 0"; sweep() summing 1 whatever the rate (p_sweep) -> "FAIL: a keyframed rate is summed
//       over the scene's time".
void puppetTiming()
{
    const float quarter = float(std::numbers::pi / 2);
    const std::string held = puppetFile(kFigureBones, figureSquares(), {turning(7, 2, 2, [&](std::uint32_t) { return quarter / 2; })}, {});
    const std::string blend = std::format(R"({{"animation": 7, "visible": true, "rate": 1,
        "blend": {{"animation": {{"c0": [{}], "options": {{"fps": 10, "length": 10, "mode": "single"}}}}, "value": 1}}}})",
                                          keys({{0, 1}, {10, 2}}));
    if (auto scene = live(puppetScene(blend), puppetFiles(held))) {
        const Frame start = scene->at(0);
        check(near(start.at(kEighthB[0], kEighthB[1]), kGreen) && near(start.at(kTurnedB[0], kTurnedB[1]), kClear),
              "a keyframed blend of 1 poses the bone as its animation");
        const Frame doubled = scene->at(1.0);
        check(near(doubled.at(kTurnedB[0], kTurnedB[1]), kGreen) && near(doubled.at(kEighthB[0], kEighthB[1]), kClear),
              "a keyframed blend of 2 turns the bone twice as far");
    }

    // Frame 19 is the quarter turn; each frame from it turns a further 0.2.
    const std::string ramp = puppetFile(kFigureBones, figureSquares(), {turning(9, 10, 100, [&](std::uint32_t f) {
                                            return quarter + (float(f) - 19) * 0.2f;
                                        })},
                                        {});
    const std::string rate = std::format(R"({{"animation": 9, "visible": true, "blend": 1,
        "rate": {{"animation": {{"c0": [{}], "options": {{"fps": 10, "length": 10, "mode": "single"}}}}, "value": 1}}}})",
                                         keys({{0, 0}, {10, 2}}));
    std::optional<Frame> fromStart, built;
    if (auto scene = live(puppetScene(rate), puppetFiles(ramp))) {
        for (const double t : {0.0, 0.25, 0.5, 0.75, 1.0, 1.25}) scene->at(t);
        fromStart = scene->at(1.5);
    }
    if (auto scene = live(puppetScene(rate), puppetFiles(ramp))) built = scene->at(1.5);
    if (!fromStart || !built) return;
    const bool summed = near(fromStart->at(kTurnedB[0], kTurnedB[1]), kGreen) && near(fromStart->at(kPartB[0], kPartB[1]), kClear);
    check(summed, "a keyframed rate is summed over the scene's time");
    check(near(built->at(kTurnedB[0], kTurnedB[1]), kGreen) && built->bgra == fromStart->bgra,
          "a renderer built at 1.5 s poses as one run from 0");
}

// GOAL (P4.741, P4.745, P4.746, P4.748): the picture shows a bone that swings where it swings; the scene is due no frame once it hangs at rest, and one at once while it swings;
//       hidden for a minute while the figure turns, it shows hanging at rest; and a scene built again in mid-swing, with a text and particles on the figure, goes on as if never built again.
// WHY-THIS-SHAPE: part B hangs from the figure's middle and has no spring, so it hangs below it whichever way the figure is turned, where its animation never has it. A key at 3 s
//       turns the figure and asks for its own frames until then, but none at once. Built again past the first second: a build that poses the figure at the scene's start begins the
//       swing anew only from further on than that. One built there without the swing is compared too, as pictures of a figure at rest would be alike anyway.
//       The particles hang from a point of the figure and come before the text: only such a figure is posed as the text is made.
// CONTROL: control_batch.sh 2026-12-30 (T89a), Lavapipe, restored green, --phase puppetSwinging; backend/daemon/we_render/scene_renderer.cpp: swingPuppet() placing the bones as posed (d_posed) -> "FAIL: a part whose bone hangs is drawn hanging",
//       "... swings is drawn on its way" and "FAIL: a scene built anew in mid-swing is told from one that goes on"; eachSource() asking for frames whenever a puppet swings (d_always) -> "FAIL: a figure
//       whose bones hang at rest is due no frame for them" and "FAIL: a figure that has swung comes to rest and is due nothing", never (d_never) ->
//       "FAIL: a figure whose bones swing is due its next frame at once"; swingPuppet() not telling hidden bones (d_unseen) -> 
//       "FAIL: a figure hidden for long and turned meanwhile is shown hanging at rest"; puppetLayer() giving the motion to its layer as it is made (d_early) -> 
//       "FAIL: a scene built again in mid-swing goes on swinging as if never built again".
Frame framesTo(Live& scene, double from, double until, double rate = 30);
void puppetSwinging()
{
    std::vector<MdlBone> bones = kFigureBones;
    bones[1].settings = R"({"se": true, "r": true, "rf": 4, "ge": true, "m": 5})";
    const std::string mdl = puppetFile(bones, figureSquares(), {}, {});
    // A quarter turn clockwise in a tenth of a second: part A goes from the left of the middle to above it.
    const std::string figure = std::format(R"({{"id": 1, "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40", "visible": {{"user": "show", "value": true}},
        "angles": {{"animation": {{"c0": [{}], "c1": [{}], "c2": [{}], "options": {{"fps": 30, "length": 93, "mode": "single"}}}}, "value": "0 0 0"}}}})", keys({{0, 0}}), keys({{0, 0}}), keys({{0, 0}, {90, 0}, {93, -std::numbers::pi / 2}, {94, -std::numbers::pi / 2}}));
    const auto hangs = [](const Frame& f) { return near(f.at(100, 80), kGreen) && near(f.at(kPartB[0], kPartB[1]), kClear); };
    if (auto drawn = live(sceneJson(figure), puppetFiles(mdl))) {
        const Frame first = drawn->at(0);
        check(hangs(first) && near(first.at(kPartA[0], kPartA[1]), kRed), "a part whose bone hangs is drawn hanging");
        const auto atOnce = [&](bool wanted, const char* what) {
            const auto next = drawn->renderer->nextChange();
            const std::size_t moving = drawn->renderer->motion().timeShaders;
            const bool ok = (next && *next <= drawn->renderer->time()) == wanted && moving == (wanted ? 1u : 0u);
            check(ok, what);
            if (!ok) std::fprintf(stderr, "  due at %s, drawn at %.3f, %zu said to move\n", next ? std::format("{:.3f}", *next).c_str() : "no time", drawn->renderer->time(), moving);
        };
        framesTo(*drawn, 0, 2);
        atOnce(false, "a figure whose bones hang at rest is due no frame for them");
        // Turned by 3.1 s, and part B to the left of the middle with it: a tenth of a second is too short to fall from there.
        const Frame swings = framesTo(*drawn, 2, 3.2);
        check(near(swings.at(100, 80), kClear) && near(swings.at(100, 20), kRed), "a part whose bone swings is drawn on its way");
        atOnce(true, "a figure whose bones swing is due its next frame at once");
        const Frame rests = framesTo(*drawn, 3.2, 15);
        check(hangs(rests) && !drawn->renderer->nextChange(), "a figure that has swung comes to rest and is due nothing");
    }
    if (auto drawn = live(sceneJson(figure), puppetFiles(mdl))) {
        framesTo(*drawn, 0, 2);
        const Setting on[] = {setting("show", Setting::Type::Bool, true)}, off[] = {setting("show", Setting::Type::Bool, false)};
        drawn->renderer->apply(off);
        const Frame away = drawn->at(2.1);
        drawn->at(3.5);
        drawn->renderer->apply(on);
        const Frame shown = drawn->at(62);
        check(near(away.at(kPartA[0], kPartA[1]), kClear) && near(away.at(100, 80), kClear), "a figure hidden by a setting is not drawn");
        check(hangs(shown) && near(shown.at(100, 20), kRed), "a figure hidden for long and turned meanwhile is shown hanging at rest");
    }
    const std::string with = sceneJson(figure + R"(, {"id": 2, "particle": "particles/dot.json", "parent": 1, "attachment": "A", "origin": "0 0 0"},
        {"id": 3, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "parent": 1, "origin": "30 0 0"})");
    Files files = puppetFiles(puppetFile(bones, figureSquares(), {}, {{"A", 0, {0, 0}}}));
    for (auto& each : particleFiles({{"particles/dot.json", dotFile()}})) files.push_back(each);
    files.emplace_back("fonts/block.ttf", blockFont());
    // 0: never built again; 1: built again in mid-swing; 2: the same without what the one before ran.
    std::array<std::optional<Frame>, 3> last;
    for (std::size_t how = 0; how < last.size(); ++how) {
        auto drawn = live(with, files);
        if (!drawn) return;
        std::optional<SceneFiles> held;
        const auto read = fixtureScene(held, with, files);
        if (!read) return;
        SceneScripting scripting, fresh;
        const auto build = [&](SceneScripting& given) {
            Gpu* g = gpu();
            drawn->renderer.reset();
            drawn->renderer.emplace(g->device, *read, *held, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                                    wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &given);
        };
        build(scripting);
        framesTo(*drawn, 0, 3.3);
        if (how > 0) build(how == 1 ? scripting : fresh);
        last[how] = framesTo(*drawn, 3.3, 3.5);
    }
    check(last[0]->bgra != last[2]->bgra, "a scene built anew in mid-swing is told from one that goes on");
    check(last[0]->bgra == last[1]->bgra, "a scene built again in mid-swing goes on swinging as if never built again");
}

// A made-up program for particles drawn along the way they move, turned by themselves, or bending what is behind them: along the way
// its corners lie `g_RenderVar0` times its speed from the middle, held between the two bounds, and it is turned to the eye, as
// production takes a trail to be; across, half its width, narrowed by its own turn about y; with REFRACT it shows, times its colour, the frame a tenth of its width to the right.
constexpr const char* kWayVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
uniform mat4 g_ModelMatrixInverse;
uniform vec4 g_RenderVar0;
attribute vec3 a_Position;
attribute vec4 a_TexCoordVec4;
attribute vec4 a_Color;
attribute vec4 a_TexCoordVec4C1;
attribute vec2 a_TexCoordC2;
varying vec4 v_Color;
varying vec3 v_ScreenCoord;
void main() {
    vec2 corner = (a_TexCoordVec4.xy * 2.0 - vec2(1.0, 1.0)) * a_TexCoordVec4.w;
    vec3 right = vec3(cos(a_TexCoordC2.y), 0.0, 0.0);
    vec3 up = vec3(0.0, 1.0, 0.0);
#if TRAILRENDERER
    up = normalize(a_TexCoordVec4C1.xyz);
    right = normalize(cross(up, mul(vec4(0.0, 0.0, 1.0, 0.0), g_ModelMatrixInverse).xyz));
    up = up * clamp(length(a_TexCoordVec4C1.xyz) * g_RenderVar0.x, g_RenderVar0.z, g_RenderVar0.y);
#endif
    gl_Position = mul(vec4(a_Position + right * corner.x - up * corner.y, 1.0), g_ModelViewProjectionMatrix);
    v_Color = a_Color;
    v_ScreenCoord = gl_Position.xyw;
}
)";
constexpr const char* kWayFragment = R"(
uniform sampler2D g_Texture0;
#if REFRACT
uniform sampler2D g_Texture1; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
#endif
varying vec4 v_Color;
varying vec3 v_ScreenCoord;
void main() {
    vec4 c = v_Color * texSample2D(g_Texture0, vec2(0.5, 0.5));
#if REFRACT
    vec2 at = v_ScreenCoord.xy / v_ScreenCoord.z * vec2(0.5, 0.5) + vec2(0.5, 0.5);
    c.rgb *= texSample2D(g_Texture1, at + vec2(0.1, 0.0)).rgb;
#endif
    gl_FragColor = c;
}
)";

// One particle that lives 100 s and stands where it was given off, whatever its speed says.
struct WayDot {
    std::string material = "way";
    int size = 4;
    std::string color = "255 0 0";
    // More of its initializers, each with a comma before it.
    std::string more = "";
    std::string renderer = R"({"name": "sprite"})";
    int flags = 0;
};
std::string wayFile(const WayDot& dot)
{
    return std::format(R"({{"material": "materials/{0}.json", "maxcount": 10, "flags": {5}, "emitter": [{{"name": "sphererandom", "rate": 0,
        "instantaneous": 1, "distancemin": 0, "distancemax": 0, "origin": "0 0 0"}}], "initializer": [{{"name": "lifetimerandom", "min": 100, "max": 100}},
        {{"name": "sizerandom", "min": {1}, "max": {1}}}, {{"name": "colorrandom", "min": "{2}", "max": "{2}"}}{3}], "renderer": [{4}]}})",
                       dot.material, dot.size, dot.color, dot.more, dot.renderer, dot.flags);
}
std::string goes(const std::string& speed) { return std::format(R"(, {{"name": "velocityrandom", "min": "{0}", "max": "{0}"}})", speed); }
std::string trailing(double most, double least) { return std::format(R"({{"name": "spritetrail", "length": 0.1, "maxlength": {}, "minlength": {}}})", most, least); }

Files wayFiles(Files more)
{
    const auto material = [](const std::string& more) {
        return R"({"passes": [{"shader": "way", "blending": "translucent", "textures": ["white"])" + more + "}]}";
    };
    Files files = {{"shaders/way.vert", kWayVertex}, {"shaders/way.frag", kWayFragment},
                   {"materials/way.json", material("")},
                   {"materials/oneside.json", material(R"(, "cullmode": "normal")")},
                   {"materials/bends.json", material(R"(, "combos": {"REFRACT": 1})")}};
    files.insert(files.end(), more.begin(), more.end());
    return files;
}
Files ropeFiles(Files more);
std::string wayLayer(int id, const std::string& file, const std::string& origin, const std::string& more = "")
{
    return std::format(R"({}{{"id": {}, "particle": "particles/{}.json", "origin": "{} 0"{}}})", id > 1 ? ", " : "", id, file, origin, more);
}

// GOAL (P4.553): a sprite trail is drawn as a streak along the way its particle moves, longer for a faster one, no shorter and no longer
//       than its file says; one that stays in the scene as its layer turns lies along the way it goes in the scene.
// WHY-THIS-SHAPE: how far each reaches from its middle, both along and across, in pixels, against the lengths worked out from its
//       file; "longer than wide" alone passes with any length and with both bounds dropped. How a speed becomes a length is the
//       item's own shader, here a made-up one: what is graded is that it is told it is a trail, its speed and its file's numbers.
// CONTROL: control_batch.sh 2026-12-22 (T71b), Lavapipe with the validation layer off (it then warned there of particle draws), restored green, --phase particleTrail; all in
//       backend/daemon/we_render/scene_renderer.cpp: particlePass() not giving TRAILRENDERER (t_untold) -> "... a streak along the way its particle moves"; the lengths told
//       (Role::TrailLengths) without the longest (t_most) -> "... no longer than its file says", without the shortest (t_least) -> "... no shorter ...";
//       fillParticles() giving one speed to all (t_speed) -> "... twice as long", the way's x and y swapped (t_way) -> "... stands upright", the
//       same for systems that stay in the scene alone (t_stays) -> "... along its way there, not its layer's".
void particleTrail()
{
    const auto trail = [](const std::string& speed, double most, double least, int flags = 0) {
        return wayFile({.more = goes(speed), .renderer = trailing(most, least), .flags = flags});
    };
    const Files files = wayFiles({{"particles/slow.json", trail("20 0 0", 10, 0)}, {"particles/fast.json", trail("40 0 0", 10, 0)},
                                  {"particles/rises.json", trail("0 40 0", 10, 0)}, {"particles/held.json", trail("40 0 0", 1.5, 0)},
                                  {"particles/least.json", trail("5 0 0", 10, 3)}, {"particles/stays.json", trail("40 0 0", 10, 0, 1)}});
    auto drawn = live(sceneJson(wayLayer(1, "slow", "15 42") + wayLayer(2, "fast", "50 42") + wayLayer(3, "rises", "88 25") +
                                wayLayer(4, "held", "15 20") + wayLayer(5, "least", "45 20") +
                                wayLayer(6, "stays", "70 20", R"(, "angles": "0 0 1.5707963")")),
                      files);
    if (!drawn) return;
    const Frame f = drawn->at(0.5);
    // Pixels from the middle at (x, y) of the canvas, to the right, left, up and down.
    const auto reaches = [&f](int x, int y) {
        std::array<int, 4> out{};
        const std::array<std::array<int, 4>, 4> ways = {{{2 * x, 99 - 2 * y, 1, 0}, {2 * x - 1, 99 - 2 * y, -1, 0}, {2 * x, 99 - 2 * y, 0, -1}, {2 * x, 100 - 2 * y, 0, 1}}};
        for (std::size_t i = 0; i < ways.size(); ++i) {
            auto [px, py, dx, dy] = ways[i];
            for (; px >= 0 && px < 200 && py >= 0 && py < 100 && near(f.at(std::uint32_t(px), std::uint32_t(py)), kRed); px += dx, py += dy) ++out[i];
        }
        return out;
    };
    const auto lies = [&](int x, int y, int along, int up, const char* what) {
        const std::array<int, 4> got = reaches(x, y), want = {along, along, up, up};
        const bool ok = std::ranges::equal(got, want, [](int a, int b) { return std::abs(a - b) <= 1; });
        check(ok, what);
        if (!ok) std::fprintf(stderr, "  reaches %d, %d, %d and %d pixels right, left, up and down, wanted %d and %d\n", got[0], got[1], got[2], got[3], along, up);
    };
    // Half its width is 2 units, 4 pixels; its length, in halves of its width, a tenth of its speed.
    lies(15, 42, 8, 4, "a trail is a streak along the way its particle moves");
    lies(50, 42, 16, 4, "a trail twice as fast is twice as long");
    lies(88, 25, 4, 16, "a trail of a particle that rises stands upright");
    lies(15, 20, 6, 4, "a trail is no longer than its file says");
    lies(45, 20, 12, 4, "a trail is no shorter than its file says");
    lies(70, 20, 4, 16, "a trail that stays in the scene lies along its way there, not its layer's");
}

// GOAL (P4.554): a particle that refracts shows the picture behind it bent, over what was drawn there, and what a refracting system
//       below it drew included.
// WHY-THIS-SHAPE: the made-up shader shows what is 20 pixels to the right, so yellow shows where only clear colour lies, which a
//       particle drawn plain, or not at all, does not give; its neighbour 10 pixels on must still be clear, or a yellow blot passes. The
//       upper system reads a place only the lower one darkened: a copy of the frame taken once for both would give bright yellow.
// CONTROL: control_batch.sh 2026-12-22 (T71b), Lavapipe with the validation layer off (it then warned there of particle draws), restored green, --phase particleRefract; both in
//       backend/daemon/we_render/scene_renderer.cpp: particlePass() leaving REFRACT out (r_plain) -> "... shows the picture behind it bent"; the last copy of the frame left out
//       (r_once, again 2026-12-28, T87, Lavapipe) -> "... shows what one below it drew".
void particleRefract()
{
    const Files files = wayFiles({{"particles/clear.json", wayFile({.material = "bends", .size = 20, .color = "255 255 255"})},
                                  {"particles/dark.json", wayFile({.material = "bends", .size = 20, .color = "128 128 128"})}});
    const std::string yellow = R"({"id": 1, "image": "models/yellow.json", "origin": "77.5 25 0", "size": "45 50"})";
    if (auto drawn = live(sceneJson(yellow + wayLayer(2, "clear", "50 25")), files)) {
        const Frame f = drawn->at(0.5);
        checkPixel(f, 98, 50, kYellow, "a refracting particle shows the picture behind it bent");
        checkPixel(f, 86, 50, kClear, "a refracting particle bends all of what is behind it alike");
        checkPixel(f, 98, 20, kClear, "beside a refracting particle the picture is as it was");
    }
    if (auto drawn = live(sceneJson(yellow + wayLayer(2, "dark", "80 25") + wayLayer(3, "clear", "64 25")), files)) {
        const Frame f = drawn->at(0.5);
        checkPixel(f, 170, 50, {128, 128, 0, 255}, "the lower refracting system is drawn");
        checkPixel(f, 125, 50, {128, 128, 0, 255}, "a refracting system shows what one below it drew");
    }
}

// GOAL (P4.555): of a scene whose particles would have the frame copied more than 32 times a frame, the first ones are drawn, the rest
//       left out and listed as particles not drawn, and no more than 32 copies are recorded.
// WHY-THIS-SHAPE: copies are counted where production's vkCmdCopyImage lands, less those of the same scene with no particle, so the
//       limit is of what the card is asked, not of what is listed. Each of the 40 is looked at, as a count alone does not say which.
// CONTROL: control_batch.sh 2026-12-22 (T71b), Lavapipe with the validation layer off (it then warned there of particle draws), restored green, --phase particleCopies; all in
//       backend/daemon/we_render/scene_renderer.cpp particleDraws(), again 2026-12-23 (T73b, NVIDIA): no limit (c_nolimit) -> "the frame is copied 32 times ..."; a limit of 31 (c_drawn) -> "the first 32 ... are drawn";
//       particleLayer() not listing one left out (c_untold) -> "each refracting system left out is listed".
// COVERAGE-ASSERT: 32 seen and 8 not, of 40 places looked at.
void particleCopies()
{
    const Files files = wayFiles({{"particles/dark.json", wayFile({.material = "bends", .size = 4, .color = "128 128 128"})}});
    const std::string under = R"({"id": 1, "image": "models/yellow.json", "origin": "50 25 0", "size": "100 50"})";
    const auto recorded = [&](const std::string& objects, Frame& f) -> std::optional<std::pair<std::uint64_t, std::vector<NotDrawn>>> {
        auto drawn = live(sceneJson(objects), files);
        if (!drawn) return std::nullopt;
        g_work.frame = {};
        g_work.counting = true;
        f = drawn->at(0.5);
        g_work.counting = false;
        return std::pair(g_work.frame[Copies], drawn->renderer->notDrawn());
    };
    const auto place = [](int i) { return std::array<int, 2>{5 + 10 * (i % 10), 44 - 12 * (i / 10)}; };
    std::string objects = under;
    for (int i = 0; i < 40; ++i) objects += wayLayer(i + 2, "dark", std::format("{} {}", place(i)[0], place(i)[1]));
    Frame without, with;
    const auto none = recorded(under, without), all = recorded(objects, with);
    if (!none || !all) return;
    checkCount(all->first - none->first, 32, "the frame is copied 32 times for a scene's particles and no more");
    int drawnFirst = 0, drawnLast = 0;
    for (int i = 0; i < 40; ++i) {
        const auto [x, y] = place(i);
        (i < 32 ? drawnFirst : drawnLast) += near(with.at(std::uint32_t(2 * x), std::uint32_t(100 - 2 * y)), {128, 128, 0, 255});
    }
    checkCount(drawnFirst, 32, "the first 32 refracting systems of a scene are drawn");
    checkCount(drawnLast, 0, "the refracting systems past the 32nd are left out");
    const auto left = std::ranges::count_if(all->second, [](const NotDrawn& each) { return each.kind == NotDrawn::Kind::Particles && each.object >= 34; });
    checkCount(left, 8, "each refracting system left out is listed");
    checkCount(all->second.size(), 8, "nothing else of the scene is listed");
}

// GOAL (P4.556): a particle layer hidden for a while, whose place jumps meanwhile, and one pinned to a puppet hidden with it, whose bone
//       turns meanwhile, look when shown again as one that was never hidden.
// WHY-THIS-SHAPE: whole pictures of two renderers given the same times, one of them hidden from 0.5 to 2.5 s, at once when shown and
//       later: a trail in the scene keeps for its 3 s where it was laid, so a system left standing and caught up in one go strews it
//       along the jump. A frame is drawn every 30th of a second in both: where none is drawn the jump is spread by design (P4-42F).
// CONTROL: control_batch.sh 2026-12-22 (T71b), Lavapipe with the validation layer off (it then warned there of particle draws), restored green, --phase particleHidden; all in
//       backend/daemon/we_render/scene_renderer.cpp: stepParticles() passing over hidden layers before advance() (h_rests, h_unposed, again T73b) -> "a hidden layer that rests, jumps ... looks as one never
//       hidden"; posePuppet() without carriesParticles (h_unposed, again 2026-12-30, T89b) -> "a layer pinned to a puppet hidden with it looks as ..."; showNodes() ignoring
//       `visible` (h_shown, again 2026-12-28, T87, Lavapipe) -> "... the hidden one is not drawn meanwhile".
// COVERAGE-ASSERT: the trail is looked for at both ends of the jump, or round the turn; the hidden one is seen to be hidden.
void particleHidden()
{
    const std::string trail = R"({"material": "materials/way.json", "maxcount": 200, "flags": 1, "emitter": [{"name": "boxrandom", "rate": 30,
        "distancemin": "0 0 0", "distancemax": "2 2 0"}], "initializer": [{"name": "lifetimerandom", "min": 3, "max": 3},
        {"name": "sizerandom", "min": 4, "max": 4}, {"name": "colorrandom", "min": "255 0 0", "max": "255 0 0"}], "renderer": [{"name": "sprite"}]})";
    const auto blank = [](const Frame& f) {
        for (std::uint32_t y = 0; y < f.height; ++y) {
            for (std::uint32_t x = 0; x < f.width; ++x) {
                if (!near(f.at(x, y), kClear)) return false;
            }
        }
        return true;
    };
    // At 2.5, 2.8 and 4 s, and the last before it is shown.
    struct Seen {
        std::vector<Frame> shown;
        Frame hidden;
    };
    const auto played = [](const std::string& scene, const Files& files, bool hides) -> std::optional<Seen> {
        const Setting on[] = {setting("show", Setting::Type::Bool, true)}, off[] = {setting("show", Setting::Type::Bool, false)};
        auto drawn = live(scene, files, on);
        if (!drawn) return std::nullopt;
        Seen out;
        for (int i = 0; i <= 120; ++i) {
            if (hides && i == 15) drawn->renderer->apply(off);
            if (hides && i == 75) drawn->renderer->apply(on);
            Frame f = drawn->at(i / 30.0);
            if (i == 74) out.hidden = std::move(f);
            else if (i == 75 || i == 84 || i == 120) out.shown.push_back(std::move(f));
        }
        return out;
    };
    const auto twins = [&](const std::string& scene, const Files& files, const std::array<std::array<std::uint32_t, 2>, 2>& laid, const std::string& what) {
        const auto never = played(scene, files, false), hidden = played(scene, files, true);
        if (!never || !hidden) return;
        for (const auto& [x, y] : laid) checkPixel(never->shown[0], x, y, kRed, what + ": the one never hidden shows a trail at both places");
        check(blank(hidden->hidden) && !blank(never->hidden), (what + ": the hidden one is not drawn meanwhile").c_str());
        for (std::size_t i = 0; i < 3; ++i) {
            const bool same = never->shown[i].bgra == hidden->shown[i].bgra;
            check(same, (what + " looks as one never hidden").c_str());
            if (!same) std::fprintf(stderr, "  picture %zu of 3 differs\n", i + 1);
        }
    };
    const std::string jumps = sceneJson(std::format(R"({{"id": 1, "particle": "particles/trail.json", "visible": {{"user": "show", "value": true}},
        "origin": {{"animation": {{"c0": [{}], "options": {{"fps": 30, "length": 200, "mode": "single"}}}}, "value": "20 25 0"}}}})",
                                                    keys({{0, 20}, {59, 20}, {60, 80}, {200, 80}})));
    twins(jumps, wayFiles({{"particles/trail.json", trail}}), {{{40, 50}, {160, 50}}}, "a hidden layer that rests, jumps and is shown again");

    // GOAL (P4.569): a rope and rope trails of a layer hidden for a while look as those of one never hidden once it is shown again.
    // CONTROL: control_batch.sh 2026-12-22 (T72a), Lavapipe, restored green, --phase particleHidden: h_rests as above -> "FAIL: a hidden layer with ropes that
    //       rests, jumps and is shown again looks as one never hidden".
    const std::string ropes = R"({"material": "materials/rope.json", "maxcount": 200, "flags": 1, "emitter": [{"name": "boxrandom", "rate": 30,
        "distancemin": "0 0 0", "distancemax": "1 1 0"}], "initializer": [{"name": "lifetimerandom", "min": 3, "max": 3},
        {"name": "sizerandom", "min": 4, "max": 4}, {"name": "colorrandom", "min": "255 0 0", "max": "255 0 0"}, {"name": "velocityrandom", "min": "0 5 0", "max": "0 5 0"}],
        "operator": [{"name": "movement"}], "renderer": [{"name": "rope"}, {"name": "ropetrail", "length": 2}]})";
    twins(jumps, ropeFiles({{"particles/trail.json", ropes}}), {{{40, 35}, {160, 48}}}, "a hidden layer with ropes that rests, jumps and is shown again");

    // The bone turns by a quarter in half a second and stands: the trail's end goes from (65, 25) round to (50, 40).
    const float quarter = float(std::numbers::pi / 2);
    const std::string mdl = puppetFile(kFigureBones, figureSquares(), {turning(5, 1, 4, [&](std::uint32_t f) { return f < 2 ? 0 : quarter; })}, {{"A", 1, {15, 0}}});
    Files files = puppetFiles(mdl);
    for (auto& each : wayFiles({{"particles/trail.json", trail}})) files.push_back(each);
    twins(sceneJson(R"({"id": 1, "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40", "visible": {"user": "show", "value": true},
        "animationlayers": [{"animation": 5, "visible": true, "blend": 1, "rate": 1}]},
        {"id": 2, "particle": "particles/trail.json", "parent": 1, "attachment": "A", "origin": "0 0 0"})"),
          files, {{{130, 50}, {100, 20}}}, "a layer pinned to a puppet hidden with it");
}

// GOAL (P4.557): a mirrored or turned layer still shows its particles, plain or trails, where their material draws one side only; a
//       particle turned away by itself is not shown.
// WHY-THIS-SHAPE: the particle turned by itself is drawn a second time by a material of both sides, so that it is missing for its side and
//       not for how it is written. Without the mirrored ones a renderer that never leaves anything out would need no telling apart.
// CONTROL: control_batch.sh 2026-12-22 (T71b), Lavapipe with the validation layer off (it then warned there of particle draws), restored green, --phase particleFacing; all in
//       backend/daemon/we_render/scene_renderer.cpp: turnedOver() false for sprites (n_sprite) -> "a mirrored layer shows its particles", false for trails (n_trail) -> "a mirrored layer
//       shows its trails", trails judged as sprites (n_asflat) -> "a layer turned round shows its trails"; particleDraws() not taking the
//       material's cullsBack (n_both, again T73b) -> "a particle turned away by itself is not shown".
void particleFacing()
{
    const std::string turned = R"(, {"name": "rotationrandom", "min": "0 3.1415927 0", "max": "0 3.1415927 0"})";
    const std::string mirrored = R"(, "scale": "-1 1 1")", about = R"(, "angles": "0 3.1415927 0")";
    const Files files = wayFiles({{"particles/one.json", wayFile({.material = "oneside", .size = 8})},
                                  {"particles/away.json", wayFile({.material = "oneside", .size = 8, .more = turned})},
                                  {"particles/both.json", wayFile({.material = "way", .size = 8, .more = turned})},
                                  {"particles/trail.json", wayFile({.material = "oneside", .size = 8, .more = goes("20 0 0"), .renderer = trailing(10, 0)})}});
    auto drawn = live(sceneJson(wayLayer(1, "one", "10 12") + wayLayer(2, "one", "30 12", mirrored) + wayLayer(3, "one", "50 12", about) +
                                wayLayer(4, "away", "70 12") + wayLayer(5, "both", "90 12") + wayLayer(6, "trail", "20 38") +
                                wayLayer(7, "trail", "50 38", mirrored) + wayLayer(8, "trail", "80 38", about)),
                      files);
    if (!drawn) return;
    const Frame f = drawn->at(0.5);
    checkPixel(f, 20, 76, kRed, "a particle that faces the viewer is drawn");
    checkPixel(f, 60, 76, kRed, "a mirrored layer shows its particles");
    checkPixel(f, 100, 76, kRed, "a layer turned round shows its particles");
    checkPixel(f, 140, 76, kClear, "a particle turned away by itself is not shown");
    checkPixel(f, 180, 76, kRed, "a particle turned away is shown by a material of both sides");
    checkPixel(f, 40, 24, kRed, "a trail that faces the viewer is drawn");
    checkPixel(f, 100, 24, kRed, "a mirrored layer shows its trails");
    checkPixel(f, 160, 24, kRed, "a layer turned round shows its trails");
}

// ---- ropes and rope trails (T72a) ------------------------------------------------------------------
// Controls named from here on: control_batch.sh 2026-12-22 (T72a), Lavapipe with the validation layer on, --phase the phase they stand over, each
// restored green; the file broken is backend/daemon/we_render/scene_renderer.cpp unless said. Again 2026-12-23 (T73b, NVIDIA), as
// layRopes() goes copy by copy now: d_color, d_order, d_gap, d_scroll, d_stands, m_side, m_mirror.

// A made-up program for ropes: each corner is handed over where it belongs but for one unit an axis, as production takes the install's to
// have it, and how far along the picture it is comes as 1 less that. With STRIPES the first half of each repeat is dark; with REFRACT
// it shows, times its colour, the frame a tenth of its width to the right.
constexpr const char* kRopeVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec4 a_PositionVec4;
attribute vec4 a_TexCoordVec4C1;
attribute vec2 a_TexCoordC3;
attribute vec4 a_Color;
varying vec4 v_Color;
varying vec2 v_Place;
varying vec3 v_ScreenCoord;
void main() {
    vec3 at = a_PositionVec4.xyz - vec3(1.0, 1.0, 1.0);
    gl_Position = mul(vec4(at, 1.0), g_ModelViewProjectionMatrix);
    v_Color = a_Color;
    v_Place = vec2(a_TexCoordC3.x, 1.0 - a_TexCoordVec4C1.w);
    v_ScreenCoord = gl_Position.xyw;
}
)";
constexpr const char* kRopeFragment = R"(
uniform sampler2D g_Texture0;
#if REFRACT
uniform sampler2D g_Texture1; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
#endif
varying vec4 v_Color;
varying vec2 v_Place;
varying vec3 v_ScreenCoord;
void main() {
    vec4 c = v_Color * texSample2D(g_Texture0, vec2(0.5, 0.5));
#if STRIPES
    c.rgb *= step(0.5, frac(v_Place.y));
#endif
#if REFRACT
    vec2 at = v_ScreenCoord.xy / v_ScreenCoord.z * vec2(0.5, 0.5) + vec2(0.5, 0.5);
    c.rgb *= texSample2D(g_Texture1, at + vec2(0.1, 0.0)).rgb;
#endif
    gl_FragColor = c;
}
)";
// For sprites, reading the frame only as a trail.
constexpr const char* kTrailBends = R"(
uniform sampler2D g_Texture0;
#if TRAILRENDERER
uniform sampler2D g_Texture1; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
#endif
varying vec4 v_Color;
varying vec3 v_ScreenCoord;
void main() {
    vec4 c = v_Color * texSample2D(g_Texture0, vec2(0.5, 0.5));
#if TRAILRENDERER
    vec2 at = v_ScreenCoord.xy / v_ScreenCoord.z * vec2(0.5, 0.5) + vec2(0.5, 0.5);
    c.rgb *= texSample2D(g_Texture1, at + vec2(0.1, 0.0)).rgb;
#endif
    gl_FragColor = c;
}
)";

// Materials name the sprites' shader, as the items' do; ropes find the other.
Files ropeFiles(Files more)
{
    const auto material = [](const std::string& more, const std::string& shader = "genericparticle") {
        return R"({"passes": [{"shader": ")" + shader + R"(", "blending": "translucent", "textures": ["white"])" + more + "}]}";
    };
    Files files = wayFiles({{"shaders/genericparticle.vert", kWayVertex}, {"shaders/genericparticle.frag", kWayFragment},
                            {"shaders/genericropeparticle.vert", kRopeVertex}, {"shaders/genericropeparticle.frag", kRopeFragment},
                            {"shaders/trailbends.vert", kWayVertex}, {"shaders/trailbends.frag", kTrailBends},
                            {"materials/rope.json", material("")},
                            {"materials/ropeside.json", material(R"(, "cullmode": "normal")")},
                            {"materials/ropestripes.json", material(R"(, "combos": {"STRIPES": 1})")},
                            {"materials/ropebends.json", material(R"(, "combos": {"REFRACT": 1})")},
                            {"materials/trailbends.json", material("", "trailbends")}});
    files.insert(files.end(), more.begin(), more.end());
    return files;
}

// A system that gives off one particle from each of these places at its start, in that order, which stay there.
struct RopeDots {
    std::vector<std::array<int, 2>> at;
    std::string renderer = R"({"name": "rope", "subdivision": 0})";
    std::string sizes = R"("min": 4, "max": 4)";
    std::string colors = R"("min": "255 0 0", "max": "255 0 0")";
    std::string lives = R"("min": 100, "max": 100)";
    std::string material = "rope";
    std::string more = "";
};
std::string ropeFile(const RopeDots& dots)
{
    std::string emitters;
    for (const auto& [x, y] : dots.at) {
        emitters += std::format(R"({}{{"name": "sphererandom", "rate": 0, "instantaneous": 1, "distancemin": 0, "distancemax": 0, "origin": "{} {} 0"}})",
                                emitters.empty() ? "" : ", ", x, y);
    }
    return R"({"material": "materials/)" + dots.material + R"(.json", "maxcount": 100, "emitter": [)" + emitters +
           R"(], "initializer": [{"name": "lifetimerandom", )" + dots.lives + R"(}, {"name": "sizerandom", )" + dots.sizes + R"(}, {"name": "colorrandom", )" +
           dots.colors + "}" + dots.more + R"(], "renderer": [)" + dots.renderer + "]}";
}

bool allClear(const Frame& f)
{
    for (std::uint32_t y = 0; y < f.height; ++y) {
        for (std::uint32_t x = 0; x < f.width; ++x) {
            if (!near(f.at(x, y), kClear)) return false;
        }
    }
    return true;
}
const ParticleMotion* onlyMotion(const Live& drawn)
{
    const auto shared = particlesOf(*drawn.renderer);
    return shared && shared->systems.size() == 1 ? &shared->systems.front()->motion : nullptr;
}

// GOAL (P4.560): a rope is one ribbon through a system's living particles in the order they were given off, as wide as each particle's size,
//       with its colour and opacity, at each; one that dies in the middle leaves it whole; one particle alone, or all at one point, draws
//       nothing and breaks nothing. Its picture scrolls with the particles where the file says so.
// WHY-THIS-SHAPE: what each particle was given is random, so width and colour are held against what the renderer's own system says of
//       it, after seeing that the particles differ. The order is seen on three sides of a square: any other order crosses its middle or
//       closes the fourth. Stripes show which half of the picture lies where; a rope drawn plain shows the same whatever its place.
// CONTROL: fillRope() with the first particle's width all along (d_width) -> "FAIL: a rope is as wide as each particle at it"; layRopes() with
//       every colour white and opaque (d_color) -> "FAIL: a rope has each particle's colour and opacity at it"; the second and the
//       last particle changed about (d_order) -> "FAIL: a rope goes through the particles in the order given off"; the rope begun
//       anew where one is missing (d_gap) -> "FAIL: a rope stays whole as particles in its middle die"; a ribbon of one point given a second
//       beside it (d_one, d_heap) -> "FAIL: a rope of one particle or none draws nothing" and "FAIL: a rope whose particles are all at one point ...";
//       onPicture() never asked (d_scroll) -> "FAIL: a picture that scrolls lies along the rope by its particles' numbers", or always (d_stands) ->
//       "FAIL: a picture that does not scroll ...".
// COVERAGE-ASSERT: the particles' widths differ by 4 pixels, and a middle one is seen to die while both ends live.
void ropeDrawing()
{
    {
        const Files files = ropeFiles({{"particles/four.json", ropeFile({.at = {{-40, 0}, {-15, 0}, {15, 0}, {40, 0}}, .sizes = R"("min": 6, "max": 24)",
                                                                       .colors = R"("min": "255 0 0", "max": "0 0 255")",
                                                                       .more = R"(, {"name": "alpharandom", "min": 0.4, "max": 1})"})}});
        auto drawn = live(sceneJson(wayLayer(1, "four", "50 25")), files);
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        const ParticleMotion* motion = onlyMotion(*drawn);
        if (motion == nullptr || motion->alive() != 4) return harnessFailure("the rope's four particles are not all there");
        bool wide = true, colored = true;
        float least = 1e9f, most = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const auto look = motion->look(i, {});
            const auto px = std::uint32_t(std::lround(100 + 2 * look.position[0]));
            least = std::min(least, look.width);
            most = std::max(most, look.width);
            if (i == 1 || i == 2) {
                int lit = 0;
                for (std::uint32_t y = 0; y < 100; ++y) lit += !near(f.at(px, y), kClear, 2);
                wide = wide && std::abs(lit - 4 * look.width) <= 2;
                if (std::abs(lit - 4 * look.width) > 2) std::fprintf(stderr, "  %d pixels high at a particle whose rope is %.1f\n", lit, 4 * look.width);
            }
            const auto over = [&](std::size_t c, int clear) { return std::uint8_t(std::lround(255 * look.color[c] * look.color[3] + clear * (1 - look.color[3]))); };
            const Rgba want{over(0, 26), over(1, 51), over(2, 77), 255}, got = f.at(i == 3 ? px - 1 : px, 50);
            colored = colored && near(got, want, 12);
            if (!near(got, want, 12)) std::fprintf(stderr, "  %d %d %d at a particle of %d %d %d\n", got.r, got.g, got.b, want.r, want.g, want.b);
        }
        check(4 * (most - least) >= 4, "the rope's particles differ in width");
        check(wide, "a rope is as wide as each particle at it");
        check(colored, "a rope has each particle's colour and opacity at it");
    }
    {
        const Files files = ropeFiles({{"particles/sides.json", ropeFile({.at = {{-30, -15}, {30, -15}, {30, 15}, {-30, 15}}})}});
        auto drawn = live(sceneJson(wayLayer(1, "sides", "50 25")), files);
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        const bool three = near(f.at(100, 80), kRed) && near(f.at(160, 50), kRed) && near(f.at(100, 20), kRed);
        check(three && near(f.at(40, 50), kClear) && near(f.at(100, 50), kClear), "a rope goes through the particles in the order given off");
    }
    {
        std::vector<std::array<int, 2>> line;
        for (int i = 0; i < 9; ++i) line.push_back({-40 + 10 * i, 0});
        auto drawn = live(sceneJson(wayLayer(1, "line", "50 25")), ropeFiles({{"particles/line.json", ropeFile({.at = line, .lives = R"("min": 0.5, "max": 6)"})}}));
        if (!drawn) return;
        int gaps = 0, ones = 0, nones = 0;
        bool whole = true, empty = true;
        for (int frame = 0; frame <= 70; ++frame) {
            const Frame f = drawn->at(frame / 10.0);
            const ParticleMotion* motion = onlyMotion(*drawn);
            if (motion == nullptr) return harnessFailure("the rope's system is not there");
            const std::size_t alive = motion->alive();
            if (alive < 2) {
                (alive == 1 ? ones : nones) += 1;
                empty = empty && allClear(f);
                continue;
            }
            const auto x = [&](std::size_t i) { return int(std::lround(100 + 2 * motion->look(i, {}).position[0])); };
            gaps += x(alive - 1) - x(0) > 20 * int(alive - 1);
            for (int px = x(0) + 1; px < x(alive - 1) - 1; ++px) whole = whole && near(f.at(std::uint32_t(px), 50), kRed);
        }
        check(gaps > 0 && ones > 0 && nones > 0, "a particle in the middle of the rope dies, then all but one, then that");
        check(whole, "a rope stays whole as particles in its middle die");
        check(empty, "a rope of one particle or none draws nothing");
    }
    {
        // All at one point, beside a layer.
        auto drawn = live(sceneJson(R"({"id": 1, "image": "models/yellow.json", "origin": "20 25 0", "size": "10 10"})" + wayLayer(2, "heap", "70 25")),
                          ropeFiles({{"particles/heap.json", ropeFile({.at = {{0, 0}, {0, 0}, {0, 0}}, .sizes = R"("min": 20, "max": 20)"})}}));
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        checkPixel(f, 40, 50, kYellow, "the layer beside a rope at one point is drawn");
        checkPixel(f, 140, 50, kClear, "a rope whose particles are all at one point draws nothing");
    }
    {
        // Four particles: of a picture that scrolls the k-th newest is at k less 4 quarters, of one that does not at k thirds.
        const auto file = [](const std::string& more) {
            return ropeFile({.at = {{-40, 0}, {-10, 0}, {10, 0}, {40, 0}}, .renderer = R"({"name": "rope", "subdivision": 0)" + more + "}", .material = "ropestripes"});
        };
        auto drawn = live(sceneJson(wayLayer(1, "scrolls", "50 38") + wayLayer(2, "stands", "50 12")),
                          ropeFiles({{"particles/scrolls.json", file(R"(, "uvscrolling": true)")}, {"particles/stands.json", file("")}}));
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        const Rgba black{0, 0, 0, 255};
        const bool scrolls = near(f.at(40, 24), kRed) && near(f.at(112, 24), kRed) && near(f.at(140, 24), black);
        check(scrolls, "a picture that scrolls lies along the rope by its particles' numbers");
        const bool stands = near(f.at(40, 76), kRed) && near(f.at(112, 76), black) && near(f.at(140, 76), black);
        check(stands, "a picture that does not scroll lies along the rope once");
        if (!scrolls || !stands) std::fprintf(stderr, "  red at 40, 112 and 140: %d %d %d, and %d %d %d\n", f.at(40, 24).r, f.at(112, 24).r, f.at(140, 24).r, f.at(40, 76).r, f.at(112, 76).r, f.at(140, 76).r);
    }
}

// GOAL (P4.561): with a subdivision a rope bends in a curve through its particles; with 0 it goes straight from one to the next.
// WHY-THIS-SHAPE: read where the two are 7 pixels apart half way up the first leg, each seen there and not at the other's place, so a
//       divided rope laid straight fails; and at the middle particle, which a curve that cuts corners misses.
// CONTROL: fillRope() with no bend (c_straight) -> "FAIL: a divided rope bends in a curve"; layRopes() dividing by 10 more than the
//       file says (c_divides) -> "FAIL: an undivided rope goes straight".
void ropeCurve()
{
    const auto file = [](int divided) {
        return ropeFile({.at = {{-40, -15}, {0, 15}, {40, -15}}, .renderer = std::format(R"({{"name": "rope", "subdivision": {}}})", divided), .sizes = R"("min": 2, "max": 2)"});
    };
    const Files files = ropeFiles({{"particles/straight.json", file(0)}, {"particles/bent.json", file(10)}});
    // The way from (10, 10) to (50, 40) of the canvas passes (27.75, 23.3) straight and (27.75, 26.7) on the curve.
    for (const bool bent : {false, true}) {
        auto drawn = live(sceneJson(wayLayer(1, bent ? "bent" : "straight", "50 25")), files);
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        const bool onCurve = near(f.at(55, 46), kRed, 60), onLine = near(f.at(55, 53), kRed, 60);
        check(bent ? onCurve && near(f.at(55, 53), kClear) : onLine && near(f.at(55, 46), kClear), bent ? "a divided rope bends in a curve" : "an undivided rope goes straight");
        if (bent ? !onCurve : !onLine) std::fprintf(stderr, "  red there %d, at the other's %d\n", f.at(55, bent ? 46 : 53).r, f.at(55, bent ? 53 : 46).r);
        check(near(f.at(100, 21), kRed, 60), bent ? "a divided rope goes through its particles" : "an undivided rope goes through its particles");
    }
}

// GOAL (P4.564): a refracting system whose first renderer has nothing to draw, or does not read the frame, still shows the picture
//       behind it as it is by then.
// WHY-THIS-SHAPE: a refracting system below takes a copy of the frame before the yellow layer is drawn, so a system that takes none of
//       its own shows clear colour where yellow is due, and not whatever memory held.
// CONTROL: FrameCopies::before() taking the number of a draw that reads nothing (e_reads) -> "FAIL: a refracting trail after a sprite that does not
//       read the frame shows ..."; record() asking it before whether the draw is recorded (e_drawn) -> "FAIL: a refracting sprite after a rope of one particle ...".
void ropeRefract()
{
    const auto made = [](const std::string& material, const std::string& renderer) {
        return wayFile({.material = material, .size = 20, .color = "255 255 255", .more = goes("20 0 0"), .renderer = renderer});
    };
    const std::string sprite = R"({"name": "sprite"})";
    const Files files = ropeFiles({{"particles/below.json", made("bends", sprite)},
                                   {"particles/ropefirst.json", made("ropebends", R"({"name": "rope"}, )" + sprite)},
                                   {"particles/spritefirst.json", made("trailbends", sprite + ", " + trailing(10, 1))}});
    for (const auto& [file, what] : {std::pair<const char*, const char*>{"ropefirst", "a refracting sprite after a rope of one particle shows the picture behind it as it is"},
                                     {"spritefirst", "a refracting trail after a sprite that does not read the frame shows the picture behind it as it is"}}) {
        auto drawn = live(sceneJson(wayLayer(1, "below", "15 25") + R"(, {"id": 2, "image": "models/yellow.json", "origin": "77.5 25 0", "size": "45 50"})" +
                                    wayLayer(3, file, "50 25")),
                          files);
        if (!drawn) return;
        const Frame f = drawn->at(0.5);
        if (std::string_view(file) == "ropefirst") {
            checkPixel(f, 98, 50, kYellow, what);
            checkPixel(f, 86, 50, kClear, "a refracting sprite after a rope of one particle shows clear colour where that is behind it");
        } else {
            // The sprite, white from 80 to 120, is behind the trail, which goes from 60 to 140.
            checkPixel(f, 112, 50, kYellow, what);
            checkPixel(f, 70, 50, kWhite, "a refracting trail after a sprite that does not read the frame shows that sprite");
        }
    }
}

// GOAL (P4.563): what ropes draw fits the buffers made for them, whatever the file; and one system's ropes take no more than 16,384 pieces, so
//       another rope of the scene keeps every piece of its own.
// WHY-THIS-SHAPE: the validation layer says what reaches past a buffer, asked right here so that its word names ropes; the pieces of each draw
//       are counted where production's draw call lands. The other rope is held against itself alone, by its pieces and its picture.
// CONTROL: backend/daemon/we_compat/particles.h quadsEach() counting 4 places for every trail, with fillParticles() not held to the index buffer (l_index)
//       -> "FAIL: ropes of crafted files raise no validation message"; stepParticles() without a system's own limit (l_own, l_other) -> "FAIL: one system of ropes
//       draws no more than its 16384 pieces" and "FAIL: a rope beside a system past its limit keeps all its pieces".
// COVERAGE-ASSERT: the large system draws at least 12,000 pieces and the other one more than 300.
void ropeLimits()
{
    const auto many = [](const std::string& renderers, int most, double life, const std::string& spread) {
        return std::format(R"({{"material": "materials/rope.json", "maxcount": {}, "emitter": [{{"name": "boxrandom", "rate": 0, "instantaneous": {}, "distancemax": "{}",
            "speedmin": 5, "speedmax": 20}}], "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "sizerandom", "min": 2, "max": 2}}],
            "operator": [{{"name": "movement"}}], "renderer": [{}]}})",
                           most, most, spread, life, life, renderers);
    };
    const std::string coarse = R"({"name": "ropetrail", "length": 100, "segments": 2, "subdivision": 0})", fine = R"({"name": "ropetrail", "length": 1, "segments": 60, "subdivision": 0})";
    std::string hostile;
    for (int i = 0; i < 40; ++i) hostile += std::string(i ? ", " : "") + R"({"name": "ropetrail", "length": 86400, "segments": 1e9, "subdivision": 1e9, "uvscale": 0, "uvscrolling": true, "fadesize": true})";
    std::string four;
    for (int i = 0; i < 4; ++i) four += R"({"name": "rope", "subdivision": 100}, )";
    const Files files = ropeFiles({{"particles/two.json", many(coarse + ", " + fine, 10, 100, "20 20 0")}, {"particles/past.json", many(coarse + ", " + fine, 500, 100, "20 20 0")},
                                   {"particles/hostile.json", many(hostile, 1000000, 86400, "1e6 1e6 1e6")}, {"particles/four.json", many(four + R"({"name": "sprite"})", 400, 100, "3000 3000 0")},
                                   {"particles/other.json", ropeFile({.at = {{-40, -15}, {-20, 15}, {0, -15}, {20, 15}, {40, -15}}, .renderer = R"({"name": "rope", "subdivision": 100})"})}});
    const auto messages = gpu() != nullptr ? gpu()->device.validationCounter() : nullptr;
    if (messages == nullptr) return;
    const int before = messages->load();
    for (const char* file : {"two", "past", "hostile"}) {
        auto drawn = live(sceneJson(R"({"id": 1, "image": "models/yellow.json", "origin": "5 25 0", "size": "10 10"})" + wayLayer(2, file, "60 25")), files);
        if (!drawn) return;
        Frame f;
        for (const double seconds : {0.0, 90.0, 90.03}) f = drawn->at(seconds);
        checkPixel(f, 10, 50, kYellow, std::string("the layer beside the ropes of ") + file + " is drawn");
    }
    if (gpu()->device.validationLayerActive()) {
        check(messages->load() == before, "ropes of crafted files raise no validation message");
        if (messages->load() != before) std::fprintf(stderr, "  %d of them\n", messages->load() - before);
    } else {
        wallpaperx::testing::notVerified("P4.563 (nothing past a buffer)", "the validation layer is not there");
    }

    const auto pieces = [&](const std::string& objects, Frame& f) -> std::optional<std::vector<std::uint32_t>> {
        auto drawn = live(sceneJson(objects), files);
        if (!drawn) return std::nullopt;
        g_indexCounts.clear();
        g_work.counting = true;
        f = drawn->at(0.5);
        g_work.counting = false;
        for (std::uint32_t& each : g_indexCounts) each /= 6;
        return g_indexCounts;
    };
    // The large system lies far off the picture.
    Frame alone, beside;
    const auto one = pieces(wayLayer(1, "other", "50 25"), alone), both = pieces(wayLayer(1, "other", "50 25") + wayLayer(2, "four", "90000 25"), beside);
    if (!one || !both) return;
    if (one->size() != 1 || both->size() != 6) return harnessFailure(std::format("{} and {} draws, not the rope's one and that with five", one->size(), both->size()));
    const std::uint32_t large = std::accumulate(both->begin() + 1, both->end(), 0u);
    check(large <= kMaxLiveParticles && large >= 12000, "one system of ropes draws no more than its 16384 pieces");
    check(one->front() > 300 && both->front() == one->front(), "a rope beside a system past its limit keeps all its pieces");
    if (large > kMaxLiveParticles || large < 12000 || both->front() != one->front()) std::fprintf(stderr, "  %u pieces; %u beside it, %u alone\n", large, both->front(), one->front());
    check(alone.bgra == beside.bgra && !allClear(alone), "a rope beside a system past its limit looks as it does alone");
}

// GOAL (P4.569): a mirrored layer and one turned round still show their rope, where the material draws one side only.
// WHY-THIS-SHAPE: a layer turned as it is made is beside them, so that a rope never drawn is told from one left out for its side.
// CONTROL: particleLayer() leaving a rope out by its material's cullmode (m_side) -> "FAIL: a layer turned round shows its rope"; with record() not
//       turning its front over besides (m_mirror, again 2026-12-28, T87, Lavapipe) -> "FAIL: a mirrored layer shows its rope".
void ropeFacing()
{
    const Files files = ropeFiles({{"particles/line.json", ropeFile({.at = {{-10, 0}, {10, 0}}, .sizes = R"("min": 8, "max": 8)", .material = "ropeside"})}});
    auto drawn = live(sceneJson(wayLayer(1, "line", "15 25") + wayLayer(2, "line", "50 25", R"(, "scale": "-1 1 1")") +
                                wayLayer(3, "line", "85 25", R"(, "angles": "0 3.1415927 0")")),
                      files);
    if (!drawn) return;
    const Frame f = drawn->at(0.5);
    checkPixel(f, 30, 50, kRed, "a layer as it is shows its rope");
    checkPixel(f, 100, 50, kRed, "a mirrored layer shows its rope");
    checkPixel(f, 170, 50, kRed, "a layer turned round shows its rope");
}

// ---- systems set off by particles, as the renderer joins and draws them (T73b) -----------------------
// Controls named from here on: control_batch.sh 2026-12-23 (T73b), the entry we_render on the card it finds, --phase the phase they stand over, each
// restored green; the file broken is backend/daemon/we_render/scene_renderer.cpp unless said.

// A made-up system: at its start one particle on its own place, unless said otherwise, which is as wide as it says and drawn in its colour.
struct Sys {
    std::string color = "255 0 0";
    double life = 100;
    double size = 6;
    // Of its emitter besides its shape and its distances of 0; where it is empty, one at once.
    std::string gives = "";
    // More of its initializers, each with a comma before it; its operators and children.
    std::string more = "";
    std::string operators = "";
    std::string children = "";
    int flags = 0;
    int most = 100;
    bool seen = true;
    // More of the file itself, each with a comma before it.
    std::string rest = "";
    std::string renderer = R"({"name": "sprite"})";
    std::string material = "oneside";

    operator std::string() const
    {
        return std::format(R"({{"material": "materials/{}.json", "maxcount": {}, "flags": {}, "emitter": [{{"name": "sphererandom", "distancemin": 0, "distancemax": 0, {}}}],
            "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "sizerandom", "min": {}, "max": {}}}, {{"name": "colorrandom", "min": "{}", "max": "{}"}}{}],
            "operator": [{}], "renderer": [{}], "children": [{}]{}}})",
                           material, most, flags, gives.empty() ? std::string(R"("rate": 0, "instantaneous": 1)") : gives, life, life, size, size, color, color, more, operators,
                           seen ? renderer : "", children, rest);
    }
};
// Emitting from a place, at once; at a rate; and in periods of `on` and `off` seconds, at once as each begins.
std::string onceAt(const std::string& place, int many = 1) { return std::format(R"("rate": 0, "instantaneous": {}, "origin": "{}")", many, place); }
std::string steadily(double rate, const std::string& more = "") { return std::format(R"("rate": {}{})", rate, more); }
std::string inPeriods(double on, double off, const std::string& more = "")
{
    return std::format(R"("rate": 0, "instantaneous": 1, "flags": 4, "minperiodicdelay": {1}, "maxperiodicdelay": {1}, "minperiodicduration": {0}, "maxperiodicduration": {0}{2})", on, off,
                       more);
}
// `type` empty for one that runs beside its parent.
std::string kid(const std::string& file, const std::string& type, const std::string& origin = "0 0 0", const std::string& more = R"(, "maxcount": 1000)")
{
    return std::format(R"({{"name": "particles/{}.json", "type": "{}", "origin": "{}"{}}})", file, type.empty() ? "static" : type, origin, more);
}
Files systems(const std::vector<std::pair<std::string, std::string>>& named)
{
    Files files;
    for (const auto& [name, text] : named) files.emplace_back("particles/" + name + ".json", text);
    return ropeFiles(files);
}
Frame framesTo(Live& scene, double from, double until, double rate)
{
    for (double frame = std::ceil(from * rate); frame / rate < until - 1e-9; ++frame) scene.at(frame / rate);
    return scene.at(until);
}

// GOAL (P4.580): a child set off at a birth, at a death, going along, and beside its parent is drawn at its parent's particle, where the layer puts that, in a
//       plain layer, a turned one and a mirrored one, for children that move with the layer and that stay in the scene; a parent with no renderer is not
//       drawn itself and what it sets off is, the same. A rope of each copy lies at that copy's own place, none from one to the next.
// WHY-THIS-SHAPE: pixels at places worked out from the files: the parent goes from 10 to 20 units along its layer in half a second and dies, and each kind of child
//       stands aside of another point of that way, so one drawn at the layer's middle, at the parent's present place, or in the scene's axes misses
//       its place in the turned or the mirrored layer. The children's material shows one side alone, so a copy whose space is not known to be mirrored
//       is not there. The child at the birth is scaled twice, and seen 2.5 units off its middle, past its own 1.5.
// CONTROL: eachMotion() giving every copy no origin of its own (d_origin) -> "FAIL: plain layer, parent drawn: what is set off at a birth is where that was";
//       stepParticles() drawing copies without the layer (d_space) -> the same of the turned layer, taking one that stays in the scene for one that does not
//       (d_stays) -> the same of the turned layer, staying in the scene; issue() never taking a layer for mirrored (d_facing, again 2026-12-28, T87, Lavapipe) -> the same of the mirrored
//       layer; copies drawn without what their file scales them by (d_linear) -> "... a child is drawn as large as its file says"; the layer put without its
//       system's place (d_beside) -> "... what runs beside its parent is at that one's place"; backend/daemon/we_compat/particle_copies.cpp bringUp() leaving
//       a follower where it began (d_goes) -> "... what goes along with a particle is at it", setOff() not told where a particle died (d_dies) -> "... what
//       is set off at a death is where that was"; particleLayer() drawing a system without a renderer (d_parent) -> "FAIL: a parent with no renderer is not
//       drawn"; stepParticles() not running one that is not drawn (d_unrun) -> "FAIL: plain layer, parent not drawn: what is set off at a birth ...";
//       layRopes() leaving a copy's origin out (d_rope) -> "FAIL: a rope of each copy lies at its own place, none between two".
void childDrawing()
{
    struct Layered {
        const char* name;
        const char* origin;
        const char* more;
        // To the canvas.
        std::array<double, 2> (*at)(double x, double y);
    };
    static const Layered layers[] = {
        {"plain layer", "12 25", "", [](double x, double y) { return std::array{12 + x, 25 + y}; }},
        {"turned layer", "58 12", R"(, "angles": "0 0 1.5707963267949")", [](double x, double y) { return std::array{58 - y, 12 + x}; }},
        {"mirrored layer", "96 25", R"(, "scale": "-1 1 1")", [](double x, double y) { return std::array{96 - x, 25 + y}; }},
    };
    for (const bool unseen : {false, true}) {
        for (const int stays : {0, 1}) {
            const auto child = [&](const char* color, double size = 6) { return std::string(Sys{.color = color, .size = size, .flags = stays}); };
            const Files files = systems({
                {"parent", Sys{.life = 0.5, .gives = onceAt("10 0 0"), .more = goes("20 0 0"), .operators = R"({"name": "movement"})",
                               .children = kid("born", "eventspawn", "0 8 0", R"(, "scale": "2 2 1")") + ", " + kid("died", "eventdeath", "0 8 0") + ", " +
                                           kid("goes", "eventfollow", "0 -8 0") + ", " + kid("beside", "", "0 -8 0"),
                               .seen = !unseen}},
                {"born", child("0 255 0", 3)}, {"died", child("0 0 255")}, {"goes", child("255 255 0")}, {"beside", child("255 255 255")}});
            std::string objects;
            int id = 0;
            for (const Layered& layer : layers) {
                ++id;
                objects += wayLayer(id, "parent", layer.origin, layer.more);
            }
            auto drawn = live(sceneJson(objects), files);
            if (!drawn) return;
            const Frame early = framesTo(*drawn, 0, 0.25), late = framesTo(*drawn, 0.26, 1);
            const auto sees = [&](const Frame& frame, const Layered& layer, double x, double y, Rgba want, const std::string& what) {
                const auto [cx, cy] = layer.at(x, y);
                checkPixel(frame, std::uint32_t(std::lround(2 * cx)), std::uint32_t(std::lround(100 - 2 * cy)), want, what);
            };
            for (const Layered& layer : layers) {
                const std::string of = std::string(layer.name) + (unseen ? ", parent not drawn" : ", parent drawn") + (stays ? ", staying in the scene: " : ": ");
                if (unseen) sees(early, layer, 15, 0, kClear, "a parent with no renderer is not drawn");
                else sees(early, layer, 15, 0, kRed, of + "the parent's particle is drawn on its way");
                sees(early, layer, 10, 8, kGreen, of + "what is set off at a birth is where that was");
                // One that stays in the scene is as large as itself alone, as other systems that do are in a scaled layer.
                if (!stays) sees(early, layer, 12.2, 8, kGreen, of + "a child is drawn as large as its file says");
                sees(early, layer, 20, 8, kClear, of + "nothing is set off at a death before it");
                // One that stays in the scene stays where it was given off, as its follower goes on.
                sees(early, layer, stays ? 10 : 15, -8, kYellow, of + "what goes along with a particle is at it");
                sees(late, layer, 20, 0, kClear, of + "the parent's particle is gone");
                sees(late, layer, 20, 8, kBlue, of + "what is set off at a death is where that was");
                sees(late, layer, stays ? 10 : 20, -8, kYellow, of + "what went along with a particle is where that died");
                sees(late, layer, 0, -8, kWhite, of + "what runs beside its parent is at that one's place");
            }
        }
    }

    const std::string rope = ropeFile({.at = {{-6, 0}, {6, 0}}});
    const std::string two = R"("rate": 0, "instantaneous": 1, "origin": "-20 0 0"}, {"name": "sphererandom", "distancemin": 0, "distancemax": 0, "rate": 0, "instantaneous": 1, "origin": "20 0 0")";
    auto drawn = live(sceneJson(wayLayer(1, "parent", "50 25")), systems({{"parent", Sys{.gives = two, .children = kid("rope", "eventspawn"), .seen = false}}, {"rope", rope}}));
    if (!drawn) return;
    const Frame f = framesTo(*drawn, 0, 0.5);
    const bool each = near(f.at(60, 50), kRed) && near(f.at(52, 50), kRed) && near(f.at(140, 50), kRed) && near(f.at(148, 50), kRed);
    check(each && near(f.at(100, 50), kClear) && near(f.at(76, 50), kClear), "a rope of each copy lies at its own place, none between two");
}

// GOAL (P4.581): forty copies of one child take one draw, as one copy does, with the particles of every copy in it.
// WHY-THIS-SHAPE: draws are counted where production's vkCmdDrawIndexed lands, for one copy and for forty of the same scene, so what else a scene draws counts in both; and each of
//       the 80 particles is looked for at its own place, as a count alone passes with 39 of the copies missing. The file says a copy holds 2, so an index buffer made for
//       one copy alone would be short of quads.
// CONTROL: issue() drawing particles a quad at a time (m_each) -> "FAIL: forty copies of a child take as many draws as one"; ParticleLayer::alive() counting
//       the first copy alone (m_first) -> "FAIL: the particles of every copy are drawn"; particleIndices() making the indices for one copy (v_index) -> the same line. P4.588, on
//       we_render_lavapipe: issue() setting a line width no device feature allows for what copies draw (v_state) -> "FAIL: the drawing raised no Vulkan validation message".
// COVERAGE-ASSERT: 80 places are looked at, 40 between them are clear.
void childOneDraw()
{
    const auto place = [](int i) { return std::array<int, 2>{5 + 10 * (i % 10), 44 - 12 * (i / 10)}; };
    const auto recorded = [&](int copies, Frame& f) -> std::optional<std::uint64_t> {
        std::string gives;
        for (int i = 0; i < copies; ++i) {
            const auto [x, y] = place(i);
            gives += (i > 0 ? std::string(R"(}, {"name": "sphererandom", "distancemin": 0, "distancemax": 0, )") : "") + onceAt(std::format("{} {} 0", x - 50, y - 25));
        }
        const std::string pair = onceAt("-2.5 0 0") + R"(}, {"name": "sphererandom", "distancemin": 0, "distancemax": 0, )" + onceAt("2.5 0 0");
        auto drawn = live(sceneJson(wayLayer(1, "parent", "50 25")),
                          systems({{"parent", Sys{.gives = gives, .children = kid("two", "eventspawn"), .most = 40, .seen = false}}, {"two", Sys{.size = 3, .gives = pair, .most = 2}}}));
        if (!drawn) return std::nullopt;
        drawn->at(0);
        g_work.frame = {};
        g_work.counting = true;
        f = drawn->at(0.5);
        g_work.counting = false;
        return g_work.frame[Draws];
    };
    Frame one, many;
    const auto alone = recorded(1, one), all = recorded(40, many);
    if (!alone || !all) return;
    check(*alone > 0, "one copy of a child takes a draw");
    checkCount(*all, *alone, "forty copies of a child take as many draws as one");
    int there = 0, between = 0;
    for (int i = 0; i < 40; ++i) {
        const auto [x, y] = place(i);
        for (const int side : {-5, 5}) there += near(many.at(std::uint32_t(2 * x + side), std::uint32_t(100 - 2 * y)), kRed);
        between += near(many.at(std::uint32_t(2 * x), std::uint32_t(100 - 2 * y)), kClear);
    }
    checkCount(there, 80, "the particles of every copy are drawn");
    checkCount(between, 40, "nothing is drawn between a copy's two particles");
}

// GOAL (P4.582): in a layer whose particles set others off, the layer's size counts twice for systems that stay in the scene and once for those that move with the
//       layer; in any other layer, also one with a child beside, it counts once.
// WHY-THIS-SHAPE: INFERRED, not documented: read off recordings of Wallpaper Engine's stock power up (layer size 0.51) and rain splashes (1.59), so what is held here is our rule, not a
//       fact about Wallpaper Engine. Widths are counted in pixels for a size of 2, where once and twice are 16 and 32; one width alone would pass with the size
//       doubled everywhere or nowhere.
// CONTROL: backend/daemon/we_compat/particle_copies.cpp: sized() never counting it twice (z_once, z_once_child) -> "FAIL: size, a parent that stays, its
//       child too: the parent" and "FAIL: size, a parent that moves, its child stays: the child"; ParticleCopies() taking every parent for one that stays
//       (z_parent) -> "FAIL: size, a parent that moves, its child stays: the parent", or every child (z_child) -> "FAIL: size, a parent that stays, its child
//       moves: the child"; stepParticles() giving any system that stays the size twice (z_any, z_any_alone) -> "FAIL: size, a child beside, both stay: the
//       parent" and "FAIL: size, a system alone that stays".
void childSizes()
{
    const auto over = [](int stays, const std::string& child, const char* type) {
        return std::string(Sys{.size = 4, .gives = onceAt("0 0 0"), .children = kid(child, type, "0 -24 0"), .flags = stays});
    };
    struct Case {
        const char* name;
        std::string file;
        int parent;
        int child;
    };
    const Case cases[] = {{"a parent that stays, its child too", over(1, "stays", "eventspawn"), 32, 32},
                          {"a parent that moves, its child stays", over(0, "stays", "eventspawn"), 16, 32},
                          {"a parent that stays, its child moves", over(1, "moves", "eventspawn"), 32, 16},
                          {"both move", over(0, "moves", "eventspawn"), 16, 16},
                          {"a child beside, both stay", over(1, "stays", ""), 16, 16},
                          {"a system alone that stays", Sys{.size = 4, .flags = 1}, 16, 0}};
    std::vector<std::pair<std::string, std::string>> named = {{"stays", Sys{.color = "0 255 0", .size = 4, .flags = 1}}, {"moves", Sys{.color = "0 255 0", .size = 4}}};
    std::string objects;
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        named.emplace_back(std::format("case{}", i), cases[i].file);
        objects += wayLayer(int(i) + 1, std::format("case{}", i), std::format("{} 38", 8.5 + 16.5 * double(i)), R"(, "instanceoverride": {"size": 2})");
    }
    auto drawn = live(sceneJson(objects), systems(named));
    if (!drawn) return;
    const Frame f = framesTo(*drawn, 0, 0.5);
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        // Upwards, where nothing else is.
        const auto high = [&](double y, Rgba color) {
            int lit = 0;
            for (std::uint32_t row = 0; row < 100; ++row) lit += std::abs(double(row) - (100 - 2 * y)) < 24 && near(f.at(std::uint32_t(17 + 33 * i), row), color);
            return lit;
        };
        const std::string of = std::format("size, {}", cases[i].name);
        const auto wide = [&](int got, int want, const std::string& what) {
            check(std::abs(got - want) <= 1, what.c_str());
            if (std::abs(got - want) > 1) std::fprintf(stderr, "  %d pixels, wanted %d\n", got, want);
        };
        wide(high(38, kRed), cases[i].parent, cases[i].child == 0 ? of : of + ": the parent");
        if (cases[i].child > 0) wide(high(14, kGreen), cases[i].child, of + ": the child");
    }
}

// GOAL (P4.583): a scene asks for no more frames once nothing seen will move: with a child beside that begins again but can show nothing (its opacity, lifetime, count or
//       probability 0), and with a system not drawn that nothing seen goes by, or whose follower by control points is over. One with a period, a birth or a death still to come goes on asking.
// WHY-THIS-SHAPE: nextChange() after a second and more of frames, as the daemon asks it. Each kind that rests stands beside one that does not, with the same parent, as a renderer
//       that asks for ever, or never, is right for half of them. Every parent is one that is not drawn and never ends, so it is only the child that could ask.
// CONTROL: backend/daemon/we_compat/particle_motion.cpp: goesOn() not asking whether anything shows (q_shows, q_lives) -> "FAIL: rest: a child begun again of
//       no opacity" and "... no lifetime", nor the count (q_count) -> "... no count", nor whether a burst is over (q_over) -> "FAIL: rest: what a death set
//       off is over"; passedOver() passing no one over that begins again (q_roll) -> "... of probability 0"; periodsToCome() without the emitter's end
//       (q_last) -> "... after its parent's last period". backend/daemon/we_compat/particle_copies.cpp Running::goesOn() without its parent's periods
//       (q_period, q_rate) -> "FAIL: goes on: a period to come" and "... gives off at a rate", without its copies (q_alive) -> "FAIL: goes on: what was set
//       off lives after its parent's last particle". ParticleLayer::goesOn() asking a child's own copies alone (q_birth, q_death) -> "FAIL: goes on: a birth
//       to come" and "... a death to come"; eachSource() asking the parent of one that goes by points too (q_unseen) -> "FAIL: rest: a child over, by the
//       particles of one not drawn"; every system run, backend/daemon/we_compat/particle_reader.cpp needOf(), and asked (q_nothing) -> "FAIL: rest: a child
//       over, beside one not drawn".
void childRest()
{
    struct Case {
        const char* name;
        bool goes;
        // Until when frames are drawn.
        double until;
        std::string parent;
        std::string child;
        std::string layer = "";
    };
    const auto unseen = [](std::string gives, const std::string& child, double life = 0.2) { return std::string(Sys{.life = life, .gives = std::move(gives), .children = child, .seen = false}); };
    const std::string again = inPeriods(0.5, 0.5), restarts = kid("child", "", "0 0 0", R"(, "flags": 2)");
    const Sys brief{.life = 0.2};
    const std::string pulled = R"({"name": "controlpointattract", "controlpoint": 1, "scale": 10})";
    const Case cases[] = {
        {"goes on: a period to come", true, 1.6, unseen(again, restarts), brief},
        {"rest: a child begun again of no opacity", false, 1.6, unseen(again, restarts), brief, R"(, "instanceoverride": {"alpha": 0})"},
        {"rest: a child begun again of no lifetime", false, 1.6, unseen(again, restarts), brief, R"(, "instanceoverride": {"lifetime": 0})"},
        {"goes on: a child begun again that gives off at a rate", true, 1.6, unseen(again, restarts), Sys{.life = 0.2, .gives = steadily(10, R"(, "duration": 0.1)")}},
        {"rest: a child begun again of no count", false, 1.6, unseen(again, restarts), Sys{.life = 0.2, .gives = steadily(10, R"(, "duration": 0.1)")}, R"(, "instanceoverride": {"count": 0})"},
        {"rest: a child begun again of probability 0", false, 1.6, unseen(again, kid("child", "", "0 0 0", R"(, "flags": 2, "probability": 0)")), brief},
        {"rest: a child begun again, after its parent's last period", false, 4, unseen(inPeriods(0.5, 0.5, R"(, "duration": 2)"), restarts), brief},
        {"goes on: a birth to come", true, 3.2, unseen(steadily(0.4), kid("child", "eventspawn")), brief},
        {"goes on: a death to come", true, 1, unseen("", kid("child", "eventdeath"), 2), brief},
        {"rest: what a death set off is over", false, 3, unseen("", kid("child", "eventdeath"), 2), brief},
        {"goes on: what was set off lives after its parent's last particle", true, 1, unseen("", kid("child", "eventdeath"), 0.5), Sys{.life = 2}},
        {"rest: a child over, beside one not drawn", false, 1, unseen(steadily(10), kid("child", "")), brief},
        {"rest: a child over, by the particles of one not drawn", false, 1, unseen(steadily(10), kid("child", "", "0 0 0", R"(, "flags": 1, "controlpointstartindex": 1)")),
         Sys{.life = 0.2, .operators = pulled}},
    };
    for (const Case& each : cases) {
        auto drawn = live(sceneJson(wayLayer(1, "parent", "50 25", each.layer)), systems({{"parent", each.parent}, {"child", each.child}}));
        if (!drawn) return;
        framesTo(*drawn, 0, each.until, 20);
        const auto next = drawn->renderer->nextChange();
        if (each.goes) check(next.has_value(), each.name);
        else checkNotDue(next, each.name);
    }
}

// GOAL (P4.608): the renderer draws colours of both kinds, and a size, an opacity and a colour that go by the scene's running time, as the time comes; a flock where its particles are, and a particle on the floor it fell on, in a plain layer and in a
//       turned one. A value linked to the time of day goes by the clock on the wall, within the second and in a time zone changed meanwhile. A scene whose only moving thing is a linked value keeps asking for frames; one whose linked particles are gone does not.
// WHY-THIS-SHAPE: each value is asked at 2.5 s and at 7.5 s, so one that never hears of the time, or is told it once, fails. The day's seconds are read from the system the renderer runs, as wide as the day is long, and held between this test's own
//       looks at the clock before and after the frame: whole seconds would lie before the first of them.
// CONTROL: control_batch.sh 2026-12-23 (T74b), the entry we_render_lavapipe as a game had the card, --phase particleLinked, each restored green; backend/daemon/we_render/scene_renderer.cpp unless said. stepParticles() telling no running time (z_runtime) ->
//       "FAIL: a size linked to the running time ... no smaller" (z_runtime_opacity and _color: the opacity and the colour), 1.4 times it (z_fast) -> "... no larger"; no day (z_day) -> "FAIL: a value linked to the time of day goes by the clock within the second"; shareOfDay() by whole seconds (z_whole) -> the same; asking for the zone once (z_zone) ->
//       "... follows a changed time zone"; fillParticles() mirroring each particle's place (z_place, z_place_plain) -> "FAIL: a flock, turned layer: each is drawn where it is" and "plain", twice as wide (z_wide) -> "...
//       nothing else is drawn"; backend/daemon/we_compat/particle_motion.cpp coloredBy() giving hue, saturation and brightness for red, green and blue (z_hue, z_list) -> "FAIL: a colour by its hue is drawn" and "a colour of a list ..."; backend/daemon/we_compat/particle_steps.cpp
//       meet() not called (z_floor, z_floor_turned) -> "FAIL: a particle lies on the floor of its layer" and "... of a turned layer"; a flock's centre passed over (z_flock, z_flock_turned) -> "... its particles draw together";
//       backend/daemon/we_compat/particle_motion.cpp goesOn() false with some alive (z_rests) -> "FAIL: a scene with a linked value alone asks for frames", true with none (z_goes) -> "FAIL: a scene whose linked particles are gone ...".
void particleLinked()
{
    const auto linked = [](const std::string& output, const std::string& least, const std::string& most) {
        return std::format(R"({{"name": "remapvalue", "input": "runtime", "inputrangemax": 10, "output": "{}", "operation": "assign", "outputrangemin": {}, "outputrangemax": {}}})", output, least, most);
    };
    const std::string floor = R"({"name": "movement", "gravity": "0 -200 0"}, {"name": "collisionplane", "plane": "0 1 0", "distance": -10, "collisionbehavior": "slide"})";
    const std::string turned = R"(, "angles": "0 0 1.5707963267949")";
    const Rgba red{255, 0, 0, 255}, blue{0, 0, 255, 255};
    {
        const Files files = systems({{"hue", Sys{.size = 8, .more = R"(, {"name": "hsvcolorrandom", "huemin": 0.33333333, "huemax": 0.33333333, "saturationmin": 1, "valuemin": 1})"}},
                                     {"list", Sys{.size = 8, .more = R"(, {"name": "colorlist", "colors": ["0 0 1"]})"}},
                                     {"size", Sys{.operators = linked("size", "0", "32")}},
                                     {"opacity", Sys{.size = 8, .operators = linked("opacity", "0", "1")}},
                                     {"color", Sys{.size = 8, .operators = linked("color", R"("0 0 0")", R"("0 1 0")")}},
                                     {"floor", Sys{.size = 6, .operators = floor}}});
        auto drawn = live(sceneJson(wayLayer(1, "hue", "10 40") + wayLayer(2, "list", "30 40") + wayLayer(3, "size", "50 35") + wayLayer(4, "opacity", "10 15") + wayLayer(5, "color", "30 10") +
                                    wayLayer(6, "floor", "90 35") + wayLayer(7, "floor", "70 10", turned)), files);
        if (!drawn) return;
        const Frame early = framesTo(*drawn, 0, 2.5), later = framesTo(*drawn, 2.51, 7.5);
        checkPixel(early, 20, 20, kGreen, "a colour by its hue is drawn");
        checkPixel(early, 60, 20, blue, "a colour of a list is drawn");
        // 8 pixels to either side of (100, 30), then 24.
        checkPixel(early, 105, 30, red, "a size linked to the running time is what it is at 2.5 s, no smaller");
        checkPixel(early, 111, 30, kClear, "a size linked to the running time is what it is at 2.5 s, no larger");
        checkPixel(later, 121, 30, red, "a size linked to the running time is what it is at 7.5 s, no smaller");
        checkPixel(later, 127, 30, kClear, "a size linked to the running time is what it is at 7.5 s, no larger");
        // Over (26, 51, 77).
        checkPixel(early, 20, 70, {83, 38, 58, 255}, "an opacity linked to the running time is what it is at 2.5 s");
        checkPixel(later, 20, 70, {198, 13, 19, 255}, "an opacity linked to the running time is what it is at 7.5 s");
        checkPixel(early, 60, 80, {0, 64, 0, 255}, "a colour linked to the running time is what it is at 2.5 s");
        checkPixel(later, 60, 80, {0, 191, 0, 255}, "a colour linked to the running time is what it is at 7.5 s");
        // 10 below where each started, which in the turned layer is to the right.
        checkPixel(early, 180, 50, red, "a particle lies on the floor of its layer");
        checkPixel(early, 180, 30, kClear, "a particle that fell is not where it started");
        checkPixel(early, 160, 80, red, "a particle lies on the floor of a turned layer");
        checkPixel(early, 140, 80, kClear, "a particle that fell in a turned layer is not where it started");
    }
    for (const bool turns : {false, true}) {
        const std::string of = turns ? "a flock, turned layer: " : "a flock, plain layer: ";
        const std::string pair = Sys{.gives = R"("rate": 0, "instantaneous": 6, "distancemin": 18, "distancemax": 18)",
                                     .operators = R"({"name": "movement"}, {"name": "boids", "neighborthreshold": 200, "separationfactor": 0, "alignmentfactor": 0, "cohesionfactor": 2})"};
        auto drawn = live(sceneJson(wayLayer(1, "pair", "60 25", turns ? turned : "")), systems({{"pair", pair}}));
        if (!drawn) return;
        const auto places = [&] {
            std::vector<std::array<float, 3>> out;
            const ParticleMotion* motion = onlyMotion(*drawn);
            for (std::size_t i = 0; motion != nullptr && i < motion->alive(); ++i) out.push_back(motion->look(i, {}).position);
            return out;
        };
        const auto wide = [](const std::vector<std::array<float, 3>>& all) {
            double most = 0;
            for (const auto& a : all) {
                for (const auto& b : all) most = std::max(most, std::hypot(double(a[0]) - b[0], double(a[1]) - b[1]));
            }
            return most;
        };
        drawn->at(0);
        const double before = wide(places());
        const Frame f = framesTo(*drawn, 0.01, 0.4);
        const auto now = places();
        if (now.size() != 6) return harnessFailure("the flock's six particles are not all there");
        check(before > 20 && wide(now) < 0.95 * before, (of + "its particles draw together").c_str());
        if (!(wide(now) < 0.95 * before)) std::fprintf(stderr, "  %.2f wide, %.2f before\n", wide(now), before);
        bool shown = true;
        for (const auto& [x, y, z] : now) {
            const double across = 60 + (turns ? -y : x), up = 25 + (turns ? x : y);
            const auto px = std::uint32_t(std::clamp(2 * across, 0.0, 199.0)), py = std::uint32_t(std::clamp(100 - 2 * up, 0.0, 99.0));
            shown = shown && near(f.at(px, py), red);
        }
        check(shown, (of + "each is drawn where it is").c_str());
        int lit = 0;
        for (std::uint32_t y = 0; y < 100; ++y) {
            for (std::uint32_t x = 0; x < 200; ++x) lit += near(f.at(x, y), red);
        }
        // Each covers 12 by 12.
        check(lit > 0 && lit <= 6 * 13 * 13, (of + "nothing else is drawn").c_str());
    }
    {
        const char* const written = std::getenv("TZ");
        struct Zone {
            std::optional<std::string> before;
            ~Zone()
            {
                if (before) ::setenv("TZ", before->c_str(), 1);
                else ::unsetenv("TZ");
                ::tzset();
            }
        } const zone{written != nullptr ? std::optional<std::string>(written) : std::nullopt};
        ::setenv("TZ", "UTC0", 1);
        const std::string day = Sys{.life = 100000, .operators = R"({"name": "remapvalue", "input": "timeofday", "output": "size", "operation": "assign", "outputrangemin": 0, "outputrangemax": 86400})"};
        auto drawn = live(sceneJson(wayLayer(1, "day", "50 25")), systems({{"day", day}}));
        if (!drawn) return;
        const auto clock = [] {
            std::timespec now{};
            ::clock_gettime(CLOCK_REALTIME, &now);
            return double(now.tv_sec) + double(now.tv_nsec) / 1e9;
        };
        const auto goesBy = [&](double seconds, double ahead) {
            const double before = clock();
            drawn->at(seconds);
            const double after = clock();
            const ParticleMotion* motion = onlyMotion(*drawn);
            if (motion == nullptr || motion->alive() != 1) return false;
            // A float this large is within 0.004.
            const double late = std::fmod(motion->given(0, nullptr, true).size - std::fmod(before + ahead, 86400) + 0.01 + 86400, 86400);
            if (late <= after - before + 0.02) return true;
            std::fprintf(stderr, "  %.3f s past the clock before the frame, which took %.3f\n", late - 0.01, after - before);
            return false;
        };
        bool held = true;
        for (int i = 0; i < 5; ++i) {
            held = goesBy(0.1 * (i + 1), 0) && held;
            std::this_thread::sleep_for(std::chrono::milliseconds(130));
        }
        check(held, "a value linked to the time of day goes by the clock within the second");
        ::setenv("TZ", "XYZ-5:30", 1);
        // It may be asked for once a second.
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        check(goesBy(1, 19800), "a value linked to the time of day follows a changed time zone");
    }
    for (const bool lives : {true, false}) {
        auto drawn = live(sceneJson(wayLayer(1, "one", "50 25")), systems({{"one", Sys{.life = lives ? 100 : 0.2, .operators = linked("size", "4", "40")}}}));
        if (!drawn) return;
        framesTo(*drawn, 0, 1, 20);
        const auto next = drawn->renderer->nextChange();
        if (lives) check(next.has_value(), "a scene with a linked value alone asks for frames");
        else checkNotDue(next, "a scene whose linked particles are gone comes to rest");
    }
}

// GOAL (P4.584): what follows the pointer or the sound only by way of its parent, set off by its particles or going by them with a control point, moves with it, whether that parent is
//       drawn or not, and the scene asks for the pointer or the sound for it; a scene where only a system not seen does, whose periods alone a child goes by, asks for neither.
// WHY-THIS-SHAPE: the child's own file names neither pointer nor sound. The layer is turned, so points taken in the scene's axes miss. That the scene asks is held apart from that it moves: this
//       test tells it the pointer whatever it asks, the daemon does not. The scene that asks for neither has a parent that does follow both, so one that asks for any system there is fails.
// CONTROL: backend/daemon/we_compat/particle_reader.cpp needOf(): what set a child off passing nothing on (f_origin, f_origin_sound) -> "FAIL: pointer, set
//       off, parent not drawn: the scene asks for the pointer" and "FAIL: sound, ...: the scene asks for the sound"; the particles its points go by passing
//       nothing on (f_led, f_led_sound) -> the same of "by its points"; periods passing it on (f_all, f_all_sound, f_all_due) -> "FAIL: only periods: the
//       scene asks for no pointer", "... no sound" and "... makes no frame due". pointerIn() giving none (f_nopointer) -> "FAIL: pointer, set off, parent not
//       drawn: the child goes to the pointer"; stepParticles() not placing points at the parent's particles (f_points) -> the same of "by its points, parent
//       drawn", nor telling the sound (f_silent) -> "FAIL: sound, set off, parent not drawn: the child comes with the sound"; particlesFollowPointer() false
//       (f_due) -> "... the pointer's going makes a frame due"; soundSeen() asking the system's own file (f_deaf) -> "FAIL: sound, set off, parent not drawn:
//       the scene asks for the sound".
void childFollows()
{
    const std::string turned = R"(, "angles": "0 0 1.5707963267949")";
    const std::string points = R"(, "controlpoint": [{"id": 1, "flags": 1, "offset": "0 0 0"}])";
    const auto over = [](double x, double y) {
        Pointer out;
        out.emplace();
        out->x = x;
        out->y = y;
        return out;
    };
    const std::string child = Sys{.color = "0 255 0", .life = 0.1}, led = Sys{.color = "0 255 0", .life = 0.1, .gives = steadily(60, R"(, "controlpoint": 1)")};
    const std::string byPoints = R"(, "flags": 1, "controlpointstartindex": 1)";
    for (const bool seen : {true, false}) {
        for (const bool set : {true, false}) {
            const std::string of = std::string(set ? "set off, " : "by its points, ") + (seen ? "parent drawn: " : "parent not drawn: ");
            const std::string kids = set ? kid("child", "eventspawn") : kid("child", "", "0 0 0", byPoints);
            {
                const std::string parent = Sys{.life = 0.1, .size = 10, .gives = steadily(30, R"(, "controlpoint": 1)"), .children = kids, .seen = seen, .rest = points};
                auto drawn = live(sceneJson(wayLayer(1, "parent", "50 25", turned)), systems({{"parent", parent}, {"child", set ? child : led}}));
                if (!drawn) return;
                check(drawn->renderer->followsPointer(), ("pointer, " + of + "the scene asks for the pointer").c_str());
                const Pointer first = over(0.2, 0.3), then = over(0.8, 0.7);
                drawn->at(0);
                drawn->renderer->point({&first, 1}, 200, 100, 0);
                const Frame before = framesTo(*drawn, 0.01, 0.8);
                const std::uint64_t revision = drawn->renderer->pointerRevision();
                drawn->renderer->point({&then, 1}, 200, 100, 0.8);
                check(drawn->renderer->pointerRevision() != revision, ("pointer, " + of + "the pointer's going makes a frame due").c_str());
                const Frame after = framesTo(*drawn, 0.81, 1.6);
                checkPixel(before, 40, 30, kGreen, "pointer, " + of + "the child is at the pointer");
                checkPixel(after, 160, 70, kGreen, "pointer, " + of + "the child goes to the pointer");
                checkPixel(after, 40, 30, kClear, "pointer, " + of + "nothing is left where the pointer was");
            }
            {
                const std::string hears = R"(, "audioprocessingmode": 3, "audioprocessingbounds": "0 1", "audioprocessingfrequencyend": 15)";
                const std::string parent = Sys{.life = 0.1, .size = 10, .gives = steadily(30, hears), .children = kids, .seen = seen};
                // By its points it is where the parent's particle is, 10 units up; without one its point is on its own middle.
                std::string moved = parent;
                moved.replace(moved.find(R"("rate")"), 6, R"("origin": "10 0 0", "rate")");
                auto drawn = live(sceneJson(wayLayer(1, "parent", "50 25", turned)), systems({{"parent", moved}, {"child", set ? child : led}}));
                if (!drawn) return;
                check(drawn->renderer->takesSound() && drawn->renderer->followsSound(), ("sound, " + of + "the scene asks for the sound").c_str());
                checkPixel(framesTo(*drawn, 0, 0.5), 100, 30, kClear, "sound, " + of + "in silence nothing is there");
                SoundLevels loud;
                loud.left.fill(1);
                loud.right.fill(1);
                drawn->renderer->setSound(loud);
                checkPixel(framesTo(*drawn, 0.51, 1.2), 100, 30, kGreen, "sound, " + of + "the child comes with the sound");
            }
        }
    }
    const std::string both = inPeriods(0.3, 0.3, R"(, "controlpoint": 1, "audioprocessingmode": 3)");
    auto drawn = live(sceneJson(wayLayer(1, "parent", "50 25")),
                      systems({{"parent", Sys{.life = 0.1, .gives = both, .children = kid("child", "", "0 0 0", R"(, "flags": 2)"), .seen = false, .rest = points}}, {"child", Sys{.color = "0 255 0", .life = 1}}}));
    if (!drawn) return;
    checkPixel(framesTo(*drawn, 0, 0.5), 100, 50, kGreen, "only periods: the child is drawn");
    check(!drawn->renderer->followsPointer(), "only periods: the scene asks for no pointer");
    check(!drawn->renderer->takesSound() && !drawn->renderer->followsSound(), "only periods: the scene asks for no sound");
    const std::uint64_t revision = drawn->renderer->pointerRevision();
    const Pointer there = over(0.2, 0.3);
    drawn->renderer->point({&there, 1}, 200, 100, 0.5);
    check(drawn->renderer->pointerRevision() == revision, "only periods: the pointer's going makes no frame due");
}

// GOAL (P4.585): systems that are only run take no room and no looks from those drawn: four that hold all they may and look a lot, not seen, leave the drawn ones of the scene as they are without them.
// WHY-THIS-SHAPE: whole pictures and counts of the scene with and without them, first drawn five seconds late, where most is looked for at once, and some frames on. The drawn ones
//       ask for nearly all a scene may hold, so any part the others took would show; those are before them in the scene, so they would be served first. They have a child that is seen but
//       never comes (probability 0), as without one they would not be run at all: that they are run is counted.
// CONTROL: stepParticles() counting them among those drawn (u_room), or taking their looks from the same (u_looks) -> "FAIL: systems only run leave the drawn
//       ones all their particles", the last also (u_picture) -> "FAIL: systems only run leave the picture as it is without them".
// COVERAGE-ASSERT: the hostile ones are seen to hold 40,000 particles at least.
void childUnseen()
{
    std::string force;
    for (int i = 0; i < 4; ++i) force += std::string(i > 0 ? ", " : "") + R"({"name": "turbulence", "speedmin": 30, "speedmax": 60})";
    const std::string hog = Sys{.gives = steadily(16000), .operators = force, .children = kid("never", "eventspawn", "0 0 0", R"(, "maxcount": 1, "probability": 0)"), .most = 16384, .seen = false};
    std::string shortLived = hog;
    shortLived.replace(shortLived.find(R"("min": 100, "max": 100)"), 22, R"("min": 1, "max": 1)");
    const std::string crowd = R"({"material": "materials/way.json", "maxcount": 16384, "emitter": [{"name": "boxrandom", "rate": 0, "instantaneous": 16384, "distancemax": "12 20 0"}],
        "initializer": [{"name": "lifetimerandom", "min": 100, "max": 100}, {"name": "sizerandom", "min": 1, "max": 1}], "renderer": [{"name": "sprite"}]})";
    struct Seen {
        Frame late, after;
        std::size_t drawn = 0, unseen = 0;
    };
    const auto played = [&](bool hostile) -> std::optional<Seen> {
        std::string objects = R"({"id": 1, "image": "models/yellow.json", "origin": "3 3 0", "size": "2 2"})";
        for (int id = 2; hostile && id < 6; ++id) objects += wayLayer(id, "hog", "50 25");
        for (int id = 6; id < 9; ++id) objects += wayLayer(id, "crowd", std::format("{} 25", 20 + 30 * (id - 6)));
        auto drawn = live(sceneJson(objects), systems({{"hog", shortLived}, {"never", Sys{}}, {"crowd", crowd}}));
        if (!drawn) return std::nullopt;
        Seen out;
        out.late = drawn->at(5);
        const auto shared = particlesOf(*drawn->renderer);
        if (!shared) return std::nullopt;
        for (const auto& each : shared->systems) out.drawn += each->key.object >= 6 ? each->motion.alive() : 0;
        out.after = framesTo(*drawn, 5.01, 6);
        for (const auto& each : shared->systems) out.unseen += each->key.object < 6 ? each->motion.alive() : 0;
        return out;
    };
    const auto without = played(false), with = played(true);
    if (!without || !with) return harnessFailure("the scene's particles are not there");
    check(with->unseen >= 40000, std::format("the hostile systems are run, {} particles of them", with->unseen).c_str());
    checkCount(without->drawn, 3 * 16384, "the drawn systems fit without them");
    checkCount(with->drawn, without->drawn, "systems only run leave the drawn ones all their particles");
    check(with->late.bgra == without->late.bgra && with->after.bgra == without->after.bgra, "systems only run leave the picture as it is without them");
}

// A parent that flies and dies, with a child of every kind, each in a colour of its own.
Files familyFiles()
{
    return systems({{"parent", Sys{.life = 0.61, .gives = steadily(7.3), .more = goes("20 6 0"), .operators = R"({"name": "movement"})",
                                             .children = kid("born", "eventspawn", "0 12 0") + ", " + kid("died", "eventdeath", "0 -6 0") + ", " + kid("goes", "eventfollow", "0 6 0") + ", " +
                                                         kid("beside", "", "-20 -10 0") + ", " + kid("points", "", "0 0 0", R"(, "flags": 1, "controlpointstartindex": 1)")}},
                               {"born", Sys{.color = "0 255 0", .life = 0.7, .size = 3}}, {"died", Sys{.color = "0 0 255", .life = 0.9, .size = 3, .flags = 1}},
                               {"goes", Sys{.color = "255 255 0", .life = 0.4, .size = 2, .gives = steadily(23)}},
                               {"beside", Sys{.color = "255 255 255", .life = 0.5, .gives = steadily(3.1), .more = goes("9 0 0"), .operators = R"({"name": "movement"})"}},
                               {"points", Sys{.color = "255 0 255", .life = 0.05, .size = 2, .gives = steadily(200, R"(, "controlpoint": 1)")}}});
}

// GOAL (P4.586): as a script pauses a layer, stops it and plays it, its children go as the rules say: paused, what runs beside gives nothing more off, while what was set off stays, and a particle dying then still sets
//       off its child; stopped, nothing is left; played, all of it comes anew. A layer is not over for its script while what it set off lives.
// GOAL (P4.587): a scene of every kind of child first drawn late looks as one that ran from its start.
// WHY-THIS-SHAPE: through the scripts' own process, as the renderer's part is that every system of the layer hears the same word. Each kind has a colour and a place of its own. That the
//       layer is not over is seen by a script that plays it again when it is: the parent's particle must not be there again while the child lives, and must be after. Late against
//       run, whole pictures are held, at the places and colours of children living 100 s and short ones alike.
// CONTROL: valuesOf() keeping the script's word from all but the layer's own system (w_word) -> "FAIL: paused: what runs beside gives off nothing more".
//       backend/daemon/we_compat/particle_copies.cpp stepTo(): copies cleared as the layer pauses (w_pause) -> "FAIL: paused: what was set off stays",
//       nothing set off while it is paused (w_dies) -> "FAIL: paused: a particle that dies sets off its child", copies not cleared (w_stop) -> "FAIL:
//       stopped: nothing is left", nothing set off once it was stopped (w_anew, w_anew_dies) -> "FAIL: played again: each child is there anew" and "... sets
//       off its child"; Running::finished() never true (w_never) -> "FAIL: a layer is over once what it set off is".
//       backend/daemon/we_scripts/scene_scripts.cpp withFinished() asking the layer's own particles alone (w_over) -> "FAIL: a layer is not over while what
//       it set off lives". backend/daemon/we_compat/particle_motion.cpp and particle_copies.cpp not going back for deaths before a late start (w_late) -> "FAIL: a scene shown late
//       looks as one that ran".
void childScripts()
{
    const auto scripted = [](const std::string& script, const Files& files) -> std::pair<std::unique_ptr<Live>, std::shared_ptr<SceneScripts>> {
        const std::string scene = sceneJson(wayLayer(1, "parent", "50 25", R"(, "name": "burst")") +
                                            R"(, {"id": 2, "name": "asks", "image": "models/white.json", "origin": "5 5 0", "size": "4 4", "alpha": {"value": 1, "script": ")" + script + R"("}})");
        auto drawn = live(scene, files);
        if (!drawn) return {};
        Gpu* g = gpu();
        drawn->renderer.reset();
        const auto read = fixtureScene(drawn->files, scene, files);
        if (!read) return {};
        SceneScripting scripting;
        scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
        scripting.wait = std::chrono::seconds(10);
        drawn->renderer.emplace(g->device, *read, *drawn->files, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                                wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
        if (!scripting.scripts) {
            harnessFailure("the scene's script was not started");
            return {};
        }
        return {std::move(drawn), scripting.scripts};
    };
    const auto step = [](Live& drawn, SceneScripts& scripts, int tenth) {
        scripts.update(tenth / 10.0, std::chrono::seconds(10));
        return drawn.at(tenth / 10.0);
    };
    {
        const std::string children = kid("born", "eventspawn", "0 10 0") + ", " + kid("died", "eventdeath", "15 10 0") + ", " + kid("beside", "", "15 0 0");
        const Files files = systems({{"parent", Sys{.life = 1, .children = children}}, {"born", Sys{.color = "0 255 0"}}, {"died", Sys{.color = "0 0 255"}},
                                     {"beside", Sys{.color = "255 255 255", .life = 0.15, .gives = steadily(30)}}});
        auto [drawn, scripts] = scripted("let n = 0; export function update() { const b = thisScene.getLayer('burst'); if (n == 5) b.pause(); if (n == 20) b.stop(); if (n == 25) b.play(); n++; }", files);
        if (!drawn) return;
        std::vector<Frame> frames;
        for (int tenth = 0; tenth <= 40; ++tenth) frames.push_back(step(*drawn, *scripts, tenth));
        if (scripts->ended() || scripts->pending()) return harnessFailure("the scene's script did not answer");
        const auto sees = [&](int tenth, bool parent, bool born, bool died, bool beside) {
            const Frame& f = frames[std::size_t(tenth)];
            return std::array{near(f.at(100, 50), parent ? kRed : kClear), near(f.at(100, 30), born ? kGreen : kClear), near(f.at(130, 30), died ? kBlue : kClear),
                              near(f.at(130, 50), beside ? kWhite : kClear)};
        };
        check(std::ranges::all_of(sees(4, true, true, false, true), std::identity()), "playing: each child is there as its file says");
        const auto paused = sees(18, false, true, true, false);
        check(paused[1], "paused: what was set off stays");
        check(paused[2], "paused: a particle that dies sets off its child");
        check(paused[3], "paused: what runs beside gives off nothing more");
        check(std::ranges::all_of(sees(23, false, false, false, false), std::identity()), "stopped: nothing is left");
        check(std::ranges::all_of(sees(29, true, true, false, true), std::identity()), "played again: each child is there anew");
        check(sees(40, false, true, true, true)[2], "played again: a particle that dies sets off its child");
    }
    {
        const Files files = systems({{"parent", Sys{.life = 0.5, .children = kid("died", "eventdeath", "15 10 0")}}, {"died", Sys{.color = "0 0 255", .life = 1}}});
        auto [drawn, scripts] = scripted("export function update() { const b = thisScene.getLayer('burst'); if (!b.isPlaying()) b.play(); }", files);
        if (!drawn) return;
        bool early = false, again = false, lives = false;
        for (int tenth = 0; tenth <= 22; ++tenth) {
            const Frame f = step(*drawn, *scripts, tenth);
            const bool there = near(f.at(100, 50), kRed);
            if (tenth >= 7 && tenth <= 14) early = early || there;
            if (tenth == 10) lives = near(f.at(130, 30), kBlue);
            if (tenth >= 16) again = again || there;
        }
        if (scripts->ended() || scripts->pending()) return harnessFailure("the scene's script did not answer");
        check(lives, "what the layer's last particle set off lives on");
        check(!early, "a layer is not over while what it set off lives");
        check(again, "a layer is over once what it set off is");
    }

    const Files all = familyFiles();
    std::optional<Frame> ran, late;
    if (auto drawn = live(sceneJson(wayLayer(1, "parent", "40 25")), all)) ran = framesTo(*drawn, 0, 3);
    if (auto drawn = live(sceneJson(wayLayer(1, "parent", "40 25")), all)) late = drawn->at(3);
    if (!ran || !late) return;
    // Where a particle lies a hair off, its edge falls on the pixel beside: that much is let pass, a particle more or less, or two pixels aside, is not.
    const auto has = [](const Frame& f, std::uint32_t x, std::uint32_t y, Rgba want) {
        for (std::uint32_t py = y - 1; py <= y + 1; ++py) {
            for (std::uint32_t px = x - 1; px <= x + 1; ++px) {
                if (near(f.at(px, py), want)) return true;
            }
        }
        return false;
    };
    int apart = 0;
    std::array<int, 5> shown{};
    const std::array<Rgba, 5> colors = {kRed, kGreen, kBlue, kYellow, kWhite};
    for (std::uint32_t y = 1; y < 99; ++y) {
        for (std::uint32_t x = 1; x < 199; ++x) {
            const Rgba a = ran->at(x, y), b = late->at(x, y);
            apart += !has(*late, x, y, a) || !has(*ran, x, y, b);
            for (std::size_t i = 0; i < colors.size(); ++i) shown[i] += near(a, colors[i]);
        }
    }
    check(std::ranges::all_of(shown, [](int many) { return many >= 10; }), "the scene that ran shows its parent and each kind of child");
    checkCount(apart, 0, "a scene shown late looks as one that ran");
}

// GOAL (P4.586): a layer hidden for a while, whose place jumps meanwhile, draws its children when shown again as one never hidden.
// WHY-THIS-SHAPE: whole pictures of two renderers given the same times, at once as it is shown and later; the child set off at a death stays in the scene, so one caught up in one go
//       would strew it along the jump. Both draw a frame every 30th of a second (P4.556).
// CONTROL: stepParticles() passing over hidden layers before advance() (h_kids) -> "FAIL: a hidden layer shown again draws its children as one never hidden".
// COVERAGE-ASSERT: the hidden one is seen to be hidden, and the other not.
void childHidden()
{
    const std::string scene = sceneJson(std::format(R"({{"id": 1, "particle": "particles/parent.json", "visible": {{"user": "show", "value": true}},
        "origin": {{"animation": {{"c0": [{}], "options": {{"fps": 30, "length": 200, "mode": "single"}}}}, "value": "25 25 0"}}}})",
                                                    keys({{0, 25}, {70, 25}, {71, 70}, {200, 70}})));
    const Files files = familyFiles();
    const auto played = [&](bool hides) {
        const Setting on[] = {setting("show", Setting::Type::Bool, true)}, off[] = {setting("show", Setting::Type::Bool, false)};
        std::vector<Frame> out;
        auto drawn = live(scene, files, on);
        for (int i = 0; drawn && i <= 100; ++i) {
            if (hides && i == 15) drawn->renderer->apply(off);
            if (hides && i == 75) drawn->renderer->apply(on);
            Frame f = drawn->at(i / 30.0);
            if (i >= 74) out.push_back(std::move(f));
        }
        return out;
    };
    const std::vector<Frame> never = played(false), hidden = played(true);
    if (never.empty() || hidden.empty()) return;
    check(allClear(hidden[0]) && !allClear(never[0]), "the hidden layer is not drawn meanwhile, the other is");
    int differ = 0;
    for (std::size_t i = 1; i < never.size(); ++i) differ += never[i].bgra != hidden[i].bgra;
    checkCount(differ, 0, "a hidden layer shown again draws its children as one never hidden");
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
// CONTROL (control_batch.sh, we_render --phase spriteFrames; backend/daemon/we_render/scene_renderer.cpp; the frame after and a second on again 2026-12-24, T75b):
//       pose() leaving every sheet on frame 0 (again 2026-12-27, T84) -> the "second", "quarter turn" and "inside its picture"
//       lines; sheetShowing() answering the frame after -> "at the start the first frame is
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

// The lowest of 16 bands: the left's in red, the right's in green.
constexpr const char* kHeard = R"(
uniform float g_AudioSpectrum16Left[16];
uniform float g_AudioSpectrum16Right[16];
void main() {
    gl_FragColor = vec4(g_AudioSpectrum16Left[0], g_AudioSpectrum16Right[0], 0.0, 1.0);
}
)";

// GOAL (P4.481): a shader reading g_AudioSpectrum16Left/Right draws the left's and the right's levels apart, each where the
//       sound gives it, and draws 0 again in silence.
// WHY-THIS-SHAPE: the two sides get different levels (0.5 and 1), so a side read from the other, or both from one, draws a
//       wrong colour; silence is drawn first and last, since an unfilled uniform also reads 0 and a renderer that kept the
//       last levels would only show at the end.
// CONTROL (control_batch.sh, we_render --phase soundShader, backend/daemon/we_render/scene_renderer.cpp, T62a, each held):
//       writeSound() reading the left for both sides, and setSound() never taking levels -> "FAIL: ...draws the left's and
//       the right's levels apart"; setSound() ignoring silent levels -> "FAIL: ...draws 0 again in silence".
void soundShader()
{
    Files extra = {{"shaders/heard.vert", kVertex}, {"shaders/heard.frag", kHeard}};
    addLayerKind(extra, "heard", R"("shader": "heard", "blending": "normal")");
    auto scene = live(sceneJson(R"({"id": 1, "image": "models/heard.json", "origin": "50 25 0", "size": "20 20"})"), extra);
    if (!scene) return;
    checkPixel(scene->at(0), 100, 50, {0, 0, 0, 255}, "a sound-reading shader draws 0 before any sound");
    wallpaperx::we::SoundLevels sound;
    for (std::size_t b = 0; b < 4; ++b) {
        sound.left[b] = 0.5f;
        sound.right[b] = 1.0f;
    }
    scene->renderer->setSound(sound);
    checkPixel(scene->at(0.05), 100, 50, {128, 255, 0, 255}, "a sound-reading shader draws the left's and the right's levels apart");
    scene->renderer->setSound({});
    checkPixel(scene->at(0.1), 100, 50, {0, 0, 0, 255}, "a sound-reading shader draws 0 again in silence");
}

// Both stages declare g_Speed, each under its own setting and default: red is the vertex stage's, green the
// pixel stage's. kSameSpeed's pixel stage annotates it exactly as the vertex stage does.
constexpr const char* kSpeedVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
uniform float g_Speed; // {"material":"speed","default":0.2}
attribute vec3 a_Position;
varying float v_Speed;
void main() {
    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
    v_Speed = g_Speed;
}
)";
constexpr const char* kOwnSpeed = R"(
uniform float g_Speed; // {"material":"speeduv","default":0.6}
varying float v_Speed;
void main() {
    gl_FragColor = vec4(v_Speed, g_Speed, 0.0, 1.0);
}
)";
constexpr const char* kSameSpeed = R"(
uniform float g_Speed; // {"material":"speed","default":0.2}
varying float v_Speed;
void main() {
    gl_FragColor = vec4(v_Speed, g_Speed, 0.0, 1.0);
}
)";

// GOAL (P4.516): a shader whose vertex and pixel stages both declare g_Speed under different settings gets
//       each stage its own setting's value, and each its own default when nothing sets it.
// GOAL (P4.517, drawn half): same-named values annotated alike in both stages read the one setting in both.
// WHY-THIS-SHAPE: the vertex stage's value reaches the pixel through a varying, so one pixel shows both
//       stages at once; the defaults (0.2, 0.6) and the set values (0.4, 0.8) all differ, so a stage reading
//       the other's setting, or its default where a value is set, draws a wrong channel.
// CONTROL (control_batch.sh, we_render --phase stageValues, each restored): backend/daemon/we_compat/
//       shader_annotations.cpp annotationsOf() never filling fragmentOwn (the old sharing), and
//       backend/daemon/we_compat/shader_translate.cpp annotationOf() reading annotations.uniforms for both
//       stages -> "FAIL: each stage of a shader reads its own default for a same-named value" and "FAIL: each
//       stage of a shader reads its own setting for a same-named value".
void stageValues()
{
    Files extra = {{"shaders/ownspeed.vert", kSpeedVertex}, {"shaders/ownspeed.frag", kOwnSpeed},
                   {"shaders/samespeed.vert", kSpeedVertex}, {"shaders/samespeed.frag", kSameSpeed}};
    addLayerKind(extra, "ownunset", R"("shader": "ownspeed", "blending": "normal")");
    addLayerKind(extra, "ownset", R"("shader": "ownspeed", "blending": "normal", "constantshadervalues": {"speed": 0.4, "speeduv": 0.8})");
    addLayerKind(extra, "sameset", R"("shader": "samespeed", "blending": "normal", "constantshadervalues": {"speed": 0.4})");
    auto scene = live(sceneJson(R"(
        {"id": 1, "image": "models/ownunset.json", "origin": "20 25 0", "size": "10 10"},
        {"id": 2, "image": "models/ownset.json", "origin": "50 25 0", "size": "10 10"},
        {"id": 3, "image": "models/sameset.json", "origin": "80 25 0", "size": "10 10"})"),
                      extra);
    if (!scene) return;
    const bool drawn = scene->renderer->notDrawn().empty();
    check(drawn, "a shader declaring one value in both stages is drawn");
    for (const NotDrawn& item : scene->renderer->notDrawn()) std::fprintf(stderr, "  %s\n", item.what.c_str());
    if (!drawn) return;
    const auto frame = scene->at(0);
    checkPixel(frame, 40, 50, {51, 153, 0, 255}, "each stage of a shader reads its own default for a same-named value");
    checkPixel(frame, 100, 50, {102, 204, 0, 255}, "each stage of a shader reads its own setting for a same-named value");
    checkPixel(frame, 160, 50, {102, 102, 0, 255}, "both stages read the one setting of a same-named value annotated alike");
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
//       the messages. The handle rule is the cubic Bezier through each keyframe's handle, its x and y
//       in halves of the gap to the other keyframe.
// WHY-THIS-SHAPE: fields built here and given to valueAt() directly, as stillValues does.
//       Every curve's shape is read under Continuous timing (`smooth`), where a time between frames
//       reads the curve there; under Stepped (`at`, the default) the same time reads the frame
//       before, which is graded apart, so neither model can pass for the other.
// CONTROL (control_run.sh, we_render_cpu --phase keyframeValues,
//       backend/daemon/we_compat/scene_values.cpp, unless another file is named): see each block. playhead(), framesPassed()
//       and kKeyframeTiming are in backend/daemon/we_compat/playback.h, and playbackOf() in scene_values.h: what a block says of
//       those was seen red there by control_batch.sh 2026-12-16, each alone: the three breaks marked T60a, green in the run after,
//       and the other twelve (T60b), restored green.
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
    // CONTROL: kKeyframeTiming made Continuous -> "FAIL: a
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

    // GOAL (P4.514): handles of x = 1 reach halfway across the gap whatever its length: over 64 frames,
    //       level handles of x = ±1 put frame 19 at exactly 10 (s = 1/4 of that curve).
    // WHY-THIS-SHAPE: a quarter point, not the midpoint: every curve symmetric about the middle reads half
    //       the rise there. Over 64 frames the readings part widely: x in frames 18.81, a third of the
    //       gap 13.57, the whole gap 2.95, a straight line 19.
    // CONTROL (control_batch.sh T67a, each held): reach()'s `half` made 1 (x in frames, the old reading)
    //       and made span / 3 -> "FAIL: handles of x 1 reach halfway across a long gap between keyframes".
    Animation halfway = line;
    halfway.channels = {{Keyframe{0, 0.0, {true, 1, 0}, {}}, Keyframe{64, 64.0, {}, {true, -1, 0}}}};
    halfway.length = 100;
    check(about(smooth(halfway, 1.9), 10), "handles of x 1 reach halfway across a long gap between keyframes");
    // GOAL (P4.515): with handles, a keyframed value still steps by whole frames: two times inside frame
    //       19 read the same value, frame 19's, and the next frame reads another.
    // WHY-THIS-SHAPE: `==` between the two times, since a value that moves within the frame differs by
    //       far less than any tolerance would notice; frame 19's value (10) and frame 20's (11.24) tie
    //       the pair to the right frame, so a reader frozen on one value cannot pass.
    // CONTROL: backend/daemon/we_compat/playback.h playhead(): `stepped` made false -> "FAIL: a keyframed
    //       value with handles holds its frame's value through the frame".
    check(at(halfway, 1.93) == at(halfway, 1.97) && about(at(halfway, 1.93), 10) && !about(at(halfway, 2.03), 10),
          "a keyframed value with handles holds its frame's value through the frame");

    // WHY-THIS-SHAPE: handles of x ±2/3 (a third of the gap: 10/3 frames) keep the curve's frame running
    //       evenly with its parameter, so the value has a closed form (7.25 at s = 1/2); y 1.2 is 6 in the
    //       value's units, which grades y's scale too (INFERRED in scene.h). A straight line gives 5.
    // CONTROL: cubic()'s second term weighted 2, and reach()'s `half` made 1 -> "FAIL: enabled handles bend
    //       the value along the cubic Bezier curve through them".
    Animation curved = line;
    curved.channels[0][0].front = {true, 2.0 / 3, 1.2};
    curved.channels[0][1].back = {true, -2.0 / 3, 0};
    check(about(smooth(curved, 0.5), 7.25) && about(at(curved, 0.5), 7.25),
          "enabled handles bend the value along the cubic Bezier curve through them");
    Animation off = curved;
    off.channels[0][0].front.enabled = false;
    off.channels[0][1].back.enabled = false;
    check(about(smooth(off, 0.5), 5), "a disabled handle bends nothing");
    // Level handles reaching halfway; under 2 at a quarter, where handles one frame long give 2.25.
    Animation eased = line;
    eased.channels[0][0].front = {true, 1, 0};
    eased.channels[0][1].back = {true, -1, 0};
    check(about(smooth(eased, 0.5), 5) && smooth(eased, 0.25) < 2 && about(smooth(eased, 0.25) + smooth(eased, 0.75), 10),
          "level handles ease the value in and out, evenly about the middle");
    Animation wide = line;
    wide.channels[0][0].front = {true, 100, 0};
    wide.channels[0][1].back = {true, -100, 0};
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
    //       reader that drops long handles altogether (a straight line for both) from passing. In
    //       halves of the 10-frame gap: x 6 is 30 frames, cut to x 2, the whole gap.
    // CONTROL: reach() shortening x only, y kept -> "FAIL: a handle three times the gap reads as the
    //       same handle cut short at the other keyframe".
    Animation tall = line;
    tall.channels[0][0].front = {true, 6, 3.6};
    Animation cut = line;
    cut.channels[0][0].front = {true, 2, 1.2};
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
    onLine.channels[0][0].front = {true, 0.4, 0.4};
    onLine.channels[0][1].back = {true, -1.6, -1.6};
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
    //       value"; playbackOf() always playing (T60a) -> "FAIL: an animation that starts paused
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
    // CONTROL: framesPassed()'s `at + (n + 1) / fps <= seconds` case removed -> "FAIL: at the moment
    //       nextChange() names, a stepped value is the next frame's (fps 24, 30, 49)"; playhead()
    //       following the time whatever the timing (T60a) -> "FAIL: between two frames of its animation a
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
    // CONTROL: playhead()'s `seconds >= last` made `>` -> "FAIL: an animation that plays once
    //       ends exactly at length / fps, on its last frame (fps 49, length 1)"; playhead() not capping
    //       its next moment at the end -> "FAIL: an animation whose length is not a whole frame ends at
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
    // CONTROL: playhead()'s stepped `moving` made true (T60a) -> "FAIL: a stepped loop whose length divides one frame
    //       (1, 0.5, 0.25) stays on its first frame and is due nothing"; made false for every
    //       stepped loop -> "FAIL: a stepped loop of length 2 or 0.3 still moves"; its Stepped test removed ->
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

    // CONTROL: playhead() naming the frame after the next -> "FAIL: a playing animation's next change
    //       is its next frame, on its own fps"; playhead() never stopping a play-once animation ->
    //       "FAIL: an animation that plays once changes last at its length"; playhead() not answering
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

// GOAL: notDrawn() lists neither a sound script nor a media script on a field whose script is run, as both are heard and
//       told; a sound script on a field scripts have no name for, which is not run, is listed as a script and as sound-reactive.
// CONTROL (control_batch.sh, we_render_cpu --phase musicAndSound, backend/daemon/we_compat/scene.cpp notDrawn(), T62a,
//       each held): scripted() listening whatever `unseen`, and unrun() not calling listens() -> "FAIL: a sound script that
//       is not run is listed, and one that is run and a media script are not".
void musicAndSound()
{
    auto scene = sceneOf(kPlainGeneral, R"(
        {"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": {"script": "const b = engine.registerAudioBuffers(32);", "value": "20 20"},
         "alpha": {"script": "const a = engine.registerAudioBuffers(16);", "value": 1}},
        {"id": 2, "image": "models/white.json", "size": "20 20",
         "origin": {"script": "export function mediaPropertiesChanged(event) {}", "value": "50 25 0"}})");
    check(scene.has_value(), "a scene with a sound and a media script loads");
    if (!scene) return;
    const std::string want = "script 1 size\nsound-reactive 1 size\n";
    check(listText(notDrawn(*scene)) == want, "a sound script that is not run is listed, and one that is run and a media script are not");
    if (listText(notDrawn(*scene)) != want) std::fprintf(stderr, "  got:\n%s", listText(notDrawn(*scene)).c_str());
    check(partlySupported(notDrawn(*scene)) == "partly supported, not drawn yet: scripted parts, sound-reactive parts",
          "the sentence names the sound-reactive parts");

    // GOAL (P4.646): a music script on a field whose scripts are not run is the music player's, and no other scripted part beside it.
    // CONTROL: control_batch.sh 2026-12-24 (T76a), we_render_cpu --phase musicAndSound, backend/daemon/we_compat/scene.cpp notDrawn(), each
    //       restored green: the music not listed (o_media), the script not marked as its (o_mark) -> "FAIL: a music script that is not run is the music player".
    const auto player = sceneOf(kPlainGeneral, R"({"id": 1, "image": "models/white.json", "size": {"script": "export function mediaPropertiesChanged(event) {}", "value": "20 20"}})");
    check(player && partlySupported(notDrawn(*player)) == "partly supported, not drawn yet: the music player", "a music script that is not run is the music player");

    // GOAL: a layer's AUDIOPROCESSING switch, which is drawn, lists nothing, and a $media... system texture on its material
    //       that is no album picture lists it as media, and the album pictures list nothing.
    // WHY-THIS-SHAPE: the material is edited in memory after loading, since the reader keeps a switch's
    //       spelling as written and the rule under test is notDrawn()'s, not the reader's. The plain
    //       layer is checked first to list neither, so the later lines are not true of any layer.
    // CONTROL: control_run.sh, we_render_cpu --phase musicAndSound, backend/daemon/we_compat/scene.cpp
    //       notDrawn(): audioOf() also given the layer's own material's switches (T62a, held) -> "FAIL: a layer's sound
    //       switch, which is drawn, lists nothing"; kMediaTexturePrefix made "$music" -> "FAIL: a \$media system
    //       texture lists the layer as media" (the last re-run T36a, held);
    //       musicTexture() not asking for albumPictureOf() (d_album, T60a, again T76a) -> "FAIL: the album pictures, which are drawn,
    //       list nothing".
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
    check(listText(notDrawn(*plain)).empty(), "a layer's sound switch, which is drawn, lists nothing");
    pass.combos.clear();
    pass.userTextures = {std::monostate{}, SystemTexture{"$mediaLyrics"}};
    check(listText(notDrawn(*plain)) == "media 7 $mediaLyrics\n", "a $media system texture lists the layer as media");
    pass.userTextures = {SystemTexture{"$mediaPreviousThumbnail"}, SystemTexture{"$mediaThumbnail"}};
    check(listText(notDrawn(*plain)).empty(), "the album pictures, which are drawn, list nothing");

    // GOAL (P4.263): an effect's material is read for what is not drawn as the layer's own is: its
    //       scripted constant and its $media texture list the layer, its sound switch, which is drawn, does not.
    // WHY-THIS-SHAPE: the layer's own material is plain, so every line can only come from the effect's
    //       material, read through readScene() from the effect file.
    // CONTROL (control_batch.sh, we_render_cpu --phase musicAndSound, T36a, restored green):
    //       backend/daemon/we_compat/scene.cpp notDrawn(): the read effect's material loop run over no
    //       passes -> the line below; kMediaTexturePrefix made "$music" (T36a) -> "FAIL: an
    //       effect material's script and media texture are listed under its layer"; audioOf() also given the read
    //       effect material's switches (T62a, held) -> the same line.
    Files effectParts = {{"effects/m/effect.json", R"({"passes": [{"material": "materials/effects/m.json"}]})"},
                         {"materials/effects/m.json",
                          R"({"passes": [{"shader": "plain", "constantshadervalues": {"speed": {"script": "s", "value": 1}},
                                          "usertextures": [{"name": "$mediaLyrics"}], "combos": {"AUDIOPROCESSING": 1}}]})"}};
    std::string why;
    auto withEffect = sceneOf(kPlainGeneral, R"({"id": 3, "image": "models/white.json", "size": "20 20",
                                                 "effects": [{"file": "effects/m/effect.json"}]})", &why, effectParts);
    check(withEffect.has_value(), "a scene whose layer has an effect with a scripted, media and sound material loads");
    if (!withEffect) {
        std::fprintf(stderr, "  %s\n", why.c_str());
        return;
    }
    const std::string wantEffect = "script 3 effect constant speed\nmedia 3 $mediaLyrics\n";
    check(listText(notDrawn(*withEffect)) == wantEffect,
          "an effect material's script and media texture are listed under its layer");
    if (listText(notDrawn(*withEffect)) != wantEffect) std::fprintf(stderr, "  got:\n%s", listText(notDrawn(*withEffect)).c_str());

    // GOAL (P4.485): an effect that is not drawn, whose layer switches its sound on in lower case, lists the layer as
    //       sound-reactive, as the renderer would read the switch in any letter case (addCombos).
    // WHY-THIS-SHAPE: the effect file is missing, so the effect is not read and only the layer's own switches are left to
    //       list; an exact-case find would miss "audioprocessing", which is the case this restores.
    // CONTROL (control_batch.sh, T62a, held): backend/daemon/we_compat/scene.cpp audioOf()'s addCombos() replaced by the
    //       written switches as they are -> "FAIL: a lower-case audioprocessing switch on an effect not drawn lists...".
    auto unread = sceneOf(kPlainGeneral, R"({"id": 4, "image": "models/white.json", "size": "20 20",
                                             "effects": [{"file": "effects/gone/effect.json", "passes": [{"combos": {"audioprocessing": 1}}]}]})",
                          &why);
    check(unread.has_value(), "a scene whose layer has an effect not drawn loads");
    if (!unread) {
        std::fprintf(stderr, "  %s\n", why.c_str());
        return;
    }
    const std::string unreadList = listText(notDrawn(*unread));
    check(unreadList.contains("sound-reactive 4 AUDIOPROCESSING\n"),
          ("a lower-case audioprocessing switch on an effect not drawn lists the layer as sound-reactive: " + unreadList).c_str());
}

// GOAL (P4.151-P4.159): an animation outside the reader's limits (fps 0.001 to 1000, length and
//       keyframes within 1e9 frames) is ignored, not refused: the field reads its written value at
//       every time and setting, the binding written beside it and whatever is written inside it do
//       not apply, a binding written outside it does; the limits themselves are kept; a malformed
//       binding or animation still refuses; and notDrawn() lists each such field once, as "field:
//       reason", a shared material's constant for each layer that uses it.
// WHY-THIS-SHAPE: read through readScene() from scene.json text, since the rule is the reader's; the
//       written value (0.5) differs from the animation's first keyframe (0.2) and from both setting
//       values (0.1, 0.9), so each wrong source reads a different number. Lists are compared whole,
//       as text, because an entry in the wrong place or twice is what could be wrong.
// CONTROL (control_run.sh, we_render_cpu --phase ignoredAnimations,
//       backend/daemon/we_compat/scene.cpp): see each block. Re-run T40a, as readLayer(), readField() and
//       notDrawn() changed for text layers, and held: the break refusing an animation out of range; the
//       binding kept beside one; what is inside one not made Fixed, and what is outside made so; a malformed
//       one taken as ignored; and notDrawn()'s four. Not re-run, their lines untouched: the limits, the
//       reasons, the malformed binding, fps 0 and the early answer.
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
    //       animation is ignored, as field: reason"; a shared
    //       material's listed for its first layer alone (i_once), or for that one twice (i_twice) (T76a, 2026-12-24)
    //       -> "FAIL: a material constant's ignored animation is listed once for each of three layers ..."; readLayer() keeping the binding
    //       beside an ignored animation -> "FAIL: bloom written off, bound, with an ignored animation
    //       is not listed as bloom".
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
                                             "animation 7 visible: {0}\nanimation 7 size: {0}\nanimation 7 alpha: {2}\n"
                                             "animation 7 color: {0}\nanimation 7 brightness: {0}\n"
                                             "animation 7 constant speed: {0}\nanimation 8 constant speed: {0}\nanimation 9 constant speed: {0}\n",
                                             kFpsReason, kLengthReason, kFrameReason);
        check(listText(list) == want,
              "notDrawn() lists one animation entry per field whose animation is ignored, as field: reason");
        if (listText(list) != want) std::fprintf(stderr, "  got:\n%s", listText(list).c_str());
        std::vector<std::int64_t> constants;
        for (const NotDrawn& item : list) if (item.what.starts_with("constant ")) constants.push_back(item.object.value_or(-1));
        check(constants == std::vector<std::int64_t>{7, 8, 9},
              "a material constant's ignored animation is listed once for each of three layers over two models that share the material");
        check(!lists(list, Kind::Bloom) && !lists(list, Kind::Hdr) && listText(list).find("animation - bloom: ") != std::string::npos,
              "bloom written off, bound, with an ignored animation is not listed as bloom");
        const std::string sentence = partlySupported(list);
        const char* wantSentence = "partly supported: some animations are left out";
        check(sentence == wantSentence, "the sentence for a real list names its ignored animations");
        if (sentence != wantSentence) std::fprintf(stderr, "  got: %s\n", sentence.c_str());
    }

    const auto others = [&](bool withAnimations) {
        const auto maybe = [&](const char* value) { return withAnimations ? animated(bad, value) : std::string(value); };
        // Beside each of the three scripts: none may take the other's entry out.
        const std::string beside = withAnimations ? R"("animation": )" + bad + ", " : std::string();
        return sceneOf(R"("bloom": true, "clearcolor": )" + maybe(R"("0.1 0.2 0.3")"),
                       R"({"id": 7, "image": "models/white.json", "origin": "50 25 0", "alpha": {"script": "registerAudioBuffers", )" + beside +
                           R"("value": 0.5}, "size": {"script": "s", )" + beside + R"("value": "20 20"}},
                          {"id": 8, "image": "models/white.json", "visible": {"script": "mediaStatusChanged", )" + beside +
                           R"("value": true}, "color": )" +
                           maybe(R"("1 1 1")") + "}");
    };
    const auto plain = others(false);
    const auto with = others(true);
    check(plain && with, "the same scene with and without ignored animations loads");
    if (plain && with) {
        const std::string base = listText(notDrawn(*plain));
        check(base == "bloom - bloom\nscript 7 size\n" && listText(notDrawn(*with), false) == base &&
                  std::ranges::count(notDrawn(*with), Kind::Animation, &NotDrawn::kind) == 5,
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
//       T40b at its current site, the size given to dividedSize(): red on the same line)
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
//       backend/daemon/we_render/scene_renderer.cpp: showNodes() taking every effect as shown (again T81b) ->
//       "FAIL: an effect turned off by its setting leaves the layer as it is"; compile() setting
//       readsTime false -> "FAIL: an effect that uses the clock is due a frame at every moment".
//       apply() returning false -> "FAIL: apply() reports the effect's setting changed" and "... the
//       switch changed". eachSource() not visiting draw constants was NOT red (again 2026-12-30, T89b): apply() reports a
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
// CONTROL (control_batch.sh, we_render --phase effectFailure, T36a, re-run T40b; each restored green), in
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
//       adds nothing to it; a scene whose canvases are past the limit on their own is refused.
// CONTROL (control_batch.sh, we_render --phase effectCanvases, T81b; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: layOut() placing each layer's canvases after those of
//       the layers before it -> "FAIL: a second, smaller layer with effects
//       takes no canvas memory of its own"; budget() refusing nothing -> "FAIL: a scene whose
//       canvases are past the limit is refused with both figures".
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
        // Two 8192 x 8192 pictures are 512 MiB, past the 384 MiB limit whatever the textures take.
        std::string refused;
        try {
            if (!live(sceneJson(effectLayer(effect, 1, "50 25 0", "8192 8192")), files, {}, kComposeAssets)) return;
        } catch (const wallpaperx::WallpaperContentError& e) {
            refused = e.what();
        }
        check(refused.starts_with("this scene needs 512.") && refused.ends_with("graphics card is 384.0 MiB"),
              ("a scene whose canvases are past the limit is refused with both figures: " + refused).c_str());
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
    // CONTROL (control_batch.sh, we_render --phase keptCanvas, T40b, restored green):
    //       backend/daemon/we_render/scene_renderer.cpp keptCanvasBytes(): `2 *` made `1 *` -> "FAIL: a kept
    //       target's two pictures are counted as its memory".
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
    // CONTROL: the "shows" line has none of its own (eachSource() not visiting constants was NOT red, again 2026-12-30, T89b);
    //       the "changed back" line is controlled by the drawnInto() break above.
    check(scene->renderer->apply(std::array{setting("trailtint", Setting::Type::Color, Setting::Rgb{0, 0, 0})}),
          "apply() reports the trail's tint changed");
    const Frame dark = scene->again();
    checkPixel(dark, 80, 40, {0, 0, 0, 255}, "a setting change on a paused kept-canvas scene shows");
    scene->renderer->apply(std::array{setting("trailtint", Setting::Type::Color, Setting::Rgb{1, 1, 1})});
    const Frame back = scene->again();
    check(back.bgra == t2.bgra, "a setting changed and changed back on a paused scene draws no step");
}

// Red: slot 0's width over 1023, green its height, blue one less the picture's blue times
// g_TextureReductionScale.
constexpr const char* kMeasureWide = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Texture0Resolution;
uniform float g_TextureReductionScale;
varying vec2 v_TexCoord;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord);
    gl_FragColor = vec4(g_Texture0Resolution.xy / 1023.0, (1.0 - c.b) * g_TextureReductionScale, 1.0);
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

// GOAL (P4.277, but for an effect's canvas of a third of the layer or less, which blurredLine holds by what it draws):
//       a layer's effect canvases are made at the size it covers on the target, not its own: a 640 x
// 320 layer covering 160 x 80 pixels gets canvases a sixteenth of its own area once that view is kept,
// prepare() alone never shrinking them; prepare() for a Free-mode zoom that makes it cover more grows
// them before any keep(), four steps (a quarter of a doubling) past it, and keep() alone never grows
// them; keeping Cover again shrinks them only when they were made for more than twice what it asks; a
// view with the scene wholly off its target asks nothing. The effect's shader is told the layer's own
// size all the same, through g_Texture0Resolution, with g_TextureReductionScale 1, and the picture is
// laid where it was, also after the kept view's sets were rewritten for remade canvases.
// WHY-THIS-SHAPE: the shader writes the sizes it is given into the pixel, so a size reported as the
//       smaller canvas's (160, 80) reads 40 and 20 rather than 160 and 80, and a reduction scale of 0
//       (no default in the shader) blanks the blue; canvasBytes() is read between the steps, as the
//       block is what the change is meant to shrink. Cover asks 2 target pixels a scene unit, step 16;
//       a zoom of 2 asks step 32 and is made for 36, which a zoom of 2.35 (step 35.7, rounded up to 36)
//       fits and Cover's 16 is past a doubling under; a zoom of 1.65 (27.6, so 28) is made for 32,
//       exactly a doubling over Cover, the edge the shrink must not cross; a zoom of 4 is past it.
// CONTROL (control_batch.sh, we_render --phase canvasFootprint, T37a, re-run T40b, those of "told the
//       layer's own size" T40c; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: canvasExtent() ignoring the scale -> "FAIL: a
//       layer covering a quarter ..."; prepare() fitting (shrinking) instead of growCanvases() -> "FAIL:
//       prepare() leaves canvases made for more ..."; prepare()'s growth skipped -> "FAIL: prepare() for
//       a Free-mode zoom of 2 ..."; keep() fitting to any other need -> "FAIL: keep() alone leaves ...";
//       kGrowHeadroom 0 -> "FAIL: a zoom of 2.35 ..."; keep() counting a view asking nothing as the
//       least -> "FAIL: a view with the scene wholly off ..."; shrink past two doublings -> "FAIL: Cover
//       shown after a zoom of 2 ..."; `>=` a doubling -> "FAIL: ... zoom of 1.65 ..."; shrinks of more
//       than two doublings skipped -> "FAIL: ... zoom of 4 ..."; g_TextureReductionScale 0, or the
//       canvas slot's resolution() giving the made size or the screen's -> "FAIL: ... told the layer's own size";
//       remake() writing the new sets before the canvases are exchanged, so that they name the old ones ->
//       "FAIL: the effect draws the same after ..." and both lines of the first frame, in software and on the
//       card (T90c); remake() not calling writeSets() -> the same on the card only: the software driver ends
//       the process with signal 11 on sets never written, before any line. Re-run T64a on the
//       exact-size scales, each red with its line and restored green: kGrowHeadroom 0; keep()'s shrink at
//       `>=` twice the need, at more than four times it, and to any need it was not made for. keep() never
//       shrinking is NOT a control for "Cover shown after a zoom of 2": Cover itself then stays unshrunk.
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

// The width and height g_TexelSize is one texel of, over 1023, as red and green; slot 0's blue.
constexpr const char* kTexelFirst = R"(
uniform sampler2D g_Texture0;
uniform vec2 g_TexelSize;
varying vec2 v_TexCoord;
void main() { gl_FragColor = vec4(1.0 / (g_TexelSize * 1023.0), texSample2D(g_Texture0, v_TexCoord).b, 1.0); }
)";

// The same in its right half, and slot 0's colour -- what the pass before was told -- in its left.
constexpr const char* kTexelSecond = R"(
uniform sampler2D g_Texture0;
uniform vec2 g_TexelSize;
varying vec2 v_TexCoord;
void main() {
    vec4 before = texSample2D(g_Texture0, v_TexCoord);
    vec2 told = 1.0 / (g_TexelSize * 1023.0);
    gl_FragColor = vec4(mix(before.rg, told, step(0.5, v_TexCoord.x)), before.b, 1.0);
}
)";

// Beside the other glow fixtures below.
Files texelGlowAssets();
std::string glowScene(const std::string& general);

// GOAL (P4.331): g_TexelSize is one texel of the screen the scene is drawn on in every pass, whatever slot 0
//       holds and whatever the pass draws into: an effect's pass over its layer's picture, one over a smaller
//       target, a layer's own pass over a texture, a glow pass over the frame and one over a glow picture;
//       where the scene covers part of the screen, of that part.
// WHY-THIS-SHAPE: on the 200 x 100 target the other phases share, the screen has the layer's own 2:1 shape;
//       here it is 300 x 100 against a layer of 640 x 320 (covering 240 x 120), a target of 160 x 80 and a
//       texture of 2 x 2, so each of those sizes, and any of square texels, reads as another colour. Blue is
//       slot 0's, so a pass that read something else than it names shows too. Zoomed out to 0.4, not a half:
//       there the part covered, 150 x 75, reads within the tolerance of the 160 x 80 target.
// CONTROL: control_batch.sh, we_render --phase screenTexel, backend/daemon/we_render/scene_renderer.cpp
//       fillUniforms(), Role::TexelSize (T40c, NVIDIA with validation, each restored green), the FAIL line its
//       check's own text: slot 0's resolution() -> every line of the layers, none of the glow's; the whole
//       target's size -> the three where the scene covers part; the width for both -> all eight; the layer's
//       shape for a canvas -> "... reading the layer's picture" and "... a smaller target"; four texels where a
//       glow pass reads the frame, then where it reads a glow picture -> that line alone. effectsDrawn()
//       answering 0 -> "the effect reading g_TexelSize builds".
void screenTexel()
{
    Files files = effectFiles("texel", R"({"material": "materials/effects/texelfirst.json", "target": "small"},
                                          {"material": "materials/effects/texelsecond.json", "bind": [{"name": "small", "index": 0}]})",
                              R"({"name": "small", "scale": 4})", {{"texelfirst", kTexelFirst}, {"texelsecond", kTexelSecond}});
    addLayerKind(files, "texellayer", R"("shader": "effects/texelfirst", "blending": "normal", "textures": ["quadrants"])");
    {
        auto scene = live(sceneJson(bigLayer(R"({"file": "effects/texel/effect.json"})") +
                                    R"(, {"id": 2, "image": "models/texellayer.json", "origin": "50 25 0", "size": "10 10"})"),
                          files, {}, kComposeAssets, std::nullopt, 300, 100);
        if (!scene) return;
        checkCount(int(scene->renderer->effectsDrawn()), 1, "the effect reading g_TexelSize builds");
        // 300 and 100 over 1023, as bytes. Three pixels a unit: the layer lies on x 30..270, its own pass's on 135..165.
        const Frame whole = scene->at(0);
        checkPixel(whole, 60, 30, {75, 25, 0, 255}, "g_TexelSize is one screen texel in a pass reading the layer's picture");
        checkPixel(whole, 240, 70, {75, 25, 255, 255}, "g_TexelSize is one screen texel in a pass reading a smaller target");
        checkPixel(whole, 158, 58, {75, 25, 255, 255}, "g_TexelSize is one screen texel in a layer's own pass, reading a texture");
        // The scene then covers 120 x 60.
        scene->renderer->place(Placement{PositionMode::Free, 0.4, 0, 0});
        const Frame part = scene->again();
        checkPixel(part, 115, 38, {30, 15, 0, 255}, "where the scene covers part of the screen, g_TexelSize is one texel of that part");
        checkPixel(part, 185, 62, {30, 15, 255, 255}, "... in a pass reading a smaller target too");
        checkPixel(part, 153, 53, {30, 15, 255, 255}, "... in a layer's own pass too");
    }
    addLayerKind(files, "greylayer", R"("shader": "plain", "blending": "translucent", "textures": ["grey"])");
    auto glow = live(glowScene(R"(, "bloom": true)"), files, {}, joined({kComposeAssets, texelGlowAssets()}), std::nullopt, 300, 100);
    if (!glow) return;
    // Blue is the frame's: the grey layer's on the left, the clear colour's on the right.
    const Frame glowing = glow->at(0);
    checkPixel(glowing, 60, 50, {75, 25, 128, 255}, "g_TexelSize is one screen texel in a glow pass reading the frame");
    checkPixel(glowing, 240, 50, {75, 25, 77, 255}, "g_TexelSize is one screen texel in a glow pass reading a glow picture");
}

// GOAL: a target an effect keeps stays at its layer's own size while the other canvases are made
// smaller and larger, and its picture carries on through both: each new scene time still adds one
// fifth of alpha.
// WHY-THIS-SHAPE: a kept target made anew starts transparent, so the step after the change would read
//       51 rather than 102 or 153; the other canvases' block is read to show a remake happened.
// CONTROL (control_batch.sh, we_render --phase keptCanvasResize, T40b; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: canvasExtent() ignoring the scale -> "FAIL: the
//       canvases not kept are made smaller, then larger"; kept canvases sized like the others
//       (canvasExtent()'s and sizeShared()'s kept tests removed) -> "FAIL: a kept target's picture
//       carries on ..." and "FAIL: the kept target stays at its layer's own size"; keptCanvasBytes()
//       counting one picture for each -> the latter.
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
    // CONTROL (control_batch.sh, we_render --phase deferredFree, T40b, restored green):
    //       backend/daemon/we_render/scene_renderer.cpp freeRetired(), which dropRetired() ends with, freeing
    //       nothing -> "FAIL: keep() returns with no old canvas block held". keep()'s dropRetired() calls
    //       removed alone were NOT red (T37a): on NVIDIA the frames had finished, so remake()'s own
    //       freeRetired() freed the blocks before keep() returned.
    check(heldAfterKeep == 0, "keep() returns with no old canvas block held");
    // Not gated on heldBeforeKeep: a remake that frees at once never holds a block, so that count is
    // itself what the break below zeroes.
    if (heldBeforeKeep == 0) {
        std::printf("we_render_test: deferredFree: no growth found a frame still pending; keep()'s shrinks may still remake under one\n");
    }
    if (g->device.validationLayerActive()) {
        // CONTROL (control_batch.sh, we_render --phase deferredFree, T40b, restored green):
        //       backend/daemon/we_render/scene_renderer.cpp remake(): pending frames no longer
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
// CONTROL (control_batch.sh, --phase offScreenFirst; each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp, T46a, firstScale()'s scale of a scene off its target,
//       kLeastScale, made kMostScale -> "FAIL: on a 64 x 24 screen ... alike"; made the budgeted scale ->
//       "FAIL: a scene built wholly off its 200 x 100 screen ..."; T40b, prepare()'s growCanvases() call
//       removed -> "FAIL: the first prepare() with the scene moved into view ...".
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
//       nothing; (c) draws at zoom 3 what a renderer built at zoom 3 draws; (d) once the drag has settled
//       (fitExactly()), has the canvas block a build at 0.5 has.
// WHY-THIS-SHAPE: the counts follow the step rule (scene_renderer.cpp): growth to ceil(16 log2(2 zoom))
//       + 4 sixteenths of a doubling, shrink to the exact need once made for more than twice it, the
//       layer's scale floored at 64 / 320 = 0.2. A remake is counted from images created (an interposed
//       vkCreateImage), not from canvasBytes(), which padding can leave equal across two sizes. Waits are
//       counted at the interposed vkWaitForFences, not timed: a wall-clock bound would grade the machine's
//       load. keep() on a remake step waits for frames drawn with the old block by contract (P4.283), so
//       those waits are printed. The drag alone ends larger than 0.5 asks (its last shrink was for a
//       larger need, under a doubling over 0.5's), so (d) needs the settle's fitExactly() to pass.
// CONTROL: each check below names its break in backend/daemon/we_render/scene_renderer.cpp; all run
//       through control_batch.sh, --phase zoomDrag, T38a, re-run T40b, each restored green.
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
    std::uint64_t unsettled = 0;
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
        unsettled = renderer.canvasBytes();
        renderer.fitExactly();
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
    // CONTROL: kGrowHeadroom 0 -> "FAIL: a zoom dragged 0.5 -> 3 remakes ..." (re-run T64a, red, restored green).
    check(grows <= 7, "a zoom dragged 0.5 -> 3 remakes the canvases at most 7 times");
    // CONTROL: keep()'s shrink taken past 4 steps instead of 16 -> "FAIL: ... back to 0.5 remakes ..." (7 down);
    //       re-run T64a as past 2^(1/4) of the need instead of twice it, red, restored green.
    check(shrinks <= 2, "a zoom dragged 3 -> back to 0.5 remakes the canvases at most 2 times");
    // CONTROL: prepare() starting with m_device.waitForSubmissions() -> "FAIL: prepare() never waits ..."
    //       (161 waits): red only where the last step's frame is still pending, which one just submitted is.
    check(prepareWaits == 0, "prepare() never waits for the GPU during a zoom drag");
    // CONTROL: keep() starting with m_device.waitForSubmissions() -> "FAIL: keep() on a step that remade
    //       nothing ..." (156 waits).
    check(quietKeepWaits == 0, "keep() on a step that remade nothing never waits for the GPU");

    const auto direct = builtAt(files, 3.0);
    const auto endState = builtAt(files, 0.5);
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
                "block %llu bytes when the drag stopped, %llu settled, a build at 0.5's %llu\n",
                differing, worst, (unsigned long long)unsettled, (unsigned long long)after, (unsigned long long)endState->second);
    // At zoom 3 the quadrants' edges cross the target through its middle: 100 rows and 200 columns.
    // Two pixels per crossing allow the canvases' differing sizes to put an edge a pixel apart; canvases
    // left at 0.5's 128 x 64 are stretched 3.75 times and blur each edge over about 7 pixels.
    // CONTROL: prepare()'s growCanvases() call removed -> "FAIL: at zoom 3 the dragged renderer draws
    //       ..." (1184 pixels, worst 118; 200, worst 18, restored).
    check(differing <= 600, "at zoom 3 the dragged renderer draws what a renderer built at zoom 3 draws");
    // Bytes, so padding can hide a size change of a few pixels: a break must move the block a step.
    // CONTROL (control_batch.sh, --phase zoomDrag, T64a, restored green): backend/daemon/we_render/scene_renderer.cpp
    //       fitExactly() returning false at once -> "FAIL: after the drag back to 0.5 settles ...".
    check(after == endState->second, "after the drag back to 0.5 settles the canvas block is what a build at 0.5 makes");
}

// The layer bigLayer() places, with a texture of 208 x 104 texels of noise: at a Free zoom of 1.3 on the
// 200 x 100 target it covers 208 x 104 pixels from (-4, -2), one texel a pixel.
std::string noiseLayer(const std::string& effects)
{
    return std::format(R"({{"id": 1, "image": "models/noise.json", "origin": "50 25 0", "size": "640 320",
                           "scale": "0.125 0.125 1", "effects": [{}]}})",
                       effects);
}

Files noiseFiles()
{
    std::vector<std::uint8_t> texels = noise(208 * 104 * 4, 7);
    for (std::size_t i = 3; i < texels.size(); i += 4) texels[i] = 255;
    Files files = {{"materials/noise.tex", rawTexture(0, 0, 208, 104, 1, texels)}};
    addLayerKind(files, "noise", R"("shader": "plain", "blending": "translucent", "textures": ["noise"])");
    return joined({files, effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}})});
}

constexpr const char* kInvertEffect = R"({"file": "effects/invert/effect.json"})";

// The canvases made since `from` in g_attachmentsMade.
std::vector<std::array<std::uint32_t, 2>> madeSince(std::size_t from)
{
    return {g_attachmentsMade.begin() + std::ptrdiff_t(std::min(from, g_attachmentsMade.size())), g_attachmentsMade.end()};
}

// GOAL: once a zoom has settled (fitExactly()), an effect layer is drawn as sharp as the same layer without
//       the effect: every pixel of the inverted layer is 255 less the plain layer's; and while the ask keeps
//       changing, the time the settle counts from moves with each change and not with a keep() of the same.
// WHY-THIS-SHAPE: noise, one texel a pixel, so a canvas of any other size than the covered 208 x 104 resamples
//       every pixel; a flat-coloured layer would differ only at its edges. The same frame before the fit
//       (canvases grown by prepare() with headroom) must differ, or the comparison could not tell sizes
//       apart and is reported as a harness failure. The settle itself is the daemon's 300 ms wait, timed
//       there; here only that unfittedSince() restarts on a new ask, which that wait is counted from.
// CONTROL (control_batch.sh, --phase exactFit, T64a, each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: fitExactly() fitting 5% over the ask -> "FAIL: after
//       the zoom settles ..."; keep() no longer setting m_resizedAt -> "FAIL: a new ask restarts ...".
void exactFit()
{
    if (gpu() == nullptr) return;
    const Files files = noiseFiles();
    const Placement zoomed{PositionMode::Free, 1.3, 0, 0};
    std::optional<Frame> plain;
    {
        auto scene = live(sceneJson(noiseLayer("")), files, {}, kComposeAssets, SceneRenderer::FirstTarget{200, 100, zoomed, {{200, 100}}});
        if (!scene) return;
        scene->renderer->place(zoomed);
        plain = scene->again();
    }
    auto scene = live(sceneJson(noiseLayer(kInvertEffect)), files, {}, kComposeAssets, SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}}});
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    renderer.place(zoomed);
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const SceneRenderer::View view = renderer.viewFor(200, 100, zoomed);
    renderer.keep(std::span(&view, 1));
    const Frame grown = scene->again();
    const auto since = renderer.unfittedSince();
    const std::size_t made = g_attachmentsMade.size();
    const bool fitted = renderer.fitExactly();
    const auto canvases = madeSince(made);
    const Frame exact = scene->again();
    const auto differing = [&](const Frame& f) {
        int count = 0;
        for (std::uint32_t y = 0; y < 100; ++y) {
            for (std::uint32_t x = 0; x < 200; ++x) {
                const Rgba a = f.at(x, y);
                const Rgba b = plain->at(x, y);
                count += std::max({std::abs(a.r - (255 - b.r)), std::abs(a.g - (255 - b.g)), std::abs(a.b - (255 - b.b))}) > 3;
            }
        }
        return count;
    };
    const int before = differing(grown);
    const int after = differing(exact);
    std::printf("we_render_test: exactFit: %d of 20000 pixels off the plain layer's inverse with the grown canvases, %d once fitted; "
                "fitted to %zu canvases of %u x %u\n",
                before, after, canvases.size(), canvases.empty() ? 0u : canvases[0][0], canvases.empty() ? 0u : canvases[0][1]);
    if (before < 1000) {
        harnessFailure("exactFit: the grown canvases draw the noise as the exact ones would, so sharpness cannot be told apart");
        return;
    }
    check(since.has_value() && fitted, "a zoom the canvases were not made for leaves them to fit, and fitExactly() makes them again");
    check(after == 0, "after the zoom settles an effect layer is drawn as sharp as the same layer without the effect");
    check(!renderer.unfittedSince().has_value(), "fitted canvases leave nothing to fit");

    // Restarts on a new ask only.
    const SceneRenderer::View further = renderer.viewFor(200, 100, Placement{PositionMode::Free, 1.32, 0, 0});
    renderer.keep(std::span(&further, 1));
    const auto first = renderer.unfittedSince();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    renderer.keep(std::span(&further, 1));
    const auto same = renderer.unfittedSince();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const SceneRenderer::View again = renderer.viewFor(200, 100, Placement{PositionMode::Free, 1.34, 0, 0});
    renderer.keep(std::span(&again, 1));
    const auto moved = renderer.unfittedSince();
    check(first && same && *same == *first, "keeping the same ask again leaves when the size last changed");
    check(first && moved && *moved > *first, "a new ask restarts the wait before the canvases are fitted");
}

// Two scenes that share their canvases' memory, as the daemon's do, and each alone.
struct SharedStep {
    double seconds;
    double zoom;
};
struct SharedScene {
    std::optional<SceneFiles> files;
    std::optional<SceneRenderer> renderer;
    const OffscreenTarget* target = nullptr;
    int slot;

    SharedScene(const std::string& scene, const Files& extra, int slot, std::shared_ptr<wallpaperx::we::SceneSharing> sharing) : slot(slot)
    {
        Gpu* g = gpu();
        const auto read = fixtureScene(files, scene, extra, kComposeAssets);
        if (!read) return;
        wallpaperx::we::SceneMemory memory{kLiveLimit, wallpaperx::TextureResolution::Automatic};
        memory.sharing = std::move(sharing);
        renderer.emplace(g->device, *read, *files, *g->compiler, std::span<const Setting>{}, SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}}},
                         wallpaperx::GiveWay::inPlace(), memory);
        target = &g->targets.create(slot, 200, 100);
    }
    ~SharedScene()
    {
        renderer.reset();
        if (target != nullptr) gpu()->targets.destroy(slot);
    }
    // Submitted and not waited for.
    void draw(const SharedStep& step)
    {
        const Placement placement = step.zoom == 1 ? Placement{} : Placement{PositionMode::Free, step.zoom, 0, 0};
        renderer->place(placement);
        renderer->setTime(step.seconds);
        renderer->prepare(200, 100, CanvasShortfall::Throw);
        gpu()->targets.render(*renderer, *target);
        const SceneRenderer::View view = renderer->viewFor(200, 100, placement);
        renderer->keep(std::span(&view, 1));
    }
    Frame read() { return {200, 100, wallpaperx::testing::reclaimAndReadback(gpu()->device, gpu()->targets, *target)}; }
};

// GOAL (P4.761): two scenes with effects drawn in turns on shared canvas memory each look as they do alone, also while one grows,
//       shrinks, is closed and comes again.
// WHY-THIS-SHAPE: the whole frame against the scene drawn alone. Both have an effect that adds to a target begun empty, which a leftover would
//       make brighter; a scene whose every canvas is drawn over would hide it. The kept target must go on counting through the moves. The
//       growing scene's canvases pass 16 MB, under which no block is left for a smaller one. Neither frame is waited for before the other.
// CONTROL: control_batch.sh 2027-01-01 (T90b), we_render_lavapipe, --phase sharedCanvases, each alone, restored green;
//       backend/daemon/we_render/scene_renderer.cpp: canvasPass() loading what shared memory holds -> "FAIL: a steady scene that shares its canvases' memory
//       looks as it does alone ..."; remake() making kept canvases anew in a move -> the same as one grows; moveCanvases() doing nothing ->
//       "FAIL: the steady scene's canvases follow ...".
//       Not seen red: record() without the barrier between the two scenes' use of the memory, on neither the card nor software.
// COVERAGE-ASSERT: the frames compared and the moves are counted.
void sharedCanvases()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    // As "trail", but onto a target that is not kept: each frame adds its fifth to an empty one.
    const Files files = joined({trailFiles(), effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                                {{"effects/once/effect.json",
                                  R"({"passes": [{"material": "materials/effects/addfifth.json", "target": "_rt_Once"},
                                                 {"material": "materials/effects/showalpha.json", "bind": [{"name": "_rt_Once", "index": 0}]}],
                                      "fbos": [{"name": "_rt_Once"}]})"}}});
    constexpr const char* kOnce = R"({"file": "effects/once/effect.json"})";
    constexpr const char* kTrail = R"({"file": "effects/trail/effect.json"})";
    // Its first layer covers 320 x 160 pixels, and its own 3200 x 1600 at a zoom of 10: canvases of 41 MB.
    const std::string changing = sceneJson(std::format(R"({{"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "3200 1600",
                                                            "scale": "0.05 0.05 1", "effects": [{}]}}, )", kInvertEffect) +
                                           effectLayer(kOnce, 2, "25 12 0", "40 20") + ", " + effectLayer(kTrail, 3, "75 38 0", "40 20"));
    const std::string steady = sceneJson(effectLayer(kOnce, 1, "50 25 0", "60 30") + ", " + effectLayer(kTrail, 2, "20 10 0", "30 16") + ", " +
                                         effectLayer(kInvertEffect, 3, "80 10 0", "30 16"));
    const std::vector<SharedStep> changes = {{0, 1}, {1, 1}, {2, 10}, {3, 10}, {4, 1}, {5, 1}};
    const std::size_t rounds = 11, closed = changes.size(), again = 8;

    const auto alone = [&](const std::string& scene, const std::vector<SharedStep>& steps) {
        std::vector<Frame> frames;
        SharedScene one(scene, files, 1, nullptr);
        if (!one.renderer) return frames;
        for (const SharedStep& step : steps) {
            one.draw(step);
            frames.push_back(one.read());
        }
        return frames;
    };
    std::vector<SharedStep> steadily;
    for (std::size_t i = 0; i < rounds; ++i) steadily.push_back({double(i), 1});
    const std::vector<Frame> changingAlone = alone(changing, changes), steadyAlone = alone(steady, steadily);
    if (changingAlone.size() != changes.size() || steadyAlone.size() != rounds) return;
    checkPixel(steadyAlone[3], 100, 50, {51, 51, 51, 255}, "a target begun empty holds one fifth in every frame of a scene alone");

    const auto sharing = std::make_shared<wallpaperx::we::SceneSharing>(g->device.memory());
    int moves = 0, compared = 0;
    const auto same = [&](const Frame& got, const Frame& want, const char* which, std::size_t round) {
        int differing = 0;
        for (std::uint32_t y = 0; y < want.height; ++y) {
            for (std::uint32_t x = 0; x < want.width; ++x) differing += !near(got.at(x, y), want.at(x, y), 1);
        }
        ++compared;
        const std::string when = round < 2 ? "at one size" : round < 4 ? "as one grows" : round < closed ? "as one shrinks" : round < again ? "once one is closed" : "as one comes again";
        check(differing == 0, std::format("{} scene that shares its canvases' memory looks as it does alone {}", which, when).c_str());
        if (differing != 0) std::fprintf(stderr, "  round %zu: %d of 20000 pixels differ\n", round, differing);
    };
    {
        std::optional<SharedScene> first(std::in_place, changing, files, 1, sharing);
        SharedScene second(steady, files, 2, sharing);
        for (std::size_t round = 0; round < rounds && second.renderer; ++round) {
            if (round == closed) first.reset();
            if (round == again) first.emplace(changing, files, 1, sharing);
            if (first && !first->renderer) return;
            const std::size_t step = round < closed ? round : round - again;
            // Each after the other in turn, and neither waited for before the next is handed over.
            if (round % 2 != 0) second.draw(steadily[round]);
            if (first) first->draw(changes[step]);
            if (round % 2 == 0) second.draw(steadily[round]);
            if (first) same(first->read(), changingAlone[step], "a changing", round);
            same(second.read(), steadyAlone[round], "a steady", round);
            if (first) moves += first->renderer->moveCanvases();
            moves += second.renderer->moveCanvases();
        }
    }
    std::printf("we_render_test: sharedCanvases: %d frames compared, canvases moved %d times\n", compared, moves);
    checkCount(compared, int(rounds + closed + rounds - again), "every frame of both scenes is compared with the one drawn alone");
    check(moves >= 3, "the steady scene's canvases follow the changing one's as it grows, shrinks and closes");
}

// The texture memory the noise scene takes, read from a build with room to spare.
std::optional<std::uint64_t> noiseTextureBytes(const Files& files)
{
    auto scene = live(sceneJson(noiseLayer(kInvertEffect)), files, {}, kComposeAssets, SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}}});
    if (!scene) return std::nullopt;
    return scene->renderer->textureMemory().held;
}

// GOAL: when the scene's own canvas room is short of what a settled zoom asks, fitExactly() makes the
//       canvases a size that fits the room and is larger on both axes than they were (the zoom asks more),
//       and does not try again for that ask; a keep() of the same ask leaves it held, another ask lifts it.
// WHY-THIS-SHAPE: the room is set from the texture bytes a roomy build reads, plus 2 x 180 x 90 x 4: Cover's
//       160 x 80 fits, zoom 1.3's 208 x 104 does not. The sizes are read from the images created
//       (interposed vkCreateImage), as canvasBytes() is the driver's padded size, not what the room counts.
//       "Not tried again" is unfittedSince() being empty and no image made, since a retry landing on the
//       same size would make none.
// CONTROL (control_batch.sh, --phase fitShortOfRoom, T64a, each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: fitExactly() given four times its room -> "FAIL: short
//       of room ... fits the room" and "... larger than Cover's ..., short of the ask"; unfittedNeed()
//       ignoring a room hold -> "FAIL: a fit short of room is not tried again ...".
void fitShortOfRoom()
{
    if (gpu() == nullptr) return;
    const Files files = noiseFiles();
    const auto textures = noiseTextureBytes(files);
    if (!textures) return;
    constexpr std::uint64_t room = 2ull * 180 * 90 * 4;
    auto scene = live(sceneJson(noiseLayer(kInvertEffect)), files, {}, kComposeAssets, SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}}},
                      200, 100, wallpaperx::we::SceneMemory{*textures + room, wallpaperx::TextureResolution::Automatic});
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    const auto keepAt = [&](double zoom) {
        const SceneRenderer::View view = renderer.viewFor(200, 100, Placement{PositionMode::Free, zoom, 0, 0});
        renderer.keep(std::span(&view, 1));
    };
    keepAt(1.3);
    const std::size_t made = g_attachmentsMade.size();
    const bool fitted = renderer.fitExactly();
    const auto canvases = madeSince(made);
    std::uint64_t bytes = 0;
    bool larger = !canvases.empty();
    for (const auto& [w, h] : canvases) {
        bytes += std::uint64_t(w) * h * 4;
        larger = larger && w > 160 && h > 80 && w < 208 && h < 104;
    }
    std::printf("we_render_test: fitShortOfRoom: %zu canvases made, the first %u x %u, %llu bytes against a room of %llu\n", canvases.size(),
                canvases.empty() ? 0u : canvases[0][0], canvases.empty() ? 0u : canvases[0][1], (unsigned long long)bytes,
                (unsigned long long)room);
    check(fitted && larger, "short of room, the fit makes the canvases larger than Cover's on both axes, short of the ask");
    check(fitted && bytes <= room, "short of room, the fit makes the canvases a size that fits the room");
    const std::size_t afterFit = g_attachmentsMade.size();
    const bool held = !renderer.unfittedSince() && !renderer.fitExactly();
    keepAt(1.3);
    const bool stillHeld = !renderer.unfittedSince() && !renderer.fitExactly();
    check(held && stillHeld && g_attachmentsMade.size() == afterFit, "a fit short of room is not tried again for the same ask");
    keepAt(1.35);
    check(renderer.unfittedSince().has_value(), "a fit short of room is tried again once the ask changes");
}

// GOAL: after a fit fails for lack of GPU memory, no further attempt is made until the asked size changes --
//       not by fitExactly() called again, not after a keep() of the same views (what follows a text refresh),
//       not once memory is there again -- and then one attempt makes them exactly the size asked.
// WHY-THIS-SHAPE: the failure is an interposed vkCreateImage refusing images to be drawn onto with
//       VK_ERROR_OUT_OF_DEVICE_MEMORY, which the renderer classes as a resource limit as it would the
//       driver's; the attempts are those refusals counted, and nothing drawn-onto made once it is lifted. A
//       refusal never reached would leave every "no attempt" check true, so it is a harness failure.
// CONTROL (control_batch.sh, --phase fitOutOfMemory, T64a, each restored green), in
//       backend/daemon/we_render/scene_renderer.cpp: unfittedNeed() ignoring a memory hold -> "FAIL: after a
//       fit runs out of memory, it is not tried again for the same ask" (and the three after it); keep()
//       clearing holds whatever the ask -> "FAIL: ... nor after a keep() of the same views"; keep() not
//       clearing m_fitShortfall AND unfittedNeed() holding for any ask -> "FAIL: once the ask changes ...".
//       Either half alone is not red: each by itself lets a new ask through.
void fitOutOfMemory()
{
    if (gpu() == nullptr) return;
    auto scene = live(sceneJson(noiseLayer(kInvertEffect)), noiseFiles(), {}, kComposeAssets, SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}}});
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    const auto keepAt = [&](double zoom) {
        const SceneRenderer::View view = renderer.viewFor(200, 100, Placement{PositionMode::Free, zoom, 0, 0});
        renderer.keep(std::span(&view, 1));
    };
    struct Lift {
        ~Lift() { g_refuseAttachments = false; }
    } lift;
    keepAt(1.3);
    const std::uint64_t bytes = renderer.canvasBytes();
    g_refuseAttachments = true;
    const int refused0 = g_attachmentsRefused;
    const bool failed = !renderer.fitExactly();
    const int firstAttempt = g_attachmentsRefused - refused0;
    if (firstAttempt == 0) {
        g_refuseAttachments = false;
        harnessFailure("fitOutOfMemory: the fit never asked for an image to draw onto, so no failure was forced");
        return;
    }
    check(failed && renderer.canvasBytes() == bytes, "a fit that runs out of memory leaves the canvases as they were");
    const int refused1 = g_attachmentsRefused;
    const bool none = !renderer.unfittedSince() && !renderer.fitExactly() && g_attachmentsRefused == refused1;
    check(none, "after a fit runs out of memory, it is not tried again for the same ask");
    keepAt(1.3);
    const bool noneAfterKeep = !renderer.unfittedSince() && !renderer.fitExactly() && g_attachmentsRefused == refused1;
    check(noneAfterKeep, "after a fit runs out of memory, it is not tried again nor after a keep() of the same views");
    g_refuseAttachments = false;
    const std::size_t made = g_attachmentsMade.size();
    const bool noneFreed = !renderer.fitExactly() && g_attachmentsMade.size() == made;
    check(noneFreed, "after a fit runs out of memory, it is not tried again when memory is there again but the ask is the same");
    keepAt(1.31);
    const bool retried = renderer.unfittedSince().has_value() && renderer.fitExactly();
    const auto canvases = madeSince(made);
    std::printf("we_render_test: fitOutOfMemory: %d image(s) refused at the first attempt, %d after; then %zu made, the first %u x %u\n",
                firstAttempt, g_attachmentsRefused - refused1, canvases.size(), canvases.empty() ? 0u : canvases[0][0],
                canvases.empty() ? 0u : canvases[0][1]);
    // 1.31 asks 2.62 pixels a unit: 640 x 320 at 0.125 of it, 209.6 x 104.8.
    const bool exact = !canvases.empty() && std::ranges::all_of(canvases, [](const auto& c) { return c[0] == 210 && c[1] == 105; });
    check(retried && exact && !renderer.unfittedSince(), "once the ask changes, one attempt makes the canvases exactly its size");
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

// The glow's stand-in materials with screenTexel's two shaders as the first pass, over the frame, and the
// last, over the glow's result; the two between copy.
Files texelGlowAssets()
{
    Files files = glowAssets();
    for (auto& [name, bytes] : files) {
        if (name == "shaders/glowbright.frag") bytes = kTexelFirst;
        if (name == "shaders/glowadd.frag") bytes = kTexelSecond;
        if (name == kGlowMaterials.back()) bytes = R"({"passes": [{"shader": "glowadd", "textures": ["_rt_Bloom"]}]})";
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
//       (T39a, NVIDIA with validation, each restored green; the two of record() T81b, Lavapipe): record() listing no Glow step
//       and no draw after it -> "FAIL: the glow brightens what is over the threshold by the strength";
//       glowDraws() giving the last pass Blend::Add -> "FAIL: the glow leaves what is under the threshold
//       as it is"; eachSource() taking a glow draw as moving with time -> "FAIL: a glow leaves a still
//       scene still"; apply() not storing Slider settings (still answering true) -> "FAIL: a glow strength
//       bound to a setting follows it in the next frame"; record() listing the Glow step, which makes its three
//       pictures, whatever `shown`, only the draw after it kept to that -> "FAIL: a glow a setting turns off runs
//       none of its four passes" alone (the pixel stayed grey); apply() calling vkCreateShaderModule ->
//       "FAIL: changing the glow's settings makes no shader module" alone (re-run T40c); apply() calling
//       vkCreateGraphicsPipelines, for none -> "FAIL: changing the glow's settings makes no pipeline" (T40c;
//       the validation layer objects to the empty call too); glow() keeping Bloom once built ->
//       "FAIL: a glow that builds is not listed as not drawn".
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
    //       (T39a; again T50b, restored green, now readsFrame() in scene_renderer.h without glowDrawn()) -> the validation layer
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

// The machine's fonts replaced by `fonts`, until destroyed; by none at all where it is empty.
struct OnlyFonts : wallpaperx::testing::SystemFonts {
    explicit OnlyFonts(const std::vector<std::string>& fonts) : SystemFonts(scratchDir(), fonts)
    {
        if (!ready) harnessFailure("the test's fonts could not be made the system's");
    }
};

// What text takes from fonts, and what it does with characters and fonts that are out of the ordinary.
struct FontFixture {
    std::optional<SceneFiles> files;
    wallpaperx::we::TextFonts fonts;
    std::size_t font = 0;

    wallpaperx::we::TextLayout lay(std::string_view words, std::optional<double> width = {}, std::optional<double> rows = {}, bool ellipsis = false)
    {
        // An em of 10, each character of blockFont() 10 wide.
        return fonts.lay(font, {.pointSize = 2.4, .maxWidth = width, .maxRows = rows, .ellipsis = ellipsis}, words);
    }
    // The glyphs drawn (blockFont()'s numbers), from left to right.
    std::string glyphs(const wallpaperx::we::TextLayout& laid) const
    {
        std::string out;
        for (const auto& glyph : laid.glyphs) out += std::to_string(glyph.id);
        return out;
    }
};

std::unique_ptr<FontFixture> fontFixture(const Files& fonts, const std::string& name)
{
    auto out = std::make_unique<FontFixture>();
    out->files = sceneFiles(sceneJson(""), fonts);
    if (!out->files) return nullptr;
    const auto font = out->fonts.font(*out->files, name);
    check(font.has_value(), ("a font of the package is opened: " + name).c_str());
    if (!font) return nullptr;
    out->font = *font;
    return out;
}

// Nothing, reported as the harness's fault, where they cannot be counted.
std::optional<int> openDescriptors()
{
    std::error_code ec;
    int count = 0;
    for (fs::directory_iterator it("/proc/self/fd", ec), end; !ec && it != end; it.increment(ec)) ++count;
    if (ec) {
        harnessFailure("/proc/self/fd could not be listed: " + ec.message());
        return std::nullopt;
    }
    return count;
}

// As the install's does, it gives the layer's colour only with its VERSION switch: laying an effect's
// canvas in, the same shader has no switch set.
constexpr const char* kTextShader = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Color4;
varying vec2 v_TexCoord;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord);
#ifdef VERSION
    c *= g_Color4;
#endif
    gl_FragColor = c;
}
)";

const Files kTextAssets = {{"shaders/genericimage2.vert", kVertex}, {"shaders/genericimage2.frag", kTextShader}};

// GOAL: a text layer draws its words in its font, colour and place: a pixel a canvas unit at 300 to the
//       inch, its alignment's edge on its origin; a colour, opacity or visibility setting changes it
//       with no new picture, new words from the next prepare() on; a picture is drawn larger for a view
//       zoomed in and smaller again when keep() finds it far too large. Words a script writes are
//       not drawn where scripts are not run, which is listed.
// WHY-THIS-SHAPE: a font made here whose "A" is a full square, so each expected pixel is worked out:
//       point size 2.4 is an em of 10 units, 20 of this target's pixels. "No new picture" is counted in
//       images, which a picture of words is: shader modules and pipelines are never made for one. That the
//       first prepare() and new words do raise the count shows the zero between them is not a deaf counter.
// CONTROL: control_batch.sh, we_render --phase textLayer, backend/daemon/we_render/scene_renderer.cpp unless
//       named (T40a, each restored green), the FAIL line its check's own text. wordsOf() giving a scripted text
//       its written words where no scripts run (T55a, 2026-12-16) -> "a scripted text's placeholder ..."; kTextPass
//       without VERSION -> "... in its setting's colour"; styleAt() not reading horizontalalign -> "padding is
//       kept clear"; backend/daemon/we_render/text_picture.cpp lay(): rows moved by the padding -> "an "A"
//       fills its square ...", "a row ends ..."; its box too wide -> "an opaque background ends ...";
//       boxShown() false -> "an opaque background fills ..."; eachSource() calling time() for a text -> "a
//       still text is due no frame"; the text's alpha taken as 1 -> "an opacity setting ..."; drawn() not
//       asking a text's node -> "a visibility setting ..."; refreshTexts() laying out and drawing every time
//       -> "... makes no new picture of the words"; not comparing the words -> "new words make a picture ...",
//       "a setting's new words ...", "an emptied text ..."; `need` left at what it had -> "words built without
//       a target ...", "a view zoomed in ..."; keep() not asking it to shrink -> "the picture is made small
//       again ...". The text's alpha, laying out every time and not comparing the words: again T88b, 2026-12-29;
//       `need` left at what it had and not asking it to shrink: again T88c, 2026-12-30.
//       Not seen red: the two lines counting shader modules and pipelines.
void textLayer()
{
    const Files extra = {{"fonts/block.ttf", blockFont()}};
    const auto opacity = [](double value) { return setting("opacity", Setting::Type::Slider, value); };
    const auto show = [](bool value) { return setting("show", Setting::Type::Bool, value); };
    const Setting settings[] = {setting("words", Setting::Type::TextInput, std::string("A")),
                                setting("tint", Setting::Type::Color, Setting::Rgb{1, 0, 0}), show(true), opacity(1)};
    auto scene = live(sceneJson(R"(
        {"id": 1, "text": {"user": "words", "value": "BB"}, "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "20 25 0",
         "horizontalalign": "left", "verticalalign": "center", "padding": 3, "color": {"user": "tint", "value": "0 0 1"},
         "alpha": {"user": "opacity", "value": 0.25}, "visible": {"user": "show", "value": false}},
        {"id": 2, "text": {"script": "export function update() { return 'B'; }", "value": "A"}, "font": "fonts/block.ttf",
         "pointsize": 2.4, "origin": "70 25 0"},
        {"id": 3, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "90 45 0", "horizontalalign": "right",
         "verticalalign": "top", "padding": "2 1", "color": "0 0 0", "opaquebackground": true, "backgroundcolor": "0 1 0"})"),
                      extra, settings, kTextAssets);
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    checkCount(int(renderer.textsDrawn()), 3, "every text layer is built, one a script writes included");
    check(listsKind(renderer.notDrawn(), NotDrawn::Kind::ScriptsStopped) && !listsKind(renderer.notDrawn(), NotDrawn::Kind::Text),
          "scripts that are not run are listed, and no text is");
    const Frame first = scene->at(0);
    checkPixel(first, 50, 50, kRed, "a text layer draws its setting's words in its setting's colour");
    checkPixel(first, 42, 42, kRed, "an \"A\" fills its square from the origin's left and half its row above it");
    checkPixel(first, 37, 50, kClear, "padding is kept clear, and does not move the words");
    checkPixel(first, 63, 50, kClear, "a row ends where its last character does");
    checkPixel(first, 140, 50, kClear, "a scripted text's placeholder is never shown");
    checkPixel(first, 170, 20, kBlack, "a text layer aligned right and top ends and starts at its origin");
    checkPixel(first, 182, 20, {0, 255, 0, 255}, "an opaque background fills the padding");
    checkPixel(first, 187, 20, kClear, "an opaque background ends with the padding");
    checkNotDue(renderer.nextChange(), "a still text is due no frame");

    const int modules = g_shaderModuleCalls;
    const int pipelines = g_pipelineCalls;
    check(renderer.apply(std::array{setting("tint", Setting::Type::Color, Setting::Rgb{1, 1, 0})}), "apply() reports a text's colour changed");
    checkPixel(scene->again(), 50, 50, kYellow, "a colour setting changes the text in the next frame");
    // Built without a target, the words are first drawn for this one's size by its first prepare().
    const int unsized = g_imagesCreated;
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const int images = g_imagesCreated;
    checkCount(images - unsized, 2, "words built without a target are drawn for its size by its first prepare()");
    const auto with = [&](auto... changed) {
        renderer.apply(std::array{changed...});
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        return scene->again();
    };
    checkPixel(with(opacity(0.5)), 50, 50, {140, 153, 38, 255}, "an opacity setting blends the text over what is behind it");
    checkPixel(with(show(false)), 50, 50, kClear, "a visibility setting hides the text");
    checkPixel(with(show(true), opacity(1)), 50, 50, kYellow, "a text hidden and shown again is drawn as before");
    checkCount(g_imagesCreated - images, 0, "a colour, opacity or visibility setting makes no new picture of the words");
    check(renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string("AA"))}), "apply() reports a text's words changed");
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    check(g_imagesCreated > images, "new words make a picture that is counted");
    checkPixel(scene->again(), 70, 50, kYellow, "a setting's new words are drawn from the next prepare() on");
    check(renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string())}), "apply() reports a text emptied");
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    checkPixel(scene->again(), 50, 50, kClear, "an emptied text draws nothing");
    renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string("A"))});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    checkPixel(scene->again(), 50, 50, kYellow, "a text emptied and written again is drawn");
    checkCount(g_shaderModuleCalls - modules, 0, "changing a text makes no shader module");
    checkCount(g_pipelineCalls - pipelines, 0, "changing a text makes no pipeline");

    const std::array fitted{renderer.viewFor(200, 100, Placement{})};
    renderer.keep(fitted);
    const std::uint64_t small = renderer.textBytes();
    renderer.place(Placement{wallpaperx::PositionMode::Free, 4.0});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    check(renderer.textBytes() > 8 * small, "a view zoomed in gets a larger picture of the words");
    renderer.place(Placement{});
    renderer.keep(fitted);
    check(renderer.textBytes() < 2 * small, "the picture is made small again once no view asks for the larger");
    checkPixel(scene->again(), 50, 50, kYellow, "the words are drawn after their picture is made small again");
    scene.reset();

    // GOAL: a text whose font is nowhere is drawn in one of the system's, and listed with both names; with
    //       no system font it is not drawn, and listed with why.
    // WHY-THIS-SHAPE: the system's fonts are the test's own, so each outcome is asked for by itself. With the
    //       machine's, either had to pass, and losing the stand-in looked like a machine without fonts.
    // CONTROL: control_batch.sh, we_render --phase textLayer (T40a, each restored green):
    //       backend/daemon/we_render/text_picture.cpp font() not asking systemNamed() -> "FAIL: a text whose font
    //       is nowhere is drawn in one of the system's" and "... is named with what stands in for it: text 1
    //       NoSuchFontAnywhere is not found ..."; backend/daemon/we_render/scene_renderer.cpp notDrawn() not
    //       listing standIn() -> "FAIL: a font that is nowhere is named ..."; textLayer() not listing a font that
    //       failed -> "FAIL: a text no font can draw is listed with why". Its pixel line was not seen red.
    const std::string nowhere = sceneJson(R"({"id": 1, "text": "A", "font": "fonts/NoSuchFontAnywhere.ttf", "pointsize": 2.4, "origin": "50 25 0", "color": "1 0 0"})");
    {
        const OnlyFonts system({blockFont()});
        if (!system.ready) return;
        auto missing = live(nowhere, {}, {}, kTextAssets);
        if (!missing) return;
        checkPixel(missing->at(0), 100, 50, kRed, "a text whose font is nowhere is drawn in one of the system's");
        const std::string list = listText(missing->renderer->notDrawn());
        check(list.starts_with("font 1 NoSuchFontAnywhere in ") && std::ranges::count(list, '\n') == 1,
              ("a font that is nowhere is named with what stands in for it: " + list).c_str());
    }
    const OnlyFonts none({});
    if (!none.ready) return;
    auto missing = live(nowhere, {}, {}, kTextAssets);
    if (!missing) return;
    checkPixel(missing->at(0), 100, 50, kClear, "a text no font can draw leaves its place clear");
    const std::string list = listText(missing->renderer->notDrawn());
    check(list == "text 1 NoSuchFontAnywhere is not found, and the system has no font to stand in for it\n",
          ("a text no font can draw is listed with why: " + list).c_str());
}

// ---- how a text looks: outline, blur and shadow (T88a) ---------------------------------------------------
// The names of the settings are guesses: every one is taken from text_keys, so that a rename is made there alone.
namespace look = wallpaperx::we::text_keys;

std::string byScript(std::string_view script, const char* field = "alpha", const char* value = "1");
std::string member(const char* key, const std::string& value) { return std::format(R"(, "{}": {})", key, value); }
// The setting's name is the member's own.
std::string bySetting(const char* key, const std::string& value) { return member(key, std::format(R"({{"user": "{}", "value": {}}})", key, value)); }
// "A", a full square: from 20 to 30 across and 20 to 30 up, which is 40 to 60 of the target's pixels both ways.
std::string square(const std::string& more, const char* color = "1 0 0", const char* words = "A")
{
    return std::format(R"({{"id": 1, "name": "words", "text": "{}", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "20 25 0", "horizontalalign": "left", "verticalalign": "center", "color": "{}"{}}})", words, color, more);
}
const Files kBlock = {{"fonts/block.ttf", blockFont()}};
Rgba mixed(Rgba under, Rgba over, double share)
{
    const auto part = [&](int a, int b) { return std::uint8_t(std::lround(a + (b - a) * share)); };
    return {part(under.r, over.r), part(under.g, over.g), part(under.b, over.b), 255};
}
// At a time, its words' pictures made for the target's size first, as before every frame.
Frame sizedAt(Live& scene, double seconds)
{
    scene.renderer->setTime(seconds);
    scene.renderer->prepare(200, 100, CanvasShortfall::Throw);
    return scene.again();
}
// How much of `over` a pixel shows on the ground, by the channel where they are farthest apart.
double shareOf(Rgba got, Rgba over, Rgba ground = kClear)
{
    const std::array<std::array<int, 3>, 3> all{{{got.r, over.r, ground.r}, {got.g, over.g, ground.g}, {got.b, over.b, ground.b}}};
    const auto& most = *std::ranges::max_element(all, {}, [](const auto& each) { return std::abs(each[1] - each[2]); });
    return double(most[0] - most[2]) / double(most[1] - most[2]);
}
void checkBetween(double got, double least, double most, const std::string& what)
{
    check(got >= least && got <= most, what.c_str());
    if (got < least || got > most) std::fprintf(stderr, "  got %.3f, wanted %.3f to %.3f\n", got, least, most);
}

// GOAL (P4.728, P4.730, P4.731, P4.732): letters are drawn as far apart as the scene says; an outline of the scene's width and colour goes around them, their own colour inside it, a wider one farther; a blur softens their
//       edges, a larger one over a wider stretch; a shadow lies under them, right and down by the scene's offset, in its colour and opacity, softened by its radius.
// WHY-THIS-SHAPE: a full square with its edges on whole pixels, two to a unit, so each place follows from the scene's numbers. How a soft edge falls is not said anywhere, so what is asked of it is what any fall has: half at the edge, all and nothing past its reach, in between between.
// CONTROL: control_batch.sh 2026-12-29 (T88a), each restored green, Lavapipe, --phase textStyled. backend/daemon/we_render/scene_renderer.cpp: styleAt() without the spacing (sp_drawn) -> "FAIL: letters are drawn as far apart ..."; lookAt() without an outline (o_none), a blur (b_none) or a shadow (s_none), the outline 3 wide at most (o_width), the blur 1 (b_width), the shadow above (s_up) or sharp (s_sharp); colorsOf() giving the outline
//       the letters' colour (o_colour) and the shadow no opacity (s_solid) -> the lines on reach, fading, place and colour of each. backend/daemon/we_render/styled_text_shader.h: the outline's colour over the letters (o_over) -> "... the letters keep their colour"; the shadow over them (s_over) -> "... the letters lie over it".
void textStyled()
{
    if (auto drawn = live(sceneJson(square(R"(, "spacing": "5 0")", "1 0 0", "AA")), kBlock, {}, kTextAssets); drawn) {
        const Frame f = sizedAt(*drawn, 0);
        check(near(f.at(58, 50), kRed) && near(f.at(61, 50), kClear) && near(f.at(68, 50), kClear) && near(f.at(71, 50), kRed) && near(f.at(88, 50), kRed) && near(f.at(91, 50), kClear), "letters are drawn as far apart as the scene says");
    }
    for (const int width : {3, 8}) {
        auto drawn = live(sceneJson(square(member(look::kOutline, "true") + member(look::kOutlineWidth, std::to_string(width)) + member(look::kOutlineColor, R"("0 1 0")"))), kBlock, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        const std::string name = std::format("an outline of {} units: ", width);
        const std::uint32_t reach = std::uint32_t(2 * width);
        checkPixel(f, 50, 50, kRed, name + "the letters keep their colour");
        check(near(f.at(41, 41), kRed) && near(f.at(58, 58), kRed), (name + "it covers nothing of the letters").c_str());
        for (const auto& [side, x, y, past] : {std::tuple{"left", 40 - reach + 1, 50u, 40 - reach - 2}, std::tuple{"right", 60 + reach - 2, 50u, 60 + reach + 1}}) {
            checkPixel(f, x, y, kGreen, name + "it reaches its width to the " + side);
            checkPixel(f, past, y, kClear, name + "it ends there to the " + side);
        }
        check(near(f.at(50, 38), kGreen) && near(f.at(50, 40 - reach + 1), kGreen) && near(f.at(50, 40 - reach - 2), kClear), (name + "above").c_str());
        check(near(f.at(50, 61), kGreen) && near(f.at(50, 60 + reach - 2), kGreen) && near(f.at(50, 60 + reach + 1), kClear), (name + "below").c_str());
        check(near(f.at(38, 38), kGreen) && near(f.at(61, 61), kGreen), (name + "around the corners").c_str());
    }
    for (const int radius : {2, 4}) {
        auto drawn = live(sceneJson(square(member(look::kBlur, "true") + member(look::kBlurRadius, std::to_string(radius)), "1 1 1")), kBlock, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        const std::string name = std::format("a blur of {} units: ", radius);
        const auto at = [&](int x) { return shareOf(f.at(std::uint32_t(x), 50), kWhite); };
        const int reach = 2 * radius;
        checkBetween((at(39) + at(40)) / 2, 0.45, 0.55, name + "the letters' edge is half clear");
        checkBetween(at(40 - reach / 2 - 1), 0.05, 0.4, name + "they fade out past their edge");
        checkBetween(at(40 + reach / 2), 0.6, 0.95, name + "they fade in within it");
        checkBetween(at(40 - reach - 2), -0.02, 0.02, name + "nothing is left past its reach");
        checkBetween(at(40 + reach + 1), 0.98, 1.02, name + "they are whole within it");
    }
    for (const int radius : {0, 3}) {
        auto drawn = live(sceneJson(square(member(look::kShadow, "true") + member(look::kShadowRadius, std::to_string(radius)) + member(look::kShadowColor, R"("0 0 1")") + member(look::kShadowOffset, R"("8 6")") + member(look::kShadowOpacity, "0.5"))), kBlock, {}, kTextAssets);
        if (!drawn) return;
        // 16 to the right and 12 down: from 56 to 76 and from 52 to 72.
        const Frame f = sizedAt(*drawn, 0);
        const std::string name = std::format("a shadow of radius {}: ", radius);
        checkPixel(f, 58, 58, kRed, name + "the letters lie over it");
        checkPixel(f, 67, 63, mixed(kClear, kBlue, 0.5), name + "it lies right and down by the offset, in its colour and opacity");
        check(near(f.at(70, 44), kClear) && near(f.at(37, 63), kClear) && near(f.at(50, 37), kClear), (name + "it lies nowhere else").c_str());
        const auto at = [&](std::uint32_t x) { return 2 * shareOf(f.at(x, 63), kBlue); };
        if (radius == 0) check(at(74) > 0.95 && at(77) < 0.05, (name + "it ends sharply").c_str());
        else {
            checkBetween((at(75) + at(76)) / 2, 0.4, 0.6, name + "its edge is half clear");
            checkBetween(at(79), 0.05, 0.4, name + "it fades out");
            checkBetween(at(84), -0.03, 0.03, name + "nothing is left past its radius");
        }
    }
}

// GOAL (P4.733): each switch and value of the outline, the blur and the shadow follows its setting from the next prepare() on, and is as before when set back; all turned off, the words are as if they never had one. So with values keyframes move,
//       and switches and values that scripts give, the field's own and another layer's.
// WHY-THIS-SHAPE: a row for each member, with a pixel worked out by hand that only that member changes, so that one bound to nothing is named. Turned off, the whole picture is held against a square worked out by hand: a text that never had a look could itself be drawn wrongly.
// CONTROL: control_batch.sh 2026-12-29 (T88a), each restored green, Lavapipe, --phase textLooksFollow. backend/daemon/we_render/scene_renderer.cpp: a member's first value kept (f_colour, f_offset) -> "FAIL: a setting of <that member> is followed"; refreshTexts() not asking for the look (f_first), or keeping a picture that reaches less far (f_room) -> "a setting of outlinewidth ..."; the shadow's first switch kept (f_off) -> "turned off, the words are as if ...";
//       the width read at 0 s (f_keys) -> "keyframes: the outline ..."; eachTextField() without width and offset (f_due) -> "keyframes: a look that moves ..."; mayBeOn() not asking for the field's own script (f_own) -> "scripts: an outline its own switch's script ...". backend/daemon/we_scripts/scene_scripts.cpp eachField() without the shadow's switch (f_other) -> "scripts: a shadow another layer's script ...".
void textLooksFollow()
{
    const auto on = [](const char* key, bool value) { return setting(key, Setting::Type::Bool, value); };
    const auto number = [](const char* key, double value) { return setting(key, Setting::Type::Slider, value); };
    const auto color = [](const char* key, Setting::Rgb value) { return setting(key, Setting::Type::Color, value); };
    const auto pair = [](const char* key, const char* value) { return setting(key, Setting::Type::TextInput, std::string(value)); };
    // The outline from 34 to 66; the shadow, of both, from 74 to 106 across.
    const std::vector<Setting> base = {on(look::kOutline, true), number(look::kOutlineWidth, 3), color(look::kOutlineColor, {0, 1, 0}), on(look::kBlur, false), number(look::kBlurRadius, 2),
                                       on(look::kShadow, true), number(look::kShadowRadius, 0), color(look::kShadowColor, {0, 0, 1}), pair(look::kShadowOffset, "20 0"), number(look::kShadowOpacity, 1)};
    std::string bound;
    // The values written show nothing of that, so one read from the file is seen.
    for (const Setting& each : base) bound += bySetting(each.name.c_str(), each.type == Setting::Type::Bool ? "false" : each.type == Setting::Type::Slider ? "0" : each.type == Setting::Type::Color ? R"("1 1 1")" : R"("0 0")");
    auto drawn = live(sceneJson(square(bound)), kBlock, base, kTextAssets);
    if (!drawn) return;
    const auto with = [&](const std::vector<Setting>& changed) {
        drawn->renderer->apply(changed);
        drawn->renderer->prepare(200, 100, CanvasShortfall::Throw);
        return drawn->again();
    };
    struct Row {
        Setting change;
        std::uint32_t x, y;
        // Of `colour` on what is clear there, before and after it.
        Rgba colour;
        std::array<double, 2> before, after;
        std::vector<Setting> first = {};
    };
    constexpr std::array<double, 2> kNone{-0.03, 0.03}, kAll{0.97, 1.03}, kPart{0.05, 0.45};
    const Row rows[] = {
        {on(look::kOutline, false), 37, 50, kGreen, kAll, kNone},
        {number(look::kOutlineWidth, 6), 30, 50, kGreen, kNone, kAll},
        // Farther than the words' picture was made for.
        {number(look::kOutlineWidth, 14), 14, 50, kGreen, kNone, kAll},
        // And round about the letter's corner, not filled out to one of its own.
        {number(look::kOutlineWidth, 14), 15, 15, kGreen, kNone, kNone},
        {color(look::kOutlineColor, {1, 0, 0}), 37, 50, kRed, {-0.2, -0.05}, kAll},
        {on(look::kBlur, true), 32, 50, kGreen, kNone, kPart},
        {number(look::kBlurRadius, 4), 29, 50, kGreen, kNone, kPart, {on(look::kBlur, true)}},
        {on(look::kShadow, false), 90, 50, kBlue, kAll, kNone},
        {number(look::kShadowRadius, 2), 107, 50, kBlue, kNone, kPart},
        {color(look::kShadowColor, {1, 0, 0}), 90, 50, kRed, {-0.2, -0.05}, kAll},
        {pair(look::kShadowOffset, "20 15"), 90, 82, kBlue, kNone, kAll},
        {number(look::kShadowOpacity, 0.5), 90, 50, kBlue, kAll, {0.47, 0.53}},
    };
    const Frame start = sizedAt(*drawn, 0);
    for (const Row& row : rows) {
        const std::string name = "a setting of " + row.change.name;
        const auto at = [&](const Frame& f) { return shareOf(f.at(row.x, row.y), row.colour); };
        checkBetween(at(with(row.first)), row.before[0], row.before[1], name + ": before it");
        checkBetween(at(with({row.change})), row.after[0], row.after[1], name + " is followed");
        check(with(base).bgra == start.bgra, (name + ": set back, the text is as it was").c_str());
    }
    // Every pixel by hand: the square's, and none else; one next to its edges may be soft by the picture's own size.
    const auto plain = [&](const Frame& f, const std::string& what) {
        int wrong = 0;
        for (std::uint32_t y = 0; y < f.height; ++y) for (std::uint32_t x = 0; x < f.width; ++x) {
            const bool inside = x >= 40 && x < 60 && y >= 40 && y < 60, middle = x >= 41 && x < 59 && y >= 41 && y < 59, near1 = x >= 39 && x < 61 && y >= 39 && y < 61;
            const double share = shareOf(f.at(x, y), kRed);
            wrong += middle || !near1 ? !near(f.at(x, y), inside ? kRed : kClear) : std::abs(share - (inside ? 1 : 0)) > 0.3;
        }
        checkCount(wrong, 0, what);
    };
    with({on(look::kBlur, true)});
    plain(with({on(look::kOutline, false), on(look::kBlur, false), on(look::kShadow, false)}), "turned off, the words are as if they never had a look");
    const Frame off = drawn->again();
    check(with(base).bgra == start.bgra, "turned on again, their look is as it was");
    drawn.reset();
    {
        auto never = live(sceneJson(square("")), kBlock, {}, kTextAssets);
        if (!never) return;
        const Frame f = sizedAt(*never, 0);
        int most = 0;
        for (std::size_t i = 0; i < f.bgra.size(); ++i) most = std::max(most, std::abs(int(f.bgra[i]) - int(off.bgra[i])));
        std::printf("we_render_test: textLooksFollow: turned off, at most %d of 255 from words that never had a look\n", most);
        check(most <= 8, "turned off, the words are drawn as words that never had a look are");
    }

    {
        // In two seconds the outline grows from nothing to 8 units, and the shadow goes from 20 to 40 to the right.
        const std::string way = R"("options": {"fps": 10, "length": 20, "mode": "single"})";
        auto moves = live(sceneJson(square(member(look::kOutline, "true") + member(look::kOutlineColor, R"("0 1 0")") + member(look::kOutlineWidth, std::format(R"({{"animation": {{"c0": [{}], {}}}, "value": 0}})", keys({{0, 0}, {20, 8}}), way)))
                                    + ", " + std::format(R"({{"id": 2, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "20 8 0", "horizontalalign": "left", "verticalalign": "center", "color": "1 0 0"{}}})",
                                                         member(look::kShadow, "true") + member(look::kShadowColor, R"("0 0 1")") + member(look::kShadowRadius, "0") +
                                                             member(look::kShadowOffset, std::format(R"({{"animation": {{"c0": [{}], "c1": [{}], {}}}, "value": "0 0"}})", keys({{0, 20}, {20, 40}}), keys({{0, 0}, {20, 0}}), way)))),
                          kBlock, {}, kTextAssets);
        if (!moves) return;
        const auto at = [&](double seconds) { return sizedAt(*moves, seconds); };
        const Frame first = at(0);
        check(near(first.at(38, 50), kClear) && near(first.at(90, 84), kBlue), "keyframes: the looks start where they say");
        check(moves->renderer->nextChange().has_value(), "keyframes: a look that moves asks for frames");
        for (int tenth = 1; tenth < 10; ++tenth) at(tenth / 10.0);
        const Frame middle = at(1), last = (at(1.5), at(2));
        check(near(middle.at(34, 50), kGreen) && near(middle.at(29, 50), kClear) && near(last.at(26, 50), kGreen) && near(last.at(21, 50), kClear), "keyframes: the outline is as wide as they say");
        check(near(middle.at(110, 84), kBlue) && near(middle.at(97, 84), kClear) && near(last.at(130, 84), kBlue) && near(last.at(117, 84), kClear), "keyframes: the shadow lies where they say");
    }
    // Nothing but scripts gives it a look: an outline its own fields', a shadow another layer's. Apart, as either would have the text ready for the other.
    for (const bool own : {true, false}) {
        const std::string others = std::format("export function update(v) {{ if (engine.runtime >= 1) {{ const l = thisScene.getLayer('words'); l.{} = true; l.{} = 0; l.{} = new Vec3(0, 0, 1); l.{} = new Vec2(20, 0); }} return v; }}",
                                               look::kShadow, look::kShadowRadius, look::kShadowColor, look::kShadowOffset);
        const std::string scene = sceneJson(own ? square(byScript("export function update() { return engine.runtime >= 1; }", look::kOutline, "false") + byScript("export function update() { return engine.runtime >= 2 ? 8 : 3; }", look::kOutlineWidth, "1") + member(look::kOutlineColor, R"("0 1 0")"))
                                                : square("") + R"(, {"id": 2, "image": "models/white.json", "origin": "95 5 0", "size": "4 4")" + byScript(others) + "}");
        auto run = live(scene, kBlock, {}, kTextAssets);
        std::optional<SceneFiles> held;
        const auto read = run ? fixtureScene(held, scene, kBlock, kTextAssets) : std::nullopt;
        if (!read) return;
        Gpu* g = gpu();
        SceneScripting scripting;
        scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
        scripting.wait = std::chrono::seconds(10);
        run->renderer.reset();
        run->renderer.emplace(g->device, *read, *held, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(), wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
        if (!scripting.scripts) return harnessFailure("the text's scripts were not started");
        const auto until = [&](int from, int to) {
            Frame last;
            for (int tenth = from; tenth <= to; ++tenth) {
                run->renderer->setTime(tenth / 10.0);
                scripting.scripts->update(tenth / 10.0, std::chrono::seconds(10));
                last = sizedAt(*run, tenth / 10.0);
            }
            return last;
        };
        const Frame early = until(0, 8), then = until(9, 17), late = until(18, 25);
        if (scripting.scripts->ended() || scripting.scripts->pending()) return harnessFailure("the text's scripts did not answer");
        check(near(early.at(50, 50), kRed) && near(early.at(37, 50), kClear) && near(early.at(90, 50), kClear), "scripts: without a look until they turn one on");
        if (own) {
            check(near(then.at(37, 50), kGreen) && near(then.at(31, 50), kClear), "scripts: an outline its own switch's script turns on shows");
            check(near(late.at(26, 50), kGreen), "scripts: an outline is as wide as its own script says");
        } else check(near(then.at(90, 50), kBlue) && near(then.at(70, 50), kClear), "scripts: a shadow another layer's script turns on shows where that says");
    }
}

// GOAL (P4.734): a stroke thinner than a pixel stays whole in a small text with a look: its outline runs along all of it, its own colour within is as much as it covers, and under a blur it is as strong everywhere.
// WHY-THIS-SHAPE: a stroke of 0.4 pixels covers half of none, so a search as coarse as the picture finds no edge to put an outline around; one of 0.7 covers half of some, and would come and go under a blur. It rises by 6 over the letter's 20, as a level one covers every pixel along it alike. Column by column, against the line it lies on.
//       The ground is measured, not kClear: its 25.5 of 255 comes out as 25 on the graphics card and 26 on Lavapipe, and one step in each of 30 rows adds up to 0.13 of a pixel.
// COVERAGE-ASSERT: the columns looked at are counted.
// CONTROL: control_batch.sh 2026-12-29 (T88a), each restored green, Lavapipe, --phase textThinStrokes, backend/daemon/we_render/text_picture.cpp draw(): edges looked for in a picture no finer than the text's (t_coarse, t_coarseblur) -> "FAIL: with an outline: it goes along all of a thin stroke", "under a blur: a thin stroke is as strong everywhere"; both again 2026-12-30 (T88d), with the ground measured.
void textThinStrokes()
{
    constexpr double kRise = 0.3;
    const double slant = 1 / std::hypot(1, kRise);
    for (const bool blurred : {false, true}) {
        const std::string name = blurred ? "under a blur: " : "with an outline: ";
        // In pixels; a letter is 20 across.
        const double kThick = blurred ? 0.7 : 0.4;
        const Files thin = {{"fonts/block.ttf", blockFont({.stroke = {int(std::lround(kThick * 50)), 300}})}};
        auto drawn = live(sceneJson(square(blurred ? member(look::kBlur, "true") + member(look::kBlurRadius, "1.5") : member(look::kOutline, "true") + member(look::kOutlineWidth, "1.5") + member(look::kOutlineColor, R"("0 1 0")"), "1 0 0", "----")), thin, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        int columns = 0, holes = 0, far = 0;
        double least = 100, most = 0, wanted = 0;
        for (int letter = 0; letter < 4; ++letter) for (int across = 4; across < 16; ++across, ++columns) {
            const auto x = std::uint32_t(40 + 20 * letter + across);
            // The stroke's middle there: its lower left corner lies on the row's baseline, at 60.
            const double middle = 60 - kRise * (across + 0.5) - kThick / 2;
            // The column's ground as the driver drew it, 20 above the letters.
            const Rgba ground = f.at(x, 20);
            far += !near(ground, kClear);
            double strength = 0;
            wanted = 0;
            for (std::uint32_t y = 40; y < 70; ++y) {
                const double off = std::abs(y + 0.5 - middle);
                const Rgba got = f.at(x, y);
                if (blurred) strength += shareOf(got, kRed, ground);
                else {
                    strength += off < 2.3 ? got.r / 255.0 : 0;
                    // The outline or the letter over all of it: nothing left of the ground's blue.
                    holes += off < 2.3 && got.b > 15;
                }
                far += off > 5 && !near(got, kClear);
                const double fall = std::clamp((slant * (kThick / 2 - off) / 3 + 1) / 2, 0.0, 1.0);
                wanted += fall * fall * (3 - 2 * fall);
            }
            least = std::min(least, strength);
            most = std::max(most, strength);
        }
        std::printf("we_render_test: textThinStrokes: %sfrom %.3f to %.3f of a pixel a column\n", name.c_str(), least, most);
        if (blurred) {
            check(least > 0.93 * wanted && most < 1.07 * wanted, (name + "a thin stroke is as strong everywhere").c_str());
            if (least <= 0.93 * wanted || most >= 1.07 * wanted) std::fprintf(stderr, "  wanted about %.3f\n", wanted);
        } else {
            checkCount(holes, 0, name + "it goes along all of a thin stroke");
            check(least > kThick - 0.1 && most < kThick + 0.1, (name + "a thin stroke keeps its own colour all along").c_str());
        }
        checkCount(far, 0, name + "nothing is drawn away from the stroke");
        checkCount(columns, 48, name + "every letter's columns were looked at");
    }
}

// GOAL (P4.323): a text layer's font and alignment follow the settings they are bound to from the next prepare() on;
//       a value that is no edge, or no name a font could have, leaves the one written; a font the setting
//       names that is nowhere is stood in for and named, and no longer once the setting names another.
// WHY-THIS-SHAPE: the second font is twice as wide a character, so "AA" in it is clear where the first
//       font's second square was: an em of 10 units is 20 of this target's pixels. The system's one font is the
//       test's, so a note that is lost cannot read as a machine with no font to stand in.
// CONTROL: control_batch.sh, we_render --phase textFollowsSettings, backend/daemon/we_render/scene_renderer.cpp
//       (T40b, each restored green), the FAIL line its check's own text: fontOf() always giving the font it had ->
//       "a font setting changes ...", "the words are laid out again ...", "a font a setting names that is
//       nowhere ..."; fontNameAt() taking any name -> "a setting that can be no font's name ..."; styleAt() not
//       reading the horizontal, then the vertical edge's setting -> "an alignment setting ...", "a vertical
//       alignment setting ..."; an edge that does not read taken as the centre -> "a setting that names no
//       edge ..."; fontOf() keeping a font once it stands in -> "a font the scene has is not listed ...".
void textFollowsSettings()
{
    // Twice as wide a character as the scene's, so that one standing in wrongly shows.
    const OnlyFonts system({blockFont({.advance = 2000})});
    if (!system.ready) return;
    const auto text = [](const char* name, std::string value) { return setting(name, Setting::Type::TextInput, std::move(value)); };
    const Setting settings[] = {text("face", "fonts/block.ttf"), text("side", "left"), text("end", "center")};
    auto scene = live(sceneJson(R"({"id": 1, "text": "AA", "font": {"user": "face", "value": "fonts/block.ttf"}, "pointsize": 2.4, "origin": "50 25 0",
                                    "color": "1 0 0", "horizontalalign": {"user": "side", "value": "left"}, "verticalalign": {"user": "end", "value": "center"}})"),
                      {{"fonts/block.ttf", blockFont()}, {"fonts/apart.ttf", blockFont({.advance = 2000})}}, settings, kTextAssets);
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    const auto with = [&](const Setting& one) {
        renderer.apply(std::array{one});
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        return scene->again();
    };
    const Frame first = scene->at(0);
    checkPixel(first, 130, 50, kRed, "a text bound to a font setting starts in the font it names");
    checkPixel(first, 90, 50, kClear, "a text aligned left starts at its origin");
    const Frame apart = with(text("face", "fonts/apart.ttf"));
    checkPixel(apart, 130, 50, kClear, "a font setting changes the text's font");
    checkPixel(apart, 150, 50, kRed, "the words are laid out again in the font a setting names");
    checkPixel(with(text("face", std::string(5000, 'x'))), 130, 50, kRed, "a setting that can be no font's name leaves the font written");
    checkPixel(with(text("side", "right")), 70, 50, kRed, "an alignment setting moves the text");
    checkPixel(with(text("side", "sideways")), 130, 50, kRed, "a setting that names no edge leaves the one written");
    const Frame under = with(text("end", "top"));
    checkPixel(under, 110, 60, kRed, "a vertical alignment setting moves the text");
    checkPixel(under, 110, 45, kClear, "a text aligned at its top lies under its origin");
    const std::string before = listText(renderer.notDrawn());
    with(text("face", "fonts/NoSuchFontAnywhere.ttf"));
    const std::string missing = listText(renderer.notDrawn());
    with(text("face", "fonts/block.ttf"));
    check(before.empty() && listText(renderer.notDrawn()).empty(), "a font the scene has is not listed as stood in for");
    check(missing.starts_with("font 1 NoSuchFontAnywhere in ") && std::ranges::count(missing, '\n') == 1,
          ("a font a setting names that is nowhere is named with what stands in: " + missing).c_str());
    scene.reset();

    // GOAL: a text's padding and its limits follow the settings they are bound to from the next prepare() on.
    // WHY-THIS-SHAPE: its top left corner on the middle of the canvas, so words that wrap go down the middle and
    //       padding shows as a band of background left of it; a square is 20 pixels.
    // CONTROL: control_batch.sh, we_render --phase textFollowsSettings, backend/daemon/we_render/scene_renderer.cpp
    //       styleAt() (T40b, each restored green) taking the value written for: maxwidth -> "a width limit setting
    //       ..."; maxrows -> "a row limit setting ..."; padding -> "a padding setting widens ..."; both limits read
    //       with their switch off -> "a limit a setting turns off ...".
    const auto number = [](const char* name, double value) { return setting(name, Setting::Type::Slider, value); };
    const Setting limits[] = {number("width", 100), number("rows", 5), number("pad", 0), setting("limited", Setting::Type::Bool, true)};
    auto limited = live(sceneJson(R"({"id": 1, "text": "AAA", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "50 25 0", "color": "1 0 0",
                                      "horizontalalign": "left", "verticalalign": "top", "opaquebackground": true, "backgroundcolor": "0 1 0",
                                      "limitwidth": {"user": "limited", "value": true}, "maxwidth": {"user": "width", "value": 100},
                                      "limitrows": {"user": "limited", "value": true}, "maxrows": {"user": "rows", "value": 5},
                                      "padding": {"user": "pad", "value": 0}})"),
                        {{"fonts/block.ttf", blockFont()}}, limits, kTextAssets);
    if (!limited) return;
    const auto after = [&](const Setting& one) {
        limited->renderer->apply(std::array{one});
        limited->renderer->prepare(200, 100, CanvasShortfall::Throw);
        return limited->again();
    };
    const Frame wide = limited->at(0);
    checkPixel(wide, 150, 60, kRed, "a text in a wide limit stays on one row");
    checkPixel(wide, 96, 60, kClear, "a text with no padding starts at its edge");
    const Frame narrow = after(number("width", 15));
    checkPixel(narrow, 110, 80, kRed, "a width limit setting wraps the words");
    checkPixel(narrow, 150, 60, kClear, "a width limit setting narrows the text");
    checkPixel(after(number("rows", 1)), 110, 80, kClear, "a row limit setting leaves rows out");
    const Frame padded = after(number("pad", 4));
    checkPixel(padded, 96, 60, kGreen, "a padding setting widens the background");
    checkPixel(padded, 110, 60, kRed, "a padding setting moves no word");
    checkPixel(after(setting("limited", Setting::Type::Bool, false)), 150, 60, kRed, "a limit a setting turns off holds nothing back");
}

// GOAL: the system fonts listed for characters a scene's font lacks are those of the words as last laid
//       out: new words add theirs with the prepare() that draws them, and words it has take them out again.
// WHY-THIS-SHAPE: the one system font is made here and has no name of its own, so the list is compared with
//       what a renderer built with the same words says; that one must name a font, or two empty lists, as
//       with notDrawn() naming none at all, would agree.
// CONTROL: control_batch.sh, we_render --phase textSubstitutes (T40a, each restored green):
//       backend/daemon/we_render/scene_renderer.cpp notDrawn() dropping the families -> "FAIL: characters the
//       scene's font lacks list the system font ..."; refreshTexts() not comparing the words -> "FAIL: new
//       words list the fonts ..."; backend/daemon/we_render/text_picture.cpp substitutes() giving every font
//       open -> "FAIL: words the scene's font holds again list no other font".
void textSubstitutes()
{
    const OnlyFonts system({blockFont({.characters = {{'Z', 2}, {'z', 2}}})});
    if (!system.ready) return;
    const Files extra = {{"fonts/block.ttf", blockFont()}};
    const std::string scene = sceneJson(R"({"id": 1, "text": {"user": "words", "value": "A"}, "font": "fonts/block.ttf", "origin": "50 25 0"})");
    const auto words = [](const char* text) { return setting("words", Setting::Type::TextInput, std::string(text)); };
    auto built = live(scene, extra, std::array{words("Zz")}, kTextAssets);
    if (!built) return;
    const std::string fresh = listText(built->renderer->notDrawn());
    built.reset();
    auto changed = live(scene, extra, std::array{words("A")}, kTextAssets);
    if (!changed) return;
    const auto with = [&](const char* text) {
        changed->renderer->apply(std::array{words(text)});
        changed->renderer->prepare(200, 100, CanvasShortfall::Throw);
        return listText(changed->renderer->notDrawn());
    };
    const std::string before = listText(changed->renderer->notDrawn());
    const std::string after = with("Zz");
    const std::string back = with("AB");
    check(fresh.starts_with("font - some characters in ") && std::ranges::count(fresh, '\n') == 1,
          ("characters the scene's font lacks list the system font they come from, once: " + fresh).c_str());
    check(before.empty(), "words the scene's font holds list no other font");
    check(after == fresh, "new words list the fonts a scene built with them lists");
    check(back.empty(), "words the scene's font holds again list no other font");
}

// GOAL: an opaque background shows whatever the words: for blank ones, for none once a setting empties
//       them, and under an effect; one a setting turns off leaves the words as they are without it, under
//       an effect too. Turning one on or off makes no new picture of the words, and without words there
//       is none.
// WHY-THIS-SHAPE: three layers of one size side by side, blank, with words and under an effect, so that the
//       same setting is read off each in one frame. textLayer shows the image count sees a text's picture.
// CONTROL: control_batch.sh, we_render --phase textBackground, backend/daemon/we_render/scene_renderer.cpp (T40a,
//       each restored green), the FAIL line its check's own text: drawn() drawing no layer without words ->
//       "blank words leave the background ...", "words a setting empties ..."; the box drawn second -> "words
//       are drawn over their background"; showNodes() turning effects off without words (again T81b) -> "a background with
//       no words keeps its effects"; boxShown() not reading the setting -> "a background turned off is gone",
//       "blank words with their background turned off ..."; boxShown() false -> "a background turned on again
//       shows"; drawn() wanting the box for the words too -> "words without their background ..."; refreshTexts() drawing every time (again T81b) ->
//       "turning a background on draws no words again"; makeText() drawing an empty layout -> "backgrounds
//       with no words take no picture"; the effect's draw left out of record()'s makePicture() (again T81b) -> its three lines on words and background;
//       fillUniforms() leaving TextBoxColor unwritten where no box shows (b_stale) -> "an effect's canvas is clear where ...". That one, the box second, the setting not read, the box wanted for the words
//       and drawing every time: T88b, 2026-12-29.
void textBackground()
{
    const Files effect = effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}});
    const Setting settings[] = {setting("words", Setting::Type::TextInput, std::string("A")), setting("box", Setting::Type::Bool, true)};
    const auto layer = [](int id, const char* text, const char* origin, const std::string& more) {
        return std::format(R"({{"id": {}, "text": {}, "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "{}", "padding": 5, "color": "1 0 0",
                              "opaquebackground": {{"user": "box", "value": false}}, "backgroundcolor": "0 1 0"{}}})",
                           id, text, origin, more);
    };
    const std::string inverted = R"(, "effects": [{"file": "effects/invert/effect.json"}])";
    auto scene = live(sceneJson(layer(1, R"("  ")", "20 25 0", "") + "," + layer(2, R"({"user": "words", "value": ""})", "50 25 0", "") + "," +
                                layer(3, R"({"user": "words", "value": ""})", "80 25 0", inverted)),
                      joined({{{"fonts/block.ttf", blockFont()}}, effect}), settings, kTextAssets);
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    const Rgba magenta{255, 0, 255, 255};
    const Frame with = scene->at(0);
    // Every place a frame's values are kept in has held the box's, so one left unwritten below shows it.
    for (int i = 0; i < 8; ++i) scene->again();
    checkPixel(with, 40, 50, kGreen, "blank words leave the background behind them");
    checkPixel(with, 100, 50, kRed, "words are drawn over their background");
    checkPixel(with, 86, 50, kGreen, "a background reaches past its words");
    checkPixel(with, 160, 50, {0, 255, 255, 255}, "an effect runs over words and their background: the words");
    checkPixel(with, 146, 50, magenta, "an effect runs over words and their background: the background");
    renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string())});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const Frame emptied = scene->again();
    checkPixel(emptied, 100, 50, kGreen, "words a setting empties leave their background");
    checkPixel(emptied, 160, 50, magenta, "a background with no words keeps its effects");
    check(renderer.textBytes() == 0, "backgrounds with no words take no picture");
    renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string("A")), setting("box", Setting::Type::Bool, false)});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const Frame without = scene->again();
    checkPixel(without, 40, 50, kClear, "blank words with their background turned off draw nothing");
    checkPixel(without, 86, 50, kClear, "a background turned off is gone");
    checkPixel(without, 100, 50, kRed, "words without their background are drawn as before");
    checkPixel(without, 160, 50, {0, 255, 255, 255}, "an effect runs over words whose background is turned off");
    checkPixel(without, 146, 50, kClear, "an effect's canvas is clear where a background was turned off");
    const int images = g_imagesCreated;
    renderer.apply(std::array{setting("box", Setting::Type::Bool, true)});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    checkPixel(scene->again(), 86, 50, kGreen, "a background turned on again shows");
    checkCount(g_imagesCreated - images, 0, "turning a background on draws no words again");
}

// GOAL (P4.324): a canvas an effect keeps on a text layer stands while the view changes size and is made anew, its
//       picture starting again, when the words change size.
// WHY-THIS-SHAPE: the trail reads its accumulated alpha as grey: 51, 102, 153 while it stands, 51 after it
//       starts again. An em of 80 units with a clear unit around makes "A" 82 x 82, "AAA" 242 x 82, shown at an
//       eighth: small enough on this target that its other canvases are made smaller than that and grow with
//       the zoom, as a kept one must not. Smaller words would meet the least canvas side at every zoom.
// CONTROL: control_batch.sh, we_render --phase textKeptCanvas, backend/daemon/we_render/scene_renderer.cpp (T40b,
//       each restored green; sizeShared() and textCanvasSizes() T81b): sizeShared() sizing kept canvases as the others -> "FAIL: a text's kept canvas is its words'
//       size ..."; remake() making every kept canvas again -> "FAIL: a text's kept canvas carries on ...";
//       textCanvasSizes() leaving kept canvases as they are -> "FAIL: a text's kept canvas follows ..." and "...
//       starts again ..."; the draws given the rectangle "A" had -> "FAIL: a text's kept canvas covers ...". The
//       last two again T88b, 2026-12-29.
void textKeptCanvas()
{
    const Setting settings[] = {setting("words", Setting::Type::TextInput, std::string("A"))};
    auto scene = live(sceneJson(R"({"id": 1, "text": {"user": "words", "value": ""}, "font": "fonts/block.ttf", "pointsize": 19.2,
                                    "origin": "50 25 0", "scale": "0.125 0.125 1", "effects": [{"file": "effects/trail/effect.json"}]})"),
                      joined({{{"fonts/block.ttf", blockFont()}}, trailFiles()}), settings, kTextAssets,
                      SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}}});
    if (!scene) return;
    SceneRenderer& renderer = *scene->renderer;
    const auto grey = [](const Frame& f) { return int(f.at(100, 50).r); };
    const std::uint64_t one = renderer.keptCanvasBytes();
    const std::uint64_t small = renderer.canvasBytes();
    const int first = grey(scene->at(0));
    const int second = grey(scene->at(1));
    renderer.place(Placement{PositionMode::Free, 4.0, 0, 0});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const int third = grey(scene->at(2));
    const std::uint64_t zoomed = renderer.keptCanvasBytes();
    const std::uint64_t others = renderer.canvasBytes();
    renderer.place(Placement{});
    renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string("AAA"))});
    renderer.prepare(200, 100, CanvasShortfall::Throw);
    const std::uint64_t three = renderer.keptCanvasBytes();
    const Frame longer = scene->at(3);
    const int fifth = grey(scene->at(4));
    std::printf("we_render_test: textKeptCanvas: kept %llu, zoomed %llu, longer %llu bytes; grey %d %d %d, longer %d %d\n",
                (unsigned long long)one, (unsigned long long)zoomed, (unsigned long long)three, first, second, third, grey(longer), fifth);
    check(others > small, "a text's other canvases grow with the view");
    check(one == 2 * 82 * 82 * 4 && zoomed == one, "a text's kept canvas is its words' size, whatever the view");
    check(std::abs(first - 51) <= 3 && std::abs(second - 102) <= 3 && std::abs(third - 153) <= 3, "a text's kept canvas carries on while the view changes");
    check(three == 2 * 242 * 82 * 4, "a text's kept canvas follows its words' size");
    check(std::abs(grey(longer) - 51) <= 3 && std::abs(fifth - 102) <= 3, "a text's kept canvas starts again with longer words");
    checkPixel(longer, 125, 50, {51, 51, 51, 255}, "a text's kept canvas covers its longer words");
}

// An image layer under an effect whose canvases take 372 MiB of the 384 at its own 6980 x 6980 units, shown
// a hundredth as large, then `objects`.
std::string crowdedScene(const std::string& objects)
{
    return sceneJson(R"({"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "6980 6980", "scale": "0.01 0.01 1",
                         "effects": [{"file": "effects/invert/effect.json"}]})" + objects);
}

// The scene's frame submitted and not waited for, as the daemon draws one.
void drawUnwaited(Live& scene)
{
    gpu()->targets.render(*scene.renderer, *scene.target);
    gpu()->targets.reclaim(*scene.target);
}

// GOAL (P4.325): a text picture drawn small for want of room in the budget is drawn larger once there is room, and
//       is not drawn again at every prepare() until then.
// WHY-THIS-SHAPE: without a first target the canvases are made at 372 MiB, leaving 12 for three texts that
//       ask 8 each at a zoom of 4; keep() then makes the canvases small. Images created tell a redraw.
// CONTROL: control_batch.sh, we_render --phase textRoom, backend/daemon/we_render/scene_renderer.cpp (T40b, each
//       restored green; those of refreshTexts() and the effect's draw T81b), the FAIL line its check's own text: refreshTexts() drawing a text that fell short again
//       each time -> "a text short of room is not drawn again ..."; keep() not refreshing the texts -> "... is
//       drawn larger once there is room"; textLayer() setting aside the size the words are
//       drawn at, not planned for (T46a) -> "text is budgeted at the size the largest screen asks"; refreshTexts() sizing every layer's canvases for the room, by canvasSizes() in place of textCanvasSizes()
//       -> "words that outgrow the room leave other layers' ..."; the effect's draw left out -> "words on
//       canvases made small ...". The first and third again T88b, 2026-12-29, the fourth T88c, 2026-12-30.
void textRoom()
{
    const Files files = joined({effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                                {{"fonts/block.ttf", blockFont()}}});
    const auto big = [](int id) { return std::format(R"(, {{"id": {}, "text": "AA", "font": "fonts/block.ttf", "pointsize": 60, "origin": "50 25 0"}})", id); };
    {
        auto scene = live(crowdedScene(big(2) + big(3) + big(4)), files, {}, kTextAssets);
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        check(renderer.effectsDrawn() == 1 && renderer.canvasBytes() > (370u << 20), "the crowded scene keeps its effect at full size");
        const Placement zoom{PositionMode::Free, 4.0, 0, 0};
        renderer.place(zoom);
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        const std::uint64_t crowded = renderer.textBytes();
        scene->again();
        const int images = g_imagesCreated;
        for (int i = 0; i < 5; ++i) renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        checkCount(g_imagesCreated - images, 0, "a text short of room is not drawn again while there is no more of it");
        const std::array views{renderer.viewFor(200, 100, zoom)};
        renderer.keep(views);
        const std::uint64_t free = renderer.textBytes();
        std::printf("we_render_test: textRoom: pictures %.1f MiB beside the large canvases, %.1f once they are small\n", double(crowded) / (1 << 20),
                    double(free) / (1 << 20));
        check(crowded < (13u << 20) && free > (20u << 20), "a text drawn small for want of room is drawn larger once there is room");
    }
    // GOAL (P4.326): the budget counts the pictures at the size the largest screen asks, not the first target's.
    // WHY-THIS-SHAPE: a screen of 10000 x 5000 asks the 372 MiB and 8 for each text; one text fits beside
    //       the canvases and three do not, though on the first target each takes a few bytes.
    for (const auto& [texts, fits] : {std::pair{big(2), true}, std::pair{big(2) + big(3) + big(4), false}}) {
        bool built = true;
        try {
            if (!live(crowdedScene(texts), files, {}, kTextAssets, SceneRenderer::FirstTarget{200, 100, Placement{}, {{200, 100}, {10000, 5000}}})) return;
        } catch (const wallpaperx::WallpaperContentError&) {
            built = false;
        }
        check(built == fits, "text is budgeted at the size the largest screen asks");
    }
    // GOAL (P4.328): words that outgrow the room shrink their own canvases, not other layers'.
    {
        const Setting settings[] = {setting("words", Setting::Type::TextInput, std::string())};
        auto scene = live(crowdedScene(R"(, {"id": 2, "text": {"user": "words", "value": ""}, "font": "fonts/block.ttf", "pointsize": 1900, "origin": "50 25 0",
                                            "effects": [{"file": "effects/invert/effect.json"}]})"),
                          files, settings, kTextAssets);
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        const std::uint64_t before = renderer.canvasBytes();
        renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string("A"))});
        renderer.prepare(200, 100, CanvasShortfall::Throw);
        std::printf("we_render_test: textRoom: canvas block %.1f MiB, %.1f with words past the room\n", double(before) / (1 << 20),
                    double(renderer.canvasBytes()) / (1 << 20));
        check(renderer.effectsDrawn() == 2 && renderer.canvasBytes() >= before, "words that outgrow the room leave other layers' canvases as they are");
        checkPixel(scene->again(), 100, 50, kBlack, "words on canvases made small for them are drawn");
    }
}

// GOAL (P4.391): the limit comes from the largest of the card's own heaps on a discrete card and is 384 MiB on
//       any other kind of device; a renderer given no limit takes its device's.
// WHY-THIS-SHAPE: the card is made up, by the entry points at the end of this file: this one's 12 GiB gives the
//       most there is, 768 MiB, which a fixed number would give too. The small heap first stands for the
//       window the processor sees of a card's memory, the largest heap of all for the computer's. Automatic is named:
//       at the 8 GiB card's limit the canvases alone fit, and high quality leaves the picture out of the count.
// CONTROL: (control_batch.sh, T46a, each restored green, we_render --phase cardLimit) in backend/daemon/we_render/scene_renderer.cpp:
//       sceneMemoryLimit() not asking the device's kind -> "FAIL: graphics in the processor gives ..."; taking the last
//       heap -> "... its largest heap first gives ..."; taking any heap -> "FAIL: a discrete card of 8 GiB gives ...";
//       the constructor with 384 MiB in its place -> "FAIL: a renderer given no limit takes that of ...".
void cardLimit()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    constexpr VkMemoryHeapFlags kOwn = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    constexpr std::uint64_t kMiB = 1ull << 20;
    const auto heap = [](std::uint64_t mib, VkMemoryHeapFlags flags) { return VkMemoryHeap{mib << 20, flags}; };
    struct Restore {
        ~Restore() { g_fakeCard.reset(); }
    } restore;
    const std::tuple<const char*, FakeCard, std::uint64_t> cards[] = {
        {"a discrete card of 8 GiB", {VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, {heap(256, kOwn), heap(65536, 0), heap(8192, kOwn)}}, 512},
        {"a discrete card of 6.5 GiB, its largest heap first", {VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, {heap(6656, kOwn), heap(256, kOwn)}}, 416},
        {"a discrete card of 4 GiB", {VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, {heap(65536, 0), heap(4096, kOwn)}}, 320},
        {"graphics in the processor", {VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, {heap(16384, kOwn)}}, 384},
        {"a virtual card", {VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU, {heap(16384, kOwn)}}, 384},
        {"a processor drawing", {VK_PHYSICAL_DEVICE_TYPE_CPU, {heap(65536, kOwn)}}, 384}};
    const Files files = effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}});
    const std::string scene = sceneJson(effectLayer(R"({"file": "effects/invert/effect.json"})", 1, "50 25 0", "8192 8192"));
    for (const auto& [name, card, mib] : cards) {
        g_fakeCard = card;
        const std::uint64_t got = wallpaperx::we::sceneMemoryLimit(g->device);
        check(got == mib * kMiB, std::format("{} gives one scene {} MiB", name, mib).c_str());
        if (got != mib * kMiB) std::fprintf(stderr, "  got %.2f MiB\n", double(got) / double(kMiB));
        // 512 MiB of canvases and one small picture, so past every limit here.
        std::string refused;
        try {
            if (!live(scene, files, {}, kComposeAssets, std::nullopt, 200, 100, {std::nullopt, wallpaperx::TextureResolution::Automatic})) return;
        } catch (const wallpaperx::WallpaperContentError& e) {
            refused = e.what();
        }
        check(refused.ends_with(std::format("graphics card is {}.0 MiB", mib)),
              std::format("a renderer given no limit takes that of {}: {}", name, refused).c_str());
        g_fakeCard.reset();
    }
}

// Pictures of 1024 x 1024 red and 512 x 512 green, 4 and 1 MiB, and a layer kind of each.
Files bigPictures()
{
    Files files = {{"materials/big.tex", texture(1024, 1024, std::vector<Rgba>(1024 * 1024, kRed))},
                   {"materials/mid.tex", texture(512, 512, std::vector<Rgba>(512 * 512, kGreen))}};
    addLayerKind(files, "big", R"("shader": "plain", "blending": "translucent", "textures": ["big"])");
    addLayerKind(files, "mid", R"("shader": "plain", "blending": "translucent", "textures": ["mid"])");
    return files;
}

// The pictures halved, by the first letters of their files: "big" "mid".
std::string halvedIn(const SceneRenderer& renderer)
{
    std::string out;
    for (const SceneRenderer::Shrunk& shrunk : renderer.textureMemory().shrunk) {
        for (const char* name : {"big", "mid"}) {
            if (shrunk.file.contains(name)) out += std::string(out.empty() ? "" : " ") + name;
        }
    }
    return out;
}

// GOAL (P4.392, P4.393, P4.140): to the byte, a scene over its limit, with the automatic resolution, has only as many pictures halved as it takes, the
//       largest first; every effect is still drawn; with all of them halved and one byte short it is refused
//       with what it needs and the limit, and no picture was sent to the card.
// WHY-THIS-SHAPE: without a first target the canvases are of the layer's own 40 x 20, twice, so what the scene
//       takes is known to the byte and each limit is at an edge: a limit between two would let an off-by-one
//       or a thing left uncounted pass.
// CONTROL: (control_batch.sh, T81b, each restored green, we_render --phase fitted) in backend/daemon/we_render/scene_renderer.cpp
//       budget(): refusing nothing -> "FAIL: a scene one byte over ..."; dropping the effects of a scene with
//       pictures halved -> "FAIL: no effect is left out ..."; fitted() not counting the canvases -> "FAIL: at a limit of ...";
//       the need given unhalved in budget()'s refusal -> "FAIL: the refusal gives what the scene needs ..."; build() uploading its
//       placeholder before budget() (T46a) -> "FAIL: a scene refused sends no picture ...".
void fitted()
{
    if (gpu() == nullptr) return;
    const Files files = joined({effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}), bigPictures()});
    const std::string scene = sceneJson(R"({"id": 1, "image": "models/big.json", "origin": "50 25 0", "size": "40 20",
                                            "effects": [{"file": "effects/invert/effect.json"}]},
                                           {"id": 2, "image": "models/mid.json", "origin": "90 25 0", "size": "10 10"})");
    constexpr std::uint64_t kMiB = 1ull << 20;
    constexpr std::uint64_t canvases = 2 * 40 * 20 * 4, big = 4 * kMiB, mid = kMiB;
    const auto built = [&](std::uint64_t limit) {
        return live(scene, files, {}, kComposeAssets, std::nullopt, 200, 100, wallpaperx::we::SceneMemory{limit, wallpaperx::TextureResolution::Automatic});
    };
    const std::tuple<std::uint64_t, const char*, std::uint64_t> limits[] = {{big + mid + canvases, "", big + mid},
                                                                            {big + mid + canvases - 1, "big", big / 4 + mid},
                                                                            {big / 4 + mid + canvases, "big", big / 4 + mid},
                                                                            {big / 4 + mid + canvases - 1, "big mid", big / 4 + mid / 4},
                                                                            {big / 4 + mid / 4 + canvases, "big mid", big / 4 + mid / 4}};
    for (const auto& [limit, halved, held] : limits) {
        std::unique_ptr<Live> made;
        const auto log = stderrOf([&] { made = built(limit); });
        if (!made || !log) return;
        // CONTROL: (as above) the line left out, or written once for each picture -> this check.
        const std::string_view line = "SceneRenderer: the scene's textures take ";
        const std::size_t first = log->find(line);
        const bool once = first != std::string::npos && log->find(line, first + 1) == std::string::npos;
        const bool names = log->contains("\"materials/big.tex\"") == std::string_view(halved).contains("big") &&
                           log->contains("\"materials/mid.tex\"") == std::string_view(halved).contains("mid");
        check((*halved == '\0' ? first == std::string::npos : once) && names, "one line of the log names every picture halved, and none is written without any");
        const SceneRenderer& renderer = *made->renderer;
        const std::string got = halvedIn(renderer);
        const std::uint64_t holds = renderer.textureMemory().held;
        check(got == halved && holds == held, std::format("at a limit of {} bytes the pictures halved are \"{}\"", limit, halved).c_str());
        if (got != halved || holds != held) std::fprintf(stderr, "  got \"%s\", %llu bytes held\n", got.c_str(), (unsigned long long)holds);
        check(renderer.effectsDrawn() == 1 && effectsNotDrawn(renderer) == 0, "no effect is left out to fit a scene in its limit");
        const Frame frame = made->at(0);
        checkPixel(frame, 100, 50, {0, 255, 255, 255}, "the effect is drawn over the picture fitted in");
        checkPixel(frame, 180, 50, kGreen, "the other picture is drawn as before");
    }
    const auto refusedAt = [&](std::uint64_t limit) {
        const int images = g_imagesCreated;
        std::string refused;
        try {
            if (!built(limit)) return std::string("(harness)");
        } catch (const wallpaperx::WallpaperContentError& e) {
            refused = e.what();
        }
        // The target live() draws on comes after the renderer, so a refusal makes no image at all.
        checkCount(g_imagesCreated - images, 0, "a scene refused sends no picture to the card");
        return refused;
    };
    const std::string byOne = refusedAt(big / 4 + mid / 4 + canvases - 1);
    check(!byOne.empty(), "a scene one byte over with every picture halved is refused");
    const std::string refused = refusedAt(kMiB);
    check(refused.starts_with("this scene needs 1.3 MiB") && refused.ends_with("is 1.0 MiB"),
          ("the refusal gives what the scene needs, halved, and the limit: " + refused).c_str());
}

// GOAL (P4.394): whether a scene is refused and which of its pictures are halved is the same at any zoom, off the
//       screen too, and whichever screen is first; built zoomed in it holds no more than the limit, its words no
//       more than they are counted at, and its effects no less than covering the largest screen takes.
// WHY-THIS-SHAPE: the layer asks 32 MiB of canvases to cover 2560 x 1440 and over 100 to cover 1440 x 2560, 137 at
//       its own size, which a zoom of 4 asks: a count that followed the zoom or the first screen would change
//       the answer at each of the first four limits. These stand a little either side of what the scene needs,
//       read from its own refusal at 1 MiB; the fifth leaves the canvases room for their next step, 110 MiB, only
//       if the 5 of the pictures were forgotten. The words, 5 MiB as counted, would take 32 at a zoom of 4.
//       The canvases are counted by the pixels of the images made to be drawn onto, as canvasBytes() is as the
//       driver pads it, 5 MiB more here; the half MiB spare is for the test's own target among them.
// CONTROL: (control_batch.sh, T46a, each restored green, we_render --phase sameVerdict) in backend/daemon/we_render/scene_renderer.cpp
//       firstScale(): counting at the first target's placement, or at the first target alone -> "FAIL: a scene gets
//       the same answer ..."; textLayer() drawing the words as large as the zoom asks -> "FAIL: words are built no
//       larger ..." and, as a second run, "FAIL: words take nothing from the effects ..."; the canvases' room not
//       less the pictures -> "FAIL: what a scene holds once built ...".
void sameVerdict()
{
    if (gpu() == nullptr) return;
    const Files files = joined({effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}), bigPictures(),
                                {{"fonts/block.ttf", blockFont()}}});
    const std::string scene = sceneJson(R"({"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "6000 3000",
                                            "scale": "0.0166667 0.0166667 1", "effects": [{"file": "effects/invert/effect.json"}]},
                                           {"id": 2, "image": "models/big.json", "origin": "20 25 0", "size": "10 10"},
                                           {"id": 3, "image": "models/mid.json", "origin": "80 25 0", "size": "10 10"},
                                           {"id": 4, "text": "AA", "font": "fonts/block.ttf", "pointsize": 7.4, "origin": "50 25 0"})");
    constexpr double kMiB = 1 << 20;
    constexpr std::array<std::array<std::uint32_t, 2>, 2> screens{{{2560, 1440}, {1440, 2560}}};
    const std::pair<const char*, Placement> placements[] = {{"covering", {}},
                                                            {"at a zoom of 4", {PositionMode::Free, 4.0, 0, 0}},
                                                            {"at a zoom of 0.5", {PositionMode::Free, 0.5, 0, 0}},
                                                            {"off the screen", {PositionMode::Free, 1.0, 8.0, 0}}};
    struct Built {
        std::string answer; // "halved: " and which, or the refusal
        double textures = 0, canvases = 0, text = 0;
    };
    const auto build = [&](double limitMib, std::size_t screen, const Placement& placement) -> std::optional<Built> {
        const auto drawnOnto = [] {
            std::uint64_t pixels = 0;
            for (const auto& [image, size] : g_drawnOnto) pixels += size;
            return pixels;
        };
        const std::uint64_t before = drawnOnto();
        try {
            const auto made = live(scene, files, {}, kTextAssets,
                                   SceneRenderer::FirstTarget{screens[screen][0], screens[screen][1], placement, {screens.begin(), screens.end()}}, 200,
                                   100, wallpaperx::we::SceneMemory{std::uint64_t(limitMib * kMiB), wallpaperx::TextureResolution::Automatic});
            if (!made) return std::nullopt;
            const SceneRenderer& renderer = *made->renderer;
            return Built{"halved: " + halvedIn(renderer), double(renderer.textureMemory().held) / kMiB, double((drawnOnto() - before) * 4) / kMiB,
                         double(renderer.textBytes()) / kMiB};
        } catch (const wallpaperx::WallpaperContentError& e) {
            return Built{e.what()};
        }
    };
    const auto least = build(1, 1, Placement{});
    if (!least) return;
    double needs = 0;
    const bool read = std::sscanf(least->answer.c_str(), "this scene needs %lf MiB", &needs) == 1;
    check(read && needs > 100 && needs < 130, ("a scene past its limit says what it needs: " + least->answer).c_str());
    if (!read) return;
    // Covering the largest screen with room to spare: what the words and the effects are counted at.
    const auto counted = build(needs + 60, 1, Placement{});
    if (!counted) return;
    int answers = 0;
    for (const auto& [over, want] : {std::pair{-0.3, "this scene needs "}, {0.3, "halved: big mid"}, {1.1, "halved: big"}, {4.1, "halved: "}, {9.5, "halved: "}}) {
        for (std::size_t screen = 0; screen < screens.size(); ++screen) {
            for (const auto& [name, placement] : placements) {
                const double limit = needs + over;
                const auto got = build(limit, screen, placement);
                if (!got) return;
                ++answers;
                const std::string where = std::format("{}, {} x {} first, limit {:.1f} MiB", name, screens[screen][0], screens[screen][1], limit);
                const bool refusal = over < 0;
                const bool same = refusal ? got->answer.starts_with(std::format("this scene needs {:.1f} MiB", needs)) : got->answer == want;
                check(same, ("a scene gets the same answer at any zoom and whichever screen is first: " + where).c_str());
                if (!same) std::fprintf(stderr, "  got \"%s\"\n", got->answer.c_str());
                if (refusal || !got->answer.starts_with("halved")) continue;
                const bool within = got->textures + got->canvases + got->text <= limit + 0.5;
                check(within, ("what a scene holds once built is within its limit: " + where).c_str());
                check(got->text > 0 && got->text <= counted->text + 0.001, ("words are built no larger than they are counted: " + where).c_str());
                const bool zoomedIn = placement.mode == PositionMode::Free && placement.zoom > 1;
                if (zoomedIn) check(got->canvases >= counted->canvases - 0.01, ("words take nothing from the effects of a scene built zoomed in: " + where).c_str());
                if (!within || got->text > counted->text + 0.001 || (zoomedIn && got->canvases < counted->canvases - 0.01)) {
                    std::fprintf(stderr, "  textures %.2f, canvases %.2f, text %.2f MiB\n", got->textures, got->canvases, got->text);
                }
            }
        }
    }
    std::printf("we_render_test: sameVerdict: needs %.1f MiB; counted: canvases %.1f, text %.2f; %d answers\n", needs, counted->canvases, counted->text,
                answers);
    // COVERAGE-ASSERT: five limits, two screens, four placements.
    checkCount(answers, 40, "every limit was asked on both screens at every placement");
}

// GOAL (P4.395): a scene that runs is not refused by longer words, a zoom, a layer grown by a setting or a larger
//       screen, though a build as it then stands would be, and is.
// WHY-THIS-SHAPE: the same words and limit twice, once reached while running and once built with, so the running
//       half cannot pass for a scene that fitted all along. CanvasShortfall::Throw is the pass's own, which may
//       refuse for memory.
// CONTROL: (control_batch.sh, T81b, each restored green, we_render --phase runningPastLimit) in backend/daemon/we_render/scene_renderer.cpp:
//       textCanvasSizes() refusing a scene where it falls short -> "FAIL: a running scene is not refused ...";
//       budget() refusing nothing -> "FAIL: the same scene built with those words is refused".
void runningPastLimit()
{
    const Files files = joined({effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                                {{"fonts/block.ttf", blockFont()}}});
    // An em of 1000 units: two canvases of each character take 8 MiB, and its picture one.
    const std::string scene = sceneJson(R"({"id": 1, "text": {"user": "words", "value": ""}, "font": "fonts/block.ttf", "pointsize": 240,
                                            "origin": "50 25 0", "scale": {"user": "size", "value": "1 1 1"}, "effects": [{"file": "effects/invert/effect.json"}]})");
    const auto settings = [](const char* words, double size) {
        return std::array{setting("words", Setting::Type::TextInput, std::string(words)), setting("size", Setting::Type::Slider, size)};
    };
    const wallpaperx::we::SceneMemory kMemory{24ull << 20, wallpaperx::TextureResolution::Automatic};
    {
        const auto start = settings("A", 1);
        auto made = live(scene, files, start, kTextAssets, std::nullopt, 200, 100, kMemory);
        if (!made) return;
        SceneRenderer& renderer = *made->renderer;
        std::string refused;
        int steps = 0;
        const auto step = [&](const char* what, auto&& change, std::uint32_t width = 200, std::uint32_t height = 100) {
            if (!refused.empty()) return;
            try {
                change();
                renderer.prepare(width, height, CanvasShortfall::Throw);
                checkPixel(made->again(), 100, 50, kBlack, std::format("a running scene is drawn on after {}", what));
                ++steps;
            } catch (const std::exception& e) {
                refused = std::format("{}: {}", what, e.what());
            }
        };
        step("longer words", [&] { renderer.apply(settings("AAAA", 1)); });
        step("a zoom", [&] { renderer.place(Placement{PositionMode::Free, 4.0, 0, 0}); });
        step("a layer grown by a setting", [&] { renderer.apply(settings("AAAA", 8)); });
        step("a larger screen", [&] { renderer.place(Placement{}); }, 4000, 2000);
        check(refused.empty() && steps == 4, ("a running scene is not refused for what it grows to: " + refused).c_str());
    }
    std::string refused;
    try {
        const auto start = settings("AAAA", 1);
        if (!live(scene, files, start, kTextAssets, std::nullopt, 200, 100, kMemory)) return;
    } catch (const wallpaperx::WallpaperContentError& e) {
        refused = e.what();
    }
    check(refused.ends_with("is 24.0 MiB"), ("the same scene built with those words is refused: " + refused).c_str());
}

// GOAL (P4.327, P4.328): pictures that outgrew what they need give their room back to one that needs it, and a text layer's
//       canvases made small for want of room grow once there is more, by prepare() alone: no keep(), and no
//       wait for the GPU.
// WHY-THIS-SHAPE: a clock that draws on never reaches keep(). "AA" of 500 x 250 units takes half a MiB at a
//       scale of 1 and the 8 MiB limit at 8, so four at 8 fill the texts' 32 MiB; a scale bound to a setting
//       changes what each needs and not its words. The effect layer's canvases take 365 MiB, which fit the
//       384 beside its own picture and not beside three more at 8 MiB. Waits are counted with frames just
//       submitted and not waited for, as a wait for one already done is no wait.
// CONTROL: control_batch.sh, we_render --phase textGivesBack, backend/daemon/we_render/scene_renderer.cpp (prepare() waiting T40b, all others T81b,
//       each restored green), the FAIL line its check's own text. prepare() waiting for every frame -> "room is
//       given back with no wait ..." and "a text layer's canvases grow with no wait ..."; the texts' bound not
//       taken -> "texts past their room ...", "texts that all need more ..."; refreshTexts() always asking for
//       room back -> "pictures larger than they need stay ..."; fitTexts() leaving pictures as they are where
//       room is short -> "... give their room ..."; no text redrawn for a gain -> "the text that grew last ...";
//       refreshTexts() drawing one that fell short again each time -> "texts short of room are not ...";
//       refreshTexts() calling remake() while canvases are short, and that making them though their sizes stand (either alone changes nothing) -> "canvases short of room ..."; `refit` without m_textCanvasShort,
//       then room not asked back for canvases -> "... canvases grow to their size ..."; the effect's draw left
//       out -> "the words are drawn on their canvases grown"; a kept canvas always given its new size -> "a kept
//       canvas stays ...". The texts' bound, room always asked back, pictures left as
//       they are, no gain and drawing again each time: again T88b, 2026-12-29; the three on canvases short of room
//       and on their growing: again T88c, 2026-12-30.
void textGivesBack()
{
    const auto size = [](const char* name, double value) { return setting(name, Setting::Type::Slider, value); };
    // `written`: the words as the scene writes them, in JSON.
    const auto text = [](int id, const char* scale, const char* written = R"("AA")") {
        return std::format(R"({{"id": {}, "text": {}, "font": "fonts/block.ttf", "pointsize": 60, "origin": "50 25 0", "scale": {{"user": "{}", "value": "1 1 1"}}}})",
                           id, written, scale);
    };
    const auto mib = [](std::uint64_t bytes) { return double(bytes) / (1 << 20); };
    {
        const Setting settings[] = {size("many", 8), size("one", 1)};
        auto scene = live(sceneJson(text(1, "many") + "," + text(2, "many") + "," + text(3, "many") + "," + text(4, "many") + "," + text(5, "one")),
                          {{"fonts/block.ttf", blockFont()}}, settings, kTextAssets);
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        const auto prepared = [&] {
            renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
            return renderer.textBytes();
        };
        const std::uint64_t full = prepared();
        drawUnwaited(*scene);
        const int waits = g_fenceWaits;
        renderer.apply(std::array{size("many", 1), size("one", 1)});
        const std::uint64_t still = prepared();
        renderer.apply(std::array{size("one", 8)});
        const std::uint64_t moved = prepared();
        checkCount(g_fenceWaits - waits, 0, "room is given back with no wait for the GPU");
        std::printf("we_render_test: textGivesBack: pictures %.1f MiB, %.1f once four need less, %.1f once the fifth needs more\n", mib(full),
                    mib(still), mib(moved));
        check(full > (28u << 20) && full <= (32u << 20), "texts past their room share it");
        check(still == full, "pictures larger than they need stay while their room is not wanted");
        check(moved > (8u << 20) && moved < (14u << 20), "pictures larger than they need give their room to one that needs it");

        // GOAL: which text asked first makes no difference: none takes more than any other may, so alike ones get alike.
        // WHY-THIS-SHAPE: the fifth grows last. Emptying the rest off every target, where nothing asks for a
        //       larger picture, leaves its bytes alone to read.
        renderer.apply(std::array{size("many", 8)});
        const std::uint64_t shared = prepared();
        const int images = g_imagesCreated;
        for (int i = 0; i < 5; ++i) prepared();
        checkCount(g_imagesCreated - images, 0, "texts short of room are not drawn again while there is no more of it");
        std::printf("we_render_test: textGivesBack: all five at 8: %.1f MiB\n", mib(shared));
        check(shared > (28u << 20) && shared <= (32u << 20), "texts that all need more share the room they have");
    }
    {
        // The texts' 32 MiB, taken by four before the fifth grows.
        const Setting settings[] = {size("many", 8), size("one", 1), setting("words", Setting::Type::TextInput, std::string("AA"))};
        std::string objects;
        for (int id = 1; id <= 4; ++id) objects += text(id, "many", R"({"user": "words", "value": ""})") + ",";
        auto scene = live(sceneJson(objects + text(5, "one")), {{"fonts/block.ttf", blockFont()}}, settings, kTextAssets);
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        renderer.apply(std::array{size("one", 8)});
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        renderer.place(Placement{PositionMode::Free, 1.0, 8.0, 0});
        renderer.apply(std::array{setting("words", Setting::Type::TextInput, std::string())});
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        std::printf("we_render_test: textGivesBack: the last to grow has %.1f MiB\n", mib(renderer.textBytes()));
        check(renderer.textBytes() > (5u << 20) && renderer.textBytes() < (7u << 20), "the text that grew last has as large a share as the others");
    }
    const Files files = joined({effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                                {{"fonts/block.ttf", blockFont()}}});
    const auto words = [](const char* value) { return setting("words", Setting::Type::TextInput, std::string(value)); };
    {
        // Built at a scale of 1, so the budget sets no more aside for them than that.
        const Setting settings[] = {size("many", 1), words("")};
        auto scene = live(sceneJson(text(1, "many") + "," + text(2, "many") + "," + text(3, "many") + R"(, {"id": 4, "text": {"user": "words", "value": ""},
                                    "font": "fonts/block.ttf", "pointsize": 1659.6, "origin": "50 25 0", "effects": [{"file": "effects/invert/effect.json"}]})"),
                          files, settings, kTextAssets);
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        renderer.apply(std::array{size("many", 8)});
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        renderer.apply(std::array{words("A")});
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        const std::uint64_t small = renderer.canvasBytes();
        scene->again();
        const int images = g_imagesCreated;
        for (int i = 0; i < 5; ++i) renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        checkCount(g_imagesCreated - images, 0, "canvases short of room are not made again while there is no more of it");
        drawUnwaited(*scene);
        const int waits = g_fenceWaits;
        renderer.apply(std::array{size("many", 1)});
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        checkCount(g_fenceWaits - waits, 0, "a text layer's canvases grow with no wait for the GPU");
        std::printf("we_render_test: textGivesBack: canvases %.1f MiB beside large pictures, %.1f once they need less\n", mib(small), mib(renderer.canvasBytes()));
        check(renderer.canvasBytes() > small && renderer.canvasBytes() > (360u << 20), "a text layer's canvases grow to their size once there is room");
        checkPixel(scene->again(), 100, 50, kBlack, "the words are drawn on their canvases grown");
    }
    // GOAL: a canvas kept from frame to frame follows its words' size only where that costs the words no
    //       sharpness.
    // WHY-THIS-SHAPE: at an em of 4000 units the kept pictures of "AA" take 244 MiB and leave its others 132 of
    //       the 244 they ask; left as "A" had them, at 122, the others fit whole.
    {
        const Setting settings[] = {words("A")};
        auto scene = live(sceneJson(R"({"id": 1, "text": {"user": "words", "value": ""}, "font": "fonts/block.ttf", "pointsize": 960,
                                        "origin": "50 25 0", "effects": [{"file": "effects/trail/effect.json"}]})"),
                          joined({{{"fonts/block.ttf", blockFont()}}, trailFiles()}), settings, kTextAssets);
        if (!scene) return;
        SceneRenderer& renderer = *scene->renderer;
        const std::uint64_t kept = renderer.keptCanvasBytes();
        renderer.apply(std::array{words("AA")});
        renderer.prepare(200, 100, CanvasShortfall::DrawSmaller);
        std::printf("we_render_test: textGivesBack: kept %.1f MiB, then %.1f, the others %.1f\n", mib(kept), mib(renderer.keptCanvasBytes()),
                    mib(renderer.canvasBytes()));
        check(renderer.effectsDrawn() == 1 && renderer.keptCanvasBytes() == kept && renderer.canvasBytes() > (240u << 20),
              "a kept canvas stays as it is where its new size would cost the words their sharpness");
    }
}

// GOAL (P4.326): a scene first built off its target has its words drawn for the size they have in view.
// CONTROL: control_batch.sh, we_render --phase textOffScreen, backend/daemon/we_render/scene_renderer.cpp (T46a,
//       restored green): textLayer() choosing the words' first size without asking whether the scene is off its
//       target, so at its canvases' least scale -> "FAIL: words built off the target ..." (again T88b, 2026-12-29).
void textOffScreen()
{
    const Files extra = {{"fonts/block.ttf", blockFont()}};
    const std::string scene = sceneJson(R"({"id": 1, "text": "AA", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "50 25 0"})");
    const auto built = [&](const Placement& first) -> std::optional<std::uint64_t> {
        auto made = live(scene, extra, {}, kTextAssets, SceneRenderer::FirstTarget{200, 100, first, {{200, 100}}});
        if (!made) return std::nullopt;
        return made->renderer->textBytes();
    };
    const auto in = built(Placement{PositionMode::Free, 1.0, 0, 0});
    const auto off = built(Placement{PositionMode::Free, 1.0, 8.0, 0});
    if (!in || !off) return;
    // An em of 10 units is 20 of the target's pixels, so "AA" is at least 40 x 20 of them.
    check(*in >= 800 && *off == *in, std::format("words built off the target take what they take in view: {}, {}", *off, *in).c_str());
}

// GOAL: effects run over a text layer, whose canvases follow its words.
// WHY-THIS-SHAPE: the words grow threefold after the canvases are made, so ones left as they were cut the
//       words or stretch them; one set of words would fit whatever rectangle it was built with.
// CONTROL: control_batch.sh, we_render --phase textEffects, backend/daemon/we_render/scene_renderer.cpp (T40a,
//       each restored green): textLayer() building no effects -> "FAIL: an effect on a text layer builds"; the
//       effect's draw left out -> "FAIL: an effect runs over a text layer's picture"; the draws given the
//       rectangle they were built with, not TextLayer::area as the words have it -> "FAIL: an effect's canvases grow with
//       the words", "... longer words start ..."; the canvas laid in 10 units too wide -> "FAIL: an effect's
//       canvases end with the words". All but the effect's draw again T88b, 2026-12-29, the last T88c, 2026-12-30.
void textEffects()
{
    const Files effect = effectFiles("swap", R"({"material": "materials/effects/swap.json"})", "",
                                     {{"swap", R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() { vec4 c = texSample2D(g_Texture0, v_TexCoord); gl_FragColor = vec4(c.b, c.g, c.r, c.a); }
)"}});
    const Setting settings[] = {setting("words", Setting::Type::TextInput, std::string("A"))};
    auto scene = live(sceneJson(R"({"id": 1, "text": {"user": "words", "value": ""}, "font": "fonts/block.ttf", "pointsize": 2.4,
                                    "origin": "20 25 0", "horizontalalign": "left", "color": "1 0 0",
                                    "effects": [{"file": "effects/swap/effect.json"}]})"),
                      joined({{{"fonts/block.ttf", blockFont()}}, effect}), settings, kTextAssets);
    if (!scene) return;
    checkCount(int(scene->renderer->effectsDrawn()), 1, "an effect on a text layer builds");
    checkPixel(scene->at(0), 50, 50, kBlue, "an effect runs over a text layer's picture");
    scene->renderer->apply(std::array{setting("words", Setting::Type::TextInput, std::string("AAA"))});
    scene->renderer->prepare(200, 100, CanvasShortfall::Throw);
    const Frame longer = scene->again();
    checkPixel(longer, 42, 50, kBlue, "longer words start where the shorter did");
    checkPixel(longer, 97, 50, kBlue, "an effect's canvases grow with the words");
    checkPixel(longer, 103, 50, kClear, "an effect's canvases end with the words");
}

// Each pixel the mean of 25 around it, colour and opacity each by itself, as the stock blur mixes them. A canvas has a pixel a unit, so it reaches 5 of the target's.
constexpr const char* kSpreadEffect = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Texture0Resolution;
varying vec2 v_TexCoord;
void main() {
    vec4 sum = vec4(0.0, 0.0, 0.0, 0.0);
    for (int i = -2; i <= 2; ++i) for (int j = -2; j <= 2; ++j) sum += texSample2D(g_Texture0, v_TexCoord + vec2(float(i), float(j)) / g_Texture0Resolution.xy);
    gl_FragColor = sum / 25.0;
}
)";
// The same 25 five pixels apart: it reaches 10 units.
const std::string kWideEffect = [] {
    std::string out = kSpreadEffect;
    const std::string_view step = "vec2(float(i), float(j))";
    return out.replace(out.find(step), step.size(), "5.0 * vec2(float(i), float(j))");
}();
constexpr const char* kSpreads = R"(, "effects": [{"file": "effects/spread/effect.json"}])";
// Two colours and a part of the frame, whose every pixel is a mix of the two: how many are not, and how many are truly mixed.
struct Mixes {
    int foreign = 0, soft = 0;
};
Mixes mixesOf(const Frame& f, Rgba one, Rgba other, const std::function<bool(int, int)>& there)
{
    const std::array<double, 3> from{double(one.r), double(one.g), double(one.b)}, way{double(other.r) - one.r, double(other.g) - one.g, double(other.b) - one.b};
    Mixes out;
    for (std::uint32_t y = 0; y < f.height; ++y) for (std::uint32_t x = 0; x < f.width; ++x) {
        if (!there(int(x), int(y))) continue;
        const Rgba p = f.at(x, y);
        const std::array<double, 3> got{p.r - from[0], p.g - from[1], p.b - from[2]};
        const double share = std::clamp((got[0] * way[0] + got[1] * way[1] + got[2] * way[2]) / (way[0] * way[0] + way[1] * way[1] + way[2] * way[2]), 0.0, 1.0);
        double off = 0;
        for (std::size_t i = 0; i < 3; ++i) off = std::max(off, std::abs(got[i] - share * way[i]));
        out.foreign += off > 5;
        out.soft += share > 0.1 && share < 0.9;
    }
    return out;
}

// GOAL (P4.737): under an effect that mixes pixels, every pixel by the edge of a text's box, of its letters within and past the box, of a box without words and of words without one, plain, outlined or with a shadow, is a mix of what lies there and nothing else; also as words and box come and go. With a shadow, the letter's edges away from it stay the letter's, or its outline's, the shadow's stay the shadow's, also under an effect that reaches 10 units, and one of opacity 0 leaves no rim.
// WHY-THIS-SHAPE: what the mix is depends on the effect, so a pixel is not held to one value but to the line between the two colours that meet there: a rim of a third colour leaves it, as the words' red around the green box or black around either. The parts asked about lie farther from any third colour than the effect reaches, and from where the colours of letter and shadow meet, over four pixels.
// COVERAGE-ASSERT: pixels truly between the two are counted in each part, as one with sharp edges alone would have no rim to find.
// CONTROL: control_batch.sh 2026-12-30 (T88c), each restored green, Lavapipe, --phase textEdges, the line of the part named. backend/daemon/we_render/styled_text_shader.h: clear pixels around the box left in the words' colour (e_rim) -> "words on a box, around the box"; the words' colour not mixed with the box's (e_in) -> "... around the letter: its edge is mixed at all" (the colour line stays green, as all of it is red then); that mix not divided by what both cover (e_half) -> "half clear words ..."; nothing past the box counted nearer than it (e_pastlook) -> "an outlined letter past its box"; the shadow not counted there (e_boxed) -> "a box with a shadow past it, the shadow itself".
//       The same file, clear pixels: the shadow's colour for all (e_away, e_soft) -> "a letter with a shadow, away from it", "a letter with a soft shadow, ..."; the letter's for all (e_shadow) -> "a shadow without a box"; the shadow's where there is none to see (e_none, e_black) -> "a letter with a shadow of opacity 0", "words whose box is off"; the letter's colour under an outline (e_awayline) -> "an outlined letter with a shadow, away from it"; what is too thin to be seen counted as something (e_thin) -> "a letter under the last of a soft shadow".
//       backend/daemon/we_render/scene_renderer.cpp: clearColor() black for a box (e_empty) -> "a box without words", or for words (e_words) or the letters' colour under an outline (e_under) -> "an outline that moves ..."; the words' draw kept to what is painted under a shadow (e_draw) -> "a letter with a shadow, the shadow itself"; makeText() not calling markOutside() (e_past) -> "a letter past its box". backend/daemon/we_render/text_picture.cpp: draw() telling distances only as far as the picture's reach (e_far) -> "a shadow under a wider effect".
void textEdges()
{
    const Files spread = effectFiles("spread", R"({"material": "materials/effects/spread.json"})", "", {{"spread", kSpreadEffect}}), files = joined({kBlock, spread});
    const Files wide = joined({kBlock, effectFiles("spread", R"({"material": "materials/effects/spread.json"})", "", {{"spread", kWideEffect.c_str()}})});
    const auto everywhere = [](int, int) { return true; };
    const auto held = [](const Frame& f, Rgba one, Rgba other, const std::function<bool(int, int)>& there, const std::string& what, int least = 10) {
        const Mixes got = mixesOf(f, one, other, there);
        checkCount(got.foreign, 0, what + ": no colour that is not theirs");
        check(got.soft >= least, std::format("{}: its edge is mixed at all: {}", what, got.soft).c_str());
    };
    const auto words = [](const char* value) { return setting("words", Setting::Type::TextInput, std::string(value)); };
    const auto box = [](bool on) { return setting("box", Setting::Type::Bool, on); };
    const std::string onBox = R"(, "opaquebackground": {"user": "box", "value": true}, "backgroundcolor": "0 1 0")";
    const auto text = [](const std::string& written, const std::string& more, const char* origin = "20 25 0") {
        return std::format(R"({{"id": {}, "text": {}, "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "{}", "horizontalalign": "left", "verticalalign": "center", "color": "1 0 0"{}{}}})", origin[3] == '2' ? 1 : 2, written, origin, more, kSpreads);
    };
    {
        // The letter from 40 to 60 both ways, its box from 30 to 70.
        const Setting start[] = {words("A"), box(true)};
        auto drawn = live(sceneJson(text(R"({"user": "words", "value": ""})", onBox + R"(, "padding": 5)")), files, start, kTextAssets);
        if (!drawn) return;
        for (int round = 0; round < 2; ++round) for (const auto& [letters, boxed] : {std::pair{"A", true}, {"", true}, {"A", true}, {"A", false}, {"", false}, {"", true}, {"A", false}}) {
            drawn->renderer->apply(std::array{words(letters), box(boxed)});
            const Frame f = sizedAt(*drawn, 0);
            const bool any = *letters != 0;
            const std::string name = any ? boxed ? "words on a box" : "words whose box is off" : boxed ? "a box without words" : "neither";
            if (any && boxed) {
                held(f, kClear, kGreen, [](int x, int y) { return x < 34 || x >= 66 || y < 34 || y >= 66; }, name + ", around the box");
                held(f, kGreen, kRed, [](int x, int y) { return x >= 36 && x < 64 && y >= 36 && y < 64; }, name + ", around the letter");
            } else if (any || boxed) held(f, kClear, any ? kRed : kGreen, everywhere, name);
            else checkCount(mixesOf(f, kClear, kRed, everywhere).soft + mixesOf(f, kClear, kGreen, everywhere).foreign, 0, name + ": nothing is drawn");
        }
    }
    if (auto drawn = live(sceneJson(text(R"("A")", R"(, "alpha": 0.5, "opaquebackground": true, "backgroundcolor": "0 1 0", "padding": 5)")), files, {}, kTextAssets); drawn) {
        const Rgba onIt = mixed(mixed(kClear, kGreen, 0.5), kRed, 0.5), got = sizedAt(*drawn, 0).at(50, 50);
        check(std::abs(got.r - onIt.r) <= 3 && std::abs(got.g - onIt.g) <= 3 && std::abs(got.b - onIt.b) <= 3, std::format("half clear words on a half clear box take no more of its colour than it shows: {} {} {}, not {} {} {}", got.r, got.g, got.b, onIt.r, onIt.g, onIt.b).c_str());
    }
    for (const bool outlined : {false, true}) {
        // A font whose letters are twice as high as it says: the letter from 35 down to 55, its box from 45 and from 20 to 80 across; an outline 8 farther each way.
        const std::string blue = member(look::kOutline, "true") + member(look::kOutlineWidth, "4") + member(look::kOutlineColor, R"("0 0 1")");
        auto drawn = live(sceneJson(text(R"("A")", R"(, "opaquebackground": true, "backgroundcolor": "0 1 0", "padding": "10 0")" + (outlined ? blue : ""))), joined({{{"fonts/block.ttf", blockFont({.ascent = 500})}}, spread}), {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        const std::string name = outlined ? "an outlined letter past its box" : "a letter past its box";
        held(f, kClear, outlined ? kBlue : kRed, [&](int x, int y) { return y < (outlined ? 29 : 40) && x >= 46 && x < 54; }, name, 5);
        held(f, kClear, kGreen, [&](int x, int y) { return (x < 27 || x >= 73) && y >= 49 && y < 52; }, name + ", the box to its sides", 5);
    }
    {
        // An outline of 3 units that grows, on a canvas with room for it; under it a shadow alone, from 70 to 90 across.
        const std::string grows = member(look::kOutline, "true") + member(look::kOutlineColor, R"("0 1 0")") + member(look::kOutlineWidth, std::format(R"({{"animation": {{"c0": [{}], "options": {{"fps": 10, "length": 20, "mode": "single"}}}}, "value": 3}})", keys({{0, 3}, {20, 5}})));
        const std::string shadow = member(look::kShadow, "true") + member(look::kShadowRadius, "0") + member(look::kShadowColor, R"("0 0 1")") + member(look::kShadowOffset, R"("15 0")");
        auto drawn = live(sceneJson(text(R"("A")", grows) + "," + text(R"("A")", shadow, "20 8 0")), files, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        held(f, kClear, kGreen, [](int x, int y) { return y < 70 && (x < 34 || x >= 66); }, "an outline that moves, without a box");
        held(f, kClear, kBlue, [](int x, int y) { return x >= 75 && y >= 71; }, "a shadow without a box");
    }
    const auto shadowed = [](double off, double radius, double opacity = 1) {
        return member(look::kShadow, "true") + member(look::kShadowColor, R"("0 0 1")") + member(look::kShadowRadius, std::format("{}", radius)) + member(look::kShadowOpacity, std::format("{}", opacity)) + member(look::kShadowOffset, std::format(R"("{} 0")", off));
    };
    // The letter from 40 to 60, its shadow 60 to the right, so that the two colours meet by 80, or nearer to the letter where the shadow is soft.
    const auto beside = [](int x, int) { return x < 66; };
    const auto past = [](int x, int) { return x >= 90; };
    for (const auto& [name, radius] : {std::pair{"a letter with a shadow", 0.0}, {"a letter with a soft shadow", 3.0}}) {
        auto drawn = live(sceneJson(text(R"("A")", shadowed(30, radius))), files, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        held(f, kClear, kRed, beside, std::string(name) + ", away from it", 100);
        held(f, kClear, kBlue, past, std::string(name) + ", the shadow itself", 100);
    }
    {
        // An outline of 5 units: from 30 to 70, its shadow from 90 to 130.
        const std::string green = member(look::kOutline, "true") + member(look::kOutlineWidth, "5") + member(look::kOutlineColor, R"("0 1 0")");
        auto drawn = live(sceneJson(text(R"("A")", green + shadowed(30, 0))), files, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        held(f, kClear, kGreen, [](int x, int y) { return x < 70 && (x < 35 || y < 35 || y >= 65); }, "an outlined letter with a shadow, away from it", 100);
        held(f, kClear, kBlue, past, "an outlined letter with a shadow, the shadow itself", 100);
    }
    {
        // A box from 30 to 70, which the shadow lies past.
        auto drawn = live(sceneJson(text(R"("A")", R"(, "opaquebackground": true, "backgroundcolor": "0 1 0", "padding": 5)" + shadowed(30, 0))), files, {}, kTextAssets);
        if (!drawn) return;
        const Frame f = sizedAt(*drawn, 0);
        held(f, kClear, kGreen, [](int x, int y) { return x < 74 && (x < 34 || x >= 66 || y < 34 || y >= 66); }, "a box with a shadow past it, around the box", 100);
        held(f, kClear, kBlue, [](int x, int) { return x >= 95; }, "a box with a shadow past it, the shadow itself", 100);
    }
    for (const double off : {30.0, 2.0}) {
        auto drawn = live(sceneJson(text(R"("A")", shadowed(off, 0, 0))), files, {}, kTextAssets);
        if (!drawn) return;
        held(sizedAt(*drawn, 0), kClear, kRed, everywhere, std::format("a letter with a shadow of opacity 0, {} off", off), 100);
    }
    {
        // The shadow, from 70 to 90, softens by 33 to each side: its last bit, too thin to be seen, ends just past the letter's left edge.
        auto drawn = live(sceneJson(text(R"("A")", shadowed(15, 16.5))), files, {}, kTextAssets);
        if (!drawn) return;
        held(sizedAt(*drawn, 0), kClear, kRed, [](int x, int y) { return x < 40 && y >= 46 && y < 54; }, "a letter under the last of a soft shadow", 20);
    }
    {
        // Letters from 10 to 30 and from 150, the first one's shadow from 42 to 62, and an effect that reaches 20.
        auto drawn = live(sceneJson(text(R"("A      A")", shadowed(16, 0), "5 25 0")), wide, {}, kTextAssets);
        if (!drawn) return;
        held(sizedAt(*drawn, 0), kClear, kBlue, [](int x, int) { return x >= 62 && x < 82; }, "a shadow under a wider effect", 100);
    }
}

// GOAL (P4.738): a box turned off under an effect is gone in every later frame, not in the first alone, and is back in each once turned on again.
// WHY-THIS-SHAPE: a value left unwritten shows what an earlier frame left in its place, which takes turns between frames; so nine frames with the box come first and nine without after, each held whole against a scene that never showed one.
// CONTROL: control_batch.sh 2026-12-29 (T88b), each restored green, Lavapipe, --phase textBoxOff, backend/daemon/we_render/scene_renderer.cpp: fillUniforms() leaving TextBoxColor unwritten where no box shows (b_stale) -> "FAIL: frames after the box was turned off that are not as if it never was on"; boxShown() false for good once it was turned off (b_gone) -> "frames after it was turned on again without it".
void textBoxOff()
{
    const Files files = joined({kBlock, effectFiles("spread", R"({"material": "materials/effects/spread.json"})", "", {{"spread", kSpreadEffect}})});
    const std::string scene = sceneJson(square(std::string(R"(, "opaquebackground": {"user": "box", "value": false}, "backgroundcolor": "0 1 0", "padding": 5)") + kSpreads));
    const auto box = [](bool on) { return setting("box", Setting::Type::Bool, on); };
    std::optional<Frame> never;
    for (const bool ever : {false, true}) {
        const Setting start[] = {box(ever)};
        auto drawn = live(scene, files, start, kTextAssets);
        if (!drawn) return;
        if (!ever) {
            never = sizedAt(*drawn, 0);
            checkPixel(*never, 50, 50, kRed, "the words are drawn without a box");
            checkPixel(*never, 34, 34, kClear, "nothing lies around them");
            continue;
        }
        const Frame with = sizedAt(*drawn, 0);
        check(with.at(35, 50).g > 220 && with.at(35, 50).b < 20, "the box shows");
        const auto differ = [&](const Frame& from) {
            int frames = 0;
            for (int i = 0; i < 9; ++i) frames += sizedAt(*drawn, 0).bgra != from.bgra;
            return frames;
        };
        checkCount(differ(with), 0, "frames in which the box is not as in the first");
        drawn->renderer->apply(std::array{box(false)});
        checkCount(differ(*never), 0, "frames after the box was turned off that are not as if it never was on");
        drawn->renderer->apply(std::array{box(true)});
        checkCount(differ(with), 0, "frames after it was turned on again without it");
    }
}

// GOAL (P4.739): a trail on a text carries on while the text's outline pulses or its shadow moves, and one whose outline first grows wide carries on from its second pulse.
// WHY-THIS-SHAPE: the trail shows a fifth more at each new time, all over the layer's canvas: 51, 102, 153, 204, 255. One that starts again falls back to 51. The wide pulse may start it again as it first grows, so only its later pulses are held to never falling.
// COVERAGE-ASSERT: the times at which it was read are counted.
// CONTROL: control_batch.sh 2026-12-29 (T88b), each restored green, Lavapipe, --phase textTrail, backend/daemon/we_render/scene_renderer.cpp: areaFor() always giving what is drawn now (tr_area) -> "FAIL: a trail carries on while its text's outline pulses"; a moving offset not counted in lookMoves (tr_shadow) -> "... while its text's shadow moves"; areaFor() giving a new room each time instead of keeping the larger one (tr_back) -> "... through every pulse after the first wide one" (again T88c, 2026-12-30).
void textTrail()
{
    const Files files = joined({kBlock, trailFiles()});
    const auto pulse = [](const char* value, double least, double most) {
        return std::format(R"({{"animation": {{"c0": [{}], "c1": [{}], "options": {{"fps": 10, "length": 6, "mode": "loop"}}}}, "value": {}}})", keys({{0, least}, {3, most}, {6, least}}), keys({{0, 0}, {6, 0}}), value);
    };
    const auto text = [](int id, const char* origin, const std::string& more) {
        return std::format(R"({{"id": {}, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "{}", "effects": [{{"file": "effects/trail/effect.json"}}]{}}})", id, origin, more);
    };
    const auto outline = [&](double most) { return member(look::kOutline, "true") + member(look::kOutlineWidth, pulse("2", 2, most)); };
    {
        auto drawn = live(sceneJson(text(1, "25 25 0", outline(7)) + "," + text(2, "75 25 0", member(look::kShadow, "true") + member(look::kShadowRadius, "0") + member(look::kShadowOffset, pulse(R"("2 0")", 2, 7)))), files, {}, kTextAssets);
        if (!drawn) return;
        std::array<std::string, 2> wrong;
        int read = 0;
        for (int tenth = 0; tenth < 14; ++tenth) {
            const Frame f = sizedAt(*drawn, tenth / 10.0);
            for (std::size_t i = 0; i < 2; ++i, ++read) {
                const int got = f.at(i == 0 ? 50 : 150, 50).r;
                if (std::abs(got - std::min(51 * (tenth + 1), 255)) > 3) wrong[i] += std::format(" {} at {:.1f} s", got, tenth / 10.0);
            }
        }
        check(wrong[0].empty(), ("a trail carries on while its text's outline pulses:" + wrong[0]).c_str());
        check(wrong[1].empty(), ("a trail carries on while its text's shadow moves:" + wrong[1]).c_str());
        checkCount(read, 28, "both trails were read at every time");
    }
    auto drawn = live(sceneJson(text(1, "50 25 0", outline(40))), files, {}, kTextAssets);
    if (!drawn) return;
    std::string fell;
    int read = 0;
    for (int tenth = 0; tenth < 30; ++tenth) {
        const int got = sizedAt(*drawn, tenth / 10.0).at(100, 50).r;
        if (tenth < 10) continue;
        ++read;
        if (std::abs(got - 255) > 3) fell += std::format(" {} at {:.1f} s", got, tenth / 10.0);
    }
    check(fell.empty(), ("a trail carries on through every pulse after the first wide one:" + fell).c_str());
    checkCount(read, 20, "the later pulses were read");
}

// GOAL (P4.740): short of text memory, a small text beside large ones stays sharp; a look turned off gives its room to a text that grows; all texts together stay within their share while a look moves and another text grows; and pictures are not made again at every frame of a pulse, nor at all at rest.
// WHY-THIS-SHAPE: the large texts are of the ground's colour, so all that shows is the small one, a square of 20 pixels: two from its edges it is whole, and gone two past them. The rest is read as textGivesBack reads it, by the texts' bytes and the images made. What a picture takes is worked out: four bytes a pixel with a look, one without, and 8 Mi pixels at most.
// COVERAGE-ASSERT: the frames in which the texts were truly short are counted.
// CONTROL: control_batch.sh 2026-12-29 (T88b), each restored green, Lavapipe, --phase textShare, backend/daemon/we_render/scene_renderer.cpp. fitTexts(): every text drawn as many steps smaller (sh_equal) -> "FAIL: a small text beside large ones ..."; pictures of a look turned off never trimmed (sh_trim) -> "a look turned off gives its room ..."; a kept picture counted at the size its look needs now (sh_share) -> "the texts stay within their share ...". refreshTexts() drawing one that fell short again each time (sh_rest) -> "an outline that pulses ..." and "at rest no picture is made again".
void textShare()
{
    constexpr std::uint64_t kShare = wallpaperx::we::kSceneTextBudgetBytes;
    const auto size = [](const char* name, double value) { return setting(name, Setting::Type::Slider, value); };
    const auto mib = [](std::uint64_t bytes) { return double(bytes) / (1 << 20); };
    const auto large = [](int id, const std::string& more) { return std::format(R"({{"id": {}, "text": "AA", "font": "fonts/block.ttf", "pointsize": 60, "origin": "50 25 0", "color": "0.1 0.2 0.3"{}}})", id, more); };
    const auto prepared = [](Live& scene) {
        scene.renderer->prepare(200, 100, CanvasShortfall::DrawSmaller);
        return scene.renderer->textBytes();
    };
    const std::string plainOutline = member(look::kOutline, "true") + member(look::kOutlineWidth, "4") + member(look::kOutlineColor, R"("0.1 0.2 0.3")");
    {
        std::string objects;
        for (int id = 2; id <= 5; ++id) objects += large(id, plainOutline + R"(, "scale": "8 8 1")") + ",";
        auto drawn = live(sceneJson(objects + square("", "1 1 1")), kBlock, {}, kTextAssets);
        if (!drawn) return;
        const std::uint64_t bytes = prepared(*drawn);
        const Frame f = drawn->again();
        int soft = 0;
        for (std::uint32_t y = 0; y < f.height; ++y) for (std::uint32_t x = 0; x < f.width; ++x) {
            const bool inside = x >= 42 && x < 58 && y >= 42 && y < 58, near2 = x >= 38 && x < 62 && y >= 38 && y < 62;
            if (inside || !near2) soft += !near(f.at(x, y), inside ? kWhite : kClear);
        }
        std::printf("we_render_test: textShare: the texts take %.1f MiB, the small one soft in %d pixels\n", mib(bytes), soft);
        check(bytes > kShare * 7 / 8 && bytes <= kShare, "large texts fill the room there is");
        checkCount(soft, 0, "a small text beside large ones that are short of room is sharp");
    }
    {
        // Two with a soft shadow 256 wide around 500 by 250 units, at two pixels a unit: 12.5 MiB each, and half of one without. Three more are to have 8 each.
        std::string objects;
        for (int id = 1; id <= 5; ++id) {
            objects += (id > 1 ? "," : "") + large(id, id > 2 ? std::string(R"(, "scale": {"user": "size", "value": "1 1 1"})")
                                                              : member(look::kShadow, R"({"user": "shadow", "value": true})") + member(look::kShadowRadius, "256") + member(look::kShadowColor, R"("0.1 0.2 0.3")"));
        }
        const auto shadow = [](bool on) { return setting("shadow", Setting::Type::Bool, on); };
        const Setting start[] = {size("size", 1), shadow(true)};
        auto drawn = live(sceneJson(objects), kBlock, start, kTextAssets);
        if (!drawn) return;
        const std::uint64_t with = prepared(*drawn);
        drawn->renderer->apply(std::array{shadow(false)});
        const std::uint64_t off = prepared(*drawn);
        drawn->renderer->apply(std::array{size("size", 8)});
        const std::uint64_t grown = prepared(*drawn);
        std::printf("we_render_test: textShare: %.1f MiB with two shadows, %.1f with them off, %.1f once three others grew\n", mib(with), mib(off), mib(grown));
        check(with > (24u << 20) && off == with, "the shadows take most of the room, and keep it while nobody wants it");
        check(grown > (24u << 20) && grown < (27u << 20), "a look turned off gives its room to texts that grow, which are as sharp as without it");
    }
    {
        // The outline goes from 200 to 30 and back five times, until frame 150; the third text grows from frame 20 to 40.
        const std::string way = R"("options": {"fps": 30, "length": 300, "mode": "single"})";
        const std::string pulses = member(look::kOutline, "true") + member(look::kOutlineColor, R"("0.1 0.2 0.3")") + member(look::kOutlineWidth, std::format(R"({{"animation": {{"c0": [{}], {}}}, "value": 200}})", keys({{0, 200}, {15, 30}, {30, 200}, {45, 30}, {60, 200}, {75, 30}, {90, 200}, {105, 30}, {120, 200}, {135, 30}, {150, 200}}), way));
        const std::string grows = std::format(R"({{"animation": {{"c0": [{}], {}}}, "value": 20}})", keys({{0, 20}, {20, 20}, {40, 150}, {300, 150}}), way);
        const auto rows = [](int id, const std::string& points, const std::string& more) { return std::format(R"({{"id": {}, "text": "AAAA", "font": "fonts/block.ttf", "pointsize": {}, "origin": "50 25 0", "color": "0.1 0.2 0.3"{}}})", id, points, more); };
        auto drawn = live(sceneJson(rows(1, "100", pulses) + "," + rows(2, "100", member(look::kOutline, "true") + member(look::kOutlineWidth, "60")) + "," + rows(3, grows, member(look::kOutline, "true") + member(look::kOutlineWidth, "6"))), kBlock, {}, kTextAssets);
        if (!drawn) return;
        std::uint64_t most = 0;
        // Frames in which the texts took nearly all there is, and those that made a picture: while the outline alone moves, and at rest.
        int shortOfRoom = 0, moving = 0, resting = 0;
        for (int frame = 0; frame < 200; ++frame) {
            const int images = g_imagesCreated;
            drawn->renderer->setTime(frame / 30.0);
            const std::uint64_t bytes = prepared(*drawn);
            drawUnwaited(*drawn);
            most = std::max(most, bytes);
            shortOfRoom += bytes > kShare * 7 / 8;
            if (g_imagesCreated == images) continue;
            moving += frame >= 60 && frame < 150;
            resting += frame >= 155;
        }
        std::printf("we_render_test: textShare: at most %.2f MiB, short in %d of 200 frames; pictures made in %d of 90 while the outline pulsed, in %d of 45 at rest\n", mib(most), shortOfRoom, moving, resting);
        check(most <= kShare, std::format("the texts stay within their share while a look moves and another text grows: {:.2f} MiB", mib(most)).c_str());
        check(shortOfRoom > 150, "they were short of room");
        check(moving <= 30, "an outline that pulses has its picture made again now and then, not at every frame");
        checkCount(resting, 0, "at rest no picture is made again");
    }
}

// GOAL (P4.329, P4.330): an HDR scene's glow starts from its HDR threshold, lowered to take from a pixel of full brightness
//       what the install's HDR pass takes, and takes no more than that pass from any other, whatever the
//       threshold and feather; a scene that is not HDR, or whose hdr does not read, keeps the normal one.
// WHY-THIS-SHAPE: grey 0.5 lies over the normal threshold (0.3) and under the HDR one (0.6), so which
//       is used decides whether it glows at all. The two passes' shares are written here from the
//       install's shader files: (b - t) or the knee over b, against b - bloomthreshold, at most 1.
// CONTROL: control_batch.sh, we_render --phase hdrGlow (T40b, each restored green), the FAIL line its check's own
//       text. backend/daemon/we_compat/scene.cpp: hdrGlowThreshold() giving the threshold unlowered -> "the HDR
//       threshold is lowered ...", "the glow takes from full brightness ..."; its `min` with the threshold gone ->
//       "the glow takes from full brightness ..."; its knee not held to 2f -> "the glow is never stronger ...";
//       an unreadable hdr keeping its thresholds -> "an hdr that does not read leaves ..."; the same taken as off
//       -> "... is listed". backend/daemon/we_render/scene_renderer.cpp fillUniforms(): the HDR threshold never
//       used -> "an HDR scene's glow leaves ..."; used whatever hdr says -> "the same scene with HDR off ..." (both again T50b).
void hdrGlow()
{
    check(std::abs(wallpaperx::we::hdrGlowThreshold(1.0, 0.1) - 0.975) < 1e-12 && wallpaperx::we::hdrGlowThreshold(0.8, 0) == 0.8,
          "the HDR threshold is lowered by what its feather takes from full brightness");
    double stronger = 0;
    double atFull = 0;
    for (int t = 0; t <= 120; ++t) {
        for (int f = 0; f <= 100; ++f) {
            const double threshold = t / 100.0;
            const double feather = f / 50.0;
            const double lowered = wallpaperx::we::hdrGlowThreshold(threshold, feather);
            for (int b = 1; b <= 255; ++b) {
                const double bright = b / 255.0;
                const double knee = std::clamp(bright - threshold + feather, 0.0, 2 * feather);
                const double hdr = std::max(feather > 0 ? knee * knee / (4 * feather) : 0, bright - threshold) / bright;
                const double normal = std::clamp(bright - lowered, 0.0, 1.0);
                stronger = std::max(stronger, normal - hdr);
                if (b == 255) atFull = std::max(atFull, std::abs(normal - std::min(hdr, 1.0)));
            }
        }
    }
    check(stronger < 1e-9, "the glow is never stronger than the HDR pass's, whatever the threshold and feather");
    check(atFull < 1e-9, "the glow takes from full brightness what the HDR pass does");
    Files extra;
    addLayerKind(extra, "greylayer", R"("shader": "plain", "blending": "translucent", "textures": ["grey"])");
    const Setting settings[] = {setting("hdr", Setting::Type::Bool, true)};
    auto scene = live(glowScene(R"(, "bloom": true, "hdr": {"user": "hdr", "value": false}, "bloomthreshold": 0.3, "bloomstrength": 1,
                                  "bloomhdrthreshold": 0.6, "bloomhdrfeather": 0.1)"),
                      extra, settings, joined({kComposeAssets, glowAssets()}));
    if (!scene) return;
    checkPixel(scene->at(0), 40, 50, kGrey, "an HDR scene's glow leaves what is under its HDR threshold");
    scene->renderer->apply(std::array{setting("hdr", Setting::Type::Bool, false)});
    checkPixel(scene->again(), 40, 50, {179, 179, 179, 255}, "the same scene with HDR off glows from its normal threshold");
    scene.reset();
    auto unread = live(glowScene(R"(, "bloom": true, "hdr": "maybe", "bloomthreshold": 0.3, "bloomstrength": 1,
                                   "bloomhdrthreshold": 0.6, "bloomhdrfeather": 0.1)"),
                       extra, {}, joined({kComposeAssets, glowAssets()}));
    if (!unread) return;
    checkPixel(unread->at(0), 40, 50, {179, 179, 179, 255}, "an hdr that does not read leaves the glow its normal threshold");
    check(listsKind(unread->renderer->notDrawn(), NotDrawn::Kind::HdrGlow), "an hdr that does not read is listed");
}

// GOAL: rows break between words within the width limit, the last row allowed takes as many characters as
//       fit, and rows past the limit are left out, marked by an ellipsis only when that is asked for; each
//       row and the whole lie against the edges asked for, padding around them (P4.299, P4.300).
// CONTROL: control_batch.sh, we_render_cpu --phase textRows, backend/daemon/we_render/text_picture.cpp
//       (T40a, the last two re-run T40c, each restored green), the FAIL line its check's own text: wrap()'s lastBreak not taken -> "a
//       row breaks between words"; a word without one given the whole line -> "a word wider than the limit
//       breaks inside"; the last row broken by words -> "the last row allowed is filled by characters";
//       charactersOf() turning a line end into a space -> "a line break starts a row"; wrapped with no limit
//       set -> "words without a limit stay on one row"; maxRows not read -> "rows past the limit are left
//       out"; the ellipsis always, then never, added -> "... only when asked: 224, 224", "222, 222"; every
//       row placed by the widest -> "centred text ..."; the vertical edge turned over -> "text aligned left
//       and top ..."; the box without its side padding -> "padding widens the box and moves no row". wrap()'s and no limit set: again T88b, 2026-12-29.
void textRows()
{
    const auto text = fontFixture({{"fonts/block.ttf", blockFont()}}, "fonts/block.ttf");
    if (!text) return;
    check(text->fonts.standIn(text->font).empty(), "a font in the package is read from it");
    const auto lay = [&](std::string_view words, std::optional<double> width, std::optional<double> rows) { return text->lay(words, width, rows); };
    const auto size = [](const wallpaperx::we::TextLayout& laid) {
        return std::pair{std::lround(laid.box.x1 - laid.box.x0), std::lround(laid.box.y1 - laid.box.y0)};
    };
    check(size(lay("AA AAA", std::nullopt, std::nullopt)) == std::pair{60l, 10l}, "words without a limit stay on one row");
    check(size(lay("AA\nAAA", std::nullopt, std::nullopt)) == std::pair{30l, 20l}, "a line break starts a row");
    check(size(lay("AA AAA", 40, std::nullopt)) == std::pair{30l, 20l}, "a row breaks between words");
    check(size(lay("AAAAA", 40, std::nullopt)) == std::pair{40l, 20l}, "a word wider than the limit breaks inside");
    check(size(lay("AA AAA", 40, 1.0)) == std::pair{40l, 10l}, "the last row allowed is filled by characters");
    check(size(lay("AA AA AA", 20, 2.0)) == std::pair{20l, 20l} && lay("AA AA AA", 20, 2.0).glyphs.size() == 4,
          "rows past the limit are left out");
    const std::string unmarked = text->glyphs(text->lay("AA AAA", 40, 1, false));
    const std::string marked = text->glyphs(text->lay("AA AAA", 40, 1, true));
    check(unmarked == "222" && marked == "224", ("words left out are marked by an ellipsis only when asked: " + unmarked + ", " + marked).c_str());

    // Rows of three characters and of one, 10 wide and high each: where the box starts and ends at its top,
    // and where the short row starts.
    using Edge = wallpaperx::we::TextObject::Edge;
    const auto placed = [&](Edge horizontal, Edge vertical, wallpaperx::we::Vec2 padding = {}) {
        const auto laid = text->fonts.lay(text->font, {.pointSize = 2.4, .horizontal = horizontal, .vertical = vertical, .padding = padding}, "AAA\nA");
        return std::array{std::lround(laid.box.x0), std::lround(laid.box.x1), std::lround(laid.box.y1),
                          laid.glyphs.size() == 4 ? std::lround(laid.glyphs[3].x) : -1000l};
    };
    check(placed(Edge::Start, Edge::Start) == std::array{0l, 30l, 0l, 0l}, "text aligned left and top has its left and top edges on its origin");
    check(placed(Edge::Center, Edge::Center) == std::array{-15l, 15l, 10l, -5l}, "centred text has each row centred on its origin");
    check(placed(Edge::End, Edge::End) == std::array{-30l, 0l, 20l, -10l}, "text aligned right and bottom has each row's right and its bottom edge on its origin");
    check(placed(Edge::Start, Edge::Start, {3, 4}) == std::array{-3l, 33l, 4l, 0l}, "padding widens the box and moves no row");

    // GOAL (P4.332): a font's line gap lies only between rows: the block the vertical edge places, and the box
    //       padding and a background surround, run from the first row's ascent to the last row's descent. A font
    //       whose descent lies above its ascent still has a block that is not upside down.
    // WHY-THIS-SHAPE: an em of 10 with 10 of ascent, 2 of descent and 5 of gap, so rows are 17 apart; in
    //       tenths, the box's top and bottom, then each row's baseline. The box as well as the baselines:
    //       centred, half the gap above every row gives the same baselines, and aligned to the top so does a
    //       gap below the last row. Three rows, as with two a gap counted once for the whole text looks right.
    // CONTROL: control_batch.sh, we_render_cpu --phase textRows, backend/daemon/we_render/text_picture.cpp
    //       lay() (T40c, each restored green), the FAIL line its check's own text: half the gap above every row
    //       (the old rule), a gap counted below the last row, and one gap whatever the rows -> all eight lines of
    //       rows, the old rule's one centred row with its baseline right and its box 85, -85; padY left out of
    //       the box, and the rows moved by it -> the two padding lines; the one unit the block is at least high
    //       removed -> "a font whose descent lies above its ascent ...".
    const auto gapped = fontFixture({{"fonts/gapped.ttf", blockFont({.descent = 200, .lineGap = 500})}}, "fonts/gapped.ttf");
    if (!gapped) return;
    const auto checkRows = [&](Edge vertical, std::string_view words, double padding, const std::vector<long>& want, const char* what) {
        const auto laid = gapped->fonts.lay(gapped->font, {.pointSize = 2.4, .vertical = vertical, .padding = {0, padding}}, words);
        std::vector<long> got = {std::lround(laid.box.y1 * 10), std::lround(laid.box.y0 * 10)};
        for (const auto& glyph : laid.glyphs) got.push_back(std::lround(glyph.y * 10));
        check(got == want, what);
        if (got == want) return;
        std::fprintf(stderr, "  top, bottom and baselines in tenths:");
        for (const long number : got) std::fprintf(stderr, " %ld", number);
        std::fprintf(stderr, "\n");
    };
    checkRows(Edge::Start, "A", 0, {0, -120, -100}, "one row aligned to the top runs from its ascent down to its descent");
    checkRows(Edge::Start, "A\nA\nA", 0, {0, -460, -100, -270, -440}, "rows aligned to the top start at the first one's ascent, a line gap between each two");
    checkRows(Edge::Center, "A", 0, {60, -60, -40}, "one centred row has the middle of its ascent and descent on the origin");
    checkRows(Edge::Center, "A\nA\nA", 0, {230, -230, 130, -40, -210}, "centred rows have the middle of their whole extent on the origin");
    checkRows(Edge::End, "A", 0, {120, 0, 20}, "one row aligned to the bottom ends at its descent");
    checkRows(Edge::End, "A\nA\nA", 0, {460, 0, 360, 190, 20}, "rows aligned to the bottom end at the last one's descent");
    checkRows(Edge::Start, "A\nA\nA", 4, {40, -500, -100, -270, -440}, "padding above and below rows aligned to the top starts at their extent and moves none");
    checkRows(Edge::End, "A", 4, {160, -40, 20}, "padding above and below a row aligned to the bottom starts at its extent and does not move it");
    const auto inverted = fontFixture({{"fonts/inverted.ttf", blockFont({.descent = -2000})}}, "fonts/inverted.ttf");
    if (!inverted) return;
    const auto upright = inverted->lay("A").box;
    check(upright.y1 > upright.y0, "a font whose descent lies above its ascent has a box that is not upside down");

    // GOAL: whatever a text asks for, at most kMaxTextCharacters of it are laid out, in fewer than
    //       kMaxTextRows rows, into a picture no side and no area of which passes its bound.
    // WHY-THIS-SHAPE: counted exactly, as "under the bound" also holds for a text that lost all its rows; and
    //       a picture for each bound, since one long row meets the side's far below the area's.
    // CONTROL: control_batch.sh, we_render_cpu --phase textRows, backend/daemon/we_render/text_picture.cpp
    //       (T40a, each restored green): charactersOf()'s bound removed -> "FAIL: the characters laid out are
    //       bounded"; lay()'s `most` made kMaxTextCharacters -> "FAIL: the rows are bounded"; measure()'s two
    //       side ratios removed -> "FAIL: a picture's side is kept within its bound: 126346"; its area ratio
    //       removed -> "FAIL: a picture's area is kept within its bound: 62673312".
    const auto many = [&](std::optional<double> width) { return lay(std::string(100000, 'A'), width, std::nullopt).glyphs.size(); };
    checkCount(many(std::nullopt), wallpaperx::we::kMaxTextCharacters, "the characters laid out are bounded");
    checkCount(many(10), wallpaperx::we::kMaxTextRows - 1, "the rows are bounded");
    std::string square;
    for (int row = 0; row < 20; ++row) square += std::string(20, 'A') + "\n";
    const auto measured = [&](const std::string& words) { return wallpaperx::we::TextFonts::measure(lay(words, std::nullopt, std::nullopt), 100, 16384); };
    const auto wide = measured(std::string(2000, 'A'));
    check(wide.width <= wallpaperx::we::kMaxTextPictureSide && wide.width > wallpaperx::we::kMaxTextPictureSide * 9 / 10,
          ("a picture's side is kept within its bound: " + std::to_string(wide.width)).c_str());
    const auto large = measured(square);
    const std::size_t pixels = std::size_t(large.width) * large.height;
    check(pixels <= wallpaperx::we::kMaxTextPicturePixels && pixels > wallpaperx::we::kMaxTextPicturePixels * 9 / 10,
          ("a picture's area is kept within its bound: " + std::to_string(pixels)).c_str());
}

// GOAL: a number in a right-to-left row reads left to right and stands on the side its place in the row
//       gives it, its separators with it; words of both directions lie in the order of the line's first
//       letter, row by row, whatever fonts they come from, and follow the marks that choose a direction;
//       characters that show nothing change nothing and ask for no font; digits beside a character from
//       another font stay in the scene's; every line break starts a row; a row does not break after a minus
//       sign, and none is wider than its limit; only words left out are marked by an ellipsis, as many
//       characters kept as leave it room; a symbol font's letters are its own.
// WHY-THIS-SHAPE: blockFont() draws each character kind as a glyph of its own number, so the order on
//       screen reads as digits: 4 is '1' or '-', 5 '2', 3 ':', 2 alef or 'A', 3 bet or 'B'. The system's font
//       is made here too: with the machine's, a wrong layout read as a machine without the font, and passed.
// CONTROL: control_batch.sh, we_render_cpu --phase textCharacters, backend/daemon/we_render/text_picture.cpp
//       (T40a, each restored green), the FAIL line its check's own text. shape(): every level above 0 shaped
//       right to left -> the three numbers beside Hebrew, the Arabic decimal, "Latin words in a Hebrew
//       line"; a run's direction taken from its line -> "a Hebrew word in a Latin line"; runs emitted in
//       reading order -> "a right-to-left word keeps its order ..."; digits following the run before them ->
//       "... is in the scene's own: sssss"; substitutes() keeping the scene's font -> "the font one letter
//       comes from ...". Row: part() given the line's first levels -> "each row is put in order by itself";
//       append() at level 0 -> "an ellipsis ends a right-to-left row at its left". charactersOf(): direction
//       marks dropped -> "a mark that turns the direction ..."; controls kept -> "characters that show
//       nothing change nothing"; only U+000A a line end -> "every line break ..."; malformed bytes dropped
//       -> "bytes that are no character ...". faceFor() asking for invisible() ones -> "... ask for no font".
//       breaksAfter(): no digit test -> "a row breaks before a minus sign ..."; no hyphen -> "a row breaks
//       after a hyphen ...". lay(): `cut` by position -> "a last line break ..."; shows() taking a space as
//       shown -> "blank rows ..."; `cut` false at a blank row -> "words left out past a blank row ..."; no
//       search -> "a marked row keeps ..."; no lone mark -> "a mark alone ...". widthOf() by advances -> "a
//       row whose ink runs far ..."; holds() by FT_Get_Char_Index -> both symbol lines; wrap()'s while made
//       if -> "a word still wider than a row ...". This, no search and no lone mark: again T88b, 2026-12-29.
void textCharacters()
{
    // The one system font: characters the scene's lacks (gimel, Z, and some that show nothing), and some it
    // has, of which A and B are each other's glyph, so that what is drawn tells which font it came from.
    const OnlyFonts system({blockFont({.characters = {{0x20, 1}, {0x31, 4}, {0x32, 5}, {0x3A, 3}, {0x41, 3}, {0x42, 2}, {0x5A, 2}, {0xAD, 2}, {0x34F, 2},
                                                      {0x5D2, 4}, {0x200B, 2}, {0x200E, 2}, {0x206B, 2}, {0xFEFF, 2}}})});
    if (!system.ready) return;
    const auto text = fontFixture({{"fonts/block.ttf", blockFont()}}, "fonts/block.ttf");
    if (!text) return;
    const auto reads = [&](const wallpaperx::we::TextLayout& laid, const std::string& want, const std::string& what) {
        const std::string got = text->glyphs(laid);
        check(got == want, what.c_str());
        if (got != want) std::fprintf(stderr, "  glyphs %s, wanted %s\n", got.c_str(), want.c_str());
    };
    const std::string alef = "\xD7\x90";
    reads(text->lay(alef + " 12:1"), "45342", "a number after a Hebrew word reads left to right, left of it");
    reads(text->lay("12:1 " + alef), "24534", "a number before a Hebrew word reads left to right, right of it");
    reads(text->lay(alef + "1-2"), "4452", "a date beside a Hebrew word reads left to right");
    reads(text->lay("A 12:1"), "24534", "a number after a Latin word is where it was");
    reads(text->lay("\xD9\xA3\xD9\xAB\xD9\xA5"), "435", "an Arabic decimal number reads left to right");
    const std::string bet = "\xD7\x91";
    reads(text->lay(alef + " A B " + bet), "3232", "Latin words in a Hebrew line read left to right between its words, the first at the right");
    reads(text->lay("A " + alef + bet + " B"), "2323", "a Hebrew word in a Latin line reads right to left in its place");
    reads(text->lay(alef + bet + " AB", 20), "3223", "each row is put in order by itself");
    reads(text->lay("\xE2\x80\xAE" "AB"), "32", "a mark that turns the direction is followed");
    reads(text->lay(alef + bet + bet, 20, 1, true), "42", "an ellipsis ends a right-to-left row at its left");

    // Each glyph's font from left to right: o the scene's own, s the system's one.
    const std::size_t own = text->lay("A").glyphs.at(0).face;
    const auto fontsOf = [&](const wallpaperx::we::TextLayout& laid) {
        std::string out;
        for (const auto& glyph : laid.glyphs) out += glyph.face == own ? 'o' : 's';
        return out;
    };
    const auto split = text->lay(alef + "\xD7\x92" + bet);
    reads(split, "342", "a right-to-left word keeps its order where one of its letters comes from another font");
    check(fontsOf(split) == "oso", ("only the letter the scene's font lacks comes from another: " + fontsOf(split)).c_str());
    const auto after = text->lay("Z12:1");
    reads(after, "24534", "a number after a letter from another font reads as it does after one of its own");
    check(fontsOf(after) == "soooo", ("a number after a letter from another font is in the scene's own: " + fontsOf(after)).c_str());
    checkCount(text->fonts.substitutes(text->font, after).size(), std::size_t(1), "the font one letter comes from is named, and the scene's own is not");

    const auto plain = text->lay("AA");
    check(text->lay("A\xC2\xAD\xE2\x80\x8B\xEF\xBB\xBF\xE2\x81\xAB\xCD\x8F\xE2\x80\x8E\x01\x7F\rA") == plain,
          "characters that show nothing change nothing");
    // WHY-THIS-SHAPE: by the descriptors held, with a system font that has these characters. The fonts of
    //       what is drawn cannot tell: these draw nothing whichever font they are given. Each starts its
    //       text, as one after a letter is never looked up; the letter after shows that a lookup counts.
    if (const auto asks = fontFixture({{"fonts/block.ttf", blockFont()}}, "fonts/block.ttf")) {
        const auto before = openDescriptors();
        for (const char* mark : {"\xC2\xAD", "\xE2\x80\x8B", "\xEF\xBB\xBF", "\xE2\x81\xAB", "\xCD\x8F", "\xE2\x80\x8E"}) asks->lay(std::string(mark) + "A");
        const auto shown = openDescriptors();
        asks->lay("Z");
        const auto letter = openDescriptors();
        if (!before || !shown || !letter) return;
        checkCount(*shown - *before, 0, "characters that show nothing ask for no font");
        checkCount(*letter - *shown, 1, "a letter the scene's font lacks asks for one");
    }
    for (const char* end : {"\n", "\r\n", "\x0B", "\x0C", "\xC2\x85", "\xE2\x80\xA8", "\xE2\x80\xA9"}) {
        check(text->lay(std::string("A") + end + "A") == text->lay("A\nA"), "every line break starts a row");
    }
    check(text->lay("\xFF\xC3") == text->lay("\xEF\xBF\xBD\xEF\xBF\xBD"), "bytes that are no character read as the replacement character");

    // WHY-THIS-SHAPE: whole layouts, which hold where each row lies; the order of glyphs is the same
    //       wherever the row breaks. Five characters in a limit of four, so that a hyphen that breaks no
    //       row would leave the fourth on the first.
    check(text->lay("AA -1", 40) == text->lay("AA\n-1"), "a row breaks before a minus sign, which stays with its number");
    check(text->lay("AA-AA", 40) == text->lay("AA-\nAA"), "a row breaks after a hyphen between words");

    reads(text->lay("A\n", {}, 1, true), "2", "a last line break is no text left out");
    reads(text->lay("A\n \n", {}, 1, true), "2", "blank rows are no text left out");
    reads(text->lay("A\n\nA", {}, 1, true), "24", "words left out past a blank row are marked");
    reads(text->lay("AAAAAAA", 40, 1, true), "2224", "a marked row keeps as many characters as leave the mark room");
    reads(text->lay("AAAAAAA", 5, 1, true), "4", "a mark alone is kept where nothing fits");

    const auto wide = fontFixture({{"fonts/wide.ttf", blockFont({.advance = 10})}}, "fonts/wide.ttf");
    if (wide) reads(wide->lay(std::string(2000, 'A') + "\nA", 5, 1, true), "4", "a row whose ink runs far past its advances is cut");
    const auto symbol = fontFixture({{"fonts/symbol.ttf", blockFont({.symbol = true})}}, "fonts/symbol.ttf");
    if (symbol) {
        reads(symbol->lay("AB"), "23", "a symbol font's letters are drawn from it");
        check(symbol->fonts.substitutes(symbol->font, symbol->lay("AB")).empty(), "a symbol font's letters ask for no other font");
    }
    // '2' three characters wide: a word broken before it, carried to the next row, is too wide for that one too.
    const auto uneven = fontFixture({{"fonts/uneven.ttf", blockFont({.wide = 3000})}}, "fonts/uneven.ttf");
    if (uneven) check(uneven->lay("A AA2", 42) == uneven->lay("A\nAA\n2"), "a word still wider than a row after it was moved to its own is broken again");
}

// Words laid out with letters and rows set apart, an em of 10 as FontFixture::lay().
wallpaperx::we::TextLayout spread(FontFixture& text, std::string_view words, wallpaperx::we::Vec2 spacing, std::optional<double> width = {}, bool ellipsis = false,
                                  wallpaperx::we::TextObject::Edge edge = wallpaperx::we::TextObject::Edge::Start)
{
    return text.fonts.lay(text.font, {.pointSize = 2.4, .horizontal = edge, .vertical = edge, .maxWidth = width, .maxRows = ellipsis ? std::optional(1.0) : std::nullopt, .ellipsis = ellipsis, .spacing = spacing}, words);
}

// GOAL (P4.728): letters and rows lie as far apart as the scene says, none after a row's last letter; the box, a row's break, the ellipsis and the alignment go by
//       the spaced width.
// WHY-THIS-SHAPE: every character is 10 wide and high, so each place is a sum of tens and spaces. A break is asked for at the width three letters take and one below:
//       a space counted after the last letter breaks the first, one not counted at all leaves the second whole.
// CONTROL: control_batch.sh 2026-12-29 (T88a), each restored green, we_render_cpu --phase textSpacing, backend/daemon/we_render/text_picture.cpp: lay() counting a space after the last letter in a row's width (sp_box) -> "FAIL: letters lie the scene's spacing apart, none after the last"; shape() keeping one there (sp_last) -> "letters that just fit ..."; wrap() counting it at the limit (sp_fit) or lay() without its allowance for rounding (sp_exact, T88b) -> "as many letters stay ...", laying a line out
//       without spacing (sp_wide) -> "a row breaks where ..."; lay() without the space between rows (sp_rows) -> "rows lie the scene's spacing apart ..."; the ellipsis's row without spacing (sp_dots) -> "an ellipsis after spread letters ...".
void textSpacing()
{
    using Edge = wallpaperx::we::TextObject::Edge;
    const auto text = fontFixture({{"fonts/block.ttf", blockFont()}}, "fonts/block.ttf");
    if (!text) return;
    // The box's left, right, top and bottom, then each letter's place.
    const auto placed = [&](std::string_view words, wallpaperx::we::Vec2 spacing, const std::vector<long>& want, const std::string& what, Edge edge = Edge::Start, std::optional<double> width = {}, bool ellipsis = false) {
        const auto laid = spread(*text, words, spacing, width, ellipsis, edge);
        std::vector<long> got = {std::lround(laid.box.x0), std::lround(laid.box.x1), std::lround(laid.box.y1), std::lround(laid.box.y0)};
        for (const auto& glyph : laid.glyphs) got.insert(got.end(), {std::lround(glyph.x), std::lround(glyph.y)});
        check(got == want, what.c_str());
        if (got == want) return;
        std::fprintf(stderr, "  got");
        for (const long number : got) std::fprintf(stderr, " %ld", number);
        std::fprintf(stderr, "\n");
    };
    placed("AAA", {5, 0}, {0, 40, 0, -10, 0, -10, 15, -10, 30, -10}, "letters lie the scene's spacing apart, none after the last");
    placed("AAA", {-4, 0}, {0, 22, 0, -10, 0, -10, 6, -10, 12, -10}, "a spacing below nothing brings letters closer");
    placed("A\nA\nA", {0, 4}, {0, 10, 0, -38, 0, -10, 0, -24, 0, -38}, "rows lie the scene's spacing apart, none under the last");
    placed("AAA\nA", {4, 0}, {-19, 19, 10, -10, -19, 0, -5, 0, 9, 0, -5, -10}, "centred rows that are spread have their middle on the origin", Edge::Center);
    placed("AAA\nA", {5, 4}, {-40, 0, 24, 0, -40, 14, -25, 14, -10, 14, -10, 0}, "spread rows aligned right end at their last letter", Edge::End);
    placed("AAA", {3, 0}, {0, 36, 0, -10, 0, -10, 13, -10, 26, -10}, "letters that just fit with their spacing stay on one row", Edge::Start, 36);
    placed("AAAA", {3, 0}, {0, 36, 0, -20, 0, -10, 13, -10, 26, -10, 0, -20}, "as many letters stay on a row that breaks as fit with their spacing", Edge::Start, 36);
    placed("AAA", {3, 0}, {0, 23, 0, -20, 0, -10, 13, -10, 0, -20}, "a row breaks where its letters no longer fit with their spacing", Edge::Start, 35);
    placed("AAAAAAA", {5, 0}, {0, 40, 0, -10, 0, -10, 15, -10, 30, -10}, "an ellipsis after spread letters fits the limit with their spacing", Edge::Start, 50, true);
}

// GOAL (P4.729): spacing sets no joined letters apart: Arabic words lie as without it, also after a bracket or a minus sign and with marks the scene's font lacks; a mark stays with its letter,
//       in the row as where a row breaks.
// WHY-THIS-SHAPE: the font made here has beh in its joined forms, a glyph for each, which HarfBuzz joins by where a font has no tables of its own; so the glyphs show the joining and the places that nothing is torn. The mark's and bracket's
//       font is the system's in one case. Latin letters in the same line show that spacing is on. A break is tried at every width, as which widths once dropped a mark follows from the fault.
// COVERAGE-ASSERT: the rows broken with a mark in them are counted.
// CONTROL: control_batch.sh 2026-12-29 (T88a), each restored green, we_render_cpu --phase textJoined, backend/daemon/we_render/text_picture.cpp: joined() knowing no script (j_script) -> "FAIL: marks of its own: an Arabic word stays joined ..."; a mark alone given no script and space let in before one (j_lone; either by itself stays green, the other holding) -> "marks from another font: one after a bracket, with marks ..."; a run with letters given that of what its mark stands on
//       (j_base) -> "an Arabic word from another font after a mark on a bracket ..."; space before a mark in the next run (j_mark) -> "marks from another font: a mark stays at its letter"; wrap() breaking between a letter and its mark (j_break) -> "a mark goes to the next row ..."; letterStart() not passing over joiners (j_joiner) -> "a mark after a joiner ...".
void textJoined()
{
    const std::string beh = "\xD8\xA8", shadda = "\xD9\x91", acute = "\xCC\x81", joiner = "\xE2\x80\x8D";
    // Isolated 2, final 3, initial 4, medial 5.
    const std::vector<std::pair<int, int>> letters = {{0x20, 1}, {0x28, 2}, {0x2D, 4}, {0x41, 2}, {0x628, 2}, {0xFE8F, 2}, {0xFE90, 3}, {0xFE91, 4}, {0xFE92, 5}};
    std::vector<std::pair<int, int>> marked = letters;
    marked.insert(std::ranges::find(marked, 0x628, &std::pair<int, int>::first), {0x301, 4});
    marked.insert(std::ranges::find(marked, 0xFE8F, &std::pair<int, int>::first), {0x651, 3});
    {
        // The bracket is the scene's, the mark on it and the letters after come together from another font.
        const OnlyFonts all({blockFont({.characters = marked})});
        const auto text = fontFixture({{"fonts/block.ttf", blockFont({.characters = {{0x28, 2}, {0x41, 2}}})}}, "fonts/block.ttf");
        if (!all.ready || !text) return;
        const std::string words = "(" + shadda + beh + beh + beh;
        const auto apart = spread(*text, words, {6, 0}), without = spread(*text, words, {});
        check(apart == without && apart.glyphs.size() == 5, "an Arabic word from another font after a mark on a bracket stays joined");
        if (apart != without) std::fprintf(stderr, "  %.1f wide, without %.1f\n", apart.box.x1, without.box.x1);
    }
    const OnlyFonts system({blockFont({.characters = {{0x301, 4}, {0x651, 3}}})});
    if (!system.ready) return;
    for (const bool lacks : {false, true}) {
        const std::string name = lacks ? "marks from another font: " : "marks of its own: ";
        const auto text = fontFixture({{"fonts/joined.ttf", blockFont({.characters = lacks ? letters : marked})}}, "fonts/joined.ttf");
        if (!text) return;
        const std::string word = beh + beh + beh;
        const auto plain = spread(*text, word, {});
        const std::string joined = text->glyphs(plain);
        if (joined != "354") harnessFailure("the test's font shows no joined letters: " + joined);
        for (const auto& [what, words] : std::initializer_list<std::pair<const char*, std::string>>{
                 {"an Arabic word", word}, {"two Arabic words", word + " " + word}, {"one after a bracket, with marks", "(" + beh + shadda + beh + shadda + beh},
                 {"one after a minus sign, with marks", "-" + beh + shadda + beh + beh}, {"one that ends with a mark", beh + beh + shadda}}) {
            for (const double by : {6.0, -3.0}) {
                const auto apart = spread(*text, words, {by, 0}), without = spread(*text, words, {});
                check(apart == without && !without.empty(), (name + what + " stays joined at a spacing of " + std::to_string(int(by))).c_str());
                if (apart != without) std::fprintf(stderr, "  %s, %.1f wide, without %s, %.1f\n", text->glyphs(apart).c_str(), apart.box.x1, text->glyphs(without).c_str(), without.box.x1);
            }
        }
        const auto mixed = spread(*text, "AA " + word, {6, 0});
        // A and A 16 apart, the word's letters 10.
        const bool placed = mixed.glyphs.size() == 5 && std::lround(mixed.glyphs[1].x - mixed.glyphs[0].x) == 16 && std::lround(mixed.glyphs[3].x - mixed.glyphs[2].x) == 10 && std::lround(mixed.glyphs[4].x - mixed.glyphs[3].x) == 10;
        check(placed, (name + "beside Latin letters that are set apart an Arabic word stays joined").c_str());

        const std::string accented = "A" + acute;
        const auto one = spread(*text, accented + "A", {}), wide = spread(*text, accented + "A", {6, 0});
        const bool both = one.glyphs.size() == 3 && wide.glyphs.size() == 3;
        check(both && std::abs((wide.glyphs[1].x - wide.glyphs[0].x) - (one.glyphs[1].x - one.glyphs[0].x)) < 0.01, (name + "a mark stays at its letter").c_str());
        check(both && std::abs((wide.glyphs[2].x - wide.glyphs[0].x) - (one.glyphs[2].x - one.glyphs[0].x) - 6) < 0.01, (name + "the next letter is set apart from one with a mark").c_str());
        int broken = 0;
        // How much higher than its letter the mark is put.
        const double above = both ? one.glyphs[1].y - one.glyphs[0].y : 0;
        for (const auto& [what, letter] : {std::pair{"", accented}, std::pair{" after a joiner", "A" + joiner + acute}}) {
            std::string alone;
            for (int width = 5; width <= 80; ++width) {
                const auto laid = spread(*text, letter + letter + letter + letter, {6, 0}, width);
                if (laid.glyphs.size() != 8) alone += std::format(" {}:{}", width, laid.glyphs.size());
                else broken += laid.glyphs[6].y < laid.glyphs[0].y - 1;
                for (std::size_t i = 1; i < laid.glyphs.size(); i += 2) {
                    if (!both || std::abs(laid.glyphs[i].y - laid.glyphs[i - 1].y - above) > 0.01) alone += std::format(" {}", width);
                }
            }
            check(alone.empty(), (name + "a mark" + what + " goes to the next row with its letter").c_str());
            if (!alone.empty()) std::fprintf(stderr, "  not at widths%s\n", alone.c_str());
        }
        check(broken > 60, (name + "rows with marks were broken: " + std::to_string(broken)).c_str());
    }
}

// GOAL: a direction mark after a space past the width limit makes no row, takes no row's place, and leaves
//       nothing to mark with an ellipsis: the text is laid out as without the mark.
// WHY-THIS-SHAPE: whole layouts compared, as a blank row draws nothing and shows only in the box and in
//       where the other rows lie. The right-to-left line also shows a space left in its row, which would
//       stand before its ink.
// CONTROL: control_batch.sh, we_render_cpu --phase textMarksAtLimit, backend/daemon/we_render/text_picture.cpp
//       Impl::wrap() (T40a, each restored green): a direction mark past the limit breaking the row -> the first
//       four lines FAIL; a row's trailing marks not dropped -> "FAIL: nor does the mark that ends a
//       right-to-left part". "a mark left over is no text left out" is held by two rules, and stays green
//       under either of them broken alone: the first break, with shows() taking a mark as shown too -> red.
//       All three again T88b, 2026-12-29.
void textMarksAtLimit()
{
    const auto text = fontFixture({{"fonts/block.ttf", blockFont()}}, "fonts/block.ttf");
    if (!text) return;
    const std::string alef = "\xD7\x90";
    const std::string bet = "\xD7\x91";
    const std::string mark = "\xE2\x80\x8F";
    check(text->lay("AB " + mark, 20) == text->lay("AB", 20), "a mark past the limit at a text's end makes no row");
    check(text->lay("\xE2\x80\xAB" + alef + bet + " \xE2\x80\xAC", 20) == text->lay(alef + bet, 20),
          "nor does the mark that ends a right-to-left part");
    check(text->lay("AB " + mark + " BA", 20) == text->lay("AB BA", 20), "nor one between the words of two rows");
    check(text->lay("AB " + mark + "\nBA", 20, 2, true) == text->lay("AB\nBA", 20, 2, true), "a mark takes no words' row where rows are limited");
    check(text->lay("AB " + mark, 20, 1, true) == text->lay("AB", 20, 1, true), "a mark left over is no text left out");
}

// GOAL: a character shared between scripts that the scene's font lacks is drawn in the font standing in for
//       the words before it, else for those after it, where that has it; digits and punctuation the
//       scene's font has are drawn in it, though the stand-in has them too.
// WHY-THIS-SHAPE: two stand-ins, each with the letter of one script and both with every shared character.
//       Looked up alone, a shared character comes from the same one of the two whichever words it is with, so
//       one script's lines fail whatever order fontconfig ranks the two in.
// CONTROL: control_batch.sh, we_render_cpu --phase textSharedCharacters, backend/daemon/we_render/text_picture.cpp
//       Impl::shape() (T40a, each restored green), one script's lines red each time unless said: faceAt() not
//       asking the font of the words before -> "FAIL: one after a word is in the word's font (b, U+060C)" and
//       the rest after a word; not asking that of those after -> "one before a word ..."; looking one
//       character ahead only -> "one before a digit before a word ..."; a digit of the scene's ending the
//       words -> "one after a digit after a word ..."; digits following the run before them -> "a time after a
//       word is in the scene's font k"; faceAt() not asking whether the scene's font holds one -> "a time
//       before a word ..." (both); a sign found alone taken for the words -> "one after a sign ..." (both);
//       faceFor() finding no other font -> "FAIL: the scene's font and the three standing in ..."; every
//       shared character asked for by itself -> "a shared character inside a word ...".
void textSharedCharacters()
{
    // Space, 1, 2, colon, the Arabic comma, tatweel, the ideographic full stop and opening bracket, the long-vowel mark.
    const std::vector<std::pair<int, int>> shared = {{0x20, 1},  {0x31, 4},   {0x32, 5},   {0x3A, 3},  {0x60C, 3},
                                                     {0x640, 3}, {0x3002, 3}, {0x300C, 3}, {0x30FC, 3}};
    const auto with = [&](int letter) {
        auto characters = shared;
        characters.emplace_back(letter, 2);
        std::ranges::sort(characters);
        return blockFont({.characters = std::move(characters)});
    };
    const OnlyFonts system({with(0x30AB), with(0x628), blockFont({.characters = {{0x2605, 2}, {0x3002, 3}}})});
    if (!system.ready) return;
    const auto text = fontFixture({{"fonts/block.ttf", blockFont()}}, "fonts/block.ttf");
    if (!text) return;
    const std::string kana = "\xE3\x82\xAB";
    const std::string beh = "\xD8\xA8";
    const std::string star = "\xE2\x98\x85";
    const std::string stop = "\xE3\x80\x82";

    std::map<std::size_t, char> names;
    for (const auto& [letter, name] : {std::pair{std::string("A"), 'o'}, {kana, 'k'}, {beh, 'b'}, {star, 's'}}) {
        const auto laid = text->lay(letter);
        if (laid.glyphs.size() == 1) names.emplace(laid.glyphs[0].face, name);
    }
    checkCount(names.size(), std::size_t(4), "the scene's font and the three standing in each draw their own letter");
    if (names.size() != 4) return;
    // How many glyphs each font draws: o the scene's own, k, b and s the one with that letter. Sorted, as
    // the two scripts run opposite ways.
    const auto drawnIn = [&](const std::string& words, const std::string& want, const std::string& what) {
        std::string got;
        for (const auto& glyph : text->lay(words).glyphs) got += names.at(glyph.face);
        std::ranges::sort(got);
        check(got == want, what.c_str());
        if (got != want) std::fprintf(stderr, "  fonts %s, wanted %s\n", got.c_str(), want.c_str());
    };
    for (const auto& [letter, name] : {std::pair{kana, 'k'}, {beh, 'b'}}) {
        const std::string one(1, name);
        for (const std::string& mark : {std::string("\xD8\x8C"), std::string("\xD9\x80"), stop, std::string("\xE3\x80\x8C"), std::string("\xE3\x83\xBC")}) {
            const std::string where = std::format(" ({}, U+{:04X})", name, wallpaperx::utf8::decodeUtf8(mark, 0).code);
            drawnIn(letter + mark + letter, one + one + one, "a shared character inside a word is in the word's font" + where);
            drawnIn(letter + mark, one + one, "one after a word is in the word's font" + where);
            drawnIn(mark + letter, one + one, "one before a word is in the word's font" + where);
            drawnIn(letter + "1" + mark, one + one + "o", "one after a digit after a word is in the word's font" + where);
            drawnIn(mark + "1" + letter, one + one + "o", "one before a digit before a word is in the word's font" + where);
        }
        drawnIn(letter + " 12:12", one + "ooooo", std::string("a time after a word is in the scene's font ") + name);
        drawnIn("12:12 " + letter, one + "ooooo", std::string("a time before a word is in the scene's font ") + name);
        drawnIn(letter + star + stop, one + one + "s", std::string("one after a sign the word's font lacks is in the word's font ") + name);
    }
}

// GOAL: a scene naming more fonts than the limit holds no more open and still has all its text; a font
//       found but not usable, and one with no name, are named so; running out of descriptors while a font is
//       opened is thrown, and not remembered as the font's or the letter's fault.
// WHY-THIS-SHAPE: the process's own descriptor count and limit, so what is graded is what the daemon would
//       run out of. The system's font is made here, and then taken away, so both outcomes are graded on
//       every machine.
// CONTROL: control_batch.sh, we_render_cpu --phase textFonts, backend/daemon/we_render/text_picture.cpp unless
//       named (T40a, each restored green), the FAIL line its check's own text: font()'s `full` made false ->
//       "a scene holds as many fonts open as the limit ..." and "the fonts past the limit are named ...";
//       systemNamed() refusing a name past the limit -> "... is all given one"; `refused = face.error()`
//       removed -> "a font found but not usable is named so: bad in system0"; shownName() giving an empty name
//       -> "a font with no name is called one"; openSystem()'s throw removed, and (apart)
//       backend/daemon/we_compat/scene_files.cpp open() refusing for want of a descriptor -> "running out of
//       descriptors is thrown ..."; a name kept as failed when font() throws -> "a scene's font ... opens
//       later" and "a system font ... opens later"; a letter kept as found nowhere when its lookup throws ->
//       "a letter ... is drawn later"; the refusal always "is not found", then always "cannot be used" -> "an
//       unusable font ..." and "a missing font ...".
void textFonts()
{
    Files fonts = {{"fonts/bad.ttf", "not a font"}};
    constexpr int kNamed = int(wallpaperx::we::kMaxSceneFonts) + 8;
    for (int i = 0; i < kNamed; ++i) fonts.emplace_back(std::format("fonts/f{}.ttf", i), blockFont());
    std::optional<OnlyFonts> system;
    system.emplace(std::vector{blockFont({.characters = {{'Z', 2}}})});
    if (!system->ready) return;
    const auto text = fontFixture(fonts, "fonts/f0.ttf");
    if (!text) return;
    const auto before = openDescriptors();
    if (!before) return;
    int opened = 0;
    int stoodIn = 0;
    for (int i = 1; i < kNamed; ++i) {
        const auto font = text->fonts.font(*text->files, std::format("fonts/f{}.ttf", i));
        opened += font.has_value();
        stoodIn += font && !text->fonts.standIn(*font).empty();
    }
    checkCount(opened, kNamed - 1, "text naming more fonts than the limit is all given one");
    checkCount(stoodIn, kNamed - int(wallpaperx::we::kMaxSceneFonts), "the fonts past the limit are named as stood in for");
    if (const auto after = openDescriptors()) {
        checkCount(*after - *before, int(wallpaperx::we::kMaxSceneFonts) - 1, "a scene holds as many fonts open as the limit, its first with them, and no more");
    }

    const auto few = fontFixture(fonts, "fonts/f0.ttf");
    if (!few) return;
    const auto standIn = [&](const char* name) {
        const auto font = few->fonts.font(*few->files, name);
        return font ? few->fonts.standIn(*font) : "(refused) " + font.error();
    };
    const std::string bad = standIn("fonts/bad.ttf");
    check(bad.starts_with("bad in ") && bad.ends_with(" as its own file cannot be used"), ("a font found but not usable is named so: " + bad).c_str());
    const std::string unnamed = standIn("");
    check(unnamed.starts_with("an unnamed font in "), ("a font with no name is called one: " + unnamed).c_str());

    // Run short, the scene's font is asked of `few`, whose system font is open already: one that was not would
    // be looked for next, and throw in its place. The system's and the letter's are asked where none is open.
    const auto letter = fontFixture(fonts, "fonts/f0.ttf");
    if (!letter) return;
    wallpaperx::we::TextFonts hungry;
    int thrown = 0;
    {
        struct NoDescriptors {
            rlimit before{};
            bool read = ::getrlimit(RLIMIT_NOFILE, &before) == 0;
            bool lowered = false;
            NoDescriptors()
            {
                const rlimit none{0, before.rlim_max};
                lowered = read && ::setrlimit(RLIMIT_NOFILE, &none) == 0;
            }
            ~NoDescriptors()
            {
                if (lowered && ::setrlimit(RLIMIT_NOFILE, &before) != 0) harnessFailure("the descriptor limit could not be put back");
            }
        } const limit;
        if (!limit.lowered) {
            harnessFailure("the descriptor limit could not be lowered");
            return;
        }
        const auto runsShort = [&](const auto& asks) {
            try {
                asks();
            } catch (const wallpaperx::ResourceExhausted&) {
                ++thrown;
            }
        };
        runsShort([&] { (void)few->fonts.font(*few->files, "fonts/f1.ttf"); });
        runsShort([&] { (void)hungry.font(*few->files, "systemfont_sans"); });
        runsShort([&] { (void)letter->lay("Z"); });
    }
    checkCount(thrown, 3, "running out of descriptors is thrown: for the scene's font, the system's, and a letter's");
    const auto again = few->fonts.font(*few->files, "fonts/f1.ttf");
    check(again && few->fonts.standIn(*again).empty(), "a scene's font that could not be opened for want of descriptors opens later");
    check(hungry.font(*few->files, "systemfont_sans").has_value(), "a system font that could not be opened for want of descriptors opens later");
    checkCount(letter->fonts.substitutes(letter->font, letter->lay("Z")).size(), std::size_t(1),
               "a letter whose font could not be opened for want of descriptors is drawn later");

    // With no system font either, the reason names what was asked for and why it has nothing.
    system.reset();
    const OnlyFonts none({});
    if (!none.ready) return;
    const auto alone = fontFixture(fonts, "fonts/f0.ttf");
    if (!alone) return;
    const auto refused = [&](const char* name) {
        const auto font = alone->fonts.font(*alone->files, name);
        return font ? std::string("(given a font)") : font.error();
    };
    const std::string unusable = refused("fonts/bad.ttf");
    const std::string gone = refused("fonts/gone.ttf");
    check(unusable == "bad cannot be used, and the system has no font to stand in for it", ("an unusable font nothing stands in for says so: " + unusable).c_str());
    check(gone == "gone is not found, and the system has no font to stand in for it", ("a missing font nothing stands in for says so: " + gone).c_str());
}

// GOAL: P4.488 -- text whose font names pass kMaxFontNames (a script may name a new one every frame) is still given
//       a font that draws, every such name the same one, so the names remembered stop growing.
// WHY-THIS-SHAPE: asked of TextFonts::font() directly, as SceneRenderer::fontOf() asks it each frame; a refusal there
//       keeps the layer's previous font, so a whole scene would hide the difference while a layer loaded past the cap
//       is dropped. The names are files the scene does not have, so each one is a system lookup, like a script's.
// CONTROL: control_batch.sh, we_render_cpu --phase '^textFontNames$', backend/daemon/we_render/text_picture.cpp, T62b,
//       each restored green: the cap answering the audit's refusal (n_refuse) -> "FAIL: text naming more fonts than
//       kMaxFontNames is still given one for each name"; the cap taken out (n_grow) -> "FAIL: every name past
//       kMaxFontNames shares one stand-in font".
// COVERAGE-ASSERT: the names asked past the cap are counted.
void textFontNames()
{
    const OnlyFonts system(std::vector{blockFont()});
    if (!system.ready) return;
    const auto text = fontFixture({{"fonts/f0.ttf", blockFont()}}, "fonts/f0.ttf");
    if (!text) return;
    constexpr int kAsked = int(wallpaperx::we::kMaxFontNames) + 20;
    int given = 0, past = 0;
    std::set<std::size_t> pastFonts;
    std::string note;
    for (int i = 1; i < kAsked; ++i) {
        const auto font = text->fonts.font(*text->files, std::format("fonts/gone{}.ttf", i));
        given += font.has_value();
        if (i < int(wallpaperx::we::kMaxFontNames)) continue;
        ++past;
        if (!font) continue;
        pastFonts.insert(*font);
        note = text->fonts.standIn(*font);
        if (text->fonts.lay(*font, {.pointSize = 2.4}, "AB").glyphs.size() != 2) note = "(draws no AB) " + note;
    }
    if (past < 20) return harnessFailure(std::format("only {} names were asked past the cap", past));
    checkCount(given, kAsked - 1, "text naming more fonts than kMaxFontNames is still given one for each name");
    checkCount(pastFonts.size(), std::size_t(1), "every name past kMaxFontNames shares one stand-in font");
    check(note.starts_with(std::format("fonts past the scene's first {} in ", wallpaperx::we::kMaxFontNames)),
          ("a font past the cap draws and is named as stood in for: " + note).c_str());
}

// GOAL: P4.490 -- a scene's own TrueType font draws from its own file, whether it starts as Windows' TrueType
//       (00 01 00 00) or Apple's ("true"); the first-bytes check before FreeType turns neither away.
// WHY-THIS-SHAPE: blockFont() with its first four bytes as written, and again with "true": the check compares bytes,
//       and the four-byte entry holding three zeros is the one most easily written wrong (as an empty text).
// CONTROL: control_batch.sh, we_render_cpu --phase '^textFontFiles$', backend/daemon/we_render/text_picture.cpp, T62b,
//       each restored green: startsAsSfnt()'s first entry without its ", 4" (s_empty) -> "FAIL: a scene's own
//       TrueType font draws from its own file (00 01 00 00)"; "true" out of the list (s_true) -> the same line, (true).
void textFontFiles()
{
    const OnlyFonts system(std::vector{blockFont()});
    if (!system.ready) return;
    std::string apple = blockFont();
    apple.replace(0, 4, "true");
    const auto files = sceneFiles(sceneJson(""), {{"fonts/plain.ttf", blockFont()}, {"fonts/apple.ttf", apple}});
    if (!files) return;
    wallpaperx::we::TextFonts fonts;
    for (const auto& [name, kind] : {std::pair{"fonts/plain.ttf", "00 01 00 00"}, {"fonts/apple.ttf", "true"}}) {
        const auto font = fonts.font(*files, name);
        const std::string standIn = font ? fonts.standIn(*font) : "(refused) " + font.error();
        check(font && standIn.empty() && fonts.lay(*font, {.pointSize = 2.4}, "AB").glyphs.size() == 2,
              std::format("a scene's own TrueType font draws from its own file ({}): {}", kind, standIn).c_str());
    }
}

// ---- particles off other layers: paths, pictures, texts and puppets (T75b) ---------------------------------
// Controls named from here on: control_batch.sh 2026-12-24 (T75b), we_render_lavapipe, --phase the phase they stand over, each restored green. The file broken is
// backend/daemon/we_render/scene_renderer.cpp unless said.

// White, so that a picture's own colours are seen, and small.
struct FromLayer {
    std::string emitter;
    std::string operators = "";
    double life = 100;
    int size = 4;
    std::string renderer = R"({"name": "sprite"})";
    std::string material = "oneside";
    std::string more = "";

    operator std::string() const
    {
        return std::format(R"({{"material": "materials/{}.json", "maxcount": 4000, "emitter": [{{{}}}], "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "sizerandom", "min": {}, "max": {}}}{}],
            "operator": [{}], "renderer": [{}]}})", material, emitter, life, life, size, size, more, operators, renderer);
    }
};
std::string offPicture(const std::string& rest) { return R"("name": "layerimage", )" + rest; }
std::string takes(const std::string& kind, int id) { return std::format(R"(, "dependencies": [{{"id": {}, "type": "{}"}}])", id, kind); }
const std::string kAtOnce = R"("rate": 0, "instantaneous": 3000)", kGoingOn = R"("rate": 3000)";
const FromLayer kFalls{.emitter = R"("name": "sphererandom", "rate": 0, "instantaneous": 1, "distancemin": 0, "distancemax": 0)", .operators = R"({"name": "movement"}, {"name": "collisionmodel", "collisionbehavior": "stop"})", .size = 12, .more = goes("0 -40 0")};
// The figure with its picture over each part: A red, B green.
std::string paintedFigure(const std::vector<MdlAnimation>& animations = {})
{
    std::vector<MdlSquare> squares = figureSquares();
    for (MdlSquare& each : squares) each.du = each.dv = 0.2f;
    return puppetFile(kFigureBones, squares, animations, {});
}
// One bone's limb of 40 by 10 across the middle, all of it red: a wall whose edge is 10 above that and whose round end is 20 to the right.
std::string redLimb()
{
    MdlSquare all = figureSquares().at(0);
    all.x0 = -20;
    all.x1 = 20;
    all.y0 = -5;
    all.y1 = 5;
    all.du = all.dv = 0.2f;
    return puppetFile({{-1, {-20, 0}, {}}}, {all}, {}, {});
}
const std::string kUpward = R"(, "angles": "0 0 1.5707963267949")";
Files fromLayers(const std::vector<std::pair<std::string, std::string>>& named, const std::string& mdl = paintedFigure(), Files more = {})
{
    Files out = systems(named);
    for (Files& each : std::array{puppetFiles(mdl), std::move(more), Files{{"fonts/block.ttf", blockFont()}}}) out.insert(out.end(), each.begin(), each.end());
    return out;
}
std::size_t aliveIn(const Live& drawn)
{
    std::size_t out = 0;
    if (const auto shared = particlesOf(*drawn.renderer)) for (const auto& each : shared->systems) out += each->motion.alive();
    return out;
}

// GOAL (P4.627): particles that start on a path, that go along it, that are given off by a picture, by a puppet's picture as posed, and that a puppet's limbs stop, are each drawn where that layer has it, plain and turned a quarter, though the layer itself is hidden and the particles'
//       own is elsewhere; a scene whose only moving thing goes along a path is due its next frame at once; a clear picture gives none.
// WHY-THIS-SHAPE: pixels at places by hand, the picture's four quarters each of its colour, so one taken upside down or not turned with its layer shows another; the puppet's part B is turned up by its bone, where only its pose has it. The particle layers
//       stand elsewhere, so a place taken for their own misses.
// CONTROL: lend() without the lending layer's place (l_place) -> "FAIL: ... plain layer: a picture's quarter ..."; lender() never giving capsules (l_walls) -> "FAIL: ... a dot stops on a puppet's edge"; lend() not giving a puppet's poses (l_bends) -> "FAIL: ... a puppet's part turned by its bone gives off where that is";
//       lenderFrom() without the path (l_path) -> "FAIL: ... particles start on a path"; a picture's clear places counted (l_clear) -> "FAIL: a clear picture gives no particles off".
void lentPlaces()
{
    const Files files = fromLayers({{"on", FromLayer{.emitter = R"("name": "layerpath", )" + kAtOnce}}, {"along", FromLayer{.emitter = R"("name": "layerpath", "rate": 0, "instantaneous": 1, "placement": "sequential")", .operators = R"({"name": "movementpath", "speedmin": 20, "speedmax": 20})", .size = 12}},
                                    {"picture", FromLayer{.emitter = offPicture(kAtOnce)}}, {"posed", FromLayer{.emitter = offPicture(R"("rate": 8000)"), .life = 0.04}},
                                    {"falls", kFalls}},
                                   paintedFigure({turning(5, 2, 2, [](std::uint32_t f) { return f * float(std::numbers::pi / 2); })}), {{"materials/clear.tex", texture(1, 1, {{0, 0, 0, 0}})}, {"models/clear.json", model("clear")},
                                    {"materials/clear.json", R"({"passes": [{"shader": "plain", "blending": "translucent", "textures": ["clear"]}]})"}});
    const std::string line = R"({"id": 1, "origin": "50 25 0", "path": {"closed": false, "points": [{"mode": 0, "position": "-30 0 0"}, {"mode": 0, "position": "30 0 0"}]})";
    const Files limb = fromLayers({{"falls", kFalls}}, redLimb());
    const auto shown = [&](const std::string& lending, const std::string& file, const char* kind, double seconds, const std::string& origin = "10 40", const Files* others = nullptr) {
        std::pair<std::unique_ptr<Live>, Frame> out;
        out.first = live(sceneJson(lending + "}" + wayLayer(2, file, origin, takes(kind, 1))), others != nullptr ? *others : files);
        if (out.first) out.second = framesTo(*out.first, 0, seconds);
        return out;
    };
    for (const bool turned : {false, true}) {
        const std::string name = turned ? "a turned layer: " : "a plain layer: ", more = turned ? kUpward : "";
        if (auto [drawn, f] = shown(line + more, "on", "path", 0.1); drawn) {
            const bool there = turned ? near(f.at(100, 8), kWhite) && near(f.at(100, 92), kWhite) && near(f.at(60, 50), kClear) : near(f.at(46, 50), kWhite) && near(f.at(154, 50), kWhite) && near(f.at(100, 10), kClear);
            check(there && near(f.at(34, 50), kClear), (name + "particles start on a path").c_str());
        }
        if (auto [drawn, f] = shown(line + more, "along", "path", 1); drawn) {
            checkPixel(f, turned ? 100 : 80, turned ? 70 : 50, kWhite, name + "a particle goes along a path");
            checkPixel(f, 100, turned ? 50 : 70, kClear, name + "a particle that goes along a path is nowhere else");
            check(drawn->renderer->nextChange() == std::optional(1.0), (name + "a scene in which only a particle goes along a path is due its next frame at once").c_str());
        }
        if (auto [drawn, f] = shown(R"({"id": 1, "image": "models/quadrants.json", "origin": "50 25 0", "size": "40 40", "visible": false)" + more, "picture", "emitterimage", 0.1); drawn) {
            const std::array<Rgba, 4> want = turned ? std::array{kGreen, kWhite, kRed, kBlue} : std::array{kRed, kGreen, kBlue, kWhite};
            const std::array<std::array<std::uint32_t, 2>, 4> places{{{75, 25}, {125, 25}, {75, 75}, {125, 75}}};
            for (std::size_t i = 0; i < 4; ++i) checkPixel(f, places[i][0], places[i][1], want[i], name + std::format("a picture's quarter {} gives off its colour there", i));
            check(near(f.at(50, 50), kClear) && near(f.at(150, 50), kClear) && near(f.at(20, 20), kClear), (name + "a picture gives none off beside it").c_str());
        }
        const std::string figure = R"({"id": 1, "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40", "visible": false, "animationlayers": [{"animation": 5, "visible": true, "blend": 1, "rate": 1}])" + more;
        if (auto [drawn, f] = shown(figure, "posed", "emitterimage", 0.5); drawn) {
            const bool there = turned ? near(f.at(100, 80), kRed) && near(f.at(70, 50), kGreen) && near(f.at(100, 20), kClear) : near(f.at(kPartA[0], kPartA[1]), kRed) && near(f.at(kTurnedB[0], kTurnedB[1]), kGreen) && near(f.at(kPartB[0], kPartB[1]), kClear);
            check(there, (name + "a puppet's part turned by its bone gives off where that is").c_str());
        }
        // The limb is 10 to a side and reaches 20 from the middle: the dot, from 60 high, comes to rest at 35, or turned on the round end at 45.
        const std::string still = R"({"id": 1, "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40", "visible": false)" + more;
        if (auto [drawn, f] = shown(still, "falls", "collisionmodel", 1.2, "50 60", &limb); drawn) {
            const std::uint32_t rests = turned ? 10 : 30;
            check(near(f.at(100, rests), kWhite) && near(f.at(100, rests + 16), kClear), (name + "a dot stops on a puppet's edge").c_str());
        }
    }
    if (auto [drawn, f] = shown(R"({"id": 1, "image": "models/clear.json", "origin": "50 25 0", "size": "40 40")", "picture", "emitterimage", 0.5); drawn) {
        check(allClear(f) && aliveIn(*drawn) == 0, "a clear picture gives no particles off");
    }
}

// GOAL (P4.628): a layer given off by a puppet's picture, one by a text, and one that the same puppet's limbs stop are drawn together whatever their order in the scene, first seen at 0 s or at 7 s, and by a renderer built again that goes on with their particles; the limbs hold each time.
// WHY-THIS-SHAPE: P4-46E's crash came only with the walls asked for after the bones were placed, which a text that is itself shown does as it is read; so it stands after the first of the three layers, and all six orders are gone through. The break of that crash (o_crash) ends the program in this phase, without a line. The dot that comes to rest on the limb shows that the walls hold, not only that nothing fell over.
// CONTROL: lender() giving capsules only to the first that asks (o_first) -> "FAIL: order 012 from 0 s: the puppet's limbs hold"; no capsules for each third renderer (o_built) -> "FAIL: order 012 from 0 s: built again: the puppet's limbs hold" (from 7 s the dot is at rest already, and only a crash would show); backend/daemon/we_compat/particle_bones.cpp
//       addCapsules() not laying the poses it holds already (o_crash) -> the program dies in this phase; the same is a line in we_particles limbsStop (b_held).
// COVERAGE-ASSERT: the 12 scenes drawn are counted.
void lentOrders()
{
    const Files files = fromLayers({{"picture", FromLayer{.emitter = offPicture(kGoingOn), .life = 0.5}},
                                    {"above", FromLayer{.emitter = offPicture(kGoingOn + R"(, "offsetmin": "0 15 0", "offsetmax": "0 15 0")"), .life = 0.5}}, {"falls", kFalls}}, redLimb());
    const std::array<std::string, 3> layers{wayLayer(11, "picture", "10 40", takes("emitterimage", 1)), wayLayer(12, "above", "10 40", takes("emitterimage", 2)), wayLayer(13, "falls", "50 60", takes("collisionmodel", 1))};
    std::array<int, 3> order{0, 1, 2};
    int made = 0;
    do {
        const std::string scene = sceneJson(R"({"id": 1, "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40", "visible": false})" + layers[std::size_t(order[0])] +
                                            R"(, {"id": 2, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "80 25 0", "horizontalalign": "left", "verticalalign": "center"})" + layers[std::size_t(order[1])] + layers[std::size_t(order[2])]);
        for (const double start : {0.0, 7.0}) {
            auto drawn = live(scene, files);
            if (!drawn) return;
            std::optional<SceneFiles> held;
            const auto again = fixtureScene(held, scene, files);
            if (!again) return;
            SceneScripting scripting;
            const std::string name = std::format("order {}{}{} from {} s: ", order[0], order[1], order[2], start);
            const auto grade = [&](const Frame& f, const std::string& when) {
                // Above the text, which is white itself.
                checkPixel(f, 170, 20, kWhite, when + "the text gives particles off");
                // The nearest of its few cells to the left end.
                checkPixel(f, 80, 50, kRed, when + "the puppet's picture gives particles off");
                check(near(f.at(100, 30), kWhite) && near(f.at(100, 14), kClear) && near(f.at(100, 50), kRed), (when + "the puppet's limbs hold").c_str());
            };
            grade(framesTo(*drawn, start, start + 1.2), name);
            for (const bool rebuilt : {false, true}) {
                Gpu* g = gpu();
                drawn->renderer.reset();
                drawn->renderer.emplace(g->device, *again, *held, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                                        wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
                // Built again while the dot is still falling: one at rest would stay without a wall too.
                if (rebuilt) grade(framesTo(*drawn, start + 0.31, start + 1.2), name + "built again: ");
                else framesTo(*drawn, start, start + 0.3);
            }
            ++made;
        }
    } while (std::ranges::next_permutation(order).found);
    checkCount(made, 12, "six orders are drawn from both times");
}

int g_textsRendered = 0;

// GOAL (P4.629): particles given off by a text with updateemissionbitmap follow its new words within about a second, those a setting gives and those a script gives while the text is hidden, and from no words to some; without it they stay with the first. A sheet's frame is followed only with it too.
//       While the words stay the same the text is not drawn again, and a scene whose particles are over is due nothing.
// WHY-THIS-SHAPE: "A" is one full square of the test's font and "AA" two, so the second square is lit or not; the particles live a tenth of a second, so what is seen is where they start now. That it is not drawn again is counted where FreeType fills an outline, and that counter is seen to
//       move as the words do. Nothing runs but the frames nextChange() asks for in the case with no words, as there nothing else would ask.
// CONTROL: lookAtText() never finding other words (w_deaf) -> "FAIL: a setting's new words ..."; always finding them (w_again) -> "FAIL: a text that stays the same is drawn once"; lookDue() owing nothing for new words (w_due) -> "FAIL: words where there were none ask for a frame"; stands() never (w_stands) -> "FAIL: ... told to
//       follow nothing"; look() showing a sheet's first frame alone (w_sheet) -> "FAIL: a sheet's frame ..."; lookDue() always owing one (w_rest) -> "FAIL: a scene at rest ..."; lender() following a sheet whatever its file says (w_always) -> "FAIL: a sheet's first frame stays ..."; words that a script changed passed over (w_script) -> "FAIL: the words a script gives ...". The first two and the last again T88b, 2026-12-29, backend/daemon/we_render/scene_renderer.cpp.
void lentWords()
{
    const auto words = [](const char* value) { return setting("words", Setting::Type::TextInput, std::string(value)); };
    const auto scene = [](const std::string& text, bool follows) {
        return sceneJson(R"({"id": 1, "text": )" + text + R"(, "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "20 25 0", "horizontalalign": "left", "verticalalign": "center", "visible": false})" + wayLayer(2, follows ? "follows" : "stays", "90 40", takes("emitterimage", 1)));
    };
    const std::string follow = R"(, "updateemissionbitmap": true)", bound = R"({"user": "words", "value": "A"})";
    const Files files = fromLayers({{"follows", FromLayer{.emitter = offPicture(kGoingOn + follow), .life = 0.1}}, {"stays", FromLayer{.emitter = offPicture(kGoingOn), .life = 0.1}}, {"over", FromLayer{.emitter = offPicture(kAtOnce + follow), .life = 0.2}}},
                                   paintedFigure(), {{"shaders/sheet.vert", kSheetVertex}, {"shaders/sheet.frag", kPlain}, {"models/sheet.json", model("sheet")}, {"materials/sheet.json", R"({"passes": [{"shader": "sheet", "blending": "translucent", "textures": ["sheet"]}]})"},
                                    {"materials/sheet.tex", sheetTexture(4, 2, {kRed, kRed, kGreen, kGreen, kRed, kRed, kGreen, kGreen}, 2, 2, {{0, 1.5f, 0, 0, 2, 0, 0, 2}, {0, 1.5f, 2, 0, 2, 0, 0, 2}})}});
    const auto shows = [](const Frame& f, bool second) { return near(f.at(50, 50), kWhite) && near(f.at(70, 50), second ? kWhite : kClear); };
    for (const bool follows : {true, false}) {
        const std::array first{words("A")};
        auto drawn = live(scene(bound, follows), files, first);
        if (!drawn) return;
        const std::string name = follows ? "a setting's new words, followed: " : "a setting's new words, told to follow nothing: ";
        check(shows(framesTo(*drawn, 0, 1), false), (name + "the first are seen").c_str());
        const int before = g_textsRendered;
        framesTo(*drawn, 1.01, 5);
        if (follows) checkCount(g_textsRendered - before, 0, "a text that stays the same is drawn once");
        drawn->renderer->apply(std::array{words("AA")});
        check(shows(framesTo(*drawn, 5.01, 6.2), follows), (name + "two after one").c_str());
        if (follows && g_textsRendered == before) harnessFailure("no outline was counted as the words changed");
        drawn->renderer->apply(std::array{words("A")});
        check(shows(framesTo(*drawn, 6.21, 7.4), false), (name + "one after two").c_str());
    }
    {
        const std::array none{words("")};
        auto drawn = live(scene(bound, true), files, none);
        if (!drawn) return;
        check(allClear(framesTo(*drawn, 0, 1.5)), "no words give no particles off");
        checkNotDue(drawn->renderer->nextChange(), "a text of no words that stays so asks for no frame");
        drawn->renderer->apply(std::array{words("AA")});
        double now = 1.5;
        int frames = 0;
        std::optional<double> due = drawn->renderer->nextChange();
        check(due.has_value(), "words where there were none ask for a frame");
        while (due && now < 3 && frames < 100) {
            now = std::max(now + 1 / 60.0, *due);
            drawn->at(now);
            ++frames;
            due = drawn->renderer->nextChange();
        }
        check(due && shows(drawn->again(), true), "words where there were none give particles off");
    }
    {
        // Of a scene at rest: its burst is over, its text the same.
        const std::array first{words("A")};
        auto drawn = live(sceneJson(R"({"id": 1, "text": )" + bound + R"(, "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "20 25 0", "visible": false})" + wayLayer(2, "over", "90 40", takes("emitterimage", 1))), files, first);
        if (!drawn) return;
        const std::size_t given = (framesTo(*drawn, 0, 0.1), aliveIn(*drawn));
        framesTo(*drawn, 0.11, 2);
        check(given > 0 && aliveIn(*drawn) == 0, "a burst off a text comes and is over");
        checkNotDue(drawn->renderer->nextChange(), "a scene at rest whose particles a text gave off is due nothing");
    }
    {
        const std::string script = scene(R"({"value": "A", "script": "export function update() { return engine.runtime < 1.5 ? 'A' : 'AA'; }"})", true);
        auto drawn = live(script, files);
        if (!drawn) return;
        std::optional<SceneFiles> held;
        const auto read = fixtureScene(held, script, files);
        if (!read) return;
        Gpu* g = gpu();
        SceneScripting scripting;
        scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
        scripting.wait = std::chrono::seconds(10);
        drawn->renderer.reset();
        drawn->renderer.emplace(g->device, *read, *held, *g->compiler, std::span<const Setting>{}, std::nullopt, wallpaperx::GiveWay::inPlace(),
                                wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
        if (!scripting.scripts) return harnessFailure("the text's script was not started");
        const auto on = [&](double from, double until) {
            for (double at = from; at < until; at += 0.1) {
                scripting.scripts->update(at, std::chrono::seconds(10));
                drawn->at(at);
            }
            return drawn->again();
        };
        const bool one = shows(on(0, 1.2), false), two = shows(on(1.6, 2.9), true);
        if (scripting.scripts->ended() || scripting.scripts->pending()) return harnessFailure("the text's script did not answer");
        check(one && two, "the words a script gives a hidden text are followed");
    }
    for (const bool follows : {true, false}) {
        auto drawn = live(sceneJson(R"({"id": 1, "image": "models/sheet.json", "origin": "50 25 0", "size": "40 40", "visible": false})" + wayLayer(2, follows ? "follows" : "stays", "90 40", takes("emitterimage", 1))), files);
        if (!drawn) return;
        const Frame early = framesTo(*drawn, 0, 1), late = framesTo(*drawn, 1.01, 2.3);
        check(near(early.at(100, 50), kRed) && near(late.at(100, 50), follows ? kGreen : kRed), follows ? "a sheet's frame is followed where the file asks for it" : "a sheet's first frame stays where the file does not ask");
    }
}

// GOAL (P4.735): particles that take their shape from a text are given off by its outline and its shadow too, each in its colour, and by nothing between them.
// WHY-THIS-SHAPE: the text is hidden, so all that shows is particles. Outline and shadow lie clear of each other by more than a particle's size, each graded in its middle, as the shape is taken in coarse cells.
// CONTROL: control_batch.sh 2026-12-29 (T88a), each restored green, Lavapipe, --phase lentStyled. backend/daemon/we_render/scene_renderer.cpp wantedOf(): the text's look left out (l_plain), its colours given only with a box (l_colour) -> "FAIL: ... in its outline"; backend/daemon/we_render/text_picture.cpp, TextPainter without the shadow (l_shadow) -> "... in its shadow".
void lentStyled()
{
    // White particles, so the colours are the text's: the letter from 40 to 60, its outline from 26 to 74, both again 80 to the right.
    const Files files = fromLayers({{"on", FromLayer{.emitter = offPicture(R"("rate": 8000)"), .life = 0.2}}});
    const std::string hidden = R"(, "visible": false)", outlined = member(look::kOutline, "true") + member(look::kOutlineWidth, "7") + member(look::kOutlineColor, R"("0 1 0")");
    const std::string shadowed = member(look::kShadow, "true") + member(look::kShadowRadius, "0") + member(look::kShadowColor, R"("0 0 1")") + member(look::kShadowOffset, R"("40 0")");
    for (const bool looks : {false, true}) {
        auto drawn = live(sceneJson(square(hidden + (looks ? outlined + shadowed : ""), "0 0 0") + wayLayer(2, "on", "90 40", takes("emitterimage", 1))), files);
        if (!drawn) return;
        const Frame f = framesTo(*drawn, 0, 1);
        const std::string name = looks ? "a text with an outline and a shadow gives off particles: " : "one without gives off none of them: ";
        check(near(f.at(33, 50), looks ? kGreen : kClear) && near(f.at(50, 33), looks ? kGreen : kClear) && near(f.at(50, 67), looks ? kGreen : kClear), (name + "in its outline").c_str());
        check(near(f.at(130, 50), looks ? kBlue : kClear) && near(f.at(113, 50), looks ? kBlue : kClear), (name + "in its shadow").c_str());
        check(near(f.at(90, 50), kClear) && near(f.at(170, 50), kClear) && near(f.at(50, 8), kClear), (name + "nothing beside them").c_str());
    }
}

// GOAL (P4.630): a picture on a dense mesh takes no place from six plain ones, before them in the scene or after them, and is listed as given fewer places, once a layer; of texts after pictures that take most of what there is, a long one is listed, a short one is not, and that is told anew as the words change.
// WHY-THIS-SHAPE: every system gives off ten at once, so one whose picture was refused has none alive. 18 pictures of 2,048 by 2,048 come first, each given half of what is left at the most: what is left then holds the short text's few cells and not the long one's.
// CONTROL: backend/daemon/we_compat/particle_picture.cpp planPicture() counting a mesh for all that is left (d_all) -> "FAIL: a dense mesh before six pictures: all seven give particles off"; not thinning one (d_refuse) -> the same; lenderFrom() not telling (d_untold) -> "FAIL: a dense mesh ... is listed once"; lookAtText()
//       comparing with what the room is (d_room) -> "FAIL: a short text ... is not listed"; not telling anew (d_anew) -> "FAIL: a text that came to have fewer places is told once", or only as it gets fewer (d_back) -> "FAIL: a text that is short again ..."; never thinned (d_long) -> "FAIL: a long text ... is listed once". (d_room) and (d_long) again T88b, 2026-12-29, backend/daemon/we_render/scene_renderer.cpp.
void lentBudget()
{
    std::vector<MdlSquare> heap;
    for (int i = 0; i < 10000; ++i) heap.push_back({0, -20, -20, 20, 20, 0.5f, 0.5f, 0.5f, 0.5f});
    const std::string big = R"("size": "2048 2048", "visible": false})";
    const auto plain = [&](int id) { return std::format(R"({{"id": {}, "image": "models/white.json", "origin": "50 25 0", {})", id, big); };
    const auto lists = [](const Live& drawn, int id) {
        return std::ranges::count_if(drawn.renderer->notDrawn(), [&](const NotDrawn& each) { return each.object == id && each.what.contains("in fewer places than its size asks for"); });
    };
    const Files files = fromLayers({{"ten", FromLayer{.emitter = offPicture(R"("rate": 0, "instantaneous": 10)")}}, {"follows", FromLayer{.emitter = offPicture(kGoingOn + R"(, "updateemissionbitmap": true)"), .life = 0.1}}}, puppetFile(kFigureBones, heap, {}, {}));
    for (const bool first : {true, false}) {
        std::string objects, layers;
        for (int i = 0; i < 7; ++i) {
            objects += (i ? ", " : "") + (i == (first ? 0 : 6) ? std::format(R"({{"id": {}, "image": "models/puppet.json", "origin": "50 25 0", {})", 101 + i, big) : plain(101 + i));
            layers += wayLayer(201 + i, "ten", "50 25", takes("emitterimage", 101 + i));
        }
        auto drawn = live(sceneJson(objects + layers), files, {}, {}, std::nullopt, 8, 8);
        if (!drawn) return;
        drawn->at(0.1);
        const std::string name = first ? "a dense mesh before six pictures: " : "a dense mesh after six pictures: ";
        checkCount(aliveIn(*drawn), 70, name + "all seven give particles off");
        const int heavy = first ? 201 : 207;
        checkCount(lists(*drawn, heavy), 1, name + "it is listed once as given fewer places");
        checkCount(lists(*drawn, first ? 207 : 201), 0, name + "a plain one is not");
    }

    std::string objects;
    for (int i = 0; i < 18; ++i) objects += (i ? ", " : "") + plain(101 + i) + wayLayer(201 + i, "ten", "50 25", takes("emitterimage", 101 + i));
    std::string many;
    for (int i = 0; i < 30; ++i) many += "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n";
    const auto words = [](const std::string& value) { return setting("words", Setting::Type::TextInput, value); };
    objects += R"(, {"id": 1, "text": {"user": "words", "value": "A"}, "font": "fonts/block.ttf", "pointsize": 12, "origin": "50 25 0", "visible": false})" + wayLayer(2, "follows", "50 25", takes("emitterimage", 1));
    const std::array brief{words("AA")};
    auto drawn = live(sceneJson(objects), files, brief, {}, std::nullopt, 8, 8);
    if (!drawn) return;
    framesTo(*drawn, 0, 0.5, 10);
    check(aliveIn(*drawn) > 200, "a short text after many pictures gives particles off");
    checkCount(lists(*drawn, 2), 0, "a short text after many pictures is not listed");
    check(!drawn->renderer->thinnedAnew(), "a short text after many pictures is told of by nobody");
    drawn->renderer->apply(std::array{words(many)});
    framesTo(*drawn, 0.6, 2, 10);
    checkCount(lists(*drawn, 2), 1, "a long text after many pictures is listed once");
    const bool once = drawn->renderer->thinnedAnew(), twice = drawn->renderer->thinnedAnew();
    check(once && !twice, "a text that came to have fewer places is told once");
    drawn->renderer->apply(std::array{words("AA")});
    framesTo(*drawn, 2.1, 3.5, 10);
    check(lists(*drawn, 2) == 0 && drawn->renderer->thinnedAnew(), "a text that is short again is no longer listed, and that is told");
}

// GOAL (P4.631): the picture on a trail keeps its place behind the particle as a jump of its path cuts the trail shorter: it does not stretch for that.
// WHY-THIS-SHAPE: the picture's first half is dark, so where it ends is seen: .2 s behind the particle for a trail of .4 s, whatever is cut off its end. Looked for on both sides at every frame of one lap; places are kept only every .1 s, so laid over what is left of the trail it would be off by up to 4 units, 8 pixels.
// CONTROL: layRopes() laying it over its last place (t_last) -> "FAIL: the picture on a trail stays where it was as a jump cuts the trail".
// COVERAGE-ASSERT: the frames looked at are counted.
void trailSpan()
{
    const Files files = fromLayers({{"trail", FromLayer{.emitter = R"("name": "layerpath", "rate": 0, "instantaneous": 1, "placement": "sequential")", .operators = R"({"name": "movementpath", "endbehavior": 2, "speedmin": 80, "speedmax": 80})", .size = 8,
                                                        .renderer = R"({"name": "ropetrail", "length": 0.5, "segments": 5, "subdivision": 0})", .material = "ropestripes"}}});
    auto drawn = live(sceneJson(R"({"id": 1, "origin": "50 25 0", "path": {"closed": false, "points": [{"mode": 0, "position": "-40 0 0"}, {"mode": 0, "position": "40 0 0"}]}})" + wayLayer(2, "trail", "50 25", takes("path", 1))), files);
    if (!drawn) return;
    framesTo(*drawn, 0, 1.99);
    int looked = 0, off = 0;
    for (int frame = 0; frame < 50; ++frame) {
        const double lap = frame / 50.0 + 0.005;
        const Frame f = drawn->at(2 + lap);
        // Where it was .2 s ago, on the lap before or this one.
        const double ago = lap - 0.2 + (lap < 0.2 ? 1 : 0), x = 10 + 80 * ago;
        // Within a tenth of a second of the jump no place was kept yet.
        if (x < 19 || x > 86) continue;
        ++looked;
        const Rgba ahead = f.at(std::uint32_t(std::lround(2 * x)) + 3, 50), behind = f.at(std::uint32_t(std::lround(2 * x)) - 3, 50);
        const bool there = near(ahead, kBlack) && near(behind, kWhite);
        off += !there;
        if (!there && off <= 4) std::fprintf(stderr, "  %.3f of a lap: %d %d %d ahead and %d %d %d behind\n", lap, ahead.r, ahead.g, ahead.b, behind.r, behind.g, behind.b);
    }
    check(looked >= 40, "the picture on a trail is looked for in at least 40 frames");
    checkCount(off, 0, "the picture on a trail stays where it was as a jump cuts the trail");
}

// ---- what a scene asks for in vain, and what the user is told of it ---------------------------------------

// `text` as JSON writes it.
std::string jsonText(std::string_view text)
{
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c == '\n' ? std::string("\\n") : std::string(1, c);
    }
    return out + '"';
}
std::string byScript(std::string_view script, const char* field, const char* value)
{
    return std::format(R"(, "{}": {{"value": {}, "script": {}}})", field, value, jsonText(script));
}
std::string listOf(std::initializer_list<std::string> objects)
{
    std::string out;
    for (const std::string& each : objects) out += (out.empty() ? "" : ", ") + each;
    return out;
}
// A white picture named "picture", and a text layer; `more` of their members, each with a comma before it.
std::string pictured(int id, const std::string& more = "", const char* model = "white")
{
    return std::format(R"({{"id": {}, "name": "picture", "image": "models/{}.json", "origin": "50 25 0", "size": "20 20"{}}})", id, model, more);
}
std::string worded(int id, const std::string& more = "")
{
    return std::format(R"({{"id": {}, "name": "words", "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "50 25 0"{}}})", id, more);
}
// One effect made of a pass that reads `g_Daytime`, which nothing fills, and one whose passes ask for nothing.
constexpr const char* kDaytime = "uniform sampler2D g_Texture0;\nuniform float g_Daytime;\nvarying vec2 v_TexCoord;\nvoid main() { gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * (1.0 + g_Daytime); }\n";
Files askingEffects()
{
    return joined({effectFiles("daytime", R"({"material": "materials/effects/daytime.json"})", "", {{"daytime", kDaytime}}), effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                   effectFiles("fine", R"({"material": "materials/effects/invert.json", "target": "_rt_fine"}, {"material": "materials/effects/invert.json"})", R"({"name": "_rt_fine", "scale": 1, "format": "r16f"})")});
}
std::string effected(const char* name, const std::string& more = "") { return std::format(R"({{"file": "effects/{}/effect.json"{}}})", name, more); }
std::string withEffects(const std::string& effects) { return std::format(R"(, "effects": [{}])", effects); }

struct Asks {
    std::string name;
    std::string objects;
    std::string general = "";
    Files files = {};
    std::vector<Setting> settings = {};
};
// What the user is told of the scene on a screen of that size, once its scripts ran a second; nothing where the test could not ask.
std::optional<std::string> toldOf(const Asks& asks, std::uint32_t width = 400, std::uint32_t height = 100)
{
    Gpu* g = gpu();
    if (g == nullptr) return std::nullopt;
    std::optional<SceneFiles> files;
    const std::string scene = R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"}, "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50})" + asks.general + R"(}, "objects": [)" + asks.objects + "]}";
    const auto read = fixtureScene(files, scene, joined({Files{{"fonts/block.ttf", blockFont()}}, asks.files}), kComposeAssets);
    if (!read) return std::nullopt;
    SceneScripting scripting;
    scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
    scripting.wait = std::chrono::seconds(10);
    SceneRenderer renderer(g->device, *read, *files, *g->compiler, asks.settings, std::nullopt, wallpaperx::GiveWay::inPlace(), wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &scripting);
    renderer.place({});
    for (int tenth = 1; scripting.scripts && tenth <= 10; ++tenth) {
        renderer.setTime(tenth / 10.0);
        scripting.scripts->update(tenth / 10.0, std::chrono::seconds(10));
    }
    if (scripting.scripts && (scripting.scripts->ended() || scripting.scripts->pending())) {
        harnessFailure("the scripts did not answer: " + asks.name);
        return std::nullopt;
    }
    renderer.prepare(width, height, wallpaperx::we::CanvasShortfall::DrawSmaller);
    return partlySupported(renderer.toTell());
}
void checkTold(const Asks& asks, const std::string& want)
{
    const auto got = toldOf(asks);
    if (!got) return;
    check(*got == want, ("told: " + asks.name).c_str());
    if (*got != want) std::fprintf(stderr, "  got \"%s\"\n", got->c_str());
}

const std::string kNotYet = "partly supported, not drawn yet: ", kTiltedPicture = R"(, "perspective": true, "angles": "0.5 0 0")", kAtUnknown = R"(, "anchor": "sideways")", kSpread = R"(, "spacing": "wide")";
const std::string kShakes = R"(, "camerashake": true)";
Setting shown(bool on) { return setting("shown", Setting::Type::Bool, on); }
// The figure, one bone of which has settings.
std::string swinging(const std::string& settings)
{
    std::vector<MdlBone> bones = kFigureBones;
    bones[1].settings = settings;
    return puppetFile(bones, figureSquares(), {}, {});
}
std::string onInit(std::string_view body) { return std::format("export function init(value) {{ {} return value; }}", body); }

// GOAL (P4.632, P4.633, P4.708): each thing a scene asks for in vain is told in the words decided for it, end to end: from the file, the renderer and the scripts' own process to the sentence; a scene that asks for most of them, several twice, gives one
//       sentence in its fixed order, each thing once.
// WHY-THIS-SHAPE: whole sentences, each from a scene that asks for that thing alone: a list given to partlySupported() by hand would pass with nothing noticed in the file, and a word looked for in the sentence would pass with others beside it, a code name among them.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, Lavapipe, --phase gapsSaid: a row for each, "FAIL: told: <the row>". backend/daemon/we_compat/scene.cpp: the key taken from its table (a_spacing, a_tilt, a_shake, a_zoom, a_clamp, a_clicks, a_reach), a target's format not looked at (a_fine), two kinds not made one phrase (a_both, a_looks), the
//       last part joined by a comma (a_join); backend/daemon/we_scripts/script_members.h: the row's said taken away (a_create, a_align, a_dates, a_bones, a_burst, a_event); backend/daemon/we_render/scene_renderer.cpp: a shown layer taken for hidden (a_setting), a script not taken to change it (a_script), the parents not
//       asked for their tilt (a_parent), a shader's input not said (a_input), what a setting switches on left out (a_shakeset); backend/daemon/we_compat/puppet.cpp: what of a bone's swinging is not done not noted (a_swing).
//       2026-12-30 (T89b): a_swing and a_shake again.
//       2026-12-27 (T84): backend/daemon/we_compat/scene.cpp: an unknown anchor passed over (u_word) -> "told: text kept to a side nobody knows", "anchor" taken from the table (u_table) -> "told: text kept to a side that is no word", other words for the spacing (u_once) -> "told: everything at once, much of it twice"; a_setting and a_script again -> "told: spread text a setting shows", "... a script may show".
//       2026-12-29 (T88a), backend/daemon/we_compat/scene.cpp: a text's unknown member noted for the log alone (g_unsaid) -> "told: a blur by a name nobody knows", what stands without its switch passed over in silence (g_loose) -> "told: an outline's width without its switch", other words for the looks (g_words) -> "told: an outline that is neither on nor off".
void gapsSaid()
{
    const std::string kTextLooks = "how some text looks";
    const Files bones = puppetFiles(swinging(R"({"stiffness": 0.5})"));
    const std::pair<Asks, std::string> rows[] = {
        {{"text kept to a side nobody knows", worded(1, kAtUnknown)}, "parts of a kind WallpaperX does not know"},
        {{"text kept to a side that is no word", worded(1, R"(, "anchor": 5)")}, "parts of a kind WallpaperX does not know"},
        {{"spread text a setting shows", worded(1, kSpread + R"(, "visible": {"user": "shown", "value": false})"), "", {}, {shown(true)}}, "text spacing"},
        {{"spread text a script may show", listOf({worded(1, kSpread + R"(, "visible": false)"), pictured(2, byScript("export function update(v) { if (v > 5) thisScene.getLayer('words').visible = true; return v; }"))})}, "text spacing"},
        {{"a text spacing that is no pair", worded(1, R"(, "spacing": "10")")}, "text spacing"},
        // P4.736
        {{"an outline that is neither on nor off", worded(1, member(look::kOutline, "3"))}, kTextLooks},
        {{"an outline's width that is no number", worded(1, member(look::kOutline, "true") + member(look::kOutlineWidth, R"("wide")"))}, kTextLooks},
        {{"a shadow's colour that is none", worded(1, member(look::kShadow, "true") + member(look::kShadowColor, R"("blue")"))}, kTextLooks},
        {{"a shadow's offset that is no pair", worded(1, member(look::kShadow, "true") + member(look::kShadowOffset, R"("4")"))}, kTextLooks},
        {{"a blur by a name nobody knows", worded(1, member("softblur", "2"))}, kTextLooks},
        {{"an outline's width without its switch", worded(1, member(look::kOutlineWidth, "2"))}, kTextLooks},
        {{"a tilted layer", pictured(1, kTiltedPicture)}, "tilted layers"},
        {{"a layer its parent tilts", listOf({R"({"id": 7, "angles": "0 0.5 0"})", pictured(1, R"(, "perspective": true, "parent": 7)")})}, "tilted layers"},
        {{"bones that swing", pictured(1, "", "puppet"), "", bones}, "swinging hair and clothes"},
        {{"camera shake", pictured(1), kShakes}, "camera shake"},
        {{"camera shake by a setting", pictured(1), R"(, "camerashake": {"user": "shown", "value": false})", {}, {shown(true)}}, "camera shake"},
        {{"a script that adds a layer", pictured(1, byScript(onInit("thisScene.createLayer({ text: 'x' });")))}, "parts its scripts add, remove or reorder"},
        {{"a script that moves a layer", pictured(1, byScript(onInit("thisLayer.alignment = 'left';")))}, "parts its scripts move"},
        {{"a script that does both", pictured(1, byScript(onInit("thisScene.sortLayer(thisLayer, 0); thisLayer.alignment = 'left';")))}, "parts its scripts add, remove, reorder or move"},
        {{"a shader input nothing fills", pictured(1, withEffects(effected("daytime"))), "", askingEffects()}, "some effects"},
        {{"an effect's target of finer steps", pictured(1, withEffects(effected("fine"))), "", askingEffects()}, "some effects"},
        {{"its own camera", pictured(1), R"(, "zoom": 1.5)"}, "its own camera view"},
        {{"how a picture's edge looks", pictured(1, R"(, "clampuvs": false)")}, "how some pictures look"},
        {{"pictures, and how others look", listOf({pictured(7, R"(, "clampuvs": false)"), pictured(1, "", "elsewhere")})}, "some pictures and how others look"},
        {{"how a date is written", pictured(1, byScript(onInit("new Date().toLocaleDateString('en-US', { era: 'long' });")))}, "how some dates are written"},
        {{"a layer that stops clicks", pictured(1, R"(, "disablepropagation": true)" + byScript("export function cursorClick(event) {}"))}, "how some parts take clicks"},
        {{"a puppet's bones by a script", pictured(1, byScript(onInit("thisLayer.getBoneCount();")))}, "puppet animation"},
        {{"particles by a script", wayLayer(1, "parent", "50 25", R"(, "name": "burst")") + ", " + pictured(2, byScript(onInit("thisScene.getLayer('burst').instance.wobble = 1;"))), "", systems({{"parent", Sys{}}})}, "how some particles move"},
        {{"a function of an animation's events", pictured(1, byScript("export function animationEvent(event) {}"))}, "scripted parts"},
    };
    for (const auto& [asks, want] : rows) checkTold(asks, kNotYet + want);
    checkTold({"an effect that is to stay in its layer", pictured(1, R"(, "copybackground": false)" + withEffects(effected("invert"))), "", askingEffects()}, "partly supported: some effects reach further than they should");

    const std::string many = onInit("thisScene.createLayer({ text: 'x' }); thisScene.createLayer({}); thisLayer.alignment = 'left'; thisLayer.getBoneCount(); thisLayer.getBoneIndex('x'); "
                                    "new Date().toLocaleDateString('en-US', { era: 'long' }); thisScene.camerashake = true;") + "\nexport function cursorClick(event) {}";
    const std::string looks = kTiltedPicture + R"(, "clampuvs": false, "copybackground": false, "disablepropagation": true)" + withEffects(listOf({effected("daytime"), effected("fine")}));
    checkTold({"everything at once, much of it twice", listOf({pictured(1, looks + byScript(many)), pictured(4, looks), worded(2, kAtUnknown + kSpread), worded(5, kAtUnknown + kSpread), pictured(3, "", "puppet")}), kShakes + R"(, "zoom": 2)", joined({askingEffects(), bones})},
              kNotYet + "some effects, how some parts take clicks, text spacing, how some dates are written, tilted layers, puppet animation, swinging hair and clothes, how some pictures look, "
                        "camera shake, its own camera view, parts of a kind WallpaperX does not know, parts its scripts add, remove, reorder or move; some effects reach further than they should");
}

// GOAL (P4.634, P4.635): nothing is said of a scene that is fully done, of what only something off for good asks for, or of a setting that means nothing where it stands. (P4.708) Nor of an anchor that is known, or none.
// WHY-THIS-SHAPE: each row is one that gapsSaid() has told of but for the one thing that makes it silent, so what it asks for is known to be told of: an empty sentence alone would also come of a scene that was not looked at.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, Lavapipe, --phase gapsSilent: "FAIL: told: <the row>" for each. backend/daemon/we_render/scene_renderer.cpp: every input a shader reads taken for unfilled (s_done), nothing taken for hidden (s_hidden, s_all), its parents not asked (s_group), a setting not (s_setting), an effect's own switch not (s_effect,
//       s_effectset, s_reachoff), any layer tilting (s_flat), what a setting switches off told all the same (s_shakeset), clicks without a script (s_clicks); backend/daemon/we_compat/scene.cpp: how it would shake for shaking, whether it does not asked (s_shake), the keys of a picture and of words
//       asked of what has neither (s_words, s_path, s_dots); backend/daemon/we_compat/unmet_said.cpp: a layer without effects told of (s_noreach), a turn in its plane taken for a tilt (s_plane).
//       2026-12-26 (T78a): backend/daemon/we_scripts/script_library.js, getVideoTexture() always told as missing -> "told: a picture whose script asks for its video".
//       2026-12-27 (T84): backend/daemon/we_compat/scene.cpp: an anchor that is known told all the same (u_all) -> "told: text kept to each side", "none" too (u_none) -> "told: text kept to nothing"; s_hidden, s_group and s_setting again. 2026-12-28 (T87): s_group again. 2026-12-30 (T89b): s_shake again.
//       2026-12-29 (T88a), backend/daemon/we_compat/scene.cpp noteStyling() telling of members that were read (g_false) -> "told: a text with spacing, an outline, a blur and a shadow".
void gapsSilent()
{
    const std::string off = R"(, "visible": false)", ofSetting = R"(, "visible": {"user": "shown", "value": true})";
    const Asks rows[] = {
        {"a scene that is fully done", listOf({pictured(1, withEffects(effected("invert")) + byScript("export function update(value) { return value; }")), worded(2)}), "", askingEffects()},
        {"text kept to nothing", worded(1, R"(, "anchor": "none")")},
        {"text kept to each side", worded(1, R"(, "anchor": "topleft")") + ", " + worded(2, R"(, "anchor": "top")") + ", " + worded(3, R"(, "anchor": "topright")") + ", " + worded(4, R"(, "anchor": "left")") + ", " +
                                       worded(5, R"(, "anchor": "center")") + ", " + worded(6, R"(, "anchor": "right")") + ", " + worded(8, R"(, "anchor": "bottomleft")") + ", " + worded(9, R"(, "anchor": "bottom")") + ", " +
                                       worded(10, R"(, "anchor": "bottomright")")},
        {"a picture with an anchor and a spacing", pictured(1, kAtUnknown + kSpread)},
        {"a text with spacing, an outline, a blur and a shadow", worded(1, R"(, "spacing": "4 2")" + member(look::kOutline, "true") + member(look::kOutlineWidth, "2") + member(look::kOutlineColor, R"("0 1 0")") + member(look::kBlur, "true") + member(look::kBlurRadius, "1") +
                                                                      member(look::kShadow, "true") + member(look::kShadowRadius, "2") + member(look::kShadowColor, R"("0 0 1")") + member(look::kShadowOffset, R"("4 4")") + member(look::kShadowOpacity, "0.5"))},
        {"a text whose looks are written off", worded(1, member(look::kOutline, "false") + member(look::kBlur, "false") + member(look::kShadow, "false"))},
        {"a hidden text with a look nobody can read", worded(1, member(look::kOutline, "3") + off)},
        {"a hidden text", worded(1, kSpread + off)},
        {"a text in a hidden group", listOf({R"({"id": 7, "visible": false})", worded(1, kSpread + R"(, "parent": 7)")})},
        {"a text a setting hides", worded(1, kSpread + ofSetting), "", {}, {shown(false)}},
        {"a hidden layer with everything", pictured(1, kTiltedPicture + R"(, "clampuvs": false, "copybackground": false)" + off + withEffects(effected("daytime"))), "", askingEffects()},
        {"an effect that is off", pictured(1, withEffects(effected("daytime", off))), "", askingEffects()},
        {"an effect a setting has off", pictured(1, withEffects(effected("daytime", ofSetting))), "", askingEffects(), {shown(false)}},
        {"no effect that could reach further", pictured(1, R"(, "copybackground": false)")},
        {"one that could, off", pictured(1, R"(, "copybackground": false)" + withEffects(effected("invert", off))), "", askingEffects()},
        {"perspective of a flat layer", pictured(1, R"(, "perspective": true)")},
        {"perspective of a layer turned in its plane", pictured(1, R"(, "perspective": true, "angles": "0 0 0.5")")},
        {"camera shake written off, with how it would shake", pictured(1), R"(, "camerashake": false, "camerashakeamplitude": 3, "camerashakespeed": 2)"},
        {"camera shake a setting has off", pictured(1), R"(, "camerashake": {"user": "shown", "value": true})", {}, {shown(false)}},
        {"a picture whose script asks for its video", pictured(1, byScript(onInit("thisLayer.getVideoTexture();")))},
        {"clicks where no script is told of them", pictured(1, R"(, "disablepropagation": true)")},
        {"a path with a picture's and a text's settings", listOf({R"({"id": 5, "path": {"points": [{"position": "0 0 0"}, {"position": "9 0 0"}]}, "clampuvs": false, "copybackground": false, "anchor": "sideways", "spacing": "3 0"})", wayLayer(1, "parent", "50 25", R"(, "dependencies": [{"id": 5, "type": "path"}])")}), "", systems({{"parent", Sys{.operators = R"({"name": "movementpath"})"}}})},
        {"particles with a picture's", wayLayer(1, "parent", "50 25", R"(, "clampuvs": false, "copybackground": false)"), "", systems({{"parent", Sys{}}})},
    };
    for (const Asks& asks : rows) checkTold(asks, "");
}

// GOAL (P4.753): the user is told of a rope that is not made or is not done as its settings ask, and not of one that is.
// WHY-THIS-SHAPE: each row is the same rope of three parts but for one thing, so the plain one's silence and the others' notes are each about that thing. Told by the sentence the user reads.
// CONTROL: control_batch.sh 2026-12-30 (T89b), each restored green, Lavapipe, --phase gapsSwinging, backend/daemon/we_compat/puppet_swing.cpp, "FAIL: told: <the row>" for each: swingPlan() silent on a rope of one bone (g_none), telling of every rope that hangs from another (g_strands); readBoneSettings() not
//       asking for the spring (g_spring), the move (g_move), the limits (g_limits) or the torque (g_torque), telling of a chain of the usual kind (g_plain), of any limits (g_left) and of the torque's switch alone (g_nolimit).
void gapsSwinging()
{
    const std::string rope = R"("ik": true, "ikcp": true, "ikd": 3, "m": 20, "rf": 10)";
    // A line of four bones, the last or `end` with those settings; or two lines from the second bone.
    const auto line = [&](const std::string& more, std::size_t end = 3) {
        std::vector<MdlBone> bones = {{-1, {-15, 0}, {}}, {0, {15, 0}, {}}, {1, {5, 0}, {}}, {2, {5, 0}, {}}};
        bones[end].settings = "{" + rope + more + "}";
        return bones;
    };
    std::vector<MdlBone> strands = line("");
    strands.push_back({1, {0, 5}, {}});
    strands.push_back({4, {0, 5}, {}, strands[3].settings});
    struct Row {
        const char* name;
        std::vector<MdlBone> bones;
        bool told;
    };
    for (const Row& row : {Row{"a rope whose end has no bone above it", line("", 0), true}, Row{"a rope with a spring", line(R"(, "se": true, "r": true, "rs": 50)"), true},
                           Row{"a rope that also moves", line(R"(, "t": true)"), true},
                           Row{"a rope that may turn by 0.5 only", line(R"(, "r": true, "la": true, "lamin": "-3.14159 -3.14159 -0.5", "lamax": "3.14159 3.14159 0.5")"), true},
                           Row{"a rope whose torque is limited", line(R"(, "lt": true, "ltmax": 5)"), true}, Row{"a plain rope", line(""), false},
                           Row{"a rope with the switches the editor leaves on", line(R"(, "re": true, "r": true, "la": true, "lamin": "-3.14159 -3.14159 -3.14159", "lamax": "3.14159 3.14159 3.14159")"), false},
                           Row{"two ropes from one bone", strands, false}, Row{"a rope whose torque is to be limited, by nothing", line(R"(, "lt": true)"), false}}) {
        checkTold({row.name, pictured(1, "", "puppet"), "", puppetFiles(puppetFile(row.bones, figureSquares(), {}, {}))}, row.told ? kNotYet + "swinging hair and clothes" : "");
    }
}

// GOAL (P4.636): what a shared model, material or effect lacks is told if any layer that uses it is seen, whichever is first in the file, and not if none is.
// WHY-THIS-SHAPE: the first layer that names a file is the only one its note names, so the row with the second seen is the one that can go wrong; the row with none seen keeps "always told" from passing.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, Lavapipe, --phase gapsShared: "FAIL: told: <a model, a material of two models, a material with an animation left out, an effect> shared, the second seen" for askersOf() in backend/daemon/we_compat/unmet_said.cpp not finding a layer by the model's file (h_model), by its material nor by its number (h_material, with UnmetList::add() of shared/we_unmet.cpp not counting layers), by its
//       effects (h_effect), and for notDrawn() in backend/daemon/we_compat/scene.cpp listing a shared material's animation once (h_anim); "..., none seen" of each for nothing taken for hidden (h_none1 to h_none4, backend/daemon/we_render/scene_renderer.cpp toTell()); "a model shared, the first seen" for the material not noted (h_first).
void gapsShared()
{
    const std::string stuck = R"({"animation": )" + animationJson(R"("fps": 99999, "length": 5, "mode": "loop")") + R"(, "value": 1})";
    const std::string pass = R"("shader": "plain", "blending": "translucent", "textures": ["white"])";
    Files files = askingEffects();
    addLayerKind(files, "flat", pass + R"(, "colorwrite": "disabled")");
    files.emplace_back("models/flat2.json", model("flat"));
    addLayerKind(files, "stuck", pass + R"(, "constantshadervalues": {"Alpha": )" + stuck + "}");
    struct Row {
        const char* name;
        const char* first;
        const char* second;
        std::string more;
        std::string want;
    };
    const Row rows[] = {{"a model", "flat", "flat", "", kNotYet + "how some pictures look"},
                        {"a material of two models", "flat", "flat2", "", kNotYet + "how some pictures look"},
                        {"a material with an animation left out", "stuck", "stuck", "", "partly supported: some animations are left out"},
                        {"an effect", "white", "white", withEffects(effected("fine")), kNotYet + "some effects"}};
    for (const Row& row : rows) {
        const auto of = [&](bool firstSeen, bool secondSeen) { return listOf({pictured(1, row.more + R"(, "visible": )" + (firstSeen ? "true" : "false"), row.first), pictured(2, row.more + R"(, "visible": )" + (secondSeen ? "true" : "false"), row.second)}); };
        const std::string name = std::string(row.name) + " shared, ";
        checkTold({name + "the first seen", of(true, false), "", files}, row.want);
        checkTold({name + "the second seen", of(false, true), "", files}, row.want);
        checkTold({name + "none seen", of(false, false), "", files}, "");
    }
}

// GOAL (P4.639): what the user is told is not pushed out by 2,400 keys only the log uses, nor by 100 of another thing that is told; and of 71 that are told alike, one seen is told though 70 hidden come first.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, Lavapipe, --phase gapsCrowded; shared/we_unmet.cpp UnmetList::add(): one room for all (d_pool, again 2026-12-27, T84) -> "FAIL: told: a spread text after 2,400 unknown keys in 240 files"; one for all that is seen (d_said, again T84) -> "... after 100 pictures that look otherwise"; backend/daemon/we_compat/unmet_said.cpp askersOf()
//       finding nobody who asks for those past the limit (d_more) -> "... after 70 hidden ones".
void gapsCrowded()
{
    std::string objects;
    Files files;
    for (int i = 0; i < 120; ++i) {
        const std::string name = std::format("crowd{}", i);
        std::string keys;
        for (int k = 0; k < 5; ++k) keys += std::format(R"(, "mystery{}": {})", k, k + 1);
        files.emplace_back("models/" + name + ".json", R"({"material": "materials/)" + name + R"(.json")" + keys + "}");
        files.emplace_back("materials/" + name + ".json", R"({"passes": [{"shader": "plain", "blending": "translucent", "textures": ["white"])" + keys + "}]" + keys + "}");
        objects += pictured(100 + i, keys, name.c_str()) + ", ";
    }
    checkTold({"a spread text after 2,400 unknown keys in 240 files", objects + worded(1, kSpread), "", files}, kNotYet + "text spacing");
    // Blend modes nobody knows, each an entry that is told.
    const auto blends = [](int from, int until, const std::string& more) {
        std::string out;
        for (int i = from; i < until; ++i) out += pictured(100 + i, std::format(R"(, "colorBlendMode": {})", 40 + i) + more) + ", ";
        return out;
    };
    checkTold({"a spread text after 100 pictures that look otherwise", blends(0, 100, "") + worded(1, kSpread)}, kNotYet + "text spacing, how some pictures look");
    checkTold({"a picture that looks otherwise after 70 hidden ones", blends(0, 70, R"(, "visible": false)") + blends(70, 71, "") + worded(1)}, kNotYet + "how some pictures look");
}

// A scene of which the user is told as time goes on, on a screen of 400 by 100 unless said; nothing of it is drawn.
struct Teller {
    std::string name;
    std::vector<Setting> settings;
    std::optional<SceneFiles> files;
    SceneScripting scripting;
    std::optional<SceneRenderer> renderer;

    // False, told as the harness's fault, where its scripts do not go on.
    bool to(double seconds)
    {
        renderer->setTime(seconds);
        if (scripting.scripts) {
            scripting.scripts->update(seconds, std::chrono::seconds(10));
            if (scripting.scripts->ended() || scripting.scripts->pending()) {
                harnessFailure("the scripts did not answer: " + name);
                return false;
            }
        }
        renderer->prepare(400, 100, wallpaperx::we::CanvasShortfall::DrawSmaller);
        return true;
    }
    std::string told(std::uint32_t width = 400, std::uint32_t height = 100)
    {
        renderer->prepare(width, height, wallpaperx::we::CanvasShortfall::DrawSmaller);
        return partlySupported(renderer->toTell());
    }
    void check(const std::string& want, const std::string& when)
    {
        const std::string got = told();
        wallpaperx::testing::check(got == want, (name + ": " + when).c_str());
        if (got != want) std::fprintf(stderr, "  got \"%s\"\n", got.c_str());
    }
};
std::unique_ptr<Teller> teller(const Asks& asks)
{
    Gpu* g = gpu();
    if (g == nullptr) return nullptr;
    auto made = std::make_unique<Teller>();
    made->name = asks.name;
    made->settings = asks.settings;
    const std::string scene = R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"}, "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50})" + asks.general + R"(}, "objects": [)" + asks.objects + "]}";
    const auto read = fixtureScene(made->files, scene, joined({Files{{"fonts/block.ttf", blockFont()}}, asks.files}), kComposeAssets);
    if (!read) return nullptr;
    made->scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
    made->scripting.wait = std::chrono::seconds(10);
    made->renderer.emplace(g->device, *read, *made->files, *g->compiler, made->settings, std::nullopt, wallpaperx::GiveWay::inPlace(), wallpaperx::we::SceneMemory{kLiveLimit, wallpaperx::TextureResolution::Automatic}, &made->scripting);
    made->renderer->place({});
    return made;
}
// `visible` as an animation that plays once, from one to the other, and is there after 2 s.
std::string playsOnce(int first, int last, const std::string& more = "")
{
    return std::format(R"("visible": {{"animation": {}, "value": {}}})", animationJson(R"("fps": 10, "length": 20, "mode": "single")" + more, {{0, first}, {20, last}}), first ? "true" : "false");
}
const std::string kApart = kNotYet + "text spacing", kSomePictures = kNotYet + "some pictures";

// A screen of its own size that renderers draw on. Declared before them, as it goes after they do.
struct Drawing {
    int slot;
    const OffscreenTarget& target;

    Drawing(int at, std::uint32_t width, std::uint32_t height) : slot(at), target(gpu()->targets.create(at, width, height)) {}
    Drawing(const Drawing&) = delete;
    ~Drawing() { gpu()->targets.destroy(slot); }
    void prepare(SceneRenderer& renderer) const { renderer.prepare(target.width, target.height, wallpaperx::we::CanvasShortfall::DrawSmaller); }
    Frame drawn(SceneRenderer& renderer) const
    {
        gpu()->targets.render(renderer, target);
        return {target.width, target.height, wallpaperx::testing::reclaimAndReadback(gpu()->device, gpu()->targets, target)};
    }
    Frame of(SceneRenderer& renderer) const
    {
        prepare(renderer);
        return drawn(renderer);
    }
};
// That a square of that colour, `side` pixels wide, is drawn around the pixel, and nothing of the colour elsewhere, to within a pixel.
void checkSquare(const Frame& frame, Rgba colour, double x, double y, double side, const std::string& what)
{
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (std::uint32_t py = 0; py < frame.height; ++py) {
        for (std::uint32_t px = 0; px < frame.width; ++px) {
            if (!near(frame.at(px, py), colour)) continue;
            x0 = std::min(x0, double(px)), y0 = std::min(y0, double(py)), x1 = std::max(x1, px + 1.0), y1 = std::max(y1, py + 1.0);
        }
    }
    const auto at = [](double got, double want) { return std::abs(got - want) <= 1; };
    const bool ok = at(x0, x - side / 2) && at(x1, x + side / 2) && at(y0, y - side / 2) && at(y1, y + side / 2);
    check(ok, what.c_str());
    if (!ok) std::fprintf(stderr, "  it is from (%g, %g) to (%g, %g), wanted a middle of (%g, %g) and %g across\n", x0, y0, x1, y1, x, y, side);
}
// A square of 4 units with its middle at that place, as a text.
std::string square(int id, const std::string& origin, const std::string& color, const std::string& more)
{
    return std::format(R"({{"id": {}, "text": "A", "font": "fonts/block.ttf", "pointsize": 0.96, "origin": "{} 0", "color": "{}"{}}})", id, origin, color, more);
}
std::string anchored(const std::string& side) { return std::format(R"(, "anchor": "{}")", side); }

// GOAL (P4.704): a text anchored to one of the nine sides, corners or the middle keeps its distance, in the scene's units, to that side of what a screen shows of the scene: on a wider and an upright screen, and as the user zooms and moves the
//       wallpaper; on a screen of the scene's own shape it stands where the scene has it. The anchor may come from the file, a setting or a script.
// WHY-THIS-SHAPE: all nine in one scene, each in its own colour, and the whole of each square measured: one pixel in its middle would pass with a text half its width off. Those by a middle stand 2 units beside it, so one put onto the middle shows. The setting and the script
//       change it while the scene runs, from "none", where neither text is on the upright screen.
// CONTROL: control_batch.sh 2026-12-27 (T84), each restored green, Lavapipe, --phase anchorSides. backend/daemon/we_render/scene_renderer.cpp: keptOf() never moving a node (a_never) -> "FAIL: a wider screen: the text by its topleft", and by each other edge that moves there; sidesOf() with no middle (a_mid) -> "... zoomed and moved: the text by its center", as if under cover
//       (a_place) -> "... zoomed and moved: the text by its topleft"; node() not looking at a setting's anchor (a_noset) -> "FAIL: a text a setting anchors ...", nor at a script's (a_noscript) -> "FAIL: a text a script anchors ...". backend/daemon/we_compat/scene.cpp: ScreenSides::moves() with the bottom moved as the top (a_up) -> "... the text by its bottom",
//       none across (a_across) -> "an upright screen: the text by its left", a unit too many (a_own) -> "a screen of the scene's own shape: ..."; screenSide() taking any word for the top right (a_none1) or the bottom left (a_none2) -> "FAIL: a text no setting anchors ...", "... no script anchors ...".
void anchorSides()
{
    if (gpu() == nullptr) return;
    // Three places across from the left, and three down from the top.
    constexpr std::array<double, 3> kAcross{5, 52, 95}, kDown{5, 27, 45};
    constexpr const char* kNames[3][3] = {{"topleft", "top", "topright"}, {"left", "center", "right"}, {"bottomleft", "bottom", "bottomright"}};
    constexpr const char* kParts[] = {"0", "0.5", "1"};
    constexpr int kLight[] = {0, 128, 255};
    std::string texts;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            texts += (texts.empty() ? "" : ", ") + square(row * 3 + column + 1, std::format("{} {}", kAcross[column], 50 - kDown[row]), std::format("1 {} {}", kParts[row], kParts[column]), anchored(kNames[row][column]));
        }
    }
    struct Seen {
        const char* name;
        std::uint32_t width, height;
        Placement placement;
        // Pixels to a unit.
        double scale;
    };
    // Zoomed to 25 of its 50 units, and those not its middle.
    const Seen screens[] = {{"a screen of the scene's own shape", 200, 100, {}, 2},
                            {"a wider screen", 400, 100, {}, 4},
                            {"an upright screen", 100, 200, {}, 4},
                            {"a wallpaper zoomed and moved", 200, 100, {wallpaperx::PositionMode::Free, 2, 0.1, 0.2}, 4}};
    for (const Seen& seen : screens) {
        const Drawing screen(0, seen.width, seen.height);
        const auto scene = teller({seen.name, texts, "", kTextAssets});
        if (!scene) return;
        scene->renderer->place(seen.placement);
        const Frame frame = screen.of(*scene->renderer);
        const auto at = [&](int place, double unit, double whole, double pixels) { return place == 0 ? unit * seen.scale : place == 1 ? pixels / 2 + (unit - whole / 2) * seen.scale : pixels - (whole - unit) * seen.scale; };
        for (int row = 0; row < 3; ++row) {
            for (int column = 0; column < 3; ++column) {
                checkSquare(frame, {255, kLight[row], kLight[column], 255}, at(column, kAcross[column], 100, seen.width), at(row, kDown[row], 50, seen.height), 4 * seen.scale,
                            std::format("{}: the text by its {}", seen.name, kNames[row][column]));
            }
        }
    }

    const Drawing upright(0, 100, 200);
    const auto side = [](const char* name) { return setting("side", Setting::Type::TextInput, std::string(name)); };
    const auto scene = teller({"anchors that change", square(1, "95 45", "1 0 0", R"(, "anchor": {"user": "side", "value": "none"})") + ", " + square(2, "5 5", "0 1 0", byScript("export function update() { return engine.runtime < 0.5 ? 'none' : 'bottomleft'; }", "anchor", "\"none\"")),
                               "", kTextAssets, {side("none")}});
    if (!scene || !scene->to(0.1)) return;
    const Frame before = upright.of(*scene->renderer);
    checkPixel(before, 80, 20, kClear, "a text no setting anchors stands where the scene has it");
    checkPixel(before, 20, 180, kClear, "a text no script anchors stands where the scene has it");
    scene->renderer->apply(std::array{side("topright")});
    if (!scene->to(1)) return;
    const Frame after = upright.of(*scene->renderer);
    checkSquare(after, kRed, 80, 20, 16, "a text a setting anchors keeps to its side");
    checkSquare(after, kGreen, 20, 180, 16, "a text a script anchors keeps to its side");
}

// GOAL (P4.705): what hangs from an anchored text moves with it; a child with an anchor of its own goes by that one alone.
// WHY-THIS-SHAPE: the two anchors are opposite corners, so a child that went by both would stand in neither.
// CONTROL: control_batch.sh 2026-12-27 (T84), each restored green, Lavapipe, --phase anchorChildren, backend/daemon/we_render/scene_renderer.cpp: keptOf() never moving a node (c_never) -> "FAIL: the text others hang from ...", not asking the parent (c_child) -> "FAIL: a picture that hangs ..."; pose() adding a child's own side to its parent's (c_both) -> "FAIL: a text that hangs from it and has an anchor of its own ...";
//       stepParticles() taking the move off again (c_dots) -> "FAIL: particles that hang from an anchored text ...".
void anchorChildren()
{
    if (gpu() == nullptr) return;
    const Drawing upright(0, 100, 200);
    const auto scene = teller({"what hangs from an anchored text",
                               listOf({square(1, "90 40", "1 0 0", anchored("topright")), R"({"id": 3, "parent": 1, "image": "models/yellow.json", "origin": "-5 -5 0", "size": "4 4"})", square(4, "-80 -30", "0 1 0", R"(, "parent": 1)" + anchored("bottomleft"))}) +
                                   wayLayer(5, "still", "5 -15", R"(, "parent": 1)"),
                               "", joined({kTextAssets, systems({{"still", Sys{.color = "0 0 255"}}})})});
    if (!scene) return;
    scene->renderer->setTime(0.1);
    const Frame frame = upright.of(*scene->renderer);
    checkSquare(frame, kRed, 60, 40, 16, "the text others hang from keeps to its corner");
    checkSquare(frame, kYellow, 40, 60, 16, "a picture that hangs from an anchored text moves with it");
    checkSquare(frame, kGreen, 40, 160, 16, "a text that hangs from it and has an anchor of its own goes by its own alone");
    checkPixel(frame, 80, 100, {0, 0, 255, 255}, "particles that hang from an anchored text move with it");
}

// GOAL (P4.706): two screens of different shape showing one scene each have the text at their own side, in any order of drawing, and all else as each would have it alone.
// WHY-THIS-SHAPE: every picture is compared byte for byte with that of a renderer that draws the one screen alone, over two seconds: a picture, one that hangs from the text and particles on it move, and a move left over from the other screen, added twice, or a step taken twice shows there. Both screens
//       have 4 pixels to a unit, as the text's picture is made for the larger and would else differ. Three orders, as the sides are looked at both when a screen is prepared and when it is drawn.
// CONTROL: control_batch.sh 2026-12-27 (T84), each restored green, Lavapipe, --phase anchorScreens, backend/daemon/we_render/scene_renderer.cpp: keptOf() never moving a node (p_never) -> "FAIL: the wide screen alone ..." and "FAIL: the upright screen alone ..."; setTime() keeping the time (p_still) -> "FAIL: a screen alone shows another picture at each step"; record() not looking at the sides (p_record) -> "FAIL: both prepared, then drawn: the wide
//       screen ..."; seeSides() moving what stands twice as far (p_last) -> "FAIL: the wide one first: the upright screen ...", not moving the particles back (p_dots) -> "FAIL: the upright one first: the wide screen ...", keeping the sides it had while the scene is not posed, and record() not looking at them (p_first) -> "FAIL: the upright one first: the upright screen ..." and "FAIL: the wide one first: the wide screen ...".
// COVERAGE-ASSERT: the pictures of each screen alone are counted, no two of them alike, and the text is looked for on each.
void anchorScreens()
{
    if (gpu() == nullptr) return;
    constexpr int kSteps = 20;
    const std::string moves = R"("origin": {"animation": {"c0": [{"frame": 0, "value": 40}, {"frame": 30, "value": 60}], "options": {"fps": 10, "length": 30, "mode": "single"}}, "value": "50 25 0"})",
                      swings = R"("origin": {"animation": {"c0": [{"frame": 0, "value": -25}, {"frame": 30, "value": -5}], "options": {"fps": 10, "length": 30, "mode": "single"}}, "value": "-20 -5 0"})";
    const Asks asks{"two screens of one scene",
                    listOf({R"({"id": 2, "image": "models/yellow.json", "size": "6 6", )" + moves + "}", square(1, "95 45", "1 0 0", anchored("topright")), R"({"id": 3, "parent": 1, "image": "models/white.json", "size": "3 3", )" + swings + "}"}) +
                        wayLayer(4, "falls", "-3 -4", R"(, "parent": 1)"),
                    "", joined({kTextAssets, systems({{"falls", Sys{.color = "0 0 255", .life = 1, .size = 2, .gives = R"("rate": 10)", .more = goes("0 -12 0"), .operators = R"({"name": "movement"})"}}})})};
    const Drawing wide(0, 400, 100), upright(1, 100, 200);
    const Drawing* const screens[] = {&wide, &upright};
    std::vector<Frame> alone[2];
    for (int i = 0; i < 2; ++i) {
        const auto one = teller(asks);
        if (!one) return;
        std::set<std::vector<unsigned char>> others;
        for (int step = 0; step < kSteps; ++step) {
            one->renderer->setTime(step / 10.0);
            alone[i].push_back(screens[i]->of(*one->renderer));
            others.insert(alone[i].back().bgra);
        }
        checkCount(others.size(), kSteps, "a screen alone shows another picture at each step");
        checkSquare(alone[i].back(), kRed, i == 0 ? 380 : 80, 20, 16, i == 0 ? "the wide screen alone has the text at its side" : "the upright screen alone has the text at its side");
    }
    for (const auto& [name, first, together] : {std::tuple("the wide one first", 0, false), {"the upright one first", 1, false}, {"both prepared, then drawn", 0, true}}) {
        const auto shared = teller(asks);
        if (!shared) return;
        int unlike[2] = {};
        for (int step = 0; step < kSteps; ++step) {
            shared->renderer->setTime(step / 10.0);
            if (together) wide.prepare(*shared->renderer), upright.prepare(*shared->renderer);
            for (const int i : {first, 1 - first}) {
                const Frame frame = together ? screens[i]->drawn(*shared->renderer) : screens[i]->of(*shared->renderer);
                unlike[i] += frame.bgra != alone[i][std::size_t(step)].bgra;
            }
        }
        checkCount(unlike[0], 0, std::format("{}: the wide screen has every picture it has alone", name));
        checkCount(unlike[1], 0, std::format("{}: the upright screen has every picture it has alone", name));
    }
}

// GOAL (P4.648, P4.649): what a layer or an effect that an animation switches off for good lacks is told until then and taken back then, for which a scene that is otherwise still asks for one frame, at that moment; one that is on at the end, one already past and one with nothing to take back ask for none.
//       A setting changed while the scene runs changes the answer; a layer or an effect that is off and that a script may switch, or whose animation a script may start, is told of.
// WHY-THIS-SHAPE: the layer is of a model that is not drawn, so nothing but the answer itself asks for a frame when it goes; of a drawn one its own animation would. "Off for good" is not graded by an empty sentence alone: every row is told of first.
// CONTROL: control_batch.sh 2026-12-24 (T76b), each restored green, Lavapipe, --phase gapsOverTime, backend/daemon/we_render/scene_renderer.cpp: orSooner() not asking for the frame (t_frame) -> "FAIL: a layer not drawn: a frame is asked for at its end"; nextHidden() not looking at layers (t_layer) -> "FAIL: a layer in a group: asked again at its end", nor at effects
//       (t_effect) -> "FAIL: an effect: asked again at its end"; what an animation has switched off taken for on (t_taken) -> "FAIL: a layer not drawn: after its end"; a frame asked for though the moment is past (t_past) -> "FAIL: a moment already past asks for no more frames"; an end that leaves it on taken for one that leaves it off (t_on) -> "FAIL: an end that leaves a layer on
//       asks for no frame"; asked for with nothing told (t_nothing) -> "FAIL: with nothing told no frame is asked for"; asked for in any scene (t_rest) -> "FAIL: a scene at rest stays at rest"; the first answer on what is hidden kept (t_setting, again 2026-12-27, T84) -> "FAIL: a layer a setting switches: off"; an effect's scripts not asked (t_script) -> "FAIL: an effect that is off
//       and a script switches: told"; an animation's not (t_starts, again T84) -> "FAIL: a layer whose animation a script starts: told"; every animation that waits taken for one that will play (t_waits, again T84) -> "FAIL: a layer whose animation nothing starts: not told".
void gapsOverTime()
{
    const std::string once = playsOnce(1, 0);
    const std::pair<Asks, std::string> ends[] = {
        {{"a layer not drawn", listOf({pictured(1, ", " + once, "elsewhere"), pictured(2)})}, kSomePictures},
        {{"a layer in a group", listOf({R"({"id": 7, )" + once + "}", pictured(1, R"(, "parent": 7)", "elsewhere")})}, kSomePictures},
        {{"an effect", pictured(1, withEffects(effected("daytime", ", " + once))), "", askingEffects()}, kNotYet + "some effects"},
    };
    for (const auto& [asks, want] : ends) {
        const auto asked = teller(asks);
        if (!asked || !asked->to(0.1)) return;
        asked->check(want, "told before its end");
        if (&asks == &ends[0].first) {
            const auto next = asked->renderer->nextChange();
            check(next && about(*next, 2), (asks.name + ": a frame is asked for at its end").c_str());
        }
        if (!asked->to(1.9)) return;
        const bool early = asked->renderer->tellsAnew();
        asked->check(want, "told to its end");
        if (!asked->to(2)) return;
        check(!early && asked->renderer->tellsAnew(), (asks.name + ": asked again at its end").c_str());
        asked->check("", "after its end");
        check(!asked->renderer->tellsAnew(), (asks.name + ": then not again").c_str());
        checkNotDue(asked->renderer->nextChange(), asks.name + ": at rest after its end");
    }

    // The answer put off, as when there is no memory for it.
    if (const auto late = teller(ends[0].first); late && late->to(0.1)) {
        late->check(kSomePictures, "told, and not asked again in time");
        if (!late->to(2.5)) return;
        check(late->renderer->tellsAnew(), "a moment already past is still owed");
        checkNotDue(late->renderer->nextChange(), "a moment already past asks for no more frames");
    }
    const std::tuple<Asks, std::string, const char*> rests[] = {
        {{"on at the end", listOf({pictured(1, ", " + playsOnce(0, 1), "elsewhere"), pictured(2)})}, kSomePictures, "an end that leaves a layer on asks for no frame"},
        {{"nothing to take back", listOf({R"({"id": 7, )" + once + "}", pictured(2)})}, "", "with nothing told no frame is asked for"},
        {{"at rest", listOf({pictured(1, "", "elsewhere"), pictured(2)})}, kSomePictures, "a scene at rest stays at rest"},
    };
    for (const auto& [asks, want, what] : rests) {
        const auto asked = teller(asks);
        if (!asked || !asked->to(0.1)) return;
        asked->check(want, "told");
        checkNotDue(asked->renderer->nextChange(), what);
    }

    const std::string ofSetting = R"(, "visible": {"user": "shown", "value": true})";
    const std::pair<Asks, std::string> switched[] = {{{"a layer a setting switches", worded(1, kSpread + ofSetting), "", {}, {shown(true)}}, kApart},
                                                     {{"an effect a setting switches", pictured(1, withEffects(effected("daytime", ofSetting))), "", askingEffects(), {shown(true)}}, kNotYet + "some effects"},
                                                     {{"camera shake a setting switches", pictured(1), R"(, "camerashake": {"user": "shown", "value": true})", {}, {shown(true)}}, kNotYet + "camera shake"}};
    for (const auto& [asks, want] : switched) {
        const auto asked = teller(asks);
        if (!asked || !asked->to(0.1)) return;
        asked->check(want, "on");
        asked->renderer->apply(std::array{shown(false)});
        asked->check("", "off");
        asked->renderer->apply(std::array{shown(true)});
        asked->check(want, "on again");
    }

    const std::string off = R"(, "visible": false)", waits = worded(1, kSpread + ", " + playsOnce(0, 1, R"(, "startpaused": true, "name": "a")"));
    const auto later = [](std::string_view body) { return byScript(std::format("let n = 0;\nexport function update(v) {{ if (n++ == 3) {{ {} }} return v; }}", body)); };
    const std::pair<Asks, std::string> scripted[] = {
        {{"an effect that is off and a script switches", pictured(1, withEffects(effected("daytime", R"(, "name": "light")" + off)) + later("thisLayer.getEffect('light').visible = true;")), "", askingEffects()}, kNotYet + "some effects"},
        {{"a layer whose animation a script starts", listOf({waits, pictured(2, later("thisScene.getLayer('words').getAnimation('a').play();"))})}, kApart},
        {{"a layer whose animation nothing starts", listOf({waits, pictured(2, later("value = 1;"))})}, ""}};
    for (const auto& [asks, want] : scripted) {
        const auto asked = teller(asks);
        if (!asked) return;
        for (int tenth = 1; tenth <= 8; ++tenth) {
            if (!asked->to(tenth / 10.0)) return;
            if (tenth == 1 || tenth == 8) asked->check(want, want.empty() ? "not told" : "told");
        }
    }
}

// GOAL (P4.650): of a hidden layer that visible particles go by, the user is told what its parents miss of their place and, where the next is pinned to them, of their bones, a script that moves one among them; not what they miss of their own picture, nor of bones nothing is pinned to, nor of anything with the particles hidden too.
//       With more particle systems than are listed whole, each layer is still told of, and one that is seen after a thousand hidden ones is said.
// WHY-THIS-SHAPE: every hidden parent misses something of its picture besides, so the whole sentence shows what is left out as well as what is told. The script that moves the parent listens to the sound: it is run, so that is not told, but would be of a parent taken for one nothing goes by; it is a path that hangs from it, as the parent of a picture is known by the picture. The particles are hidden by a setting: those hidden in the file are never made.
// CONTROL: control_batch.sh 2026-12-24 (T76b), each restored green, Lavapipe, --phase gapsLent; backend/daemon/we_render/scene_renderer.cpp toTell(): a parent's bones not looked at (l_pinned) -> "FAIL: told: particles off a picture pinned to a hidden figure", looked at whatever hangs from it (l_loose) -> "... hung from a hidden figure, not pinned", its place not (l_place) -> "... from a
//       hidden parent whose turning is left out", its picture taken as told too (l_look) -> "... from a hidden parent with a picture of its own", hidden particles taken for seen (l_hidden) -> "... that are hidden too"; backend/daemon/we_compat/scene.cpp notDrawn(): a lender's parents not carried (l_carry) -> "... on a path of a hidden parent a script moves with the sound"; nothing listed past
//       the thousand (l_most) -> "FAIL: each of 1,100 particle layers is told of" and "FAIL: told: particles after 1,099 hidden ones".
// COVERAGE-ASSERT: the 1,100 layers are more than are listed whole, which is seen by the entries that were cut.
void gapsLent()
{
    const std::string off = R"(, "visible": false)", look = R"(, "clampuvs": false)", lends = takes("emitterimage", 3), stuck = R"(, "angles": {"animation": )" + animationJson(R"("fps": 99999, "length": 5, "mode": "loop")") + R"(, "value": "0 0 0"})";
    std::vector<MdlBone> bones = kFigureBones;
    bones[1].settings = R"({"stiffness": 0.5})";
    const Files files = joined({puppetFiles(puppetFile(bones, figureSquares(), {}, {{"A", 1, {0, 0}}})), systems({{"picture", FromLayer{.emitter = offPicture(kGoingOn), .life = 0.1}}, {"on", FromLayer{.emitter = R"("name": "layerpath", )" + kGoingOn, .life = 0.1}}})});
    const auto of = [&](const std::string& parent, const std::string& child = "", const std::string& particles = "") { return listOf({parent, pictured(3, R"(, "parent": 1)" + off + child)}) + wayLayer(2, "picture", "50 25", lends + particles); };
    const std::string figure = pictured(1, off + look, "puppet"), pinned = R"(, "attachment": "A")", animations = "partly supported: some animations are left out";
    const std::pair<Asks, std::string> rows[] = {
        {{"particles off a picture pinned to a hidden figure", of(figure, pinned), "", files}, kNotYet + "swinging hair and clothes"},
        {{"particles off a picture hung from a hidden figure, not pinned", of(figure), "", files}, ""},
        {{"particles off a picture pinned to a hidden figure, that are hidden too", of(figure, pinned, R"(, "visible": {"user": "shown", "value": true})"), "", files, {shown(false)}}, ""},
        {{"particles off a picture from a hidden parent with a picture of its own", of(pictured(1, off + look)), "", files}, ""},
        {{"particles off a picture from a hidden parent whose turning is left out", of(pictured(1, off + look + stuck)), "", files}, animations},
        {{"particles on a path of a hidden parent a script moves with the sound", listOf({R"({"id": 1)" + off + byScript("const levels = engine.registerAudioBuffers(16);\nexport function update(v) { return new Vec3(50, 25 + levels.average[0], 0); }", "origin", R"("50 25 0")") + "}", R"({"id": 3, "parent": 1, "origin": "0 0 0", "path": {"closed": false, "points": [{"mode": 0, "position": "-30 0 0"}, {"mode": 0, "position": "30 0 0"}]}})"}) + wayLayer(2, "on", "50 25", takes("path", 3)), "", files}, ""},
    };
    for (const auto& [asks, want] : rows) checkTold(asks, want);

    constexpr int kLayers = 1100;
    std::vector<std::pair<std::string, std::string>> named;
    std::string hidden;
    for (int i = 0; i < kLayers; ++i) {
        const std::string name = std::format("{}{:04}", std::string(120, 'p'), i);
        named.emplace_back(name, Sys{.operators = std::format(R"({{"name": "movement"}}, {{"name": "madeup{}"}})", i), .most = 1});
        hidden += wayLayer(10 + i, name, "50 25", i + 1 < kLayers ? off : "").substr(i == 0 ? 2 : 0);
    }
    const Files many = systems(named);
    const auto scene = sceneOf(kPlainGeneral, hidden, nullptr, many);
    check(scene.has_value(), "a scene of 1,100 particle layers is read");
    if (scene) {
        std::set<std::int64_t> told;
        std::size_t cut = 0;
        for (const NotDrawn& item : notDrawn(*scene)) {
            if (item.kind != NotDrawn::Kind::ParticleMotion || !item.object) continue;
            told.insert(*item.object);
            cut += !item.what.contains("madeup");
        }
        checkCount(told.size(), kLayers, "each of 1,100 particle layers is told of");
        check(cut >= 50 && cut <= 100, "those past the thousand are told of in short");
    }
    checkTold({"particles after 1,099 hidden ones", hidden, "", many}, kNotYet + "how some particles move");
}

// GOAL (P4.640): a list holds 64 of what is told alike and one that stands for the rest; full, it still counts the layers of an entry it holds, and what joins it from another group is one of the rest; the log says that there is more.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, we_render_cpu --phase gapsListed; shared/we_unmet.h kMost 63 (l_most) -> "FAIL: a full list holds its 64 ..."; shared/we_unmet.cpp: one room for all (l_room) -> "... has room of its own", one for all that is seen (l_other) -> "what is told otherwise is kept ...", layers counted only while there is room
//       (l_layers) -> "a full list counts the layers ...", one that joins kept besides (l_joins) -> "one that joins ...", no line for the unknown (l_lines) -> "the log has a line ...", the rest not said (l_says) -> "... says that there is more", one layer too many (l_count) -> "the log counts the layers".
void gapsListed()
{
    using enum Unmet::Kind;
    using enum Unmet::Shows;
    UnmetList list;
    const auto at = [](std::int64_t layer) { return UnmetPlace{"scene.json", layer, std::format("layer {}", layer)}; };
    // Of the log's until it is seen somewhere, by when its group there is full.
    list.add(Word, Unknown, "layer blend mode 500", at(5));
    for (int i = 0; i < 500; ++i) list.add(Key, Unknown, std::format("layer mystery{}", i), at(1));
    for (int i = 0; i < 100; ++i) list.add(Word, Seen, std::format("layer blend mode {}", 40 + i), at(1), NotDrawnKind::PictureLook);
    list.add(Key, Seen, "layer spacing", at(2), NotDrawnKind::Spacing);
    const auto entry = [&](std::string_view what) {
        const auto found = std::ranges::find(list.entries(), what, &Unmet::what);
        return found == list.entries().end() ? nullptr : &*found;
    };
    const auto of = [&](Unmet::Shows shows) { return std::ranges::count(list.entries(), shows, &Unmet::shows); };
    checkCount(of(Unknown), 65, "a full list holds its 64 and one that stands for the rest");
    checkCount(of(Seen), 66, "what is told alike has room of its own");
    check(entry("layer spacing") != nullptr, "what is told otherwise is kept after a full group");
    // Two more layers ask for one it holds, one of them twice, and then the first again.
    for (const std::int64_t layer : {3, 4, 3, 1}) list.add(Word, Seen, "layer blend mode 41", at(layer), NotDrawnKind::PictureLook);
    const Unmet* held = entry("layer blend mode 41");
    check(held != nullptr && held->others == std::vector<std::int64_t>{3, 4}, "a full list counts the layers of an entry it holds");
    check(entry("layer blend mode 500") != nullptr, "one that is to join is held");
    list.add(Word, Seen, "layer blend mode 500", at(5), NotDrawnKind::PictureLook);
    check(of(Seen) == 66 && of(Unknown) == 64 && entry("layer blend mode 500") == nullptr, "one that joins a full group is one of the rest");
    const std::vector<std::string> lines = unmetLines(list);
    checkCount(lines.size(), 2, "the log has a line for what is seen and one for what is not known to be");
    for (const std::string& line : lines) check(line.contains("; more than these"), "a line of a full list says that there is more");
    check(lines.front().contains("layer blend mode 41 (scene.json, layer \"layer 1\" and 2 more)"), "the log counts the layers");
}

// GOAL (P4.637, P4.638): the settings note is there when a setting of a scene cannot be changed here, whatever the reason, and not there when all can, nor for what is no setting.
// WHY-THIS-SHAPE: every row has a good setting beside the one it is about, so that a note given for having settings, or for having none, is seen.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, we_render_cpu --phase settingsNote: "FAIL: the note is there: <row>" or "FAIL: no note: <row>". shared/we_project.cpp: a refused one not noted (n_refused, n_null), the two types not (n_type, n_picture), those not sent not (n_long, n_many) or always (n_all, n_empty), headings and the accent colour taken for
//       settings (n_heading, n_accent), a condition too (n_odd), other kinds of wallpaper (n_video); shared/we_settings_page.cpp not passing it on (n_page) -> "the page and the list agree on the note"; backend/daemon/we_compat/scene.cpp what only shaders are given taken for the log's (n_shader); shared/we_unmet.cpp settingsLeftOut()
//       true of an empty list (n_plain).
//       2026-12-26 (T78a): shared/we_project.cpp, a picture setting taken for a type nobody knows -> "no note: a picture the user may choose".
void settingsNote()
{
    const auto noted = [](const std::string& properties) -> std::optional<bool> {
        const auto project = parseProject(R"({"type": "scene", "file": "scene.json", "title": "made up", "general": {"properties": )" + properties + "}}");
        if (!project) {
            check(false, ("a project is read: " + project.error()).c_str());
            return std::nullopt;
        }
        const bool page = settingsPage(*project, sceneProperties(*project).properties).settingsLeftOut;
        check(page == settingsLeftOut(project->unmet), "the page and the list agree on the note");
        return page;
    };
    const std::string good = R"("fine": {"type": "bool", "text": "Fine", "value": true, "order": 1})";
    const auto row = [&](const char* name, const std::string& more, bool want) {
        const auto got = noted("{" + good + (more.empty() ? "" : ", " + more) + "}");
        if (got) check(*got == want, (std::string(want ? "the note is there: " : "no note: ") + name).c_str());
    };
    row("a setting refused", R"("bad": {"type": "slider", "text": "Bad", "value": "much", "min": 0, "max": 1})", true);
    row("a type nobody knows", R"("dial": {"type": "dial", "text": "Dial", "value": 1})", true);
    row("a type that is no text", R"("none": {"type": null, "text": "None", "value": 1})", true);
    row("a picture the user may choose", R"("picture": {"type": "scenetexture", "text": "Picture", "value": ""})", false);
    row("a text too long to send", R"("long": {"type": "textinput", "text": "Long", "value": ")" + std::string(65, 'x') + R"("})", true);
    std::string many;
    for (std::size_t i = 0; i < wallpaperx::manifest::kMaxWallpaperProperties; ++i) many += std::format(R"({}"s{}": {{"type": "bool", "text": "S", "value": true}})", i == 0 ? "" : ", ", i);
    row("more settings than are sent", many, true);
    row("all offered", R"("colour": {"type": "color", "text": "Colour", "value": "1 0 0"}, "much": {"type": "slider", "text": "Much", "value": 1, "min": 0, "max": 2})", false);
    row("a heading that does not read", R"("heading": {"text": 5}, "label": {"type": "text", "text": ["x"]}, "group": {"type": "group", "text": 7})", false);
    row("a condition that cannot be judged", R"js("odd": {"type": "bool", "text": "Odd", "value": true, "condition": "fine.value === (x => x)(1)"})js", false);
    row("an accent colour that does not read", R"("schemecolor": {"type": "color", "text": "Accent", "value": 5})", false);
    const auto none = noted("{}");
    if (none) check(!*none, "no note: a wallpaper without settings");
    const auto video = parseProject(R"({"type": "video", "file": "a.mp4", "title": "made up", "general": {"properties": {"dial": {"type": "dial", "text": "Dial", "value": 1}}}})");
    check(video && !settingsLeftOut(video->unmet), "no note: a video");

    // One only its shaders are given.
    Files files;
    addLayerKind(files, "given", R"("shader": "plain", "blending": "translucent", "textures": ["white"], "usershadervalues": {"g_UserAlpha": "fine"})");
    const auto scene = sceneOf(kPlainGeneral, pictured(1, "", "given"), nullptr, files), plain = sceneOf(kPlainGeneral, pictured(1));
    check(scene && settingsLeftOut(scene->unmet), "the note is there: a setting only a shader is given");
    check(plain && !settingsLeftOut(plain->unmet), "no note: a scene whose shaders are given none");
}

// ---- what scripts ask for --------------------------------------------------------------------------------

// A scene's scripts run by themselves, by the program at `path`; `files` holds what `scene` was read from.
struct ScriptRig {
    std::optional<SceneFiles> files;
    std::optional<Scene> scene;
    std::unique_ptr<SceneScripts> scripts;

    // From one time to another, both among them; false, told as the harness's fault, where they do not go on.
    bool run(double from, double until, double step = 1.0 / 30)
    {
        for (int i = 0; from + i * step <= until + 1e-9; ++i) scripts->update(from + i * step, std::chrono::seconds(20));
        if (!scripts->ended() && !scripts->pending()) return true;
        harnessFailure("the scripts did not go on");
        for (const ScriptNote& note : scripts->takeNotes()) if (!note.text.empty()) std::fprintf(stderr, "  %s\n", note.text.c_str());
        return false;
    }
    // "scene sortLayer(), layer x"; and what of them the user is told.
    std::string asked() const
    {
        std::string out;
        for (const Unmet& entry : scripts->unmet().entries()) out += (out.empty() ? "" : ", ") + entry.what;
        return out;
    }
    std::string said() const
    {
        std::vector<NotDrawn> items;
        for (const Unmet& entry : scripts->unmet().entries()) {
            if (entry.said) items.push_back({*entry.said, std::nullopt, entry.what});
        }
        return partlySupported(items);
    }
    const std::string* text() const
    {
        for (std::size_t i = 0; i < scripts->targets().size(); ++i) {
            if (scripts->targets()[i].name == "text" && scripts->given(i)->value) return std::get_if<std::string>(&*scripts->given(i)->value);
        }
        return nullptr;
    }
};
std::optional<ScriptRig> scriptRig(const std::string& objects, const char* program = WALLPAPERX_SCENE_SCRIPTS_PATH)
{
    ScriptRig rig;
    rig.scene = fixtureScene(rig.files, sceneJson(objects), {});
    if (!rig.scene) return std::nullopt;
    SceneScripts::Setup setup;
    setup.program = program;
    setup.screen = {200, 100};
    setup.canvas = {100, 50};
    rig.scripts = std::make_unique<SceneScripts>(*rig.scene, std::span<const Setting>{}, std::move(setup));
    return rig;
}

// GOAL (P4.641, P4.642): what a script asks for in vain is noted and told, however much else is asked for before; what is there, its own, asked for only if it is there, or no code at all is not.
// WHY-THIS-SHAPE: the scripts run in their own process, as they do in the daemon: which names are a gap is worked out there, from the script's text as well as from what it asks. The helpers after a quote, a comment's sign and a block are written so that a reader which takes a regular expression for a division reads the rest as
//       a text and never finds the call.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, we_render_cpu --phase scriptGaps: "FAIL: scripts: <row>: noted", "... told" or "... what is kept". backend/daemon/we_scripts/script_members.h: a row's said gone (g_create, g_sort, g_function), its shows gone (g_keep), one room for all names (g_endings, g_endings2); backend/daemon/we_scripts/asked_members.cpp:
//       isGap() dropping reads (g_absent), not asking for "?.(" (g_optional, g_optional2) or for one's own (g_own), counting a function's names wrongly (g_unused, g_helper) or in the text as written (g_again); codeOf() leaving in comments (g_comment, g_line), texts (g_quotes), templates (g_template) and expressions (g_expression),
//       and reading as said above (g_quote, g_star, g_nested, g_block); backend/daemon/we_scripts/script_host.cpp: modules not asked (g_module), known names waiting with the rest (g_madeup, g_written, g_copies), a name counted for each script (g_later); backend/daemon/we_scripts/scene_scripts.cpp (g_kept) and scene_scripts.h
//       (g_readback) for what is kept.
void scriptGaps()
{
    const auto onUpdate = [](std::string_view body) { return std::format("export function update(value) {{ {} return value; }}", body); };
    struct Row {
        const char* name;
        std::string script;
        // What the log names, and what the user is told.
        std::string asked;
        std::string said;
        bool storage = false;
    };
    const std::string rearranged = kNotYet + "parts its scripts add, remove or reorder", imports = "import * as WEMath from 'WEMath';\n", shakes = kNotYet + "camera shake";
    std::string written;
    for (int i = 0; i < 3000; ++i) written += std::format("thisScene.q{};", i);
    const Row rows[] = {
        {"a layer added", onInit("thisScene.createLayer({ text: 'x' });"), "scene createLayer()", rearranged},
        {"layers sorted", onInit("thisScene.sortLayer(thisLayer, 0);"), "scene sortLayer()", rearranged},
        {"something kept", onInit("localStorage.set('a', 1);"), "localStorage set()", "", true},
        {"something only read back", onInit("localStorage.get('a');"), "", ""},
        {"a member that is not there", onUpdate("if (thisLayer.absent) value = 0;"), "image layer absent", ""},
        {"a function that is not there", onUpdate("try { thisScene.camerashakeNow(); } catch {}"), "scene camerashakeNow", shakes},
        {"the same, called only if it is there", onUpdate("thisScene.camerashakeNow?.(); thisLayer.absent?.(); thisLayer.absent?.();"), "", ""},
        {"a member of its own", "export function init(value) { thisLayer.mine = 3; return value; }\n" + onUpdate("return thisLayer.mine + (thisLayer.other ?? 0); thisLayer.other = 1;"), "", ""},
        {"a function of a module that is not there", imports + onUpdate("if (value > 5) WEMath.gone(1);"), "module WEMath.gone", ""},
        {"that one in a comment", imports + onUpdate("/* WEMath.gone(1) */ // WEMath.gone(2)\n"), "", ""},
        {"that one in quotes and a template", imports + onUpdate("const a = 'WEMath.gone(1)' + \"WEMath.gone(2)\" + `WEMath.gone(3)`;"), "", ""},
        {"that one in a regular expression", imports + onUpdate("/WEMath.gone(1)/.test('x');"), "", ""},
        {"a function nothing calls", "export function pressed(s) { return /[/\"]/.test(s) ? 1 / 2 / 3 : 0; }\n" + onUpdate(""), "event function pressed()", ""},
        {"a function only a comment names again", "export function pressed(s) { return s; }\n" + onUpdate("/* pressed() */ const a = 'pressed()';"), "event function pressed()", ""},
        {"a helper of its own", "export function fmt(s) { return s; }\n" + onUpdate("fmt('x');"), "", ""},
        {"a helper after a quote in an expression", "export function fmt(s){return s}" + onUpdate("const t='a\"b'.replace(/\"/g,'');fmt(t);"), "", ""},
        {"a helper after a comment's sign in an expression", "export function fmt(s) { return s; }\n" + onUpdate("const t = 'a/'.replace(/\\/*$/, ''); fmt(t);"), "", ""},
        {"a helper in a template in a template", "export function fmt(s) { return s; }\n" + onUpdate("const t = `a ${ `it's ${fmt('x')}` } /* b`;"), "", ""},
        {"a helper after an expression after a block", "export function fmt(s) { return s; }\n" + onUpdate("if (value > 5) { value = 1; } /\"/.test('a'); fmt('x');"), "", ""},
        {"camera shake after 4,000 made-up names", "let n = 0;\n" + onUpdate("for (let i = 0; i < 100 && n < 4000; i++) thisScene['pp' + n++]; if (n >= 4000) thisScene.camerashake = true;"), "*", shakes},
        {"camera shake after 3,000 names written out", "let n = 0;\n" + onUpdate("if (n === 0) { " + written + " } if (n++ > 5) thisScene.camerashake = true;"), "*", shakes},
        {"camera shake after 4,000 endings of one that is known", "let n = 0;\n" + onUpdate("for (let i = 0; i < 100 && n < 4000; i++) thisScene['fog' + n++]; if (n >= 4000) thisScene.camerashake = true;"), "*", shakes},
        {"layers sorted after 4,000 endings of one that is told", "let n = 0;\n" + onUpdate("for (let i = 0; i < 100 && n < 4000; i++) thisScene['camerashake' + n++]; if (n >= 4000) thisScene.sortLayer(thisLayer, 0);"), "*", kNotYet + "camera shake, parts its scripts add, remove or reorder"},
    };
    for (const Row& row : rows) {
        auto rig = scriptRig(pictured(1, byScript(row.script)));
        if (!rig || !rig->run(0, 2)) return;
        const std::string name = std::string("scripts: ") + row.name;
        const std::string asked = rig->asked(), said = rig->said();
        if (row.asked != "*") check(asked == row.asked, (name + ": noted").c_str());
        check(said == row.said, (name + ": told").c_str());
        check(rig->scripts->storageAsked() == row.storage, (name + ": what is kept").c_str());
        if (asked != row.asked || said != row.said) std::fprintf(stderr, "  noted \"%s\"\n  told \"%s\"\n", asked.substr(0, 300).c_str(), said.c_str());
    }

    std::string copies, asks;
    for (int i = 0; i < 20; ++i) asks += std::format("thisLayer.absent{}; ", i);
    for (int i = 0; i < 200; ++i) copies += pictured(10 + i, byScript(onUpdate(asks))) + ", ";
    auto rig = scriptRig(copies + pictured(1, byScript("let n = 0;\n" + onUpdate("if (n++ > 30) { thisLayer.lateone; thisScene.camerashake = true; }"))));
    if (!rig || !rig->run(0, 3)) return;
    check(rig->said() == shakes, "scripts: 200 copies of one: what another asks for later is told");
    check(rig->asked().contains("image layer lateone") && rig->asked().contains("image layer absent19"), "scripts: 200 copies of one: a new name is noted later, and theirs are");
}

// GOAL (P4.755): getInitialLayerConfig() gives a layer's settings as the scene has them, one a script drives as an object with its value in it, whatever the scripts have made of them since; a layer made from it stands
//       by them; and a vector a script puts into it counts as that, and is not told of as asked for a member it lacks.
// WHY-THIS-SHAPE: the layer asked about has been moved by its own script before, so its place now and its written one differ. What the script saw comes back as a text; the exact list of what it asked in vain holds createLayer() alone,
//       which is not done and is told of by design.
// CONTROL: control_batch.sh 2026-12-30 (T89b), each restored green, we_render_cpu --phase layerConfig, backend/daemon/we_scripts/script_library.js: a driven setting given plain (c_plain) -> "FAIL: getInitialLayerConfig() gives a layer's settings ..."; detached() not taking the value out of one (c_unwrap) ->
//       "FAIL: a layer made from them stands ...", or passing over a vector (c_vector) -> "FAIL: a layer made with a vector ..."; wraps() asking the vector itself (c_asks) -> "FAIL: a vector put into a layer's settings is not told of ...".
void layerConfig()
{
    const std::string script = R"js(let asked = false, seen = '';
export function update(value) {
    if (asked || thisScene.getLayer('picture').origin.x !== 60) return seen;
    asked = true;
    const config = thisScene.getInitialLayerConfig('picture');
    const made = thisScene.createLayer(config);
    seen = `${config.name}, ${config.origin.value}, ${config.alpha}; ${made.origin.x} ${made.origin.y}, ${made.alpha}`;
    config.origin = new Vec3(7, 8, 9);
    const moved = thisScene.createLayer(config);
    return seen += `; ${moved.origin.x} ${moved.origin.y} ${moved.origin.z}`;
})js";
    const std::string picture = R"({"id": 1, "name": "picture", "image": "models/white.json", "size": "20 20", "alpha": 0.5)" + byScript("export function update(value) { return new Vec3(60, 5, 0); }", "origin", R"("30 25 0")") + "}";
    const std::string words = R"({"id": 2, "name": "words", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "50 25 0")" + byScript(script, "text", R"("A")") + "}";
    auto rig = scriptRig(listOf({picture, words}));
    if (!rig || !rig->run(0, 0.5)) return;
    const std::string seen = rig->text() ? *rig->text() : "nothing", asked = rig->asked();
    const auto part = [&seen](std::size_t which) {
        std::size_t from = 0;
        for (; which > 0 && from != std::string::npos; --which) from = seen.find("; ", from == 0 ? 0 : from + 2);
        if (from == std::string::npos) return std::string();
        from += from == 0 ? 0 : 2;
        return seen.substr(from, seen.find("; ", from) - from);
    };
    check(part(0) == "picture, 30 25 0, 0.5", "getInitialLayerConfig() gives a layer's settings as the scene has them");
    check(part(1) == "30 25, 0.5", "a layer made from them stands where the scene has it");
    check(part(2) == "7 8 9", "a layer made with a vector put into them stands there");
    check(asked == "scene createLayer()", "a vector put into a layer's settings is not told of as lacking a member");
    if (seen != "picture, 30 25 0, 0.5; 30 25, 0.5; 7 8 9" || asked != "scene createLayer()") std::fprintf(stderr, "  saw \"%s\"\n  asked for \"%s\"\n", seen.c_str(), asked.c_str());
}

// What scripts see of members that are not there.
constexpr const char* kSees = R"js(
const thrown = (f) => { try { f(); return 'nothing'; } catch (e) { return `${e.name}: ${e.message}`; } };
export function init() {
    const wrong = [];
    let asked = 0;
    const is = (name, ok) => { ++asked; if (!ok) wrong.push(name); };
    const objects = { layer: thisLayer, scene: thisScene, engine, input, storage: localStorage, vector: new Vec3(1, 2, 3), matrix: new Mat4() };
    for (const [name, o] of Object.entries(objects)) {
        const there = () => 'absent' in o || Object.keys(o).includes('absent') || Object.hasOwn(o, 'absent') || (() => { for (const k in o) if (k === 'absent') return true; return false; })();
        const before = there();
        is(name + ' undefined', o.absent === undefined);
        is(name + ' there', !before && !there());
        is(name + ' call', thrown(() => o.absent()) === thrown(() => ({}).absent()));
        o.absent = 5;
        is(name + ' back', o.absent === 5 && Object.hasOwn(o, 'absent') && Object.keys(o).includes('absent'));
        o.absent = undefined;
        is(name + ' again', o.absent === undefined && 'absent' in o);
        delete o.absent;
        is(name + ' gone', !there());
    }
    const plain = {};
    const alike = (name, f) => { const own = thrown(() => f(plain)); is(name, own !== 'nothing' && thrown(() => f(thisLayer)) === own); };
    Object.defineProperty(Object.prototype, 'fixed', { value: 1, configurable: true });
    Object.defineProperty(Object.prototype, 'lone', { get() { return this === thisLayer; }, configurable: true });
    alike('read-only', (o) => { o.fixed = 2; });
    alike('no setter', (o) => { o.lone = 2; });
    is('getter', thisLayer.lone === true && thisLayer.fixed === 1);
    delete Object.prototype.fixed;
    delete Object.prototype.lone;
    return `${asked} asked; wrong: ${wrong.join(', ')}`;
}
)js";
constexpr const char* kFreezes = R"js(
for (let at = Vec3.prototype; at !== null; at = Object.getPrototypeOf(at)) if (at !== Object.prototype) Object.freeze(at);
let turns = 0;
export function update() {
    const v = new Vec3(1, 2, 3).add(new Vec3(1, 1, 1)).multiply(2), w = v.copy();
    w.x = 7;
    return `${++turns > 1} ${v.x} ${v.y} ${v.z} ${w.x}`;
}
)js";
// GOAL (P4.643): that a member is watched for shows in nothing a script can see; a frozen prototype does not stop a vector from being made and changed.
// WHY-THIS-SHAPE: an error's text is held against that of the same line on a plain object in the same engine, not against words written here, which would be the engine's of one version.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, we_render_cpu --phase scriptsSame, backend/daemon/we_scripts/script_host.cpp: null for a member that is not there (m_null), other words for a read-only one (m_error), a member without a setter written in silence (m_silent) -> "FAIL: a member that is not there is to a script as it always was"; a vector
//       watched for what is written too, and that refused once its prototype is frozen (m_frozen) -> "FAIL: a script that freezes a vector's prototype goes on working".
// COVERAGE-ASSERT: the script counts what it asked, and the number is part of what is compared.
void scriptsSame()
{
    const std::pair<const char*, const char*> rows[] = {{kSees, "45 asked; wrong: "}, {kFreezes, "true 4 6 8 7"}};
    for (const auto& [script, want] : rows) {
        auto rig = scriptRig(R"({"id": 1, "name": "words", "font": "systemfont_arial", "pointsize": 2, "origin": "0 0 0")" + byScript(script, "text", "\"written\"") + "}");
        if (!rig || !rig->run(0, 0.2)) return;
        const std::string got = rig->text() ? *rig->text() : "nothing";
        check(got == want, script == kSees ? "a member that is not there is to a script as it always was" : "a script that freezes a vector's prototype goes on working");
        if (got != want) std::fprintf(stderr, "  got \"%s\"\n", got.c_str());
        for (const ScriptNote& note : rig->scripts->takeNotes()) if (got != want) std::fprintf(stderr, "  %s\n", note.text.c_str());
    }
}

// GOAL (P4.668): on a layer without a video or a sprite sheet getVideoTexture() and getTextureAnimation() give an object all of whose members can be used, and the script goes on.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, we_render_cpu --phase scriptNoVideo: backend/daemon/we_scripts/script_library.js, no object for a layer without a video -> "FAIL: ... a script that asks a plain picture".
void scriptNoVideo()
{
    const char* const script = R"js(let turns = 0;
export function update() {
    const layer = thisScene.getLayer('picture'), video = layer.getVideoTexture(), sheet = layer.getTextureAnimation();
    video.play(); video.setCurrentTime(1); video.rate = 2; video.loop = false; video.addEndedCallback(() => {}); video.pause(); video.stop();
    sheet.play(); sheet.setFrame(3); sheet.rate = 2; sheet.pause(); sheet.stop();
    return `${++turns > 3} ${video.isPlaying()} ${video.getCurrentTime()} ${video.duration > 0} ${sheet.isPlaying()} ${sheet.getFrame()} ${sheet.frameCount}`;
})js";
    auto rig = scriptRig(pictured(1) + R"(, {"id": 2, "name": "words", "font": "systemfont_arial", "pointsize": 2, "origin": "0 0 0")" + byScript(script, "text", "\"written\"") + "}");
    if (!rig || !rig->run(0, 0.5)) return;
    const std::string got = rig->text() ? *rig->text() : "nothing", want = "true false 0 true false 0 1";
    check(got == want, "a script that asks a plain picture for its video and its sheet goes on");
    if (got == want) return;
    std::fprintf(stderr, "  got \"%s\"\n", got.c_str());
    for (const ScriptNote& note : rig->scripts->takeNotes()) std::fprintf(stderr, "  %s\n", note.text.c_str());
}

// The notes with a text, which are those that are logged.
std::vector<std::string> logged(SceneScripts& scripts, std::size_t& taken)
{
    std::vector<std::string> out;
    for (const ScriptNote& note : scripts.takeNotes()) {
        ++taken;
        if (!note.text.empty()) out.push_back(note.text);
    }
    return out;
}
// GOAL (P4.645): neither a script that throws something new without end nor a process that says something without end fills the log or the memory, and an error a minute after three others is still logged.
// WHY-THIS-SHAPE: by the scene's clock, which the test moves, so nothing depends on how fast the machine is; the late error's own words are looked for, as a count alone would take any fourth line for it. The process is one of the test's own (script_notes_stand_in.cpp), since the real one bounds itself and would never show whether
//       the daemon's side does.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, we_render_cpu --phase scriptFloods; backend/daemon/we_scripts/scene_scripts.cpp: a script's errors not counted (f_each) -> "FAIL: a script that throws something new ..."; no room given back with time (f_late, f_which) -> "FAIL: an error a minute after ..." and "FAIL: the late error ..."; a hundred times the notes
//       held (f_pile) -> "FAIL: notes that nobody takes ..."; the log's room not asked (f_log) -> "FAIL: a process that says something without end fills no log"; as many names as come, in shared/we_unmet.h and backend/daemon/we_scripts/script_members.h (f_names) -> "FAIL: names without end ...".
//       f_pile again 2026-12-24 (T76c), its line having changed. 2026-12-27 (T85a): the stand-in's answers without their last count (q_count) -> "FAIL (harness): the scripts did not go on".
// COVERAGE-ASSERT: the stand-in's answers are counted, so one that is refused is not taken for a quiet one.
void scriptFloods()
{
    std::size_t taken = 0;
    {
        // Errors of a scene in two halves: one that never ends, never ten in a row, and three at the start with one an hour later.
        auto rig = scriptRig(listOf({pictured(1, byScript("let n = 0;\nexport function update(value) { if (n++ % 2) throw new Error(`flood ${n}`); return value; }")),
                                     pictured(2, byScript("let n = 0;\nexport function update(value) { const t = engine.runtime; if (n < 3 || (n < 4 && t > 67)) throw new Error(`rare ${n++}`); return value; }"))}));
        if (!rig || !rig->run(0, 130, 0.1)) return;
        const std::vector<std::string> lines = logged(*rig->scripts, taken);
        const auto of = [&](std::string_view word) { return std::ranges::count_if(lines, [&](const std::string& line) { return line.contains(word); }); };
        checkCount(of("flood"), 5, "a script that throws something new without end is logged three times and once a minute");
        checkCount(of("rare"), 4, "an error a minute after three others is logged");
        check(of("rare 3") == 1, "the late error is the one logged");
    }
    // A process that says 2,000 things an answer, of no script in particular, and asks for as many names as it may.
    // Its script is only how it is told which field it may speak of.
    const auto speaksOf = [](std::size_t field) { return pictured(1, byScript(std::format("field={};", field))); };
    const auto fields = scriptRig(speaksOf(0));
    if (!fields) return;
    const auto alpha = std::ranges::find(fields->scripts->targets(), "alpha", &ScriptTarget::name);
    auto rig = scriptRig(speaksOf(std::size_t(alpha - fields->scripts->targets().begin())), WALLPAPERX_SCRIPT_NOTES_STAND_IN_PATH);
    if (!rig || !rig->run(0, 1, 0.05)) return;
    taken = 0;
    std::size_t lines = logged(*rig->scripts, taken).size();
    // As many as are held at once, the one that says the log is full, and one for each name that is listed.
    constexpr std::size_t kHeld = 256 + 1 + wallpaperx::we::MembersTold::kMostUnknown;
    check(taken >= 256 && taken <= kHeld, "notes that nobody takes do not pile up");
    if (taken > kHeld) std::fprintf(stderr, "  %zu held\n", taken);
    for (int i = 1; i <= 40; ++i) {
        if (!rig->run(1 + i * 0.05, 1 + i * 0.05)) return;
        lines += logged(*rig->scripts, taken).size();
    }
    check(rig->scripts->answers() >= 60, "the stand-in's answers were taken");
    check(lines >= 200 && lines <= 257, "a process that says something without end fills no log");
    if (lines < 200 || lines > 257) std::fprintf(stderr, "  %zu lines\n", lines);
    const std::size_t entries = rig->scripts->unmet().entries().size();
    check(entries >= 64 && entries <= 65, "names without end are listed as so many and more than these");
    if (entries < 64 || entries > 65) std::fprintf(stderr, "  %zu entries\n", entries);

    // GOAL (P4.659): where a process floods its notes and is then stopped, why is still noted, for each process and for the scripts' end, and what the processes sent stays bounded.
    // WHY-THIS-SHAPE: nobody takes the notes until the end, and each process floods in a good answer before its wrong one, so that all there is room for is full of its notes by the time the daemon has something to say.
    // CONTROL: control_batch.sh 2026-12-24 (T76c), each restored green, we_render_cpu --phase scriptFloods; backend/daemon/we_scripts/scene_scripts.cpp note(): the daemon's own refused while 256 wait, as any other (f_own) -> "FAIL: why the scripts were stopped is noted ..."; a hundred times the notes held (f_bound) -> "FAIL: what the processes sent before ...".
    // COVERAGE-ASSERT: the processes' notes must have filled the room there is for them.
    auto stopped = scriptRig(pictured(1, byScript(std::format("field={}; wrong=1;", alpha - fields->scripts->targets().begin()))), WALLPAPERX_SCRIPT_NOTES_STAND_IN_PATH);
    if (!stopped) return;
    for (int i = 0; i <= 20 && !stopped->scripts->ended(); ++i) stopped->scripts->update(i * 0.05, std::chrono::seconds(20));
    check(stopped->scripts->ended(), "scripts whose process gives wrong answers are ended");
    std::size_t sent = 0, wrong = 0, lost = 0, own = 0;
    for (const ScriptNote& note : stopped->scripts->takeNotes()) {
        if (note.kind != ScriptNote::Kind::Process) {
            ++sent;
            continue;
        }
        ++own;
        wrong += note.text.contains("gave an answer of the wrong form");
        lost += note.text.contains("was lost 3 times");
    }
    check(wrong == 3 && lost == 1, "why the scripts were stopped is noted, however much their process said before");
    check(sent >= 256 && sent <= 256 + wallpaperx::we::MembersTold::kMostUnknown && own <= 5, "what the processes sent before they were stopped stays bounded");
    std::fprintf(stderr, "  %zu of the processes' notes, %zu of the daemon's: %zu on a wrong answer, %zu on the end\n", sent, own, wrong, lost);
}

// GOAL (P4.644): a scene of 300 layers, 8 effects each, all of one material with 1,000 bad constants, is told of by a few entries a layer and effect, and every effect is; a bone's settings are read up to their limit and not past it.
// WHY-THIS-SHAPE: entries are counted, not timed: 2,400,000 of them was the bug.
// CONTROL: control_batch.sh 2026-12-24 (T76a), each restored green, we_render_cpu --phase gapsHostile; backend/daemon/we_compat/scene.cpp notDrawn(): all of a material's misses for each effect (v_each) -> "FAIL: a hostile scene is told of by few entries", an effect's place not given (v_effect) -> "FAIL: each effect of a hostile scene is told of"; again 2026-12-30 (T89b), backend/daemon/we_compat/puppet_swing.cpp
//       readBoneSettings(): the limit itself refused (v_exact) -> "FAIL: a bone's settings up to the limit are read", twice the limit taken (v_past) -> "FAIL: a bone's settings past the limit are not read".
void gapsHostile()
{
    const std::string stuck = R"({"animation": )" + animationJson(R"("fps": 99999, "length": 5, "mode": "loop")") + R"(, "value": 1})";
    std::string passes, effects, objects;
    for (int p = 0; p < 4; ++p) {
        passes += std::format(R"({}{{"shader": "effects/invert", "blending": "normal", "constantshadervalues": {{)", p ? ", " : "");
        for (int i = 0; i < 250; ++i) passes += std::format(R"({}"amount{}_{}": {})", i ? ", " : "", p, i, stuck);
        passes += "}}";
    }
    for (int i = 0; i < 8; ++i) effects += (i ? ", " : "") + effected("bad");
    for (int i = 0; i < 300; ++i) objects += (i ? ", " : "") + pictured(10 + i, withEffects(effects));
    const Files files = joined({effectFiles("bad", R"({"material": "materials/effects/bad.json"})"), Files{{"materials/effects/bad.json", R"({"passes": [)" + passes + "]}"}}});
    const auto scene = sceneOf(kPlainGeneral, objects, nullptr, files);
    check(scene.has_value(), "a scene of 300 layers, 8 effects and 1,000 bad constants is read");
    if (scene) {
        const std::vector<NotDrawn> list = notDrawn(*scene);
        std::set<std::pair<std::int64_t, std::size_t>> told;
        for (const NotDrawn& item : list) if (item.kind == NotDrawn::Kind::Animation && item.object && item.effect) told.emplace(*item.object, *item.effect);
        checkCount(told.size(), 2400, "each effect of a hostile scene is told of");
        check(list.size() >= 3000 && list.size() <= 5 * 2400, "a hostile scene is told of by few entries");
        std::fprintf(stderr, "  %zu entries\n", list.size());
    }

    // One bone's settings, none of which swing it: read up to the limit, and past it not at all, so taken to.
    const auto swings = [](std::size_t bytes) {
        std::string settings = R"({"tm": 1})";
        settings.resize(std::max(bytes, settings.size()), ' ');
        const auto puppet = readPuppet(swinging(settings));
        check(puppet.has_value(), "a puppet with long settings is read");
        return puppet && !puppet->unmet.entries().empty();
    };
    check(!swings(0) && !swings(kMaxScenePartBytes), "a bone's settings up to the limit are read");
    check(swings(kMaxScenePartBytes + 1), "a bone's settings past the limit are not read");
}

// CONTROL (test side): set to 71 with 70 scenes present -> "FAIL: at least the 70 scenes this library
//       held are found"; set back.
constexpr int kRealSceneFloor = 70;
// Not a whole number of any likely frame or loop time.
constexpr double kRealLaterSeconds = 2.37;
// For the pictures of a real scene's videos, which another thread decodes: long past any that comes.
constexpr std::chrono::seconds kRealVideoPatience{20};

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
    std::string refusal; // why, when it is Refused
};

// NotScene: no scene at all. Refused: a scene production would not set, with the reason printed.
// Fault: the test's own failure, reported as a harness fault.
enum class RealOpen { NotScene, Refused, Fault, Opened };

RealOpen openRealScene(const fs::path& item, const RealLibrary& library, RealScene& out)
{
    const auto refuse = [&out](const fs::path& path, std::string why) {
        std::fprintf(stderr, "  %s refused: %s\n", path.c_str(), why.c_str());
        out.refusal = std::move(why);
        return RealOpen::Refused;
    };
    // GOAL: P4.248 -- an item holding a scene package whose project.json is missing or does not parse is
    //       counted as a refused scene: the daemon would refuse to set it.
    // WHY-THIS-SHAPE: skipping it, as an item that is no scene, would let a stricter project.json rule
    //       shrink the denominator instead of failing the "no scene refused" line.
    // CONTROL (test side): a scratch steamapps holding scene.pkg beside a project.json of "{", scene.pkg
    //       alone, and a third item below, run by hand 2026-12-09 (T33b) -> two scenes counted
    //       refused and "FAIL: every real scene draws".
    const auto project = projectOf(item);
    if (!project || !*project) {
        std::error_code pkgEc;
        if (fs::exists(item / "scene.pkg", pkgEc) || fs::exists(item / "gifscene.pkg", pkgEc)) {
            return refuse(item, "it holds a scene package but its project.json is " +
                                    (project ? "not read: " + project->error() : std::string("missing")));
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
    if (!offered) return refuse(item, offered.error());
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
        return refuse(out.pkg, std::string("the package does not open: ") + std::strerror(errno));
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
        return refuse(out.pkg, "the package does not open: " + package.error());
    }
    out.files.emplace(std::move(*package), UniqueFd(assetsCopy));
    auto scene = readScene(*out.files, (*project)->file);
    if (!scene) return refuse(out.pkg, "the scene is not read: " + scene.error());
    out.scene = std::move(*scene);
    for (const Setting& setting : (*project)->settings) {
        if (holdsValue(setting.type)) out.settings.push_back(setting);
    }
    out.project = **project;
    return RealOpen::Opened;
}

// GOAL: every one of the user's scenes (at least the 70 the library held) is read, built with its
//       project.json settings and drawn to a picture, with no scene and no image layer refused, but
//       what known_real_items.h lists, refused for the reason given there. Their videos play.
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
    int flatStarts = 0; // one flat colour at the start only
    // Scenes due another frame at their start, and those of them whose later picture differs.
    int moving = 0;
    int movedOn = 0;
    // Scenes that hold videos, those one plays in at the later time, and those that still showed the first picture when the patience ended
    // or whose scripts stopped.
    int withVideos = 0;
    int filmed = 0;
    int stood = 0;
    KnownFailures known;
    // True too for a frame with no pixels, which shows no picture either.
    const auto oneColour = [](const std::vector<unsigned char>& frame) {
        for (std::size_t at = 4; at + 4 <= frame.size(); at += 4) {
            if (!std::equal(frame.begin(), frame.begin() + 4, frame.begin() + std::ptrdiff_t(at))) return false;
        }
        return true;
    };
    // Its own error code: a walk that ends early must not look like a walk that finished.
    std::error_code walkEc;
    for (fs::directory_iterator it(library->workshop, walkEc), end; !walkEc && it != end; it.increment(walkEc)) {
        RealScene real;
        const RealOpen opened = openRealScene(it->path(), *library, real);
        if (opened == RealOpen::NotScene) continue;
        ++scenes;
        const std::string id = it->path().filename().string();
        if (opened != RealOpen::Fault) known.graded(Refused::Scene, id);
        if (opened != RealOpen::Opened) {
            refused += opened == RealOpen::Refused && !known.holds(Refused::Scene, id, "", real.refusal);
            continue;
        }
        const fs::path& pkg = real.pkg;
        const Scene* scene = &*real.scene;
        const SceneFiles& files = *real.files;
        const std::vector<Setting>& settings = real.settings;
        try {
            const auto started = std::chrono::steady_clock::now();
            std::optional<SceneRenderer> built;
            bool hasVideos = false;
            const auto build = [&](SceneScripting* with) {
                built.reset();
                built.emplace(g->device, *scene, files, *g->compiler, settings, std::nullopt, wallpaperx::GiveWay::inPlace(), wallpaperx::we::SceneMemory{},
                              with, wallpaperx::we::ChosenTextureReader{},
                              wallpaperx::we::SceneVideoMeans{.shaderDir = WALLPAPERX_TEST_SHADER_DIR, .met = &hasVideos});
            };
            build(nullptr);
            // Again with its scripts, as which of its videos is seen may be theirs to say.
            SceneScripting scripting;
            scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
            scripting.wait = std::chrono::seconds(10);
            if (hasVideos) build(&scripting);
            SceneRenderer& renderer = *built;
            bool scriptsStopped = false;
            const auto runScripts = [&](double seconds) {
                if (!scripting.scripts) return;
                scripting.scripts->update(seconds, std::chrono::seconds(10));
                if (scripting.scripts->ended() || scripting.scripts->pending()) {
                    std::fprintf(stderr, "  %s: its scripts do not go on at %.2f s\n", id.c_str(), seconds);
                    scriptsStopped = true;
                }
            };
            runScripts(0);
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
            runScripts(kRealLaterSeconds);
            const auto drawLater = [&] {
                renderer.advanceVideos();
                auto frame = wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, 640, 360);
                g->targets.destroy(0);
                return frame;
            };
            auto later = drawLater();
            // A video's picture for then comes when it is decoded: drawn again until it is there, or none plays any more.
            const bool films = renderer.motion().videos > 0;
            const auto waiting = [&] { return renderer.motion().videos > 0 && (later == pixels || oneColour(later)); };
            const auto asked = std::chrono::steady_clock::now();
            while (waiting() && std::chrono::steady_clock::now() - asked < kRealVideoPatience) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                later = drawLater();
            }
            withVideos += hasVideos;
            filmed += films;
            const bool stands = films && later == pixels;
            stood += stands || scriptsStopped;
            if (films) {
                std::printf("we_render_test: %s: %zu videos play; %s after %.2f s\n", id.c_str(), renderer.motion().videos,
                            stands ? "still the first picture" : "the later picture",
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - asked).count());
            }
            moving += due;
            movedOn += due && later != pixels;
            known.graded(Refused::Picture, id);
            if (pixels.size() != 640u * 360u * 4u) {
                flat += !known.holds(Refused::Picture, id, "", std::format("the frame is the wrong size ({} bytes)", pixels.size()));
            } else if (oneColour(pixels)) {
                if (oneColour(later)) {
                    flat += !known.holds(Refused::Picture, id, "",
                                         std::format("the frame is one flat colour, at its start and {:.2f} s on", kRealLaterSeconds));
                } else {
                    ++flatStarts;
                    std::printf("we_render_test: %s starts as one flat colour and draws a picture %.2f s on\n", id.c_str(),
                                kRealLaterSeconds);
                }
            }
            known.graded(Refused::Texture, id);
            for (const NotDrawn& item : renderer.notDrawn()) {
                // A layer refused for a texture that is a video is listed as Video, and so is an effect, which names its place.
                const bool layer = item.kind == NotDrawn::Kind::Layer || (item.kind == NotDrawn::Kind::Video && !item.effect);
                if (!layer) continue;
                // A refusal over a texture opens with the file's name in quotes; any other names none.
                const std::size_t close = item.what.starts_with('"') ? item.what.find('"', 1) : std::string::npos;
                const std::string texture = close == std::string::npos ? "" : item.what.substr(1, close - 1);
                refusedLayers += !known.holds(Refused::Texture, id, texture,
                                              std::format("layer {} refused: {}", item.object.value_or(-1), item.what));
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "  %s refused: %s\n", pkg.c_str(), e.what());
            refused += !known.holds(Refused::Scene, id, "", e.what());
            if (g->targets.has(0)) g->targets.destroy(0);
        }
    }
    std::printf("we_render_test: real items: %d scenes; besides the known ones %d refused, %d layers refused, %d drawn as one flat "
                "colour at both times; %d so at their start only\n",
                scenes, refused, refusedLayers, flat, flatStarts);
    std::fflush(stdout);
    if (walkEc) {
        harnessFailure("could not list " + library->workshop.string() + " to its end: " + walkEc.message());
        return;
    }
    if (scenes == 0) {
        wallpaperx::testing::notVerified("the real-item phase", "the steamapps folder holds no scene packages");
        return;
    }
    // CONTROL (all three, control_run.sh on the working tree, we_render_real_items): backend/daemon/
    //       we_render/scene_renderer.cpp -- canvas() throwing for every scene -> "every real scene
    //       draws"; unsupported() refusing every program -> "no real scene's image layer is refused"; and
    //       backend/daemon/we_compat/scene.cpp, readScene refusing a scene with over 40 objects ->
    //       "every real scene draws" with "the scene is not read" lines, not a harness fault. For the list,
    //       see known_real_items.h. 2026-12-26 (T80), each restored green, "no real scene's image layer is refused": backend/
    //       daemon/we_render/scene_video.cpp, every video refused as it is opened (v_refuses) -> 7 layers, of the two scenes that hold
    //       videos; backend/daemon/we_render/scene_renderer.cpp, unsupported() refusing every shader that passes anything between its
    //       stages (r_layer) -> 586 layers.
    known.checkAllStillFail();
    check(refused == 0, "every real scene draws");
    check(refusedLayers == 0, "no real scene's image layer is refused");
    // GOAL: in every real scene that shows a video it plays: kRealLaterSeconds on, the scene shows another picture.
    // WHY-THIS-SHAPE: drawn again until it does, for kRealVideoPatience at most, as the picture comes when another thread has decoded it: one
    //       frame there passes or fails by how fast that is. Patience at its end leaves the first picture, which fails. Such a scene is built
    //       with its scripts: without them the videos of one lie on each other, and the one on top stands. What else moves in a scene may
    //       hide a video that stands; that each shows the right picture is we_render_videos' to say.
    // CONTROL: control_batch.sh 2026-12-26 (T80), restored green: backend/daemon/we_render/scene_renderer.cpp, advanceVideos() bringing no
    //       video on (v_stands) -> this line, for the scene that is all videos; the other moves otherwise.
    // COVERAGE-ASSERT: where scenes hold videos, one at least plays in one.
    std::printf("we_render_test: real items: videos play in %d of the %d scenes that hold some\n", filmed, withVideos);
    check(stood == 0 && (filmed > 0 || withVideos == 0), "every real scene a video plays in shows another picture later");
    // GOAL (P4.127): every real scene shows a picture at its start or kRealLaterSeconds on: one flat colour
    //       at both times fails it.
    // WHY-THIS-SHAPE: read back, since "did not throw" is all a submitted frame says otherwise. The first
    //       frame alone fails a scene whose author opens it on black and fades the picture in; the later
    //       frame alone fails one that has faded out by then. So a fault blanking only a first frame is
    //       printed above ("so at their start only"), not failed: it looks the same as such an opening.
    // CONTROL (control_batch.sh, we_render_real_items, 2026-12-26, T80, each restored green): backend/daemon/we_render/
    //       scene_renderer.cpp, record()'s vkCmdDrawIndexed removed -> this line, naming 27 of the 78 drawn;
    //       setTime() keeping second 0, so the later frame is the first again -> this line, naming the one scene that opens on
    //       black; backend/daemon/we_render/scene_video.cpp, videos left clear and refused by nothing (v_undrawn) -> this line,
    //       naming the scene that is all videos.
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
// ---- videos inside scenes, and Cursor Ripple ---------------------------------------------------------------

// Pictures given to a video decoder, on any thread; counted by the avcodec_send_packet() below.
std::atomic<int> g_packets{0};

std::string wholeFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream out;
    out << in.rdbuf();
    if (!in || out.str().empty()) harnessFailure("could not read " + path.string());
    return out.str();
}

// scene_count.mp4 (backend/CMakeLists.txt): 40 pictures, ten a second, only the first a key picture. Number n has the colour of its second at the top
// left, white below that and the grey 6 n on its right half.
constexpr int kFilmPictures = 40;
constexpr double kFilmSeconds = 4;
constexpr std::array<Rgba, 4> kFilmColours{kRed, kGreen, kBlue, kYellow};
const std::string& filmFile()
{
    static const std::string bytes = wholeFile(fs::path(WALLPAPERX_VIDEO_ASSET_DIR) / "scene_count.mp4");
    return bytes;
}
// The .tex file of 64 by 64 that is the video `mp4`.
std::string filmTexture(const std::string& mp4)
{
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (const std::uint32_t v : {0u, 0x22u, 64u, 64u, 64u, 64u, 0xff000000u}) u32(out, v);
    tag(out, "TEXB0003");
    for (const std::uint32_t v : {1u, std::uint32_t(-1), 1u, 64u, 64u, 0u, std::uint32_t(mp4.size()), std::uint32_t(mp4.size())}) u32(out, v);
    return out + mp4;
}
// A model, material and texture `name` for each, all of the same video.
Files filmFiles(std::initializer_list<const char*> names, const std::string& mp4 = filmFile())
{
    Files files{{"fonts/block.ttf", blockFont()}};
    for (const std::string name : names) {
        addLayerKind(files, name, R"("shader": "plain", "blending": "translucent", "textures": [")" + name + "\"]");
        files.emplace_back("materials/" + name + ".tex", filmTexture(mp4));
    }
    return files;
}
std::string filmLayer(int id, const std::string& name, const char* origin, const char* size, const std::string& more = "", const std::string& kind = "film")
{
    return std::format(R"({{"id": {}, "name": "{}", "image": "models/{}.json", "origin": "{} 0", "size": "{}"{}}})", id, name, kind, origin, size, more);
}
// Out of sight; its text is what `script` returns, which has `at`, what is to be done from which second on.
std::string filmScript(const std::string& at, const std::string& answer, const std::string& more = "")
{
    const std::string script = "let n = 0, film; " + more + "\nconst at = [" + at + "];\nexport function init(v) { film = thisScene.getLayer('film').getVideoTexture(); return v; }\n"
                               "export function update(v) { while (n < at.length && engine.runtime >= at[n][0] - 1e-6) at[n++][1](); return `" + answer + "`; }";
    return R"(, {"id": 90, "name": "words", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "400 400 0", "text": {"value": "none", "script": )" + jsonText(script) + "}}";
}

using Place = std::array<std::uint32_t, 2>;
// The number of the picture a film shows, by its grey there.
int numberOf(const Frame& frame, Place at) { return int(std::lround(frame.at(at[0], at[1]).b / 6.0)); }

// A scene whose videos play and whose scripts run, on 200 by 100 pixels.
struct Film {
    // For pictures that another thread decodes: long past any that comes.
    static constexpr std::chrono::seconds kPatience{20};
    std::optional<SceneFiles> files;
    SceneScripting scripting;
    std::optional<SceneRenderer> renderer;
    const OffscreenTarget* target = nullptr;
    Frame last;
    bool broken = false;

    ~Film()
    {
        renderer.reset();
        if (target != nullptr) gpu()->targets.destroy(Live::kSlot);
    }
    const Frame& step(double seconds)
    {
        renderer->setTime(seconds);
        if (scripting.scripts) {
            scripting.scripts->update(seconds, std::chrono::seconds(10));
            if ((scripting.scripts->ended() || scripting.scripts->pending()) && !std::exchange(broken, true)) check(false, "a film's scripts go on");
        }
        renderer->prepare(200, 100, wallpaperx::we::CanvasShortfall::DrawSmaller);
        gpu()->targets.render(*renderer, *target);
        last = {target->width, target->height, wallpaperx::testing::reclaimAndReadback(gpu()->device, gpu()->targets, *target)};
        return last;
    }
    // Every twentieth of a second after `from`, up to `to`.
    void walk(double from, double to)
    {
        for (int i = 1; from + i * 0.05 < to + 1e-6; ++i) step(from + i * 0.05);
    }
    // Drawn again at that time until `right`; false once that took too long.
    bool until(double seconds, const std::function<bool(const Frame&)>& right)
    {
        for (const auto end = std::chrono::steady_clock::now() + kPatience; std::chrono::steady_clock::now() < end;) {
            if (right(step(seconds))) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    void checkShows(double seconds, Place at, int number, const std::string& what)
    {
        const bool ok = until(seconds, [&](const Frame& f) { return numberOf(f, at) == number; });
        check(ok, what.c_str());
        if (!ok) std::fprintf(stderr, "  at %.3f s: picture %d, wanted %d\n", seconds, numberOf(last, at), number);
    }
    std::string words() const
    {
        const SceneScripts& scripts = *scripting.scripts;
        for (std::size_t i = 0; i < scripts.targets().size(); ++i) {
            if (scripts.targets()[i].name != "text" || !scripts.given(i)->value) continue;
            if (const auto* const text = std::get_if<std::string>(&*scripts.given(i)->value)) return *text;
        }
        return "nothing";
    }
    void checkWords(const std::string& want, const std::string& what)
    {
        const std::string got = words();
        check(got == want, what.c_str());
        if (got != want) std::fprintf(stderr, "  got \"%s\", wanted \"%s\"\n", got.c_str(), want.c_str());
    }
    std::string told() { return partlySupported(renderer->toTell()); }
};
std::unique_ptr<Film> film(const std::string& objects, const Files& files, std::span<const Setting> settings = {}, std::uint64_t limit = 4096ull << 20)
{
    Gpu* g = gpu();
    if (g == nullptr) return nullptr;
    auto made = std::make_unique<Film>();
    const auto read = fixtureScene(made->files, sceneJson(objects), files, kComposeAssets);
    if (!read) return nullptr;
    made->scripting.program = WALLPAPERX_SCENE_SCRIPTS_PATH;
    made->scripting.wait = std::chrono::seconds(10);
    made->renderer.emplace(g->device, *read, *made->files, *g->compiler, settings, std::nullopt, wallpaperx::GiveWay::inPlace(),
                           wallpaperx::we::SceneMemory{limit, wallpaperx::TextureResolution::HighQuality}, &made->scripting, wallpaperx::we::ChosenTextureReader{},
                           wallpaperx::we::SceneVideoMeans{.shaderDir = WALLPAPERX_TEST_SHADER_DIR});
    made->target = &g->targets.create(Live::kSlot, 200, 100);
    return made;
}

constexpr const char* kMasked = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
varying vec2 v_TexCoord;
void main() { gl_FragColor = vec4(texSample2D(g_Texture0, v_TexCoord).rgb * texSample2D(g_Texture1, v_TexCoord).rgb, 1.0); }
)";
constexpr Place kFilmGrey{70, 50};

// GOAL (P4.662, P4.663): a layer whose texture is a video, an effect's mask and a particle that take the same one each show the picture that stands at the scene's time, the layer upright and in its colours, in every second of it and in the passes after the first; nothing is told
//       of it. Of a video that gives off particles by its shape the user is still told.
// WHY-THIS-SHAPE: each picture has its number in its grey, so one early or late shows, where a film of a few colours would pass at a tenth of the right pace. The three are read at the same time: one of them on a copy that stands still fails its own line.
// CONTROL: each FAIL: in backend/daemon/we_render/scene_renderer.cpp, videoHead() 0.3 s ahead (the layer, the mask and the particle), and the refusal of a video that gives off particles taken away (that it is told); in backend/daemon/we_render/scene_video.cpp, show() drawing the first picture alone
//          (the colours). 2026-12-26 (T78a): every video refused -> "nothing is told of a layer, an effect and a particle that show a video", among others.
void videoPlays()
{
    Files files = joined({particleFiles(), filmFiles({"film"}), effectFiles("masked", R"({"material": "materials/effects/masked.json"})", "", {{"masked", kMasked}})});
    for (auto& [name, bytes] : files) {
        if (name == "materials/effects/masked.json") bytes = R"({"passes": [{"shader": "effects/masked", "blending": "normal", "textures": [null, "film"]}]})";
    }
    files.emplace_back("materials/filmdot.json", R"({"passes": [{"shader": "dot", "blending": "translucent", "textures": ["film"]}]})");
    files.emplace_back("particles/filmed.json", dotFile("0 0 0", "", "", "materials/filmdot.json"));
    const auto scene = film(listOf({filmLayer(1, "film", "25 25", "40 40"), filmLayer(2, "masked", "75 36", "20 20", withEffects(effected("masked")), "white")}) + wayLayer(3, "filmed", "75 12"), files);
    if (!scene) return;
    check(scene->told().empty(), "nothing is told of a layer, an effect and a particle that show a video");
    if (const std::string told = scene->told(); !told.empty()) std::fprintf(stderr, "  told \"%s\"\n", told.c_str());
    for (const double seconds : {0.05, 0.75, 1.25, 2.55, 3.95, 4.15, 7.35, 9.05}) {
        const int number = int(seconds * 10) % kFilmPictures;
        const std::string at = std::format("at {} s ", seconds);
        scene->checkShows(seconds, kFilmGrey, number, at + "a layer shows the picture of a video that stands there");
        const Frame& f = scene->last;
        check(near(f.at(30, 30), kFilmColours[std::size_t(number / 10)], 12) && near(f.at(30, 70), kWhite, 12), (at + "a video is upright and in its colours").c_str());
        check(numberOf(f, {160, 28}) == number, (at + "an effect's mask shows the video's picture").c_str());
        // Its shader changes red and blue about.
        check(numberOf(f, {160, 76}) == number, (at + "a particle shows the video's picture").c_str());
    }

    files.emplace_back("particles/shaped.json", FromLayer{.emitter = offPicture(kAtOnce), .material = "dot"});
    if (const auto shaped = film(filmLayer(1, "film", "25 25", "40 40") + wayLayer(3, "shaped", "75 12", takes("emitterimage", 1)), files)) {
        shaped->walk(0, 0.2);
        check(!shaped->told().empty(), "that a video gives off no particles by its shape is told");
    }
}

// GOAL (P4.664): a scene in which only a video moves is due its next frame at the video's next picture, across its end too, and a frame drawn before then shows the same; hidden it asks for none, and neither then nor with its time standing is anything decoded.
// WHY-THIS-SHAPE: the frame is drawn at the very time the scene asked for, as the daemon does, so one asked for too early shows the picture before. Decoding ahead may finish as the video is hidden, so what is counted is held against a few pictures where playing on takes 600.
// CONTROL: each FAIL: in backend/daemon/we_render/scene_video.cpp, nextIn() always 0 (when it is due); in backend/daemon/we_render/scene_renderer.cpp, videoHead() 0.03 s ahead (before that), 0.03 s behind (at that time) or on by itself at every frame (standing), videoSeen() always true (a hidden one decodes,
//          and asks for frames). 2026-12-26 (T78a): one that was hidden never seen again -> "a video shown again is where the scene's time has it".
// COVERAGE-ASSERT: that the pictures decoded while it plays are counted at all.
void videoDue()
{
    const Setting on[] = {shown(true)};
    const auto scene = film(filmLayer(1, "film", "25 25", "40 40", R"(, "visible": {"user": "shown", "value": true})"), filmFiles({"film"}), on);
    if (!scene) return;
    g_packets = 0;
    scene->checkShows(0.05, kFilmGrey, 0, "a video begins with its first picture");
    int wrongDue = 0, wrongEarly = 0, wrongThen = 0;
    double due = 0.05;
    for (int k = 1; k <= 45; ++k) {
        const auto next = scene->renderer->nextChange();
        const bool right = next && std::abs(*next - k * 0.1) < 0.002;
        if (!right && ++wrongDue == 1) std::fprintf(stderr, "  picture %d is due at %s\n", k, next ? std::format("{:.4f}", *next).c_str() : "no time");
        due = right ? *next : k * 0.1;
        wrongEarly += numberOf(scene->step(due - 0.01), kFilmGrey) != (k - 1) % kFilmPictures;
        wrongThen += !scene->until(due, [&](const Frame& f) { return numberOf(f, kFilmGrey) == k % kFilmPictures; });
        if (wrongThen > 1) break;
    }
    checkCount(wrongDue, 0, "a scene with a video is due its next frame at the video's next picture");
    checkCount(wrongEarly, 0, "before that a video's picture stays");
    checkCount(wrongThen, 0, "at the time it asked for, the next picture of a video is there");
    check(g_packets >= 40, "what is decoded is counted");

    const auto few = [&](const char* what, const std::function<void(int)>& frame) {
        g_packets = 0;
        for (int i = 1; i <= 600; ++i) frame(i);
        check(g_packets <= 24, what);
        if (g_packets > 24) std::fprintf(stderr, "  %d pictures decoded\n", g_packets.load());
    };
    few("a scene that stands decodes nothing", [&](int) { scene->step(due); });
    scene->renderer->apply(std::array{shown(false)});
    int asked = 0;
    few("a hidden video decodes nothing", [&](int i) {
        scene->step(due + i * 0.1);
        asked += scene->renderer->nextChange().has_value();
    });
    checkCount(asked, 0, "a scene whose video is hidden asks for no frame");
    scene->renderer->apply(std::array{shown(true)});
    scene->checkShows(100.25, kFilmGrey, 2, "a video shown again is where the scene's time has it");
}

// GOAL (P4.665): of three videos with room to decode three, two, one or none, as many play and the others stand on their first picture; with none the rest of the scene is still drawn; the user is told that some stand still and that memory is why. Of nine with memory enough, eight play, and he is told that
//       too many would play.
// WHY-THIS-SHAPE: which of them plays is the renderer's own choice, so they are counted, at two times: one that stands on a picture played before, or begins late, fails the second.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase videosShort, backend/daemon/we_render/scene_renderer.cpp: no room for the first video either -> "3 videos and 100 MiB: 1 play ..."; no video looked at where none has room -> "3 videos and 40 MiB: what is told"; room for nine -> "9 videos and 4096 MiB: 8 play ..."; none without room noted -> "3 videos and 260 MiB: what is told";
//       nothing drawn where no video has room -> "3 videos and 40 MiB: the rest of the scene is drawn".
void videosShort()
{
    struct Row {
        std::uint64_t mebibytes;
        int films, play;
        const char* told;
    };
    const char* const memory = "partly supported: some of its videos stand still, as there is too little graphics memory to play them all";
    const char* const many = "partly supported: some of its videos stand still, as too many would play at once";
    for (const Row& row : {Row{1024, 3, 3, ""}, {260, 3, 2, memory}, {100, 3, 1, memory}, {40, 3, 0, memory}, {4096, 9, 8, many}}) {
        Files files = filmFiles({"f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9"});
        std::string objects = R"({"id": 80, "image": "models/yellow.json", "origin": "50 5 0", "size": "100 10"})";
        for (int i = 0; i < row.films; ++i) objects += ", " + filmLayer(i + 1, "film", std::format("{} 30", 5 + 10 * i).c_str(), "10 10", "", std::format("f{}", i + 1));
        const std::string name = std::format("{} videos and {} MiB: ", row.films, row.mebibytes);
        const auto scene = film(objects, files, {}, row.mebibytes << 20);
        if (!scene) return;
        const auto split = [&](const Frame& f, int number) {
            int playing = 0, first = 0;
            for (int i = 0; i < row.films; ++i) {
                const int shows = numberOf(f, {std::uint32_t(15 + 20 * i), 40});
                playing += shows == number;
                first += shows == 0;
            }
            return playing == row.play && first == row.films - row.play;
        };
        const bool ok = scene->until(1.25, [&](const Frame& f) { return split(f, 12); }) && scene->until(2.25, [&](const Frame& f) { return split(f, 22); });
        check(ok, (name + std::format("{} play and the rest stand on their first picture", row.play)).c_str());
        if (!ok) {
            for (int i = 0; i < row.films; ++i) std::fprintf(stderr, "  video %d shows %d\n", i + 1, numberOf(scene->last, {std::uint32_t(15 + 20 * i), 40}));
        }
        checkPixel(scene->last, 100, 90, kYellow, name + "the rest of the scene is drawn");
        const std::string told = scene->told();
        check(told == row.told, (name + "what is told").c_str());
        if (told != row.told) std::fprintf(stderr, "  told \"%s\"\n", told.c_str());
    }
}

// GOAL (P4.666): a script's pause(), play(), rate, setCurrentTime(), stop() and loop each change which picture is drawn from then on, and isPlaying(), getCurrentTime() and duration say so.
// WHY-THIS-SHAPE: the number drawn and the script's own answer are both held against the place worked out by hand; either alone would pass where the two part.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase videoScripts, backend/daemon/we_scripts/script_library.js: for a video pause(), play(), rate, setCurrentTime(), stop() or loop doing nothing -> its row's "its picture"; duration always that of a layer without a video -> "playing: what it is told".
void videoScripts()
{
    const auto scene = film(filmLayer(1, "film", "25 25", "40 40") + filmScript(R"([0.55, () => film.pause()], [1, () => film.play()], [1.5, () => { film.rate = 2; }], [2, () => { film.rate = 1; film.setCurrentTime(3.05); }],
        [2.2, () => film.stop()], [2.5, () => { film.loop = false; film.play(); film.setCurrentTime(3.05); }], [4, () => { film.loop = true; film.play(); }])",
                                                                                   "${film.isPlaying()} ${film.getCurrentTime().toFixed(2)} of ${film.duration.toFixed(2)}"),
                            filmFiles({"film"}));
    if (!scene) return;
    scene->step(0);
    struct Row {
        double seconds;
        int number;
        const char* words;
        const char* what;
    };
    double from = 0;
    for (const Row& row : {Row{0.45, 4, "true 0.45 of 4.00", "playing"}, {0.95, 5, "false 0.55 of 4.00", "after pause()"}, {1.45, 10, "true 1.00 of 4.00", "after play()"}, {1.95, 19, "true 1.95 of 4.00", "at rate 2"},
                           {2.15, 32, "true 3.20 of 4.00", "after setCurrentTime()"}, {2.45, 0, "false 0.00 of 4.00", "after stop()"}, {2.95, 35, "true 3.50 of 4.00", "played again"}, {3.95, 39, "false 4.00 of 4.00", "at its end with loop off"},
                           {4.55, 5, "true 0.55 of 4.00", "with loop on again"}}) {
        scene->walk(from, row.seconds);
        scene->checkShows(from = row.seconds, kFilmGrey, row.number, std::string("a script's video ") + row.what + ": its picture");
        scene->checkWords(row.words, std::string("a script's video ") + row.what + ": what it is told");
    }
}

// GOAL (P4.667): an ended callback is called once for each end, one reached by playing on as one a script jumps to, and one that is added after an end is not called for that one.
// WHY-THIS-SHAPE: three added at three times, each counting for itself, read before and well after each end, so one called at every frame past an end shows as well as one never called.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase videoEnds, backend/daemon/we_scripts/script_library.js: no end ever told -> "one is called at the end"; an end told at every step after it -> "it is called once"; what passed before a callback was added not kept from it -> "it is called once, and one added later ..."; an end jumped to not counted -> "both are called at an end jumped to".
void videoEnds()
{
    const auto scene = film(filmLayer(1, "film", "25 25", "40 40") + filmScript(R"([0, () => hear(0)], [5.05, () => hear(1)], [9.05, () => { film.loop = false; film.setCurrentTime(4); }], [10, () => hear(2)])", "${heard.join(' ')}",
                                                                                   "const heard = [0, 0, 0], hear = (i) => film.addEndedCallback(() => { heard[i]++; });"),
                            filmFiles({"film"}));
    if (!scene) return;
    scene->step(0);
    double from = 0;
    for (const auto& [seconds, words, what] : {std::tuple{3.9, "0 0 0", "none is called before the end"}, {4.2, "1 0 0", "one is called at the end"}, {7.9, "1 0 0", "it is called once, and one added later not for that end"},
                                              {8.2, "2 1 0", "both are called at the next end"}, {9.3, "3 2 0", "both are called at an end jumped to"}, {12.0, "3 2 0", "none is called again while it stands there"}}) {
        scene->walk(from, seconds);
        from = seconds;
        scene->checkWords(words, std::string("ended callbacks: ") + what);
    }
}

// GOAL (P4.669): a paused video that a script sends to one place and at once to another, in one turn or in two, comes to show the last, in frames drawn only where the scene asks for one; nothing is shown but the picture it had, the places it was sent to and none on the way.
// WHY-THIS-SHAPE: every frame is looked at, not only the last; and nothing else moves in the scene, so where it asks for no frame the picture never comes, which the wait ends as a failure. With only the first of its pictures a key picture, the way to any place leads through all before it.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase videoSent, backend/daemon/we_render/scene_video.cpp: no frame asked for on the way -> "sent to another place on its way: it shows the last ..."; each picture on the way shown -> "no picture on the way is shown".
void videoSent()
{
    for (const bool together : {true, false}) {
        const std::string name = together ? "sent to two places in one turn: " : "sent to another place on its way: ";
        const auto scene = film(filmLayer(1, "film", "25 25", "40 40") + filmScript(std::string("[0.55, () => film.pause()], [1, () => { film.setCurrentTime(3.05); ") + (together ? "film.setCurrentTime(2.05); }]" : "}], [1.05, () => film.setCurrentTime(2.05)]"), "${n}"),
                                filmFiles({"film"}));
        if (!scene) return;
        scene->step(0);
        scene->walk(0, 0.95);
        scene->checkShows(0.95, kFilmGrey, 5, name + "it stands where it was paused");
        std::set<int> seen;
        double now = 1;
        int shows = -1, frames = 0;
        const auto look = [&] {
            seen.insert(shows = numberOf(scene->step(now), kFilmGrey));
            ++frames;
            return scene->renderer->scriptRevision();
        };
        auto drawn = look();
        if (!together) {
            now = 1.05;
            drawn = look();
        }
        for (const auto end = std::chrono::steady_clock::now() + Film::kPatience; shows != 20 && std::chrono::steady_clock::now() < end;) {
            const auto revision = scene->renderer->scriptRevision();
            const auto next = scene->renderer->nextChange();
            if (revision != drawn || (next && *next <= now)) drawn = look();
            else if (next) now = *next;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(shows == 20, (name + "it shows the last of them, in frames it asks for").c_str());
        const bool none = std::ranges::all_of(seen, [&](int number) { return number == 5 || number == 20 || (!together && number == 30); });
        check(none, (name + "no picture on the way is shown").c_str());
        if (shows != 20 || !none) {
            for (const int number : seen) std::fprintf(stderr, "  picture %d was shown\n", number);
            std::fprintf(stderr, "  %d frames, the last at %.3f s\n", frames, now);
        }
    }
}

// GOAL (P4.671): two layers that show one video show the same picture all along, and what a script does to it by either layer moves both.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase videoShared, backend/daemon/we_scripts/script_library.js: the second layer to ask given an object that reaches no video -> "two layers of one video: paused by the second, both stand".
void videoShared()
{
    Files files = filmFiles({"film"});
    files.emplace_back("models/again.json", model("again"));
    files.emplace_back("materials/again.json", R"({"passes": [{"shader": "plain", "blending": "normal", "textures": ["film"]}]})");
    const auto scene = film(listOf({filmLayer(1, "film", "25 25", "40 40"), filmLayer(2, "other", "75 25", "40 40", "", "again")}) +
                                filmScript("[0.55, () => { other = thisScene.getLayer('other').getVideoTexture(); other.pause(); }], [1, () => film.setCurrentTime(3.05)], [1.5, () => other.play()]", "${film.isPlaying()}", "let other;"),
                            files);
    if (!scene) return;
    scene->step(0);
    double from = 0;
    for (const auto& [seconds, number, what] : {std::tuple{0.45, 4, "both play alike"}, {0.95, 5, "paused by the second, both stand"}, {1.45, 30, "sent on by the first, both go there"}, {1.95, 35, "played by the second, both play"}}) {
        scene->walk(from, seconds);
        from = seconds;
        scene->checkShows(seconds, kFilmGrey, number, std::string("two layers of one video: ") + what);
        check(numberOf(scene->last, {170, 50}) == number, (std::string("two layers of one video: ") + what + ": the second").c_str());
    }
}

// ---- effects that show another layer's picture ---------------------------------------------------

// Its slot 1 alone, and that where slot 2 has something too.
constexpr const char* kShowOther = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
varying vec2 v_TexCoord;
void main() { gl_FragColor = texSample2D(g_Texture1, v_TexCoord); }
)";
constexpr const char* kShowTwo = R"(
uniform sampler2D g_Texture1;
uniform sampler2D g_Texture2;
varying vec2 v_TexCoord;
void main() { gl_FragColor = texSample2D(g_Texture1, v_TexCoord) * texSample2D(g_Texture2, v_TexCoord).a; }
)";
// In the layer's colour and opacity.
constexpr const char* kPainted = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Color4;
varying vec2 v_TexCoord;
void main() { gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * g_Color4; }
)";
// The frame behind the layer, over the whole of its canvas.
constexpr const char* kBehindVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    gl_Position = vec4(a_TexCoord * 2.0 - 1.0, 0.0, 1.0);
    v_ScreenCoord = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix).xyw;
}
)";
constexpr const char* kBehind = R"(
uniform sampler2D g_Texture0; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
varying vec3 v_ScreenCoord;
void main() { gl_FragColor = vec4(texSample2D(g_Texture0, v_ScreenCoord.xy / v_ScreenCoord.z * 0.5 + 0.5).rgb, 1.0); }
)";
// Lays a layer with a blend mode in multiplied by the frame, any other as it is.
constexpr const char* kLayIn = R"(
uniform sampler2D g_Texture0;
#if BLENDMODE
uniform sampler2D g_Texture4; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
#endif
varying vec2 v_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    vec4 color = texSample2D(g_Texture0, v_TexCoord);
#if BLENDMODE
    color.rgb *= texSample2D(g_Texture4, v_ScreenCoord.xy / v_ScreenCoord.z * 0.5 + 0.5).rgb;
#endif
    gl_FragColor = color;
}
)";
const Files kLayInAssets = {{"shaders/genericimage2.vert", kVertex}, {"shaders/genericimage2.frag", kLayIn}};

Files otherFiles()
{
    Files files = joined({effectFiles("show", R"({"material": "materials/effects/show.json"})", "", {{"show", kShowOther}}),
                          effectFiles("showtwo", R"({"material": "materials/effects/showtwo.json"})", "", {{"showtwo", kShowTwo}}),
                          effectFiles("invert", R"({"material": "materials/effects/invert.json"})", "", {{"invert", kInvert}}),
                          effectFiles("tint", R"({"material": "materials/effects/tint.json"})", "", {{"tint", kTintEffect}}),
                          Files{{"shaders/painted.vert", kVertex}, {"shaders/painted.frag", kPainted}, {"shaders/behind.vert", kBehindVertex}, {"shaders/behind.frag", kBehind},
                                {"shaders/broken.vert", kVertex}, {"shaders/broken.frag", kBroken}}});
    addLayerKind(files, "painted", R"("shader": "painted", "blending": "translucent", "textures": ["white"])");
    addLayerKind(files, "paintedquadrants", R"("shader": "painted", "blending": "translucent", "textures": ["quadrants"])");
    addLayerKind(files, "broken", R"("shader": "broken", "textures": ["white"])");
    files.emplace_back("models/behind.json", R"({"material": "materials/behind.json", "passthrough": true})");
    files.emplace_back("materials/behind.json", R"({"passes": [{"shader": "behind", "blending": "translucent"}]})");
    return files;
}
// The effect that shows layer `id`'s picture; and one that reads a second layer's too.
std::string showing(int id) { return effected("show", std::format(R"(, "passes": [{{"textures": [null, "_rt_imageLayerComposite_{}_a"]}}])", id)); }
std::string showingBoth(int id, int other) { return effected("showtwo", std::format(R"(, "passes": [{{"textures": [null, "_rt_imageLayerComposite_{}_a", "_rt_imageLayerComposite_{}_a"]}}])", id, other)); }
std::string tinting(const char* tint) { return effected("tint", std::format(R"(, "passes": [{{"constantshadervalues": {{"tint": "{}"}}}}])", tint)); }
std::string placed(int id, const char* model, const std::string& at, const std::string& size, const std::string& effects = "", const std::string& more = "")
{
    return std::format(R"({{"id": {}, "image": "models/{}.json", "origin": "{} 0", "size": "{}"{}{}}})", id, model, at, size, effects.empty() ? "" : withEffects(effects), more);
}
const std::string kHidden = R"(, "visible": false)";
// The effects left out, by layer, with why.
std::map<std::int64_t, std::string> effectsLeftOut(const SceneRenderer& renderer)
{
    std::map<std::int64_t, std::string> out;
    for (const NotDrawn& item : renderer.notDrawn()) {
        if (item.kind == NotDrawn::Kind::Effect && item.object) out.emplace(*item.object, item.what);
    }
    return out;
}
void checkLeftOut(const SceneRenderer& renderer, const std::set<std::int64_t>& want, const std::string& what)
{
    std::set<std::int64_t> got;
    for (const auto& [id, why] : effectsLeftOut(renderer)) got.insert(id);
    check(got == want, what.c_str());
    if (got != want) {
        for (const auto& [id, why] : effectsLeftOut(renderer)) std::fprintf(stderr, "  layer %lld: %s\n", (long long)id, why.c_str());
    }
}
// The middles of the four quarters of a layer 20 by 20 units whose top left corner lies at (x, y) of a target of `scale` pixels a unit.
void checkMiddles(const Frame& frame, int x, int y, int scale, const std::array<Rgba, 4>& want, const std::string& what)
{
    for (int q = 0; q < 4; ++q) checkPixel(frame, std::uint32_t((x + 5 + 10 * (q % 2)) * scale), std::uint32_t((y + 5 + 10 * (q / 2)) * scale), want[std::size_t(q)], what + std::format(", quarter {}", q + 1));
}

// GOAL (P4.687): an effect that names another layer's picture shows it finished, with its effect, colour and opacity, wherever that layer stands, hidden or shown, and through a third layer's effect; at two screen sizes in turn.
// WHY-THIS-SHAPE: four colours, each other than what the picture is without its effect, its colour or its opacity, so one kept or lost shows. A layer with an effect of its own stands between in each row: canvases share memory, and without one a picture that is not kept until it is read would still be there by luck.
// COVERAGE-ASSERT: the layers are of 200 units at a tenth, so that the larger screen has their canvases made anew between two turns, which is checked.
// CONTROL: control_batch.sh 2026-12-26 (T81a), each restored green, Lavapipe, --phase otherPicture; all in backend/daemon/we_render/scene_renderer.cpp:
//       flatten() not holding a picture until its last reader (p_held) -> "FAIL: a source before, 200 wide, turn 1: ..."; showNodes() making one only where its layer is shown (p_hidden) -> "a hidden source after ...", or going through the layers from the first (p_chain) -> "a chain of hidden ones after ..."; p_held and p_hidden again 2026-12-28 (T87);
//       the picture as it was before its effect read (p_finished), or its opacity taken twice (p_opacity) -> "a source after ..."; record() making it for the first screen only (p_second) -> "a source after, 400 wide, turn 1: ...".
void otherPicture()
{
    Gpu* g = gpu();
    if (g == nullptr) return;
    // Red, green, blue and white, their red halved, inverted, half laid over the clear colour; and the same without blue.
    const std::array<Rgba, 4> finished{Rgba{77, 153, 166, 255}, Rgba{140, 26, 166, 255}, Rgba{140, 153, 38, 255}, Rgba{77, 26, 38, 255}};
    const std::array<Rgba, 4> tinted{Rgba{77, 153, 38, 255}, Rgba{140, 26, 38, 255}, Rgba{140, 153, 38, 255}, Rgba{77, 26, 38, 255}};
    const std::string tenth = R"(, "scale": "0.1 0.1 1")", looks = tenth + R"(, "color": "0.5 1 1", "alpha": 0.5)";
    const std::string source = placed(2, "paintedquadrants", "70 25", "200 200", effected("invert"), looks), hiddenSource = placed(2, "paintedquadrants", "70 25", "200 200", effected("invert"), looks + kHidden);
    const std::string between = placed(3, "quadrants", "45 10", "200 200", tinting("0 1 0"), tenth);
    const std::string reader = placed(1, "white", "20 25", "200 200", showing(2), tenth), last = placed(1, "white", "20 25", "200 200", showing(4), tenth), middle = placed(4, "white", "45 40", "200 200", listOf({showing(2), tinting("1 1 0")}), tenth + kHidden);
    const struct {
        const char* name;
        std::string objects;
        const std::array<Rgba, 4>& shown;
        bool sourceShown;
    } rows[] = {{"a source before", listOf({source, between, reader}), finished, true},
                {"a source after", listOf({reader, between, source}), finished, true},
                {"a hidden source before", listOf({hiddenSource, between, reader}), finished, false},
                {"a hidden source after", listOf({reader, between, hiddenSource}), finished, false},
                {"a chain of hidden ones after", listOf({last, between, middle, hiddenSource}), tinted, false},
                {"a chain before", listOf({source, middle, between, last}), tinted, true}};
    for (const auto& row : rows) {
        std::optional<SceneFiles> files;
        const auto read = fixtureScene(files, sceneJson(row.objects), otherFiles(), kComposeAssets);
        if (!read) return;
        SceneRenderer renderer(g->device, *read, *files, *g->compiler, {}, SceneRenderer::FirstTarget{200, 100, {}, {{200, 100}}});
        const std::uint64_t small = renderer.canvasBytes();
        check(renderer.notDrawn().empty(), (std::string(row.name) + ": all of it is drawn").c_str());
        const std::array<const OffscreenTarget*, 2> targets{&g->targets.create(0, 200, 100), &g->targets.create(1, 400, 200)};
        for (int turn = 0; turn < 4; ++turn) {
            const OffscreenTarget& target = *targets[std::size_t(turn % 2)];
            const int scale = turn % 2 == 0 ? 2 : 4;
            // The second screen joins once the first was drawn; from then on each keeps what was made for it.
            if (turn < 2) {
                const std::array views{renderer.viewFor(200, 100, {}), renderer.viewFor(400, 200, {})};
                renderer.keep(std::span(views).first(std::size_t(turn) + 1));
            }
            renderer.prepare(target.width, target.height, CanvasShortfall::Throw);
            g->targets.render(renderer, target);
            const Frame frame{target.width, target.height, wallpaperx::testing::reclaimAndReadback(g->device, g->targets, target)};
            const std::string when = std::format("{}, {} wide, turn {}", row.name, target.width, turn / 2 + 1);
            checkMiddles(frame, 10, 15, scale, row.shown, when + ": its picture where the effect shows it");
            if (row.sourceShown) checkMiddles(frame, 60, 15, scale, finished, when + ": at its own place");
        }
        check(renderer.canvasBytes() > small, (std::string(row.name) + ": the larger screen made the canvases anew").c_str());
        g->device.waitForSubmissions();
        g->targets.destroy(0);
        g->targets.destroy(1);
    }
}

// GOAL (P4.688): a layer that multiplies what is behind it, or passes that on through its effect, hides nothing drawn after an earlier layer that shows its picture; with that one shown, switched off and shown again. That one shows what was there when it was drawn.
// WHY-THIS-SHAPE: the white layer is listed between the two and lies under half of the later one: a picture or a copy of the frame made for the earlier layer and used again has no white in it. Switched in one renderer, as a scene built with it hidden never plans the picture for it.
// CONTROL: control_batch.sh 2026-12-26 (T81a), each restored green, Lavapipe, --phase otherOverFrame; all in backend/daemon/we_render/scene_renderer.cpp:
//       record() copying the frame when the picture is made and not again where it is laid in (o_copy) -> "FAIL: a layer that multiplies, the earlier one shown: over the layer between"; schedule() making every picture once (o_once) -> "a layer that passes on what is behind, the earlier one shown: over the layer between";
//       showNodes() not making the one for its own place where the earlier reader is hidden (o_switched) -> "... the earlier one hidden: over the layer between". o_copy and o_switched again 2026-12-28 (T87).
void otherOverFrame()
{
    const std::string reader = placed(1, "white", "15 25", "20 20", showing(3), R"(, "visible": {"user": "shown", "value": true})");
    const std::string between = placed(2, "white", "50 25", "20 20");
    const struct {
        const char* name;
        std::string layer;
        Rgba overWhite, overClear, read;
    } rows[] = {{"a layer that multiplies", placed(3, "painted", "65 25", "60 40", tinting("1 1 0"), R"(, "color": "0.5 0.5 0.5", "colorBlendMode": 2)"), {128, 128, 0, 255}, {13, 26, 0, 255}, {128, 128, 0, 255}},
                {"a layer that passes on what is behind", placed(3, "behind", "65 25", "60 40", tinting("1 1 0")), {255, 255, 0, 255}, {26, 51, 0, 255}, {26, 51, 0, 255}}};
    for (const auto& row : rows) {
        auto scene = live(sceneJson(listOf({reader, between, row.layer})), otherFiles(), std::array{shown(true)}, kLayInAssets);
        if (!scene) return;
        const std::string name = row.name;
        check(scene->renderer->notDrawn().empty(), (name + ": all of it is drawn").c_str());
        for (const bool on : {true, false, true}) {
            scene->renderer->apply(std::array{shown(on)});
            const Frame frame = scene->at(0);
            const std::string when = name + (on ? ", the earlier one shown" : ", the earlier one hidden");
            checkPixel(frame, 100, 50, row.overWhite, when + ": over the layer between");
            checkPixel(frame, 160, 50, row.overClear, when + ": beside it");
            // Where the white one lies in the later layer's picture, and where it does not.
            checkPixel(frame, 20, 50, on ? row.read : kClear, when + ": the earlier one's place, left");
            checkPixel(frame, 40, 50, on ? row.read : kClear, when + ": the earlier one's place, right");
        }
    }
}

// GOAL (P4.689): a shown layer keeps its own picture though a hidden one that nothing shows any more names it: the effect that showed the hidden one failed, or was left out for want of memory.
// WHY-THIS-SHAPE: the hidden layer stands first, so a picture made for it is made before the layer between, whose own takes the same memory; the two that are seen have different colours in every quarter looked at.
// CONTROL: control_batch.sh 2026-12-26 (T81a), each restored green, Lavapipe, --phase otherUnread; all in backend/daemon/we_render/scene_renderer.cpp:
//       seen() counting the hidden layer nothing reads, which flatten() then leaves out after all (u_failed2, u_memory2) -> "FAIL: its reader failed: the layer the hidden one names has its own picture", and "no memory for its reader: ..."; both again 2026-12-28 (T87).
void otherUnread()
{
    const std::array<Rgba, 4> inverted{Rgba{0, 255, 255, 255}, Rgba{255, 0, 255, 255}, Rgba{255, 255, 0, 255}, kBlack}, noBlue{kRed, kGreen, kBlack, kYellow};
    const std::string between = placed(3, "quadrants", "45 25", "20 20", tinting("1 1 0")), last = placed(4, "quadrants", "80 25", "20 20", effected("invert"));
    const struct {
        const char* name;
        std::string effect, size;
        std::uint64_t limit;
    } rows[] = {{"its reader failed", showingBoth(2, 99), "20 20", kLiveLimit}, {"no memory for its reader", showing(2), "2000 2000", 20ull << 20}};
    for (const auto& row : rows) {
        auto scene = live(sceneJson(listOf({placed(1, "white", "15 25", "20 20", row.effect), placed(2, "white", "0 0", row.size, showing(4), kHidden), between, last})), otherFiles(), {}, kComposeAssets, std::nullopt, 200, 100,
                          {row.limit, wallpaperx::TextureResolution::Automatic});
        if (!scene) return;
        const std::string name = row.name;
        checkLeftOut(*scene->renderer, {1}, name + ": only that effect is left out");
        const Frame frame = scene->at(0);
        checkMiddles(frame, 70, 15, 2, inverted, name + ": the layer the hidden one names has its own picture");
        checkMiddles(frame, 35, 15, 2, noBlue, name + ": so has the layer between");
        checkPixel(frame, 30, 50, kWhite, name + ": the first is drawn without its effect");
    }
}

// GOAL (P4.690): a scene asks for no frame where only the place of a hidden layer it shows the picture of changes, by an animation or a script; it asks for one, and shows another picture, where the layer's opacity does.
// WHY-THIS-SHAPE: the same scene with the one or the other changed the same way, so "at rest" is not that of a scene that never asks. Of a script nextChange() says nothing: a frame is due when scriptRevision() moves. Drawn at each step all the same: a picture that changed with no frame asked for would show too.
// CONTROL: control_batch.sh 2026-12-26 (T81a), each restored green, Lavapipe, --phase otherAtRest; all in backend/daemon/we_render/scene_renderer.cpp:
//       showNodes() having a hidden layer's place count whatever its shaders are told (r_place, r_script) -> "FAIL: its place animated: no frame is asked for" and "its place set by a script: ..."; eachSource() leaving out what a hidden layer is drawn with (r_look, r_lookscript) -> "its opacity animated: a frame is asked for" and "its opacity set by a script: ...";
//       fillUniforms() giving a hidden layer the opacity it had at the start (r_frozen) -> "its opacity animated: another picture".
void otherAtRest()
{
    const std::string loop = R"("fps": 10, "length": 10, "mode": "loop")";
    const std::string place = R"(, "origin": {"animation": )" + animationJson(loop, {{0, 10}, {10, 90}}) + R"(, "value": "70 25 0"})", look = R"(, "alpha": {"animation": )" + animationJson(loop, {{0, 0}, {10, 1}}) + R"(, "value": 1})";
    const std::string scriptPlace = byScript("export function update(value) { value.x = engine.runtime > 0.5 ? 20 : 80; return value; }", "origin", R"("70 25 0")"), scriptLook = byScript("export function update(value) { return engine.runtime > 0.5 ? 1 : 0; }");
    for (const auto& [name, more, scripted, moves] : {std::tuple{"its place animated", place, false, false}, {"its opacity animated", look, false, true}, {"its place set by a script", scriptPlace, true, false}, {"its opacity set by a script", scriptLook, true, true}}) {
        const bool placeOnly = !moves;
        // Its place is written once, by `more` where that changes it.
        const std::string source = std::format(R"({{"id": 2, "image": "models/painted.json", "size": "20 20", "visible": false{}{}}})", placeOnly ? "" : R"(, "origin": "70 25 0")", more);
        const auto scene = film(listOf({placed(1, "white", "20 25", "20 20", showing(2)), source}), otherFiles());
        if (!scene) return;
        check(scene->renderer->notDrawn().empty(), std::format("{}: all of it is drawn", name).c_str());
        scene->step(0.1);
        const Rgba before = scene->step(0.2).at(40, 50);
        const auto due = scene->renderer->nextChange();
        const auto revision = scene->renderer->scriptRevision();
        if (!scripted) check(due.has_value() == moves, std::format("{}: {}", name, moves ? "a frame is asked for" : "no frame is asked for").c_str());
        const Rgba after = scene->step(0.8).at(40, 50);
        if (scripted) check((scene->renderer->scriptRevision() == revision) != moves, std::format("{}: {}", name, moves ? "a frame is asked for" : "no frame is asked for").c_str());
        check(near(before, after) != moves, std::format("{}: {}", name, moves ? "another picture" : "the same picture").c_str());
        if (placeOnly) check(near(before, kWhite), std::format("{}: the picture is there", name).c_str());
    }
}

// GOAL (P4.691): with too little graphics memory only the effect that shows the large picture is left out and told, whichever stands first; with 40 pictures of what is behind to be made again for one frame the first 32 effects are drawn and the last 8 told with that reason, not memory.
// WHY-THIS-SHAPE: both orders of the large and the tiny one, as leaving out by place would be right in one of them. Each effect left out is known by its number and by its layer's own white.
// CONTROL: control_batch.sh 2026-12-26 (T81a), each restored green, Lavapipe, --phase otherShort; all in backend/daemon/we_render/scene_renderer.cpp:
//       budget() putting none of the effects back (s_all) -> "FAIL: the large picture's effect first: only the large one's is left out and told", or only the first of the scene's (s_place) -> "...: the tiny one's effect is drawn"; amiss() giving the one reason for the other -> "...: told that memory is short" (s_tell) and "40 pictures to make again: told that they are too many ..." (s_why);
//       schedule() not counting (s_limit) -> "...: the last 8 are left out and told"; readers() giving the last of the scene first (s_first) -> "...: the first 32 effects are drawn".
void otherShort()
{
    const std::string large = placed(1, "white", "15 25", "20 20", showing(3)), tiny = placed(2, "white", "45 25", "20 20", showing(4));
    const std::string sources = listOf({placed(3, "yellow", "0 0", "2000 2000", "", kHidden), placed(4, "yellow", "80 25", "20 20")});
    for (const bool largeFirst : {true, false}) {
        auto scene = live(sceneJson(listOf({largeFirst ? large : tiny, largeFirst ? tiny : large, sources})), otherFiles(), {}, kComposeAssets, std::nullopt, 200, 100, {20ull << 20, wallpaperx::TextureResolution::Automatic});
        if (!scene) return;
        const std::string name = largeFirst ? "the large picture's effect first" : "the tiny picture's effect first";
        checkLeftOut(*scene->renderer, {1}, name + ": only the large one's is left out and told");
        const auto told = effectsLeftOut(*scene->renderer);
        check(told.contains(1) && told.at(1).contains("memory"), (name + ": told that memory is short").c_str());
        const Frame frame = scene->at(0);
        checkPixel(frame, 30, 50, kWhite, name + ": its layer is drawn without it");
        checkPixel(frame, 90, 50, kYellow, name + ": the tiny one's effect is drawn");
        checkPixel(frame, 160, 50, kYellow, name + ": the rest is drawn");
    }

    constexpr int kReaders = 40, kFit = 32;
    std::string objects;
    const auto x = [](int i) { return 5 * (i % 20) + 2; };
    const auto y = [](int i) { return 45 - 10 * (i / 20); };
    for (int i = 0; i < kReaders; ++i) objects += placed(100 + i, "white", std::format("{} {}", x(i), y(i)), "4 4", showing(1)) + ", ";
    auto scene = live(sceneJson(objects + placed(1, "behind", "50 10", "60 10", tinting("1 1 0"))), otherFiles(), {}, kLayInAssets);
    if (!scene) return;
    std::set<std::int64_t> last;
    for (int i = kFit; i < kReaders; ++i) last.insert(100 + i);
    checkLeftOut(*scene->renderer, last, "40 pictures to make again: the last 8 are left out and told");
    const auto told = effectsLeftOut(*scene->renderer);
    check(!told.empty() && std::ranges::all_of(told, [](const auto& each) { return each.second.contains("made again") && !each.second.contains("memory"); }), "40 pictures to make again: told that they are too many, not that memory is short");
    const Frame frame = scene->at(0);
    int drawn = 0, without = 0;
    for (int i = 0; i < kReaders; ++i) {
        const Rgba got = frame.at(std::uint32_t(2 * x(i)), std::uint32_t(2 * (50 - y(i))));
        drawn += i < kFit && near(got, {26, 51, 0, 255});
        without += i >= kFit && near(got, kWhite);
    }
    checkCount(drawn, kFit, "40 pictures to make again: the first 32 effects are drawn");
    checkCount(without, kReaders - kFit, "40 pictures to make again: the last 8 layers are drawn without theirs");
    checkPixel(frame, 100, 80, {26, 51, 0, 255}, "40 pictures to make again: the layer they show is drawn");
}

// GOAL (P4.692): an effect whose other layer is missing, shows its own layer in the end, or is not drawn is left out and told, its layer drawn without it; an effect beside them that can be drawn is.
// WHY-THIS-SHAPE: of two layers that show each other either may be the one left without its effect; what holds for both is that one is told, and that both then show that one's own colour.
// CONTROL: control_batch.sh 2026-12-26 (T81a), each restored green, Lavapipe, --phase otherMissing; all in backend/daemon/we_render/scene_renderer.cpp:
//       effects() not telling of one that fails (m_missing, m_circle, m_undrawn) -> "FAIL: a missing layer: the effect is told ...", "a circle of two: one effect is told", "a layer that is not drawn: the effect is told ..."; dropping the layer with it (m_layer) -> "a missing layer: its reader is drawn without the effect".
void otherMissing()
{
    const std::string red = R"(, "color": "1 0 0")", green = R"(, "color": "0 1 0")";
    auto scene = live(sceneJson(listOf({placed(1, "white", "10 40", "10 10", showing(99)), placed(2, "painted", "30 40", "10 10", showing(3), red), placed(3, "painted", "50 40", "10 10", showing(2), green),
                                        placed(4, "white", "70 40", "10 10", showing(5)), placed(5, "broken", "90 40", "10 10"), placed(6, "white", "30 10", "10 10", showing(7)), placed(7, "yellow", "70 10", "10 10")})),
                      otherFiles(), {}, kComposeAssets);
    if (!scene) return;
    const auto told = effectsLeftOut(*scene->renderer);
    check(told.contains(1) && !told.at(1).empty(), "a missing layer: the effect is told, with a reason");
    check(told.contains(2) != told.contains(3), "a circle of two: one effect is told");
    check(told.contains(4) && !told.at(4).empty(), "a layer that is not drawn: the effect is told, with a reason");
    check(!told.contains(6), "the effect that can be drawn is not told");
    const Frame frame = scene->at(0);
    checkPixel(frame, 20, 20, kWhite, "a missing layer: its reader is drawn without the effect");
    const Rgba own = told.contains(2) ? kRed : kGreen;
    checkPixel(frame, 60, 20, own, "a circle of two: the first is drawn");
    checkPixel(frame, 100, 20, own, "a circle of two: the second is drawn");
    checkPixel(frame, 140, 20, kWhite, "a layer that is not drawn: its reader is drawn without the effect");
    checkPixel(frame, 180, 20, kClear, "the layer that cannot be drawn is not");
    checkPixel(frame, 60, 80, kYellow, "beside them an effect shows the layer it names");
    checkPixel(frame, 140, 80, kYellow, "beside them that layer is drawn");
}

// GOAL (P4.693): a text whose effect shows another layer's picture is, once its words grew, the very picture a scene built with the long words gives.
// WHY-THIS-SHAPE: every byte of the two frames, as a picture left at the size the short words asked is only softer where its colours meet; the four colours are looked at too, or two scenes without the effect would pass. The layer shown is hidden, so nothing but the text decides how large its picture is.
// CONTROL: control_batch.sh 2026-12-26 (T81b), restored green, Lavapipe, --phase otherText, backend/daemon/we_render/scene_renderer.cpp: textCanvasSizes() not sizing again what a text reads (x_text) -> "FAIL: words that grow: the picture shown is as sharp as in a scene built with them".
void otherText()
{
    const auto scene = [](const char* start) -> std::unique_ptr<Live> {
        const std::string text = std::format(R"({{"id": 1, "text": {{"user": "words", "value": ""}}, "font": "fonts/block.ttf", "pointsize": 19.2, "origin": "50 25 0", "scale": "0.125 0.125 1"{}}})", withEffects(showing(2)));
        return live(sceneJson(listOf({text, placed(2, "quadrants", "50 25", "200 200", "", R"(, "scale": "0.1 0.1 1")" + kHidden)})), joined({otherFiles(), {{"fonts/block.ttf", blockFont()}}}),
                    std::array{setting("words", Setting::Type::TextInput, std::string(start))}, kTextAssets, SceneRenderer::FirstTarget{200, 100, {}, {{200, 100}}});
    };
    const auto drawnAt = [](Live& made) {
        made.renderer->prepare(200, 100, CanvasShortfall::Throw);
        return made.at(0);
    };
    std::optional<Frame> built;
    {
        const auto whole = scene("AAA");
        if (!whole) return;
        check(whole->renderer->notDrawn().empty(), "words that grow: all of the scene is drawn");
        built = drawnAt(*whole);
    }
    const auto growing = scene("A");
    if (!growing) return;
    const Frame before = drawnAt(*growing);
    checkPixel(before, 80, 45, kClear, "words that grow: the short ones do not reach as far");
    growing->renderer->apply(std::array{setting("words", Setting::Type::TextInput, std::string("AAA"))});
    const Frame grown = drawnAt(*growing);
    checkPixel(grown, 80, 45, kRed, "words that grow: the picture shown, top left");
    checkPixel(grown, 120, 45, kGreen, "words that grow: the picture shown, top right");
    checkPixel(grown, 80, 55, kBlue, "words that grow: the picture shown, bottom left");
    checkPixel(grown, 120, 55, kWhite, "words that grow: the picture shown, bottom right");
    check(grown.bgra == built->bgra, "words that grow: the picture shown is as sharp as in a scene built with them");
}

// GOAL (P4.694): a layer whose effects' result cannot be laid into the scene is drawn without them and told with that reason; effects of other layers, before and after it, that show its picture still do, and are not told.
// WHY-THIS-SHAPE: no scene of the user's makes that step fail, as the shader for it is Wallpaper Engine's own; here the test's stand-in for that shader does not compile with a blend mode, which only this layer has. The layer's effect would leave it black, so its picture with the effect, without it and the readers' own white all differ.
// CONTROL: control_batch.sh 2026-12-26 (T81b), restored green, Lavapipe, --phase otherUnlaid, backend/daemon/we_render/scene_renderer.cpp: effects() taking the layer's picture away with its effects where the laying-in fails (x_unlaid) -> "FAIL: a layer that cannot be laid in: its own effect alone is told", and the readers' lines.
void otherUnlaid()
{
    const Files assets = {{"shaders/genericimage2.vert", kVertex}, {"shaders/genericimage2.frag", "#if BLENDMODE\nnot a shader\n#endif\n" + std::string(kPlain)}};
    auto scene = live(sceneJson(listOf({placed(1, "white", "15 25", "20 20", showing(2)), placed(2, "painted", "50 25", "20 20", tinting("0 1 1"), R"(, "color": "1 0 0", "colorBlendMode": 2)"),
                                        placed(3, "white", "85 25", "20 20", showing(2))})),
                      otherFiles(), {}, assets);
    if (!scene) return;
    checkLeftOut(*scene->renderer, {2}, "a layer that cannot be laid in: its own effect alone is told");
    const auto told = effectsLeftOut(*scene->renderer);
    check(told.contains(2) && told.at(2).contains("laid into the scene"), "a layer that cannot be laid in: told for that reason");
    const Frame frame = scene->at(0);
    checkPixel(frame, 100, 50, kRed, "a layer that cannot be laid in: it is drawn without its effect");
    checkPixel(frame, 30, 50, kRed, "a layer that cannot be laid in: an effect before it shows its picture");
    checkPixel(frame, 170, 50, kRed, "a layer that cannot be laid in: an effect after it shows its picture");
}


// The film saying of itself that it is `times` as long.
std::string filmSaying(double times)
{
    std::string bytes = filmFile();
    int written = 0;
    for (const auto& [box, before] : {std::pair{"mvhd", 16}, {"tkhd", 20}, {"mdhd", 16}}) {
        const std::size_t at = bytes.find(box);
        if (at == std::string::npos || bytes[at + 4] != 0) continue;
        unsigned char* const length = reinterpret_cast<unsigned char*>(bytes.data()) + at + 4 + before;
        const std::uint32_t was = std::uint32_t(length[0]) << 24 | std::uint32_t(length[1]) << 16 | std::uint32_t(length[2]) << 8 | length[3];
        const std::uint32_t now = std::uint32_t(was * times);
        for (int i = 0; i < 4; ++i) length[i] = static_cast<unsigned char>(now >> (24 - 8 * i));
        ++written;
    }
    if (written != 3) harnessFailure("the film's lengths are not where they were looked for");
    return bytes;
}

// The composition layer the phases below attach layers to ("behind", of otherFiles()), and what they attach. The effects "solid", which makes
// every pixel solid, and "shrink", which brings the picture down by four, taking 4 by 4 units in four looks between the pixels, and up again.
constexpr const char* kSolid = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() { gl_FragColor = vec4(texSample2D(g_Texture0, v_TexCoord).rgb, 1.0); }
)";
constexpr const char* kShrink = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Texture0Resolution;
varying vec2 v_TexCoord;
void main() {
    vec2 d = 1.0 / g_Texture0Resolution.xy;
    gl_FragColor = 0.25 * (texSample2D(g_Texture0, v_TexCoord + d) + texSample2D(g_Texture0, v_TexCoord - d) +
                           texSample2D(g_Texture0, v_TexCoord + vec2(d.x, -d.y)) + texSample2D(g_Texture0, v_TexCoord + vec2(-d.x, d.y)));
}
)";
// Multiplies what is behind it by its picture as far as that covers, and says of itself only how far that is, 0 where it changes nothing.
constexpr const char* kMixes = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture4; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
varying vec2 v_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    vec4 color = texSample2D(g_Texture0, v_TexCoord);
    vec3 screen = texSample2D(g_Texture4, v_ScreenCoord.xy / v_ScreenCoord.z * 0.5 + 0.5).rgb;
    gl_FragColor = vec4(mix(screen, screen * color.rgb, color.a), color.a);
}
)";
// Words in their colour, and a layer with a blend mode laid in multiplied by the frame as far as it is solid, which it mixes itself.
constexpr const char* kGroupedShader = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Color4;
#if BLENDMODE
uniform sampler2D g_Texture4; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
#endif
varying vec2 v_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    vec4 c = texSample2D(g_Texture0, v_TexCoord);
#ifdef VERSION
    c *= g_Color4;
#endif
#if BLENDMODE
    vec3 screen = texSample2D(g_Texture4, v_ScreenCoord.xy / v_ScreenCoord.z * 0.5 + 0.5).rgb;
    c.rgb = mix(screen, screen * c.rgb, c.a);
#endif
    gl_FragColor = c;
}
)";
const Files kGroupAssets = {{"shaders/genericimage2.vert", kVertex}, {"shaders/genericimage2.frag", kGroupedShader}};
const std::string kIn10 = R"(, "parent": 10)", kNoCopy = R"(, "copybackground": false)";
std::string coloured(const char* color, double alpha = 1) { return std::format(R"(, "color": "{}", "alpha": {})", color, alpha); }
Files groupFiles()
{
    Files files = joined({otherFiles(), effectFiles("solid", R"({"material": "materials/effects/solid.json"})", "", {{"solid", kSolid}}),
                          effectFiles("shrink", R"({"material": "materials/effects/shrink.json", "target": "small"}, {"material": "materials/effects/plain.json", "bind": [{"name": "small", "index": 0}]})",
                                      R"({"name": "small", "scale": 4})", {{"shrink", kShrink}, {"plain", kPlain}}),
                          systems({{"spot", Sys{.color = "0 0 255", .size = 10}}}),
                          Files{{"fonts/block.ttf", blockFont()}, {"shaders/mixes.vert", kVertex}, {"shaders/mixes.frag", kMixes},
                                {"materials/spark.tex", texture(2, 1, {kBlack, Rgba{100, 100, 100, 255}})}, {"materials/part.tex", texture(2, 1, {kGrey, Rgba{128, 128, 128, 0}})}}});
    addLayerKind(files, "spark", R"("shader": "plain", "blending": "additive", "textures": ["spark"])");
    addLayerKind(files, "mixes", R"("shader": "mixes", "blending": "translucent", "textures": ["part"])");
    std::vector<Rgba> steps;
    for (int i = 1; i <= 12; ++i) steps.push_back({255, 255, 255, std::uint8_t(i)});
    files.emplace_back("materials/steps.tex", texture(12, 1, steps));
    addLayerKind(files, "steps", R"("shader": "painted", "blending": "translucent", "textures": ["steps"])");
    return files;
}
// Its canvases as the daemon has them for a screen of that size.
Frame asOnScreen(Live& scene)
{
    const std::uint32_t width = scene.target->width, height = scene.target->height;
    scene.renderer->place(Placement{});
    scene.renderer->prepare(width, height, CanvasShortfall::Throw);
    const SceneRenderer::View view = scene.renderer->viewFor(width, height, Placement{});
    scene.renderer->keep(std::span(&view, 1));
    return scene.at(0);
}

// GOAL (P4.719, P4.720): what is attached to a composition layer, a picture, a text and particles, gets its effect with it: cut at its rectangle, drawn at its place in the order, whatever is listed between, before it or after. With "Copy background" on or left out what is behind it gets the effect too; off, that stays as it was.
// WHY-THIS-SHAPE: each attached layer has a colour of its own and the effect turns colours over, so one missing, not affected or affected twice shows; "drawn" alone would not tell. Two unrelated layers lie over an attached one's place, one listed before the composition layer and one after it, as with only one either wrong order could pass.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupLayers; backend/daemon/we_render/scene_renderer.cpp: wouldGather() never (l_none) -> "FAIL: copy background off: an attached picture has the effect", with "of one that sticks out, the part inside has the effect" and "... the part outside is cut off"; findGathering() leaving texts out (l_text) -> "... an attached text has the effect", particles (l_particles) -> "... attached particles have the effect";
//       composition layers ranked after all else (l_last) -> "... listed after the composition layer lies over what is attached ...", before all else (l_first) -> "... listed before the composition layer lies under what is attached"; layer() always copying (l_always) -> "copy background off: a layer behind it stays as it was", never (l_never) -> "copy background on: the ground behind it has the effect";
//       backend/daemon/we_compat/scene.h copyBackground false by default (l_left) -> "copy background left out: the ground behind it has the effect" and nothing of the other two.
void groupLayers()
{
    const std::string objects[] = {placed(1, "white", "50 10", "20 6"),
                                   R"({"id": 2, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "0 0 0", "color": "0 1 0")" + kIn10 + "}",
                                   placed(3, "painted", "50 21", "6 6", "", coloured("0 0.5 1"))};
    const std::string later = listOf({placed(4, "painted", "35 25", "6 10", "", coloured("1 0.5 0")), placed(5, "painted", "-20 0", "10 10", "", coloured("1 0 0") + kIn10),
                                      R"({"id": 6, "particle": "particles/spot.json", "origin": "20 0 0")" + kIn10 + "}", placed(7, "yellow", "-30 15", "10 10", "", kIn10)});
    const struct {
        const char* name;
        std::string copy;
        bool copies;
    } rows[] = {{"copy background on", R"(, "copybackground": true)", true}, {"copy background off", kNoCopy, false}, {"copy background left out", "", true}};
    for (const auto& row : rows) {
        auto scene = live(sceneJson(listOf({objects[0], objects[1], objects[2], placed(10, "behind", "50 25", "60 40", effected("invert"), row.copy), later})), groupFiles(), {}, kGroupAssets);
        if (!scene) return;
        const std::string name = std::string(row.name) + ": ";
        check(scene->renderer->notDrawn().empty(), (name + "all of it is drawn").c_str());
        const Frame frame = scene->at(0);
        checkPixel(frame, 56, 50, {0, 255, 255, 255}, name + "an attached picture has the effect");
        checkPixel(frame, 100, 44, {255, 0, 255, 255}, name + "an attached text has the effect");
        checkPixel(frame, 140, 50, kYellow, name + "attached particles have the effect");
        checkPixel(frame, 46, 20, kBlue, name + "of one that sticks out, the part inside has the effect");
        checkPixel(frame, 34, 20, kClear, name + "of one that sticks out, the part outside is cut off");
        checkPixel(frame, 68, 50, {255, 128, 0, 255}, name + "an unrelated layer listed after the composition layer lies over what is attached, unaffected");
        checkPixel(frame, 100, 56, {255, 0, 255, 255}, name + "an unrelated layer listed before the composition layer lies under what is attached");
        checkPixel(frame, 100, 62, row.copies ? Rgba{255, 127, 0, 255} : Rgba{0, 128, 255, 255}, name + (row.copies ? "a layer behind it has the effect" : "a layer behind it stays as it was"));
        checkPixel(frame, 100, 80, row.copies ? kBlack : kWhite, name + (row.copies ? "a white layer behind it has the effect" : "a white layer behind it stays as it was"));
        checkPixel(frame, 150, 20, row.copies ? Rgba{229, 204, 178, 255} : kClear, name + (row.copies ? "the ground behind it has the effect" : "the ground behind it stays as it was"));
        checkPixel(frame, 180, 20, kClear, name + "beside it nothing changes");
    }
}

// GOAL (P4.721): a composition layer's opacity, colour and blend mode act once on all that is attached to it, as on one picture, and a layer that shows its picture gets it with its opacity and colour.
// WHY-THIS-SHAPE: seen where two solid layers overlap: were the look given to each, the lower one would show through the upper. The same upper layer beside the overlap has to look alike.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupLook; backend/daemon/we_render/scene_renderer.cpp: fillUniforms() giving the opacity to each attached layer and not to the whole (k_each) -> "FAIL: half clear and tinted: where the two overlap, the upper one alone", and the same of the layer that shows its picture; the whole given neither opacity nor colour (k_plain) -> "a layer that shows its picture: the upper attached layer";
//       the result laid in without its blend mode (k_blend) -> "with a blend mode: where the two overlap ...".
void groupLook()
{
    {
        auto scene = live(sceneJson(listOf({placed(10, "behind", "30 25", "40 30", "", coloured("1 1 0.5", 0.5) + kNoCopy), placed(11, "painted", "-5 0", "20 10", "", coloured("1 0 0") + kIn10),
                                            placed(12, "white", "5 0", "20 10", "", kIn10), placed(3, "white", "75 25", "40 30", showing(10))})),
                          groupFiles(), {}, kGroupAssets);
        if (!scene) return;
        check(scene->renderer->notDrawn().empty(), "half clear and tinted: all of it is drawn");
        const Frame frame = scene->at(0);
        const std::string names[] = {"half clear and tinted: ", "a layer that shows its picture: "};
        for (const std::uint32_t part : {0u, 1u}) {
            checkPixel(frame, 40 + 90 * part, 50, {140, 26, 38, 255}, names[part] + "the lower attached layer");
            checkPixel(frame, 80 + 90 * part, 50, {140, 153, 102, 255}, names[part] + "the upper attached layer");
            checkPixel(frame, 60 + 90 * part, 50, {140, 153, 102, 255}, names[part] + "where the two overlap, the upper one alone");
            checkPixel(frame, 60 + 90 * part, 30, kClear, names[part] + "beside them nothing");
        }
    }
    auto scene = live(sceneJson(listOf({placed(1, "painted", "50 25", "100 50", "", coloured("0.5 1 0.5")), placed(10, "behind", "30 25", "40 30", "", R"(, "colorBlendMode": 2)" + kNoCopy), placed(11, "painted", "-5 0", "20 10", "", coloured("1 1 0") + kIn10),
                                        placed(12, "painted", "5 0", "20 10", "", coloured("0.5 0.5 0.5") + kIn10)})),
                      groupFiles(), {}, kGroupAssets);
    if (!scene) return;
    check(scene->renderer->notDrawn().empty(), "with a blend mode: all of it is drawn");
    const Frame frame = scene->at(0);
    checkPixel(frame, 40, 50, {128, 255, 0, 255}, "with a blend mode: the lower attached layer times what is behind");
    checkPixel(frame, 60, 50, {64, 128, 64, 255}, "with a blend mode: where the two overlap, the upper one alone times what is behind");
    checkPixel(frame, 60, 30, {128, 255, 128, 255}, "with a blend mode: beside them what is behind");
}

// GOAL (P4.722): with "Copy background" off, a glow on black leaves no square, a layer that blends with what is behind it no hole in an attached layer under it, and a soft edge no pixels of a foreign colour once an effect makes clear ones solid.
// WHY-THIS-SHAPE: under an effect that turns colours over, as one that keeps them hides a square that is solid in the ground's own colour. The hole is looked for in a grey layer near the ground's colour: a bright one is told by its change of colour alone. A pixel of a soft edge may lie anywhere between the ground and
//       the layer's colour, a tenth beyond at most, as eight bits hold no more of so faint a cover; the strongest has to be past half way, or an edge lost altogether would pass.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupEdges; backend/daemon/we_render/scene_renderer.cpp flatten(): an added layer taken to cover the group (e_black) -> "FAIL: the black around a glow leaves no square", one that mixes by its own shader (e_hole) -> "where it is clear, there is no hole in the one under it";
//       backend/daemon/we_render/shaders/gathered.frag: the change of colour not asked (e_glow) -> "a glow is added to the ground"; nothing left out for rounding (e_specks) -> "grey: a soft edge made solid has no foreign colour", too much of it (e_lost) -> "...: the strongest part of the edge has the layer's colour".
// COVERAGE-ASSERT: the pixels of the soft edges are counted.
void groupEdges()
{
    {
        auto scene = live(sceneJson(listOf({placed(10, "behind", "25 25", "40 40", effected("invert"), kNoCopy), placed(11, "spark", "0 10", "20 10", "", kIn10), placed(12, "painted", "0 -8", "20 10", "", coloured("0.5 0.5 0.5") + kIn10),
                                            placed(13, "mixes", "0 -8", "20 10", "", kIn10), placed(20, "behind", "75 25", "40 40", tinting("1 1 1"), kNoCopy), placed(21, "spark", "0 10", "20 10", "", R"(, "parent": 20)"),
                                            placed(22, "mixes", "0 -8", "20 10", "", R"(, "parent": 20)")})),
                          groupFiles(), {}, kGroupAssets);
        if (!scene) return;
        check(scene->renderer->notDrawn().empty(), "glow and blending: all of it is drawn");
        const Frame frame = scene->at(0);
        checkPixel(frame, 40, 30, kClear, "the black around a glow leaves no square");
        checkPixel(frame, 160, 30, {126, 151, 177, 255}, "a glow is added to the ground");
        checkPixel(frame, 40, 66, {191, 191, 191, 255}, "a layer that blends with an attached one under it is seen on that");
        checkPixel(frame, 60, 66, {127, 127, 127, 255}, "where it is clear, there is no hole in the one under it");
        checkPixel(frame, 140, 66, {13, 26, 38, 255}, "one that blends with the ground is seen on that");
        checkPixel(frame, 160, 66, kClear, "where that is clear, the ground stays");
    }
    int compared = 0;
    for (const auto& [name, color, full] : {std::tuple{"grey", "0.5 0.5 0.5", Rgba{128, 128, 128, 255}}, {"white", "1 1 1", kWhite}, {"purple", "1 0 1", Rgba{255, 0, 255, 255}}}) {
        auto scene = live(sceneJson(listOf({placed(10, "behind", "50 25", "80 40", effected("solid"), kNoCopy), placed(11, "steps", "0 0", "48 10", "", coloured(color) + kIn10)})), groupFiles(), {}, kGroupAssets);
        if (!scene) return;
        const Frame frame = scene->at(0);
        checkPixel(frame, 40, 20, kClear, std::string(name) + ": where nothing is attached the ground stays");
        const auto between = [](int got, int ground, int layer) { return got >= std::min(ground, layer) - 26 && got <= std::max(ground, layer) + 26; };
        std::string foreign;
        for (int i = 0; i < 12; ++i, ++compared) {
            const Rgba got = frame.at(std::uint32_t(56 + 8 * i), 50);
            if (!between(got.r, kClear.r, full.r) || !between(got.g, kClear.g, full.g) || !between(got.b, kClear.b, full.b)) foreign += std::format(" {} of 255 solid: {} {} {};", i + 1, got.r, got.g, got.b);
        }
        check(foreign.empty(), (std::string(name) + ": a soft edge made solid has no foreign colour").c_str());
        if (!foreign.empty()) std::fprintf(stderr, " %s\n", foreign.c_str());
        const Rgba last = frame.at(144, 50);
        check(last.r > (kClear.r + full.r) / 2, (std::string(name) + ": the strongest part of the edge has the layer's colour").c_str());
    }
    checkCount(compared, 36, "every part of the three soft edges was looked at");
}

// GOAL (P4.723): a layer attached to a composition layer that a layer drawn earlier shows the picture of is seen in its group all the same, with the group's effect; and so is one in a group that shows a picture drawn later.
// WHY-THIS-SHAPE: the attached layer has an effect of its own, without which its picture is not made ahead of its place; the reader shows red and the group turns that over, so neither can stand for the other.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupReadEarly; backend/daemon/we_render/scene_renderer.cpp: flatten() laying a layer in where its picture was made (r_turn) -> "FAIL: copy background on: the attached layer is seen in its group, with the group's effect"; layerPicture() refusing every layer in a group (r_refused) -> "... so is an attached layer that shows a picture drawn later".
void groupReadEarly()
{
    for (const auto& [name, copy] : {std::pair{"copy background on", std::string()}, {"copy background off", kNoCopy}}) {
        auto scene = live(sceneJson(listOf({placed(1, "white", "15 25", "20 20", showing(11)), placed(10, "behind", "65 25", "50 30", effected("invert"), copy), placed(11, "white", "-10 0", "20 20", tinting("1 0 0"), kIn10),
                                            placed(12, "painted", "12 0", "10 10", "", coloured("0 1 0") + kIn10), placed(13, "white", "12 -11", "10 6", showing(2), kIn10), placed(2, "white", "95 25", "8 8", tinting("0 0 1"))})),
                          groupFiles(), {}, kGroupAssets);
        if (!scene) return;
        const std::string when = std::string(name) + ": ";
        check(scene->renderer->notDrawn().empty(), (when + "all of it is drawn").c_str());
        const Frame frame = scene->at(0);
        checkPixel(frame, 30, 50, kRed, when + "the earlier layer shows the attached one's picture");
        checkPixel(frame, 110, 50, {0, 255, 255, 255}, when + "the attached layer is seen in its group, with the group's effect");
        checkPixel(frame, 154, 50, {255, 0, 255, 255}, when + "so is the one beside it");
        checkPixel(frame, 154, 72, kYellow, when + "so is an attached layer that shows a picture drawn later");
        checkPixel(frame, 190, 50, kBlue, when + "the layer drawn later is at its place");
    }
}

// GOAL (P4.724): while a setting has the effects of a composition layer, and of one in it, switched off, what is attached is drawn as it is, once, cut at the same rectangles; switched on again the picture is the one before, to the byte.
// WHY-THIS-SHAPE: half clear layers, as a solid one drawn twice looks like one; both stick out, one of the inner rectangle and one of the outer. The two effects change different colours, so one of them left on, or off, shows.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupSwitched; backend/daemon/we_render/scene_renderer.cpp: record() not cutting (s_uncut) -> "FAIL: copy background off, effects off: it is cut at the inner rectangle" and "... at the outer rectangle"; showGroup() showing the layers only where the canvas is made (s_gone) -> "... effects off: the layer in the inner one"; showNodes() keeping an effect off once it was (s_stays) -> "..., effects on again: the same picture as before".
void groupSwitched()
{
    const std::string by = R"(, "visible": {"user": "shown", "value": true})";
    const std::string outer = effected("tint", R"(, "passes": [{"constantshadervalues": {"tint": "1 1 0"}}])" + by), inner = effected("invert", by);
    for (const bool copies : {false, true}) {
        const std::string copy = copies ? "" : kNoCopy, name = copies ? "copy background on" : "copy background off";
        auto scene = live(sceneJson(listOf({placed(10, "behind", "50 25", "60 40", outer, copy), placed(20, "behind", "-5 0", "30 20", inner, copy + kIn10), placed(21, "painted", "-15 0", "20 10", "", coloured("1 0 0", 0.5) + R"(, "parent": 20)"),
                                            placed(11, "painted", "30 0", "20 10", "", coloured("1 1 1", 0.5) + kIn10)})),
                          groupFiles(), std::array{shown(true)}, kGroupAssets);
        if (!scene) return;
        check(scene->renderer->notDrawn().empty(), (name + ": all of it is drawn").c_str());
        std::vector<unsigned char> before;
        for (const int turn : {0, 1, 2}) {
            const bool on = turn != 1;
            scene->renderer->apply(std::array{shown(on)});
            const Frame frame = scene->at(0);
            const std::string when = name + (turn == 0 ? ", effects on: " : turn == 1 ? ", effects off: " : ", effects on again: ");
            checkPixel(frame, 70, 50, !on ? Rgba{140, 26, 38, 255} : copies ? Rgba{115, 229, 0, 255} : Rgba{13, 153, 38, 255}, when + "the layer in the inner one");
            checkPixel(frame, 50, 50, on && copies ? Rgba{26, 51, 0, 255} : kClear, when + "it is cut at the inner rectangle");
            checkPixel(frame, 150, 50, !on ? kHalfWhite : copies ? Rgba{140, 153, 0, 255} : Rgba{140, 153, 38, 255}, when + "the layer in the outer one");
            checkPixel(frame, 170, 50, kClear, when + "it is cut at the outer rectangle");
            if (turn == 0) before = frame.bgra;
            if (turn == 2) check(frame.bgra == before, (when + "the same picture as before").c_str());
        }
    }
}

// GOAL (P4.726): words and thin lines in a composition layer with only an opacity or a colour are as sharp on a screen of two pixels a unit as without it; under an effect that shrinks the picture, in a group enlarged three times, equal thin lines give an even glow wherever they stand.
// WHY-THIS-SHAPE: every pixel against the same scene with the look given to the words themselves: a canvas of one pixel a unit softens each edge, and a single pixel looked at may lie where it does not. Of the glow all the light around each line is added up, which spreads otherwise by where the line stands; the lines are
//       two thirds of a unit wide, on each of the four places the shrinking takes together, and lie far enough apart to be told from each other.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupSharp; backend/daemon/we_render/scene_renderer.cpp layerScales(): every group at its layer's own size (h_coarse) -> "FAIL: half clear: words and a thin line are as sharp in the group as without it" and the same tinted; every one as fine as the screen (h_fine) -> "thin lines under a shrinking blur: they glow alike wherever they stand".
// COVERAGE-ASSERT: the pixels that show words are counted.
void groupSharp()
{
    const auto on = [](const std::string& objects) { return live(sceneJson(objects), groupFiles(), {}, kGroupAssets, SceneRenderer::FirstTarget{200, 100, {}, {{200, 100}}}); };
    for (const auto& [name, look] : {std::pair{"half clear", coloured("1 1 1", 0.5)}, {"tinted", coloured("1 0.4 0.4")}}) {
        const auto drawnWith = [&](const std::string& group, const std::string& each, const std::string& middle, const std::string& line) {
            const auto words = R"({"id": 2, "text": "1AB1 2A1B", "font": "fonts/block.ttf", "pointsize": 0.84, "origin": ")" + middle + R"( 0")" + each + "}";
            auto scene = on((group.empty() ? "" : group + ", ") + listOf({words, placed(3, "painted", line, "0.5 20", "", each)}));
            return scene ? std::optional(asOnScreen(*scene)) : std::nullopt;
        };
        const auto apart = drawnWith("", look, "50 25", "20.25 25"), grouped = drawnWith(placed(10, "behind", "50 25", "80 40", "", look + kNoCopy), kIn10, "0 0", "-29.75 0");
        if (!apart || !grouped) return;
        int words = 0, off = 0, most = 0;
        for (std::uint32_t y = 0; y < 100; ++y) {
            for (std::uint32_t x = 0; x < 200; ++x) {
                const Rgba a = apart->at(x, y), b = grouped->at(x, y);
                words += !near(a, kClear, 20);
                off += !near(a, b, 8);
                most = std::max({most, std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)});
            }
        }
        std::printf("we_render_test: groupSharp: %s: %d pixels show words or the line, %d differ, by %d at most\n", name, words, off, most);
        check(words > 300, (std::string(name) + ": the words and the line are drawn").c_str());
        check(off == 0, (std::string(name) + ": words and a thin line are as sharp in the group as without it").c_str());
    }

    // At 4 and 21 units from the left in the upper row, 6 and 23 in the lower: the first to the fourth place of the four.
    std::string lines;
    const int places[] = {4, 21, 6, 23};
    for (int i = 0; i < 4; ++i) lines += ", " + placed(11 + i, "white", std::format("{} {}", places[i] + 1.0 / 3 - 16, i < 2 ? 6 : -6), "0.66667 4", "", kIn10);
    auto scene = on(placed(10, "behind", "50 25", "32 16", effected("shrink"), R"(, "scale": "3 3 1")") + lines);
    if (!scene) return;
    check(scene->renderer->notDrawn().empty(), "thin lines under a shrinking blur: all of it is drawn");
    const Frame frame = asOnScreen(*scene);
    std::array<double, 4> light{};
    for (std::uint32_t y = 4; y < 96; ++y) {
        for (std::uint32_t x = 6; x < 194; ++x) light[(y < 50 ? 0 : 2) + (x < 100 ? 0 : 1)] += std::max(0, int(frame.at(x, y).r) - kClear.r);
    }
    std::printf("we_render_test: groupSharp: the light of the four lines: %.0f %.0f %.0f %.0f\n", light[0], light[1], light[2], light[3]);
    const auto [least, most] = std::ranges::minmax(light);
    check(least > 10000, "thin lines under a shrinking blur: each glows");
    check(most < 1.25 * least, "thin lines under a shrinking blur: they glow alike wherever they stand");
}

// GOAL (P4.727): a composition layer with nothing attached shows its colour and its blend mode on what is behind it, inside its rectangle.
// WHY-THIS-SHAPE: over the ground and over a white layer, as white alone looks the same multiplied by itself. Outside, and in the scene without them, the ground's own colours.
// CONTROL: control_batch.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase groupAlone; backend/daemon/we_render/scene_renderer.cpp layer(): showsAlone for a blend mode only (a_colour) -> "FAIL: a colour alone, over white", for a colour only (a_blend) -> "a blend mode alone, over the ground".
void groupAlone()
{
    const std::string band = placed(1, "white", "50 35", "100 20");
    const std::string both = listOf({placed(10, "behind", "20 25", "30 40", "", coloured("1 0.5 0")), placed(20, "behind", "60 25", "30 40", "", R"(, "colorBlendMode": 2)")});
    for (const bool there : {true, false}) {
        auto scene = live(sceneJson(there ? listOf({band, both}) : band), groupFiles(), {}, kGroupAssets);
        if (!scene) return;
        const Frame frame = scene->at(0);
        const std::string when = there ? "" : "without the layers: ";
        checkPixel(frame, 40, 30, there ? Rgba{255, 128, 0, 255} : kWhite, when + "a colour alone, over white");
        checkPixel(frame, 40, 80, there ? Rgba{26, 26, 0, 255} : kClear, when + "a colour alone, over the ground");
        checkPixel(frame, 120, 80, there ? Rgba{3, 10, 23, 255} : kClear, when + "a blend mode alone, over the ground");
        checkPixel(frame, 80, 80, kClear, when + "between the two the ground stays");
        checkPixel(frame, 180, 80, kClear, when + "beside them the ground stays");
    }
}

// GOAL (P4.670): a video whose file says it is forty times as long as it is, or less than a third, still moves twelve seconds on, and no frame takes long.
// WHY-THIS-SHAPE: how it moves on is not stated here, only that new pictures go on coming: the frames come about ten times as fast as they would, so a file opened again stands for some of them. Five seconds for one frame is no measure of speed but of a wait that does not end.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase videoLengths, backend/daemon/we_render/scene_video.cpp: an end before the one the file states taken for a failure -> "40 times as long: it goes on playing"; a picture after it likewise -> "0.3 times as long: it goes on playing"; one wait of six seconds -> "0.3 times as long: no frame waits ...".
void videoLengths()
{
    for (const double times : {40.0, 0.3}) {
        const std::string name = std::format("a video that says it is {} times as long: ", times);
        const auto scene = film(filmLayer(1, "film", "25 25", "40 40"), filmFiles({"film"}, filmSaying(times)));
        if (!scene) return;
        double longest = 0;
        std::set<int> late;
        std::string shown;
        for (int i = 0; i < 120; ++i) {
            const auto begun = std::chrono::steady_clock::now();
            const int number = numberOf(scene->step(0.05 + i * 0.1), kFilmGrey);
            longest = std::max(longest, std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count());
            if (i >= 80) late.insert(number);
            shown += std::format(" {}", number);
            // A tenth of what there is between two, for the thread that decodes.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::printf("we_render_test: videoLengths: %slongest frame %.3f s; pictures%s\n", name.c_str(), longest, shown.c_str());
        check(late.size() >= 5, (name + "it goes on playing").c_str());
        check(longest < 5, (name + "no frame waits for it without a bound").c_str());
    }
}

// A stock effect, the folder `name`, with what it is made of, from the install, for the phase `phase`.
std::optional<Files> stockEffect(const char* name, const char* phase)
{
    const auto library = realLibrary(phase);
    if (!library) return std::nullopt;
    Files out;
    // Each from the folder it is named from: a scene's package has an effect's materials and shaders beside its own.
    const auto take = [&](const fs::path& path, const fs::path& from) { out.emplace_back(fs::relative(path, from).string(), wholeFile(path)); };
    const fs::path effect = library->assets / "effects" / name;
    std::error_code ec;
    if (!fs::exists(effect / "effect.json", ec)) {
        wallpaperx::testing::notVerified(phase, std::string("the installed Wallpaper Engine has no effect ") + name);
        return std::nullopt;
    }
    for (const auto& entry : fs::recursive_directory_iterator(effect, ec)) {
        if (!entry.is_regular_file() || entry.path().string().contains("/preview/")) continue;
        take(entry.path(), entry.path().filename() == "effect.json" ? library->assets : effect);
    }
    for (const auto& entry : fs::directory_iterator(library->assets / "shaders", ec)) {
        if (entry.path().extension() == ".h" || entry.path().stem() == "genericimage2") take(entry.path(), library->assets);
    }
    return out;
}

// A layer with the stock Cursor Ripple and a picture that shades from left to right and from top to bottom, so that wherever it is pushed about shows; from 20 to 140 across and 20 to 80 down; frames 60 a second and only where the scene asks, as the daemon draws them.
struct Rippling {
    std::unique_ptr<Live> scene;
    double seconds = 0;
    std::uint64_t drawn = 0;
    Frame last;

    void draw(double at)
    {
        last = scene->at(seconds = at);
        drawn = scene->renderer->pointerRevision();
    }
    bool due() const
    {
        const auto next = scene->renderer->nextChange();
        return drawn != scene->renderer->pointerRevision() || (next && *next <= seconds);
    }
    // The next of 60 a second.
    void frame()
    {
        seconds += 1.0 / 60;
        scene->renderer->setTime(seconds);
        if (due()) draw(seconds);
    }
    void point(const Pointer& to)
    {
        const Pointer trail[]{to};
        scene->renderer->point(trail, 200, 100, seconds);
    }
    // From 40 to 90 across, in six frames.
    void stroke()
    {
        for (int i = 0; i <= 6; ++i) {
            point(PointerOver{0.2 + i * 0.25 / 6, 0.5, false});
            frame();
        }
    }
    // Until it asks for no more; false after a minute of its time.
    bool rests()
    {
        for (int i = 0, quiet = 0; i < 3600; ++i) {
            frame();
            quiet = due() ? 0 : quiet + 1;
            if (quiet > 30) return true;
        }
        return false;
    }
};
std::optional<Rippling> rippling(const Files& assets)
{
    Files files;
    std::vector<Rgba> shades;
    for (int y = 0; y < 128; ++y) for (int x = 0; x < 256; ++x) shades.push_back({std::uint8_t(x), std::uint8_t(2 * y), 0, 255});
    addLayerKind(files, "shades", R"("shader": "plain", "blending": "translucent", "textures": ["shades"])");
    files.emplace_back("materials/shades.tex", pictureIn(2, 256, 128, 256, 128, shades));
    Rippling out;
    out.scene = live(sceneJson(R"({"id": 1, "image": "models/shades.json", "origin": "40 25 0", "size": "60 30")" + withEffects(effected("cursorripple")) + "}"), files, {}, assets);
    if (!out.scene) return std::nullopt;
    const bool there = out.scene->renderer->effectsDrawn() == 1 && effectsNotDrawn(*out.scene->renderer) == 0;
    check(there, "the stock Cursor Ripple is drawn");
    if (!there) {
        std::fprintf(stderr, "  %s", listText(out.scene->renderer->notDrawn()).c_str());
        return std::nullopt;
    }
    out.draw(0);
    return out;
}
// How much two frames differ from `left` to `right` across.
long apart(const Frame& a, const Frame& b, std::uint32_t left, std::uint32_t right)
{
    long out = 0;
    for (std::size_t i = 0; i < a.bgra.size(); ++i) {
        const std::size_t x = i / 4 % a.width;
        if (x >= left && x < right) out += std::abs(int(a.bgra[i]) - int(b.bgra[i]));
    }
    return out;
}

// GOAL (P4.672): with the stock Cursor Ripple, the pointer drawn across a layer changes its picture there, and nothing 35 pixels from it that soon. With the pointer still, a press changes it as a click does, once: holding the button adds nothing, and the scene comes to rest while it is held.
// GOAL (P4.673): once the pointer stops, the picture comes back to the very one before and then no more frames are asked for; a new move wakes it, and so does another placement.
// GOAL (P4.674): a scene that stood for five minutes in the middle of a ripple goes on as after a tenth of a second, and a pointer that comes back elsewhere after such a time leaves no ripple on its way.
// WHY-THIS-SHAPE: the effect is the installed one, as only that tells whether what it reads is given as it expects. "Does not jump" is held against a twin of the same strokes: against the frame before, a ripple cut dead by a long step passes as a small change. So is "adds nothing": a press held is drawn beside one let go in the next frame, and every frame of the two is to be the same; that the held one is still there after some frames is no answer, as the push of the press itself is.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, --phase cursorRipple, backend/daemon/we_render/scene_renderer.cpp: the pointer never moving -> "the pointer drawn across a layer changes ..."; its last place always another -> "the pointer changes nothing far from it"; g_PointerState's third number always 0 -> "a press of a still pointer changes the picture", or 1 while held ->
//       "holding the button adds nothing to a press"; a held button owing a frame -> "with the button held, no more frames ..."; resting() never -> "after the pointer stops, no more frames ...", or always -> "... the picture is the very one before"; no report after the first seven -> "a new move wakes ..."; place()
//       counting no change -> "another placement wakes ..."; a pointer that comes in taken to have crossed the screen -> "a pointer back elsewhere after minutes ..."; a step as long as the pause -> "after minutes of standing ...".
void cursorRipple()
{
    const auto assets = stockEffect("cursorripple", "cursorRipple");
    if (!assets) return;
    long moved = 0;
    {
        auto plain = rippling(*assets);
        if (!plain) return;
        check(plain->rests(), "a layer no pointer came to asks for no more frames");
        const Frame before = plain->last;
        plain->stroke();
        const Frame rippled = plain->last;
        moved = apart(before, rippled, 20, 110);
        const long far = apart(before, rippled, 125, 200) + apart(before, rippled, 0, 20);
        std::printf("we_render_test: cursorRipple: a stroke changes %ld near it and %ld far from it\n", moved, far);
        check(moved > 200, "the pointer drawn across a layer changes its picture there");
        checkCount(far, 0, "the pointer changes nothing far from it");
        const double stopped = plain->seconds;
        const bool rests = plain->rests();
        check(rests, "after the pointer stops, no more frames are asked for");
        std::printf("we_render_test: cursorRipple: at rest within %.2f s\n", plain->seconds - stopped);
        check(rests && plain->last.bgra == before.bgra, "after the pointer stops, the picture is the very one before");
        if (!rests) return;

        plain->stroke();
        check(apart(before, plain->last, 20, 110) > 200, "a new move wakes a layer at rest");
        check(plain->rests() && plain->last.bgra == before.bgra, "it comes to rest again");

        plain->point(std::nullopt);
        plain->scene->renderer->pointerStood();
        plain->seconds += 300;
        plain->point(PointerOver{0.6, 0.5, false});
        plain->draw(plain->seconds);
        check(plain->last.bgra == before.bgra, "a pointer back elsewhere after minutes leaves no ripple on its way");
        check(plain->rests(), "it asks for no more frames after that");

        plain->scene->renderer->place(Placement{.mode = PositionMode::Centre});
        check(plain->due(), "another placement wakes a layer at rest");
        plain->draw(plain->seconds);
        check(plain->rests(), "after another placement it comes to rest again");
    }
    {
        // The frames after the press, 60 a second, let go in the next one or held.
        std::array<std::vector<Frame>, 2> pressed;
        for (const bool held : {false, true}) {
            auto one = rippling(*assets);
            if (!one) return;
            one->point(PointerOver{0.4, 0.5, false});
            if (!one->rests()) return check(false, "a pointer that only came leaves the layer at rest");
            const Frame before = one->last;
            for (int i = 0; i < 20; ++i) {
                if (i < 2) one->point(PointerOver{0.4, 0.5, held || i == 0});
                one->frame();
                pressed[held].push_back(one->last);
            }
            if (!held) {
                long pushed = 0;
                std::string each;
                for (const Frame& frame : pressed[held]) {
                    const long changed = apart(before, frame, 20, 140);
                    pushed = std::max(pushed, changed);
                    each += std::format(" {}", changed);
                }
                std::printf("we_render_test: cursorRipple: frame by frame a click changes%s\n", each.c_str());
                check(pushed > 100, "a press of a still pointer changes the picture");
                continue;
            }
            const double since = one->seconds;
            const bool rests = one->rests();
            check(rests, "with the button held, no more frames are asked for in the end");
            std::printf("we_render_test: cursorRipple: at rest %.2f s into the hold\n", one->seconds - since);
            check(rests && one->last.bgra == before.bgra, "at rest with the button held, the picture is the very one before");
        }
        std::size_t differ = 0;
        for (std::size_t i = 0; i < pressed[0].size(); ++i) differ += pressed[0][i].bgra != pressed[1][i].bgra ? 1 : 0;
        check(differ == 0, "holding the button adds nothing to a press");
        if (differ != 0) std::fprintf(stderr, "  %zu of %zu frames differ from a click's\n", differ, pressed[0].size());
    }
    std::array<Frame, 2> after;
    for (const bool paused : {false, true}) {
        auto twin = rippling(*assets);
        if (!twin) return;
        const Frame before = twin->last;
        twin->stroke();
        for (int i = 0; i < 6; ++i) twin->frame();
        twin->draw(twin->seconds + (paused ? 300 : 0.1));
        after[paused] = twin->last;
        if (!paused) check(apart(before, twin->last, 20, 140) > 200, "a ripple is still under way when the scene stands");
    }
    check(after[0].bgra == after[1].bgra, "after minutes of standing a ripple goes on as after a tenth of a second");
    if (after[0].bgra != after[1].bgra) std::fprintf(stderr, "  %ld apart\n", apart(after[0], after[1], 0, 200));
}

// GOAL (P4.678): on a screen half the scene's size, the stock blur at its least strength draws a thin slanted line whole: its light does not come and go along it.
// WHY-THIS-SHAPE: read off the picture and not off the canvases' sizes, as it is dots that were seen. In each row what is lighter than the ground is added up across the line, which a blur of any width leaves the same, so only a line that is missing in places comes and goes. The same line at the scene's own size is held to the same bound, which says that the bound is one Wallpaper Engine's blur keeps.
// CONTROL: control_batch.sh 2026-12-26 (T78a), each red on its own line and restored green, Lavapipe, we_render_cursor_ripple --phase blurredLine, backend/daemon/we_render/scene_renderer.cpp canvasExtent(): the quarter canvases made smaller with the screen as the larger ones are -> "at half the scene's size: it is whole and not dotted".
void blurredLine()
{
    const auto assets = stockEffect("blur", "blurredLine");
    if (!assets) return;
    constexpr int kWidth = 800, kHeight = 400;
    // Down the picture, 0.31 across for each row, three pixels wide.
    const auto lineAt = [](double y) { return 330 + 0.31 * y; };
    std::vector<Rgba> pixels;
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            const bool on = x >= int(lineAt(y)) && x < int(lineAt(y)) + 3;
            const std::uint8_t v = on ? 255 : 20;
            pixels.push_back({v, v, v, 255});
        }
    }
    Files files;
    addLayerKind(files, "line", R"("shader": "plain", "blending": "translucent", "textures": ["line"])");
    files.emplace_back("materials/line.tex", pictureIn(2, kWidth, kHeight, kWidth, kHeight, pixels));
    const std::string weakest = R"({"constantshadervalues": {"scale": "0.01 0.01"})";
    const std::string passes = R"(, "passes": [{}, )" + weakest + "}, " + weakest + R"(, "combos": {"VERTICAL": 1}}, {}])";
    const std::string scene = sceneJson(R"({"id": 1, "image": "models/line.json", "origin": "50 25 0", "size": "800 400", "scale": "0.125 0.125 1")" + withEffects(effected("blur", passes)) + "}");
    for (const std::uint32_t part : {1u, 2u}) {
        const std::uint32_t width = kWidth / part, height = kHeight / part;
        const auto on = live(scene, files, {}, *assets, std::nullopt, width, height);
        if (!on) return;
        if (on->renderer->effectsDrawn() != 1 || effectsNotDrawn(*on->renderer) != 0) {
            check(false, "the stock blur is drawn");
            std::fprintf(stderr, "  %s", listText(on->renderer->notDrawn()).c_str());
            return;
        }
        // As the daemon draws a screen, its canvases made for it.
        on->renderer->place(Placement{});
        on->renderer->prepare(width, height, CanvasShortfall::Throw);
        const SceneRenderer::View view = on->renderer->viewFor(width, height, Placement{});
        on->renderer->keep(std::span(&view, 1));
        const Frame frame = on->at(0);
        double least = 1e9, most = 0, sum = 0;
        int rows = 0;
        for (std::uint32_t y = height / 10; y < height * 9 / 10; ++y, ++rows) {
            const int middle = int(lineAt(y * part) / part);
            double light = 0;
            for (int x = middle - 30; x < middle + 30; ++x) light += std::max(0, int(frame.bgra[(std::size_t(y) * width + x) * 4 + 1]) - 20);
            least = std::min(least, light), most = std::max(most, light), sum += light;
        }
        const double mean = sum / rows;
        std::printf("we_render_test: blurredLine: at %ux%u the light along the line is %.0f to %.0f, %.0f on average, in %d rows\n", width, height, least, most, mean, rows);
        const std::string name = part == 1 ? "a thin line under the stock blur, at the scene's own size: " : "a thin line under the stock blur, at half the scene's size: ";
        check(mean > 100, (name + "it is drawn").c_str());
        check(least > 0.6 * mean && most < 1.4 * mean, (name + "it is whole and not dotted").c_str());
    }
}

struct Grid {
    int width = 0;
    int height = 0;
    std::vector<float> lum;
};

constexpr int kGridWidth = 64;

// The light of a picture summed from its top left corner, so that any part of it gives its grid at once.
class LightSums {
public:
    // `pixels` RGBA (alpha laid over black) or, with `bgra`, the renderer's opaque BGRA; rows top first.
    LightSums(const unsigned char* pixels, int width, int height, bool bgra)
        : m_stride(std::size_t(width) + 1), m_sums(m_stride * (std::size_t(height) + 1), 0.0)
    {
        const unsigned char* p = pixels;
        for (int y = 1; y <= height; ++y) {
            const double* above = m_sums.data() + std::size_t(y - 1) * m_stride;
            double* here = m_sums.data() + std::size_t(y) * m_stride;
            double row = 0;
            for (int x = 1; x <= width; ++x, p += 4) {
                const int r = bgra ? p[2] : p[0], b = bgra ? p[0] : p[2];
                const double a = bgra ? 1.0 : p[3] / 255.0;
                row += a * (0.299 * r + 0.587 * p[1] + 0.114 * b);
                here[x] = above[x] + row;
            }
        }
    }
    // Of the part of `w` by `h` pixels whose top left corner is at `left`, `top`.
    Grid grid(int left, int top, int w, int h, int gridHeight) const
    {
        Grid grid{kGridWidth, gridHeight, {}};
        grid.lum.reserve(std::size_t(kGridWidth) * gridHeight);
        for (int gy = 0; gy < gridHeight; ++gy) {
            const int y0 = gy * h / gridHeight, y1 = std::max(y0 + 1, (gy + 1) * h / gridHeight);
            const double* above = m_sums.data() + std::size_t(top + y0) * m_stride + left;
            const double* below = m_sums.data() + std::size_t(top + y1) * m_stride + left;
            for (int gx = 0; gx < kGridWidth; ++gx) {
                const int x0 = gx * w / kGridWidth, x1 = std::max(x0 + 1, (gx + 1) * w / kGridWidth);
                grid.lum.push_back(float((below[x1] - below[x0] - above[x1] + above[x0]) / double((y1 - y0) * (x1 - x0))));
            }
        }
        return grid;
    }

private:
    std::size_t m_stride;
    std::vector<double> m_sums;
};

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
            preview.frames.push_back(LightSums(pixels.get() + frame * std::size_t(w) * h * 4, w, h, false).grid(0, 0, w, h, gridHeight));
        }
        return preview;
    }
    return std::nullopt;
}

// The scene times drawn: a GIF's start is unknown, so every one is tried against every frame.
constexpr std::array kPreviewTimes{0.0, 1.0, 2.37, 4.0, 6.5};
constexpr int kMaxRenderSide = 1024;
// The asserted bound, on mean absolute luminance difference (0..255) over the grid. It catches a picture
// grossly wrong (upside down, layers missing), not a subtly wrong effect: the 35 graded scenes of this
// library measure 0.8 to 23.0 (2026-12-26).
constexpr double kStillThreshold = 60.0;
// The fully supported scenes with a still preview this library held on 2026-12-22, three of them for their particles being drawn.
constexpr int kStillFloor = 13;

// The part of a drawing a preview is compared with, in its pixels.
struct Part {
    int left = 0, top = 0, width = 0, height = 0;
};

// The closest pair of a drawn part and a preview frame found so far.
struct Match {
    double mad = 1e9;
    int frame = 0;
    double seconds = 0;
    Part part;
    Grid ours;
    Grid theirs;

    void compare(const LightSums& light, const Part& at, const Preview& preview, double when)
    {
        const Grid grid = light.grid(at.left, at.top, at.width, at.height, preview.frames[0].height);
        for (std::size_t f = 0; f < preview.frames.size(); ++f) {
            const double diff = meanAbsDiff(grid, preview.frames[f]);
            if (diff < mad) mad = diff, frame = int(f), seconds = when, part = at, ours = grid, theirs = preview.frames[f];
        }
    }
};

// A part other than the middle counts only where it is plainly the preview's picture: the least
// correlation, and about the smallest part looked for, of the largest of the preview's shape.
constexpr double kSamePicture = 0.8;
constexpr double kSmallestPart = 0.6;

struct PreviewRow {
    std::string id;
    bool animated = false;
    std::string partly;
    std::uint32_t width = 0, height = 0; // of the drawing, the scene whole
    double largest = 0;                  // the width of the largest part of the preview's shape
    Match middle;
    Match elsewhere;
    double flippedMad = 0;

    bool moved() const { return elsewhere.mad < middle.mad && correlation(elsewhere.ours, elsewhere.theirs) >= kSamePicture; }
    const Match& match() const { return moved() ? elsewhere : middle; }
};

// The frame closest to the preview as it was drawn, a PPM, to look at beside the preview.
void writeOurs(const fs::path& dir, const std::string& id, const std::vector<unsigned char>& bgra, std::uint32_t w, std::uint32_t h)
{
    std::ofstream out(dir / (id + "_ours.ppm"), std::ios::binary);
    out << "P6\n" << w << ' ' << h << "\n255\n";
    std::string rgb;
    rgb.reserve(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < std::size_t(w) * h * 4; i += 4) rgb.append({char(bgra[i + 2]), char(bgra[i + 1]), char(bgra[i])});
    out << rgb;
}

// Writes |ours - theirs| x2, four times the grid's size, as a PGM: a derived picture, not the preview.
void writeDiff(const fs::path& dir, const PreviewRow& row)
{
    const Grid &ours = row.match().ours, &theirs = row.match().theirs;
    const int scale = 4, w = ours.width * scale, h = ours.height * scale;
    std::ofstream out(dir / (row.id + "_diff.pgm"), std::ios::binary);
    out << "P5\n" << w << ' ' << h << "\n255\n";
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = std::size_t(y / scale) * ours.width + std::size_t(x / scale);
            out.put(char(std::min(255.0, 2.0 * std::abs(double(ours.lum[i]) - theirs.lum[i]))));
        }
    }
    if (!out) std::fprintf(stderr, "  the diff picture for %s could not be written to %s\n", row.id.c_str(), dir.c_str());
}

// GOAL: P4.273-P4.276 -- each of the user's scenes with a Wallpaper Engine preview is drawn whole and the
//       part of it the preview shows is scored against it; a fully supported scene with a still preview
//       comes within the bound of Wallpaper Engine's own picture of it.
void previewComparison()
{
    const auto library = realLibrary("the preview comparison");
    if (!library) return;
    Gpu* g = gpu();
    if (g == nullptr) return;
    const char* diffs = std::getenv("WALLPAPERX_TEST_PREVIEW_DIFFS");
    if (diffs != nullptr && *diffs != '\0') {
        std::error_code ec;
        fs::create_directories(diffs, ec);
    }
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
            // The scene whole, as large as covers the preview's shape: one side of it may be longer.
            const double wide = double(renderer.canvasWidth()) / renderer.canvasHeight();
            row.width = std::max(rw, std::uint32_t(std::lround(rh * wide)));
            row.height = std::max(rh, std::uint32_t(std::lround(rw / wide)));
            row.largest = rw;
            const int playX = int(row.width - rw), playY = int(row.height - rh);
            const int cell = std::max(2, int(rw) / kGridWidth);
            std::optional<LightSums> closest;
            for (const double seconds : kPreviewTimes) {
                if (seconds > 0 && !moves) break;
                renderer.setTime(seconds);
                const auto pixels = wallpaperx::testing::renderReference(g->device, g->targets, renderer, 0, row.width, row.height);
                g->targets.destroy(0);
                if (pixels.size() != std::size_t(row.width) * row.height * 4) throw std::runtime_error("the read-back frame is the wrong size");
                LightSums light(pixels.data(), int(row.width), int(row.height), true);
                const double best = std::min(row.middle.mad, row.elsewhere.mad);
                row.middle.compare(light, {playX / 2, playY / 2, int(rw), int(rh)}, seen, seconds);
                for (int at = 0; at <= playX + playY; at += cell / 2) {
                    row.elsewhere.compare(light, {std::min(at, playX), std::min(at, playY), int(rw), int(rh)}, seen, seconds);
                }
                if (std::min(row.middle.mad, row.elsewhere.mad) >= best) continue;
                if (diffs != nullptr && *diffs != '\0') writeOurs(diffs, row.id, pixels, row.width, row.height);
                closest = std::move(light);
            }
            // Smaller parts at the closest time, for a still preview the largest do not match: first two cells
            // and a twentieth of the size apart, then finer around the closest.
            const bool plain = row.animated || row.moved() || correlation(row.middle.ours, row.middle.theirs) >= kSamePicture;
            const double when = (row.elsewhere.mad < row.middle.mad ? row.elsewhere : row.middle).seconds;
            const auto tryPart = [&](int x, int y, double size) {
                const int w = int(std::lround(rw * size)), h = int(std::lround(rh * size));
                if (size > 1 || x < 0 || y < 0 || x + w > int(row.width) || y + h > int(row.height)) return;
                row.elsewhere.compare(*closest, {x, y, w, h}, seen, when);
            };
            for (int twentieths = 19; closest && !plain && twentieths >= kSmallestPart * 20; --twentieths) {
                for (int y = 0; y < int(row.height); y += 2 * cell) {
                    for (int x = 0; x < int(row.width); x += 2 * cell) tryPart(x, y, twentieths / 20.0);
                }
            }
            const Part around = row.elsewhere.part;
            for (int by = -2; closest && !plain && by <= 2; ++by) {
                for (int y = -4; y <= 4; ++y) {
                    for (int x = -4; x <= 4; ++x) tryPart(around.left + x * cell / 2, around.top + y * cell / 2, double(around.width) / rw + by / 80.0);
                }
            }
        } catch (const std::exception& e) {
            ++notDrawn;
            std::fprintf(stderr, "  %s: not drawn for the comparison: %s\n", row.id.c_str(), e.what());
            if (g->targets.has(0)) g->targets.destroy(0);
            continue;
        }
        row.flippedMad = meanAbsDiff(upsideDown(row.match().ours), row.match().theirs);
        rows.push_back(std::move(row));
    }
    if (walkEc) {
        harnessFailure("could not list " + library->workshop.string() + " to its end: " + walkEc.message());
        return;
    }
    std::ranges::sort(rows, {}, [](const PreviewRow& r) { return r.match().mad; });
    std::printf("we_render_test: previews: rank, item, preview, difference (0-255, lower is closer), correlation, those of the middle "
                "and of the closest part, that part's size and corner, "
                "upside-down difference, best GIF frame / scene second, support\n");
    int stillAsserted = 0, stillOver = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const PreviewRow& r = rows[i];
        const Match &m = r.match(), &e = r.elsewhere;
        const bool asserted = !r.animated && r.partly.empty();
        stillAsserted += asserted;
        stillOver += asserted && m.mad > kStillThreshold;
        std::printf("we_render_test: previews: %2zu %-11s %-5s %6.1f %5.2f | middle %5.1f %5.2f | part %5.1f %5.2f %3.0f%% %+5d%+5d of %4ux%-4u%s | %6.1f %3d/%4.2f s %s%s\n",
                    i + 1, r.id.c_str(), r.animated ? "gif" : "still", m.mad, correlation(m.ours, m.theirs), r.middle.mad,
                    correlation(r.middle.ours, r.middle.theirs), e.mad, correlation(e.ours, e.theirs), 100 * e.part.width / r.largest,
                    e.part.left, e.part.top, r.width, r.height, r.moved() ? " taken" : "", r.flippedMad, m.frame, m.seconds,
                    asserted ? "fully supported, graded" : r.partly.empty() ? "fully supported" : "partly supported",
                    asserted && m.mad > kStillThreshold ? "  <-- over the bound" : "");
        if (i + 10 >= rows.size() && !r.partly.empty()) std::printf("we_render_test: previews:      %s\n", r.partly.c_str());
    }
    std::printf("we_render_test: previews: %d scenes with a preview, %zu compared, %d previews not decoded, %d scenes not "
                "opened, %d not drawn; %d graded against the bound %.0f, %d over it\n",
                withPreview, rows.size(), undecoded, notOpened, notDrawn, stillAsserted, kStillThreshold, stillOver);
    std::fflush(stdout);
    if (diffs != nullptr && *diffs != '\0') {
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
    //       The part compared: authors cut their previews where they like, so the middle alone puts a
    //       scene drawn right over the bound (Workshop 1705988015: 93.5, and 5.4 for the part 82% as large
    //       at its right end). A part elsewhere, or for a still preview a smaller one, counts only where its
    //       correlation with the preview is kSamePicture: the closest of thousands of parts would otherwise
    //       bring a wrong picture under the bound. A scene without such a part is graded by its middle.
    //       Not caught: a scene drawn moved, or too small down to kSmallestPart, with what the preview
    //       shows still in the picture; placement() and alignments() check pixels at known places.
    // CONTROL (control_batch.sh, --phase previewComparison, T82e, each restored green): the first two breaks
    //       below in backend/daemon/we_render/scene_renderer.cpp again -> 12 of 35 over the bound upside
    //       down (61.2 to 115.6), 29 of 35 additive (83.9 to 223.8); test side, each scene compared with the
    //       preview of the one before it -> 21 of 28 over it (62.7 to 163.1), 15 of which had a part under
    //       it that kSamePicture refused.
    // CONTROL (control_batch.sh, --phase previewComparison, T36b, each restored green):
    //       backend/daemon/we_render/scene_renderer.cpp, the final viewport made negative-height (the
    //       picture upside down) -> 2 of 8 over the bound (64.3, 79.6); the colour attachment's dstColorBlendFactor ONE
    //       for every blend (translucent drawn additive) -> 5 of 8 over it (129.5 to 169.6).
    // COVERAGE-ASSERT: at least kStillFloor scenes graded, so a rule that quietly sends them all to the
    //       "partly supported" or "not drawn" rows fails instead of passing on none. CONTROL (control_run.sh,
    //       T36b): backend/daemon/we_compat/scene.cpp partlySupported() returning a sentence always -> "0
    //       graded" and "FAIL: at least the 8 fully supported scenes ... are graded"; restored green. CONTROL (control_batch.sh,
    //       2026-12-22, T70e, restored green): backend/daemon/we_render/scene_renderer.cpp particleLayer() listing every particle layer
    //       as not drawn (v_none) -> "10 graded" and "FAIL: at least the 13 fully supported scenes ...".
    check(stillOver == 0, "every fully supported scene with a still preview comes within the bound of Wallpaper Engine's picture");
    check(stillAsserted >= kStillFloor, std::format("at least the {} fully supported scenes with a still preview are graded", kStillFloor).c_str());
}

// The scene's record() inside one pipeline statistics query, while the entry points at the end of this
// file count what it records. The hand-over barriers around it are outside both.
class CountedScene final : public wallpaperx::IRenderer {
public:
    CountedScene(SceneRenderer& scene, VkQueryPool pool) : m_scene(scene), m_pool(pool) {}
    VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override
    {
        struct Counting {
            Counting() { g_work.counting = true; }
            ~Counting() { g_work.counting = false; }
        };
        vkCmdResetQueryPool(cmd, m_pool, 0, 1);
        vkCmdBeginQuery(cmd, m_pool, 0, 0);
        const VkImageLayout layout = [&] {
            const Counting counting;
            return m_scene.record(cmd, target);
        }();
        vkCmdEndQuery(cmd, m_pool, 0);
        return layout;
    }
    void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override { m_scene.submit(device, recordBatch); }

private:
    SceneRenderer& m_scene;
    VkQueryPool m_pool;
};

struct CountedName {
    const char* column;
    const char* words;
    bool memory;
};
constexpr std::array<CountedName, kCounted> kCountedNames{{{"passes", "render passes", false},
                                                           {"draws", "draws", false},
                                                           {"copies", "copies and clears", false},
                                                           {"pixels_shaded", "pixels shaded", false},
                                                           {"pixels_copied", "pixels copied or cleared", false},
                                                           {"picture_bytes", "bytes held for pictures", true},
                                                           {"canvas_bytes", "bytes held for canvases and the rest", true}}};

struct CostRow {
    std::string item;
    // Of the package and project.json: tells an item the Workshop changed from one it did not.
    std::uint64_t content = 0;
    Counts counts{};
};

constexpr std::uint32_t kCostWidth = 2560;
constexpr std::uint32_t kCostHeight = 1440;
// Drawn once at second 0, uncounted, then at each of these, counted.
constexpr std::array<double, 10> kCostTimes{1.0 / 60, 2.0 / 60, 0.5, 1, 2, 5, 10, 30, 60, 3600};

// The file's first line; the second names the machine it was written on.
std::string costFormat()
{
    return std::format("# WallpaperX scene drawing work, format 1, {} x {}, {} frames", kCostWidth, kCostHeight, kCostTimes.size());
}

std::string costColumns()
{
    std::string out = "item,content";
    for (const CountedName& name : kCountedNames) out += std::string(",") + name.column;
    return out;
}

bool writeCosts(const fs::path& file, const std::string& machine, const std::vector<CostRow>& rows)
{
    std::ofstream out(file);
    out << costFormat() << "\n# " << machine << '\n' << costColumns() << '\n';
    for (const CostRow& row : rows) {
        out << row.item << ',' << std::format("{:016x}", row.content);
        for (const std::uint64_t n : row.counts) out << ',' << n;
        out << '\n';
    }
    out.close();
    return bool(out);
}

struct CostBaseline {
    std::string machine;
    std::vector<CostRow> rows;
};

// The error says what is wrong with the file, to follow its name.
std::expected<CostBaseline, std::string> readCosts(const fs::path& file)
{
    std::ifstream in(file);
    if (!in) return std::unexpected("is missing or unreadable");
    std::string line;
    std::getline(in, line);
    if (line.starts_with("item,") && line.find("gpu_ms") != std::string::npos) {
        return std::unexpected("is in the old format, which holds GPU milliseconds and not counted work");
    }
    if (line != costFormat()) return std::unexpected("does not begin with \"" + costFormat() + "\"");
    CostBaseline out;
    std::getline(in, line);
    if (!line.starts_with("# ")) return std::unexpected("does not name the machine it was written on in line 2");
    out.machine = line.substr(2);
    std::getline(in, line);
    if (line != costColumns()) return std::unexpected("does not have the columns " + costColumns());
    for (int number = 4; std::getline(in, line); ++number) {
        std::vector<std::string> cells;
        std::istringstream cut(line);
        for (std::string cell; std::getline(cut, cell, ',');) cells.push_back(cell);
        const auto whole = [](const std::string& cell, std::uint64_t& to, int base) {
            const auto [end, ec] = std::from_chars(cell.data(), cell.data() + cell.size(), to, base);
            return ec == std::errc() && end == cell.data() + cell.size();
        };
        CostRow row;
        bool good = cells.size() == 2 + kCounted && !cells[0].empty() && whole(cells[1], row.content, 16);
        for (std::size_t i = 0; good && i < kCounted; ++i) good = whole(cells[2 + i], row.counts[i], 10);
        if (!good) return std::unexpected(std::format("has a line {} that does not hold an item and its numbers", number));
        row.item = cells[0];
        out.rows.push_back(std::move(row));
    }
    if (out.rows.empty()) return std::unexpected("holds no scene");
    return out;
}

constexpr std::uint64_t kHashPrime = 0x100000001b3ull;
constexpr std::uint64_t kHashSeed = 0xcbf29ce484222325ull;

// FNV-1a, eight bytes at a time. False when the file could not be read to its end.
bool addFile(std::uint64_t& hash, const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    static std::vector<char> block(1 << 20);
    do {
        in.read(block.data(), std::streamsize(block.size()));
        const auto got = std::size_t(in.gcount());
        for (std::size_t i = 0; i < got; i += 8) {
            std::uint64_t word = 0;
            std::memcpy(&word, block.data() + i, std::min<std::size_t>(8, got - i));
            hash = (hash ^ word) * kHashPrime;
            hash ^= hash >> 32;
        }
        hash = (hash ^ got) * kHashPrime;
    } while (in);
    return in.eof();
}

std::uint64_t contentOf(const fs::path& item, const fs::path& pkg)
{
    std::uint64_t hash = kHashSeed;
    const bool project = addFile(hash, item / kProjectName);
    const bool package = addFile(hash, pkg.empty() ? item / "scene.pkg" : pkg);
    return project && package ? hash : 0;
}

// Wallpaper Engine's own shaders and pictures, which scenes share: an update of the install can change
// what a scene costs with neither the scene nor this project changed.
std::uint64_t contentOfAssets(const fs::path& assets)
{
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(assets, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fileEc;
        if (it->is_regular_file(fileEc)) files.push_back(it->path());
    }
    std::ranges::sort(files);
    std::uint64_t hash = kHashSeed;
    for (const fs::path& file : files) {
        for (const char c : file.lexically_relative(assets).string()) hash = (hash ^ std::uint8_t(c)) * kHashPrime;
        addFile(hash, file);
    }
    return hash;
}

// What one scene's counted frames do, and what it holds after them, at the automatic texture resolution, which the
// baseline was counted with. Throws as drawing it does.
Counts countScene(Device& device, OffscreenTargetManager& targets, const OffscreenTarget& target, ShaderCompiler& compiler,
                  const RealScene& real, VkQueryPool pool)
{
    const auto allocated = [&] {
        VmaTotalStatistics stats{};
        vmaCalculateStatistics(device.memory().handle(), &stats);
        return stats.total.statistics.allocationBytes;
    };
    const std::uint64_t before = allocated();
    const Placement cover;
    SceneRenderer renderer(device, *real.scene, *real.files, compiler, real.settings,
                           SceneRenderer::FirstTarget{kCostWidth, kCostHeight, cover, {{kCostWidth, kCostHeight}}}, wallpaperx::GiveWay::inPlace(),
                           {std::nullopt, wallpaperx::TextureResolution::Automatic});
    CountedScene counted(renderer, pool);
    const auto frame = [&](double seconds) {
        renderer.setTime(seconds);
        renderer.place(cover);
        renderer.prepare(kCostWidth, kCostHeight, CanvasShortfall::Throw);
        const SceneRenderer::View view = renderer.viewFor(kCostWidth, kCostHeight, cover);
        renderer.keep(std::span(&view, 1));
        g_work.frame = {};
        targets.render(counted, target);
        // Bounded: a stalled frame throws here and the scene counts as failed.
        device.waitForSubmissions();
        std::uint64_t shaded = 0;
        const VkResult got = vkGetQueryPoolResults(device.device(), pool, 0, 1, sizeof shaded, &shaded, sizeof shaded, VK_QUERY_RESULT_64_BIT);
        if (got != VK_SUCCESS) throw std::runtime_error(std::format("no statistics after the frame: {}", int(got)));
        g_work.frame[PixelsShaded] = shaded;
    };
    frame(0);
    Counts out{};
    for (const double seconds : kCostTimes) {
        frame(seconds);
        for (std::size_t i = 0; i < kCounted; ++i) out[i] += g_work.frame[i];
    }
    renderer.dropRetired();
    for (const auto& [image, held] : g_work.images) {
        if (held.filled) out[PictureBytes] += held.bytes;
    }
    out[CanvasBytes] = allocated() - before - out[PictureBytes];
    return out;
}

// GOAL (P4.291): what ten frames of each of the user's scenes take to draw at 2560 x 1440, at fixed scene
//       times, and the GPU memory the scene holds after them, are not more than in the baseline; a rise
//       names the scene and what rose.
// WHY-THIS-SHAPE: work counted, not time: the same code gave a median of 0.623 and 1.638 ms in one evening,
//       as the card's clock and the desktop moved. Passes, draws and copies are counted where production
//       hands them to Vulkan (the entry points at the end of this file), not from the renderer's own
//       figures, which a fault could leave wrong too. Pixels come from the GPU's count of fragment shader
//       runs, not from canvas sizes, which say nothing of how much of the target a layer covers. Any rise
//       fails, with no allowance: nine runs gave the same numbers to the last one, idle, under load and with the
//       shaders already compiled. The frame at second 0 is not counted: it also sends every word and
//       clears the kept canvases, once. No validation layer: it adds nothing here that `we_render` does not grade.
// CONTROL: at the checks below.
// COVERAGE-ASSERT: a baseline scene still here unchanged must be counted, and with under half of the
//       baseline's scenes left to compare the run is NOT VERIFIED, not passed.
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
    CostBaseline baseline;
    if (!writing) {
        auto read = readCosts(baselineEnv);
        if (!read) {
            wallpaperx::testing::notVerified("the GPU cost phase", std::format("{} {}; write one with WALLPAPERX_GPU_BASELINE_WRITE=1",
                                                                               baselineEnv, read.error()));
            return;
        }
        baseline = std::move(*read);
    }
    g_work = {};
    g_work.wanted = true;
    struct Off {
        ~Off() { g_work.wanted = false; }
    } off;
    Device device(false);
    if (!g_work.enabled) {
        wallpaperx::testing::notVerified("the GPU cost phase", "the device was not made with pipeline statistics queries");
        return;
    }
    OffscreenTargetManager targets(device);
    auto compiler = wallpaperx::testing::startedCompiler(WALLPAPERX_SHADER_COMPILER_PATH, ShaderCache(scratchDir() / "cost-cache"));
    if (!compiler) {
        harnessFailure("the shader compiler did not start: " + compiler.error());
        return;
    }
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(device.physicalDevice(), &props);
    const std::string machine = std::format("{}, driver {:#x}, Wallpaper Engine assets {:016x}", device.info().gpuName,
                                            props.driverVersion, contentOfAssets(library->assets));
    std::printf("we_render_test: gpuCost: %s\n", machine.c_str());
    VkQueryPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    poolInfo.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
    poolInfo.queryCount = 1;
    poolInfo.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
    VkQueryPool pool = VK_NULL_HANDLE;
    if (vkCreateQueryPool(device.device(), &poolInfo, nullptr, &pool) != VK_SUCCESS) {
        harnessFailure("could not make a pipeline statistics query pool");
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

    std::vector<fs::path> items;
    std::error_code walkEc;
    for (fs::directory_iterator it(library->workshop, walkEc), end; !walkEc && it != end; it.increment(walkEc)) items.push_back(it->path());
    if (walkEc) {
        harnessFailure("the workshop folder could not be listed: " + walkEc.message());
        return;
    }
    std::ranges::sort(items);
    std::vector<CostRow> measured;
    std::map<std::string, std::string> titles;
    // Items here that gave no counts, by their content (0: not readable): no scene any more, refused, or failed to draw.
    std::map<std::string, std::uint64_t> notCounted;
    int failed = 0;
    const OffscreenTarget& target = targets.create(0, kCostWidth, kCostHeight, 1);
    for (const fs::path& item : items) {
        RealScene real;
        const RealOpen opened = openRealScene(item, *library, real);
        CostRow row{item.filename().string(), contentOf(item, real.pkg), {}};
        if (opened != RealOpen::Opened) {
            notCounted.emplace(row.item, row.content);
            continue;
        }
        titles[row.item] = real.project->title;
        try {
            row.counts = countScene(device, targets, target, *compiler, real, pool);
            measured.push_back(std::move(row));
        } catch (const std::exception& e) {
            ++failed;
            notCounted.emplace(row.item, row.content);
            std::fprintf(stderr, "  %s (%s): not counted: %s\n", row.item.c_str(), real.project->title.c_str(), e.what());
        }
    }
    Counts all{};
    for (const CostRow& row : measured) {
        for (std::size_t i = 0; i < kCounted; ++i) all[i] += row.counts[i];
    }
    std::printf("we_render_test: gpuCost: %zu scenes counted, %d failed; together", measured.size(), failed);
    for (std::size_t i = 0; i < kCounted; ++i) std::printf("%s %llu %s", i ? "," : "", (unsigned long long)all[i], kCountedNames[i].words);
    std::printf("\n");
    if (const char* csv = std::getenv("WALLPAPERX_GPU_COST_CSV"); csv != nullptr && *csv != '\0') {
        if (!writeCosts(csv, machine, measured)) harnessFailure(std::string("could not write ") + csv);
    }
    if (writing) {
        if (measured.empty()) {
            harnessFailure("no baseline written: no scene was counted");
        } else if (!writeCosts(baselineEnv, machine, measured)) {
            harnessFailure(std::string("could not write the baseline ") + baselineEnv);
        } else {
            wallpaperx::testing::notVerified("the GPU cost phase", std::format("baseline written to {} ({} scenes, {} that failed left "
                                                                               "out); nothing compared",
                                                                               baselineEnv, measured.size(), failed));
        }
        return;
    }
    if (machine != baseline.machine) {
        std::fprintf(stderr, "  the baseline was written with %s: a rise below can come from that change\n", baseline.machine.c_str());
    }
    const auto nameOf = [&](const std::string& item) {
        const auto found = titles.find(item);
        return found == titles.end() ? item : std::format("{} ({})", item, found->second);
    };
    int compared = 0, drawsMore = 0, holdsMore = 0, lost = 0, added = 0;
    for (const CostRow& was : baseline.rows) {
        const auto now = std::ranges::find(measured, was.item, &CostRow::item);
        const std::string name = nameOf(was.item);
        if (now == measured.end()) {
            const auto here = notCounted.find(was.item);
            if (here != notCounted.end() && here->second == was.content) {
                ++lost;
                std::fprintf(stderr, "  %s: unchanged since the baseline, but not counted today\n", name.c_str());
            } else {
                std::printf("we_render_test: gpuCost: %s: %s since the baseline; not compared\n", name.c_str(),
                            here == notCounted.end() ? "removed" : "updated, and not drawn,");
            }
            continue;
        }
        const bool updated = now->content != was.content;
        if (updated) {
            std::printf("we_render_test: gpuCost: %s: updated since the baseline; its differences are not graded\n", name.c_str());
        } else {
            ++compared;
        }
        std::array<bool, 2> more{};
        for (std::size_t i = 0; i < kCounted; ++i) {
            const std::uint64_t then = was.counts[i], today = now->counts[i];
            if (then == today) continue;
            const bool rose = today > then;
            const bool memory = kCountedNames[i].memory;
            // Memory is held, the rest is spent again by every frame.
            const double frames = memory ? 1.0 : double(kCostTimes.size());
            std::fprintf(rose && !updated ? stderr : stdout, "  %s: %s%s %s, %.12g to %.12g (%+.3f%%)\n", name.c_str(),
                         kCountedNames[i].words, memory ? "" : " per frame", rose ? "rose" : "fell", double(then) / frames,
                         double(today) / frames, then ? (double(today) / double(then) - 1) * 100 : 100.0);
            if (rose && !updated) more[memory] = true;
        }
        drawsMore += more[0];
        holdsMore += more[1];
    }
    for (const CostRow& row : measured) {
        if (std::ranges::find(baseline.rows, row.item, &CostRow::item) != baseline.rows.end()) continue;
        ++added;
        std::printf("we_render_test: gpuCost: %s: added since the baseline; not compared\n", nameOf(row.item).c_str());
    }
    std::printf("we_render_test: gpuCost: %d of the baseline's %zu scenes compared, %d added; %d draw more, %d hold more memory\n",
                compared, baseline.rows.size(), added, drawsMore, holdsMore);
    // CONTROL: (control_batch.sh, --phase gpuCost, T45a) all in backend/daemon/we_render/scene_renderer.cpp,
    //       each restored green:
    //       canvasExtent() making every canvas at its layer's own size -> 41 scenes draw more, one by 529%;
    //       canvasExtent() one pixel wider -> 53 scenes; an effect's pass recorded twice -> 53 scenes;
    //       drawn() without its "node is shown" line -> 4 scenes, each naming the added draws; the glow's
    //       copyFrame() called twice -> 8 scenes' copies. Each "FAIL: no scene takes more passes, ...". The first
    //       re-run T90c, of 78 scenes: 45 draw more.
    check(drawsMore == 0, "no scene takes more passes, draws, copies or pixels than in the baseline");
    // CONTROL: (as above)
    //       backend/daemon/we_render/scene_renderer.cpp canvasExtent() as above -> 38 scenes hold more for
    //       canvases; createImage() making each texture twice as wide -> all 70 hold more for pictures;
    //       (T46a) backend/daemon/we_compat/texture_plan.h sceneMemoryLimit() an eighth, up to 1536 MiB, in place of a
    //       sixteenth, up to 768 -> one scene. Each "FAIL: no scene holds more GPU memory ...". The first two
    //       re-run T90c, of 78 scenes: 41 hold more for canvases, and all 78 more for pictures.
    check(holdsMore == 0, "no scene holds more GPU memory than in the baseline");
    // GOAL: a scene that stops drawing cannot leave the comparison unseen, while one the Workshop updated
    //       or the user removed or added is named and fails nothing.
    // WHY-THIS-SHAPE: an item is the same one only when its package and project.json are, by content: the
    //       file times change when Steam checks an item.
    // CONTROL: (control_batch.sh, --phase gpuCost, T45a) backend/daemon/we_render/scene_renderer.cpp
    //       record() throwing at second 5 in a scene with a glow -> "unchanged since the baseline, but not
    //       counted today" for each and "FAIL: every baseline scene ...", restored green.
    // CONTROL: (test side, by hand, T45a) on a scratch library of four items: one item's project.json made
    //       longer together with a rise in it, one removed, one added -> each named, no FAIL.
    check(lost == 0, "every baseline scene that is still here unchanged is counted today");
    if (std::size_t(compared) * 2 < baseline.rows.size()) {
        wallpaperx::testing::notVerified("the GPU cost phase", "fewer than half of the baseline's scenes are still here unchanged; write a "
                                                               "new one with WALLPAPERX_GPU_BASELINE_WRITE=1");
    }
}

} // namespace

namespace {
template <typename Fn> Fn realSymbol(const char* name)
{
    const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
    if (real == nullptr) harnessFailure(std::string("cannot resolve the Vulkan loader's ") + name);
    return real;
}

void countCopy(std::uint32_t width, std::uint32_t height)
{
    if (!g_work.counting) return;
    ++g_work.frame[Copies];
    g_work.frame[PixelsCopied] += std::uint64_t(width) * height;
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

extern "C" void vkGetPhysicalDeviceProperties(VkPhysicalDevice physical, VkPhysicalDeviceProperties* out)
{
    using Fn = void (*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
    static const Fn real = realSymbol<Fn>("vkGetPhysicalDeviceProperties");
    if (real != nullptr) real(physical, out);
    if (g_fakeCard) out->deviceType = g_fakeCard->type;
}

extern "C" void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties* out)
{
    using Fn = void (*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
    static const Fn real = realSymbol<Fn>("vkGetPhysicalDeviceMemoryProperties");
    if (real != nullptr) real(physical, out);
    if (!g_fakeCard) return;
    out->memoryHeapCount = std::uint32_t(g_fakeCard->heaps.size());
    std::ranges::copy(g_fakeCard->heaps, out->memoryHeaps);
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
    if (g_work.counting) {
        ++g_work.frame[Passes];
        // Only a pass that clears is given clear values.
        if (info->clearValueCount > 0) {
            g_work.frame[PixelsCopied] += std::uint64_t(info->renderArea.extent.width) * info->renderArea.extent.height;
        }
    }
    if (real != nullptr) real(cmd, info, contents);
}

extern "C" VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator,
                                  VkImage* image)
{
    using Fn = VkResult (*)(VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage*);
    static const Fn real = realSymbol<Fn>("vkCreateImage");
    ++g_imagesCreated;
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_refuseAttachments && (info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        ++g_attachmentsRefused;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    const VkResult made = real(device, info, allocator, image);
    if (made == VK_SUCCESS) ++g_liveImages;
    if (made == VK_SUCCESS && (info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        g_drawnOnto[*image] = std::uint64_t(info->extent.width) * info->extent.height;
        g_attachmentsMade.push_back({info->extent.width, info->extent.height});
    }
    if (made == VK_SUCCESS && g_work.wanted) {
        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(device, *image, &needs);
        g_work.images[*image] = {needs.size, info->extent.width, info->extent.height, false};
    }
    return made;
}

extern "C" void vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
{
    using Fn = void (*)(VkDevice, VkImage, const VkAllocationCallbacks*);
    static const Fn real = realSymbol<Fn>("vkDestroyImage");
    if (image != VK_NULL_HANDLE) --g_liveImages;
    g_drawnOnto.erase(image);
    g_work.images.erase(image);
    if (real != nullptr) real(device, image, allocator);
}

extern "C" VkResult vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator,
                                   VkBuffer* buffer)
{
    using Fn = VkResult (*)(VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer*);
    static const Fn real = realSymbol<Fn>("vkCreateBuffer");
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult made = real(device, info, allocator, buffer);
    if (made == VK_SUCCESS) ++g_liveBuffers;
    return made;
}

extern "C" void vkDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
{
    using Fn = void (*)(VkDevice, VkBuffer, const VkAllocationCallbacks*);
    static const Fn real = realSymbol<Fn>("vkDestroyBuffer");
    if (buffer != VK_NULL_HANDLE) --g_liveBuffers;
    if (real != nullptr) real(device, buffer, allocator);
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

// Production never asks for statistics queries, so the counting phase's device is given them here.
extern "C" VkResult vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator,
                                   VkDevice* device)
{
    using Fn = VkResult (*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*);
    static const Fn real = realSymbol<Fn>("vkCreateDevice");
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const auto* head = static_cast<const VkPhysicalDeviceFeatures2*>(info->pNext);
    VkPhysicalDeviceFeatures has{};
    vkGetPhysicalDeviceFeatures(physical, &has);
    if (!g_work.wanted || !has.pipelineStatisticsQuery || head == nullptr || head->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
        return real(physical, info, allocator, device);
    }
    VkPhysicalDeviceFeatures2 features = *head;
    features.features.pipelineStatisticsQuery = VK_TRUE;
    VkDeviceCreateInfo with = *info;
    with.pNext = &features;
    const VkResult made = real(physical, &with, allocator, device);
    g_work.enabled = made == VK_SUCCESS;
    return made;
}

extern "C" void vkCmdDraw(VkCommandBuffer cmd, uint32_t vertices, uint32_t instances, uint32_t firstVertex, uint32_t firstInstance)
{
    using Fn = void (*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
    static const Fn real = realSymbol<Fn>("vkCmdDraw");
    if (g_work.counting) ++g_work.frame[Draws];
    if (real != nullptr) real(cmd, vertices, instances, firstVertex, firstInstance);
}

// Quads are drawn so. CONTROL (test side, 2026-12-22, T70e): without this, every real scene was counted as 0 draws.
extern "C" void vkCmdDrawIndexed(VkCommandBuffer cmd, uint32_t indices, uint32_t instances, uint32_t firstIndex, int32_t vertexOffset,
                                 uint32_t firstInstance)
{
    using Fn = void (*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
    static const Fn real = realSymbol<Fn>("vkCmdDrawIndexed");
    if (g_work.counting) {
        ++g_work.frame[Draws];
        g_indexCounts.push_back(indices);
    }
    if (real != nullptr) real(cmd, indices, instances, firstIndex, vertexOffset, firstInstance);
}

extern "C" void vkCmdClearAttachments(VkCommandBuffer cmd, uint32_t attachmentCount, const VkClearAttachment* attachments,
                                      uint32_t rectCount, const VkClearRect* rects)
{
    using Fn = void (*)(VkCommandBuffer, uint32_t, const VkClearAttachment*, uint32_t, const VkClearRect*);
    static const Fn real = realSymbol<Fn>("vkCmdClearAttachments");
    for (uint32_t i = 0; i < rectCount; ++i) countCopy(rects[i].rect.extent.width, rects[i].rect.extent.height);
    if (real != nullptr) real(cmd, attachmentCount, attachments, rectCount, rects);
}

extern "C" void vkCmdClearColorImage(VkCommandBuffer cmd, VkImage image, VkImageLayout layout, const VkClearColorValue* color,
                                     uint32_t rangeCount, const VkImageSubresourceRange* ranges)
{
    using Fn = void (*)(VkCommandBuffer, VkImage, VkImageLayout, const VkClearColorValue*, uint32_t, const VkImageSubresourceRange*);
    static const Fn real = realSymbol<Fn>("vkCmdClearColorImage");
    if (const auto held = g_work.images.find(image); held != g_work.images.end()) countCopy(held->second.width, held->second.height);
    if (real != nullptr) real(cmd, image, layout, color, rangeCount, ranges);
}

extern "C" void vkCmdCopyImage(VkCommandBuffer cmd, VkImage source, VkImageLayout sourceLayout, VkImage target, VkImageLayout targetLayout,
                               uint32_t count, const VkImageCopy* regions)
{
    using Fn = void (*)(VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, const VkImageCopy*);
    static const Fn real = realSymbol<Fn>("vkCmdCopyImage");
    for (uint32_t i = 0; i < count; ++i) countCopy(regions[i].extent.width, regions[i].extent.height);
    if (real != nullptr) real(cmd, source, sourceLayout, target, targetLayout, count, regions);
}

extern "C" void vkCmdBlitImage(VkCommandBuffer cmd, VkImage source, VkImageLayout sourceLayout, VkImage target, VkImageLayout targetLayout,
                               uint32_t count, const VkImageBlit* regions, VkFilter filter)
{
    using Fn = void (*)(VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, const VkImageBlit*, VkFilter);
    static const Fn real = realSymbol<Fn>("vkCmdBlitImage");
    for (uint32_t i = 0; i < count; ++i) {
        const VkOffset3D* to = regions[i].dstOffsets;
        countCopy(std::uint32_t(std::abs(to[1].x - to[0].x)), std::uint32_t(std::abs(to[1].y - to[0].y)));
    }
    if (real != nullptr) real(cmd, source, sourceLayout, target, targetLayout, count, regions, filter);
}

extern "C" void vkCmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer buffer, VkImage image, VkImageLayout layout, uint32_t count,
                                       const VkBufferImageCopy* regions)
{
    using Fn = void (*)(VkCommandBuffer, VkBuffer, VkImage, VkImageLayout, uint32_t, const VkBufferImageCopy*);
    static const Fn real = realSymbol<Fn>("vkCmdCopyBufferToImage");
    if (const auto held = g_work.images.find(image); held != g_work.images.end()) held->second.filled = true;
    for (uint32_t i = 0; i < count; ++i) countCopy(regions[i].imageExtent.width, regions[i].imageExtent.height);
    if (real != nullptr) real(cmd, buffer, image, layout, count, regions);
}

// Where a text's picture is filled, by which lentWords() counts how often one is drawn.
extern "C" int FT_Outline_Render(void* library, void* outline, void* params)
{
    using Fn = int (*)(void*, void*, void*);
    static const Fn real = realSymbol<Fn>("FT_Outline_Render");
    ++g_textsRendered;
    return real != nullptr ? real(library, outline, params) : 1;
}

// Each picture handed to a decoder, which videoDue() counts.
extern "C" int avcodec_send_packet(AVCodecContext* context, const AVPacket* packet)
{
    using Fn = int (*)(AVCodecContext*, const AVPacket*);
    static const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "avcodec_send_packet"));
    ++g_packets;
    return real != nullptr ? real(context, packet) : -1;
}

// No argument: the synthetic phases on the device. "cpu": the parts that need none. "videos": those whose scenes
// have videos. "cursor-ripple": the installed effect. "real-items": the user's items alone, some of which have videos.
int main(int argc, char** argv)
{
    wallpaperx::testing::g_testName = "we_render_test";
    using Phase = std::pair<const char*, void (*)()>;
    const std::vector<Phase> gpuPhases = {
        {"placement", placement},     {"alignments", alignments},     {"alpha", alpha},           {"blendMode", blendMode},
        {"frameReads", frameReads},   {"slots", slots},               {"refusals", refusals},     {"replacedSize", replacedSize},
        {"transforms", transforms},   {"resize", resize},             {"shaderModule", shaderModule},
        {"exhaustion", exhaustion},   {"givenUp", givenUp},   {"identity", identity},         {"comboKeys", comboKeys},
        {"blockTexture", blockTexture}, {"volumeTexture", volumeTexture}, {"keyframes", keyframes},
        {"particleDrawing", particleDrawing}, {"particleSharing", particleSharing}, {"particleFinished", particleFinished},
        {"particleTrail", particleTrail}, {"particleRefract", particleRefract}, {"particleCopies", particleCopies},
        {"particleHidden", particleHidden}, {"particleFacing", particleFacing}, {"particleLinked", particleLinked},
        {"ropeDrawing", ropeDrawing}, {"ropeCurve", ropeCurve}, {"ropeRefract", ropeRefract}, {"ropeLimits", ropeLimits}, {"ropeFacing", ropeFacing},
        {"childDrawing", childDrawing}, {"childOneDraw", childOneDraw}, {"childSizes", childSizes}, {"childRest", childRest}, {"childFollows", childFollows},
        {"lentPlaces", lentPlaces}, {"lentOrders", lentOrders}, {"lentWords", lentWords}, {"lentStyled", lentStyled}, {"lentBudget", lentBudget}, {"trailSpan", trailSpan},
        {"gapsSaid", gapsSaid}, {"gapsSilent", gapsSilent}, {"gapsSwinging", gapsSwinging}, {"gapsShared", gapsShared}, {"gapsCrowded", gapsCrowded},
        {"anchorSides", anchorSides}, {"anchorChildren", anchorChildren}, {"anchorScreens", anchorScreens}, {"gapsOverTime", gapsOverTime}, {"gapsLent", gapsLent},
        {"childUnseen", childUnseen}, {"childScripts", childScripts}, {"childHidden", childHidden},
        {"puppetBending", puppetBending}, {"puppetPosed", puppetPosed}, {"puppetTiming", puppetTiming}, {"puppetLayered", puppetLayered}, {"puppetSwinging", puppetSwinging},
        {"spriteFrames", spriteFrames}, {"paddedPictures", paddedPictures}, {"shaderTime", shaderTime}, {"soundShader", soundShader},
        {"stageValues", stageValues}, {"liveSettings", liveSettings}, {"recordOnce", recordOnce},     {"ignoredLog", ignoredLog},
        {"scrollShader", scrollShader}, {"effectPasses", effectPasses}, {"effectSettings", effectSettings},
        {"effectFailure", effectFailure}, {"effectCanvases", effectCanvases}, {"keptCanvas", keptCanvas},
        {"canvasFootprint", canvasFootprint}, {"screenTexel", screenTexel}, {"keptCanvasResize", keptCanvasResize}, {"deferredFree", deferredFree}, {"offScreenFirst", offScreenFirst},
        {"effectConditions", effectConditions}, {"zoomDrag", zoomDrag}, {"exactFit", exactFit}, {"fitShortOfRoom", fitShortOfRoom},
        {"fitOutOfMemory", fitOutOfMemory}, {"sharedCanvases", sharedCanvases}, {"sceneGlow", sceneGlow},
        {"textLayer", textLayer}, {"textStyled", textStyled}, {"textLooksFollow", textLooksFollow}, {"textThinStrokes", textThinStrokes}, {"textEdges", textEdges}, {"textBoxOff", textBoxOff}, {"textTrail", textTrail}, {"textShare", textShare}, {"textEffects", textEffects}, {"textSubstitutes", textSubstitutes}, {"textBackground", textBackground},
        {"textKeptCanvas", textKeptCanvas}, {"textRoom", textRoom}, {"textGivesBack", textGivesBack}, {"textFollowsSettings", textFollowsSettings}, {"textOffScreen", textOffScreen}, {"hdrGlow", hdrGlow},
        {"otherPicture", otherPicture}, {"otherOverFrame", otherOverFrame}, {"otherUnread", otherUnread}, {"otherAtRest", otherAtRest}, {"otherShort", otherShort}, {"otherMissing", otherMissing}, {"otherText", otherText}, {"otherUnlaid", otherUnlaid},
        {"groupLayers", groupLayers}, {"groupLook", groupLook}, {"groupEdges", groupEdges}, {"groupReadEarly", groupReadEarly}, {"groupSwitched", groupSwitched}, {"groupSharp", groupSharp}, {"groupAlone", groupAlone},
        {"cardLimit", cardLimit}, {"fitted", fitted}, {"sameVerdict", sameVerdict}, {"runningPastLimit", runningPastLimit}};
    const std::vector<Phase> cpuPhases = {{"memoryLimit", memoryLimit}, {"budget", budget},           {"blocks", blocks},           {"values", values},
                                          {"planner", planner},         {"halving", halving},         {"blockDecode", blockDecode},
                                          {"stillValues", stillValues}, {"notDrawnText", notDrawnText}, {"textRows", textRows},
                                          {"textCharacters", textCharacters}, {"textMarksAtLimit", textMarksAtLimit}, {"textSpacing", textSpacing}, {"textJoined", textJoined},
                                          {"textSharedCharacters", textSharedCharacters}, {"textFonts", textFonts},
                                          {"textFontNames", textFontNames}, {"textFontFiles", textFontFiles},
                                          {"musicAndSound", musicAndSound},
                                          {"keyframeValues", keyframeValues}, {"ignoredAnimations", ignoredAnimations}, {"gapsListed", gapsListed}, {"settingsNote", settingsNote},
                                          {"scriptGaps", scriptGaps}, {"layerConfig", layerConfig}, {"scriptsSame", scriptsSame}, {"scriptNoVideo", scriptNoVideo}, {"scriptFloods", scriptFloods}, {"gapsHostile", gapsHostile}};
    const std::vector<Phase> videoPhases = {{"videoPlays", videoPlays}, {"videoDue", videoDue}, {"videosShort", videosShort}, {"videoScripts", videoScripts},
                                            {"videoEnds", videoEnds}, {"videoSent", videoSent}, {"videoShared", videoShared}, {"videoLengths", videoLengths}};
    const std::vector<Phase> ripple = {{"cursorRipple", cursorRipple}, {"blurredLine", blurredLine}};
    const std::vector<Phase> real = {{"realItems", realItems}};
    const std::vector<Phase> previews = {{"previewComparison", previewComparison}};
    const std::vector<Phase> cost = {{"gpuCost", gpuCost}};
    const std::string_view mode = argc > 1 ? argv[1] : "";
    // CONTROL (test side): run with the argument "real_items" -> "FAIL (harness): unknown mode", exit 1
    //       and no phase run; before, the synthetic phases ran and the run passed.
    const std::vector<Phase>* phases = argc <= 1                          ? &gpuPhases
                                       : argc == 2 && mode == "cpu"        ? &cpuPhases
                                       : argc == 2 && mode == "videos"     ? &videoPhases
                                       : argc == 2 && mode == "cursor-ripple" ? &ripple
                                       : argc == 2 && mode == "real-items" ? &real
                                       : argc == 2 && mode == "previews"   ? &previews
                                       : argc == 2 && mode == "gpu-cost"   ? &cost
                                                                           : nullptr;
    if (phases == nullptr) {
        harnessFailure("unknown mode '" + std::string(mode) +
                       "'; expected no argument, 'cpu', 'videos', 'cursor-ripple', 'real-items', 'previews' or 'gpu-cost'; no phase was run");
    } else if (scratchDir().empty()) {
        harnessFailure("could not make a scratch folder under the temporary directory; no phase was run");
    } else {
        // The validation layer reads this as the first device is made. The message is ffmpeg's own decoder's; every other counts.
        if (const fs::path excused = scratchDir() / "vk_layer_settings.txt"; phases == &videoPhases || phases == &real) {
            std::ofstream out(excused);
            out << "khronos_validation.message_id_filter = " << wallpaperx::testing::kExcusedDecoderMessageId << "\n";
            out.close();
            if (!out || ::setenv("VK_LAYER_SETTINGS_PATH", excused.c_str(), 1) != 0) harnessFailure("could not write " + excused.string());
            std::printf("we_render_test: %s is excused, being ffmpeg's own\n", wallpaperx::testing::kExcusedDecoderMessageId);
        }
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
