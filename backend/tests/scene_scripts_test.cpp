// SPDX-License-Identifier: GPL-3.0-or-later

// Scenes with scripts on screen (goals P4.459 to P4.466), and those that show the music playing or start animations (P4.473 to
// P4.478), judged by the pictures handed to the desktop. The players are stand-ins on the private bus.
//
// In process, as texture_change_test: the manager and its worker, with the real script program. A number a script has is
// read from the words it writes: 17 characters of block_font.h, a full square for a 1 and a lower half for a 0.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "tests/block_font.h"
#include "tests/client/scratch_dir.h"
#include "tests/other_app_rig.h"
#include "tests/private_test_bus.h"
#include "tests/puppet_file.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <locale.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
using scene_rig::Pixel;
using wallpaperx::MonitorStatus;
using wallpaperx::WallpaperManager;
using wallpaperx::WallpaperProperties;

// How often the daemon asked the allocator to give memory back.
std::atomic<int> g_trims{0};
extern "C" int malloc_trim(std::size_t keep) noexcept {
    static const auto real = reinterpret_cast<int (*)(std::size_t)>(::dlsym(RTLD_NEXT, "malloc_trim"));
    const int out = real != nullptr ? real(keep) : 0;
    g_trims.fetch_add(1);
    return out;
}

namespace {

// Two pixels to each unit of the scenes' 100 x 50 canvas, nothing cut off; and an upright screen.
constexpr Size kWide{200, 100}, kUpright{100, 200};
constexpr uint32_t kPictureSide = 300;
constexpr Pixel kClear{26, 51, 77}, kWhite{255, 255, 255}, kRed{255, 0, 0}, kGreen{0, 255, 0}, kBlue{0, 0, 255};
constexpr int kBits = 17;

const char* kScreens[] = {"SCR-0", "SCR-1", "SCR-2"};

// In every script that writes a number.
constexpr const char* kBitsFunction = R"(
const bits = (n) => [...n.toString(2).padStart(17, '0')].map((c) => (c === '1' ? 'A' : 'B')).join('');
)";
constexpr const char* kClockScript = R"(
export function update() { const now = new Date(); return bits(now.getHours() * 3600 + now.getMinutes() * 60 + now.getSeconds()); }
)";
// How often it was run.
constexpr const char* kCountScript = R"(
let runs = 0;
export function update() { return bits(++runs); }
)";

std::string quoted(const std::string& text) { return nlohmann::json(text).dump(); }

// A field a script writes, as scene.json has it.
std::string scripted(const std::string& script, const std::string& value) {
    return R"({"script": )" + quoted(script) + R"(, "value": )" + value + "}";
}
// Words in a row from the left edge on, at that height. As its author wrote it, the layer has a 1 in every place.
std::string number(int id, const std::string& script, int y = 25) {
    return std::format(R"({{"id": {}, "text": {}, "font": "fonts/block.ttf", "pointsize": 1.2, "origin": "5 {} 0", "horizontalalign": "left",
                           "verticalalign": "center", "color": "1 1 1"}})",
                       id, scripted(kBitsFunction + script, quoted(std::string(kBits, 'A'))), y);
}
std::string layer(int id, const std::string& origin, const std::string& size, const std::string& rest) {
    return std::format(R"({{"id": {}, "name": "layer{}", "image": "models/colour.json", "origin": {}, "size": "{}"{}}})", id, id, origin, size, rest);
}

constexpr const char* kColoured = R"(
uniform sampler2D g_Texture0;
uniform vec4 g_Color4;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * g_Color4;
}
)";

// A picture of a size nothing else has, white.
std::string largePicture() {
    std::string out = we_item::texture({255, 255, 255, 255});
    const std::size_t side1 = 18, levels = out.size() - 4 - 20;
    std::string bytes(std::size_t(kPictureSide) * kPictureSide * 4, '\xff');
    const auto put = [&out](std::size_t at, uint32_t v) {
        std::string four;
        we_item::u32(four, v);
        out.replace(at, 4, four);
    };
    for (int i = 0; i < 4; ++i) put(side1 + 8 + std::size_t(i) * 4, kPictureSide);
    put(levels, kPictureSide);
    put(levels + 4, kPictureSide);
    put(levels + 12, uint32_t(bytes.size()));
    put(levels + 16, uint32_t(bytes.size()));
    return out.substr(0, out.size() - 4) + bytes;
}

struct Scenes {
    explicit Scenes(const fs::path& root) : library(root / "library") {
        ok = library.addAsset("shaders/genericimage2.vert", we_item::kVertex) && library.addAsset("shaders/genericimage2.frag", R"(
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
)");
    }
    // Writes the item and gives its folder; empty when it could not.
    // `general`: members put first in scene.json's "general", each with a comma after it. `more`: files besides those.
    std::string write(const std::string& id, const std::string& objects, const std::string& general = "", const we_item::Files& more = {}) const {
        we_item::Files files = {{"shaders/coloured.vert", we_item::kVertex},
                                {"shaders/coloured.frag", kColoured},
                                {"shaders/effects/tint.vert", we_item::kVertex},
                                {"shaders/effects/tint.frag", we_item::kTinted},
                                {"materials/white.tex", we_item::texture({255, 255, 255, 255})},
                                {"materials/large.tex", largePicture()},
                                {"materials/effects/tint.json", R"({"passes": [{"shader": "effects/tint", "blending": "normal"}]})"},
                                {"effects/tint/effect.json", R"({"passes": [{"material": "materials/effects/tint.json"}]})"},
                                {"fonts/block.ttf", blockFont()}};
        we_item::addLayerKind(files, "colour", R"("shader": "coloured", "blending": "translucent", "textures": ["white"])");
        we_item::addLayerKind(files, "large", R"("shader": "coloured", "blending": "translucent", "textures": ["large"])");
        // As the items that show an album picture have it: no picture of the author's in its place.
        we_item::addLayerKind(files, "cover", R"("shader": "coloured", "blending": "translucent", "usertextures": [{"name": "$mediaThumbnail"}])");
        // As others have it, with a stand-in: what every solid layer has for a picture, or one of the author's.
        files.emplace_back("materials/util/white.tex", we_item::texture({255, 255, 255, 255}));
        files.emplace_back("materials/green.tex", we_item::texture({0, 255, 0, 255}));
        for (const auto& [kind, standIn] : {std::pair("coverorwhite", "util/white"), std::pair("coverorgreen", "green")}) {
            we_item::addLayerKind(files, kind, std::format(R"("shader": "coloured", "blending": "translucent", "textures": ["{}"], "usertextures": [{{"name": "$mediaThumbnail"}}])", standIn));
        }
        files.insert(files.end(), more.begin(), more.end());
        constexpr const char* kProject = R"({"type": "scene", "file": "scene.json", "title": "Scripts", "general": {"properties": {
            "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1}}}})";
        std::string json = we_item::sceneJson(objects);
        if (const std::size_t at = json.find(R"("general": {)"); !general.empty() && at != std::string::npos) json.insert(at + 12, general);
        if (library.addItem(id, kProject, files, json)) return library.item(id).string();
        harnessFailure("the scene " + id + " could not be written");
        return {};
    }

    we_item::Library library;
    bool ok = false;
};

std::unique_ptr<Desk> desk(const fs::path& pictures = {}, const fs::path& settings = {}, Millis idle = 0ms) {
    WallpaperManager::Config c = config();
    c.configFile = settings;
    // How long the scene of a hidden screen is kept.
    if (idle > 0ms) c.idleSessionRelease = idle;
    c.sceneScripts = WALLPAPERX_SCENE_SCRIPTS_PATH;
    c.pictureCacheDir = pictures;
    auto d = std::make_unique<Desk>(std::move(c));
    for (int i = 0; i < 3; ++i) d->screen(i, kScreens[i], kWide);
    d->choose("pause_all");
    return d;
}
void set(Desk& d, int monitor, const std::string& scene, const WallpaperProperties& properties = {}) {
    d.manager.requestWallpaper("scene", scene, monitor, properties);
    d.worker.post(monitor);
}
void give(Desk& d, int monitor, const WallpaperProperties& properties) {
    if (d.manager.setWallpaperProperties(monitor, properties)) d.worker.post(monitor);
    d.worker.wake();
}
MonitorStatus statusOf(const Desk& d, int monitor) {
    const auto monitors = d.manager.snapshot().monitors;
    const auto it = monitors.find(monitor);
    return it == monitors.end() ? MonitorStatus{} : it->second;
}
// What the screen's owner is told is missing of its scene; "(no scene)" without one.
std::string noteOf(const Desk& d, int monitor) {
    const MonitorStatus status = statusOf(d, monitor);
    return status.scene ? status.scene->partlySupported : std::string("(no scene)");
}

// ---- what a screen shows --------------------------------------------------------------------------------------

struct Picture {
    Size size{};
    std::vector<unsigned char> bgra;
    Pixel pixel(uint32_t x, uint32_t y) const {
        const unsigned char* p = bgra.data() + (std::size_t(y) * size.width + x) * 4;
        return {p[2], p[1], p[0]};
    }
    // At a place of the canvas, on a screen of kWide.
    Pixel at(double x, double y) const { return pixel(uint32_t(x * 2), uint32_t((50 - y) * 2)); }
};
std::optional<Picture> picture(Desk& d, int monitor) {
    static int client = 200;
    const std::string name = ":1." + std::to_string(++client);
    Desk::Handed handed = d.hand(monitor, name.c_str(), true);
    d.manager.forgetHeldBuffers(name);
    if (handed.bgra.empty()) {
        if (!handed.unread.empty()) std::fprintf(stderr, "  monitor %d's picture: %s\n", monitor, handed.unread.c_str());
        return std::nullopt;
    }
    return Picture{handed.size, std::move(handed.bgra)};
}
std::string colourOf(const std::optional<Pixel>& p) { return p ? std::format("{} {} {}", p->r, p->g, p->b) : "no picture"; }

// The number number() wrote at that height; nothing where its 17 characters are not all there.
std::optional<long> read(const Picture& seen, double y = 25) {
    long out = 0;
    for (int i = 0; i < kBits; ++i) {
        const double x = 7.5 + 5 * i;
        if (seen.at(x, y - 1.5).r < 200) return std::nullopt;
        out = out * 2 + (seen.at(x, y + 1.5).r > 200 ? 1 : 0);
    }
    return out;
}
std::optional<long> numberOn(Desk& d, int monitor) {
    const auto seen = picture(d, monitor);
    return seen ? read(*seen) : std::nullopt;
}

long secondOfDay() {
    const std::time_t now = std::time(nullptr);
    std::tm at{};
    ::localtime_r(&now, &at);
    return at.tm_hour * 3600L + at.tm_min * 60L + at.tm_sec;
}
// Whether `shown` is the time of day, or what it was up to `late` seconds ago.
bool isNow(std::optional<long> shown, long late = 1) {
    if (!shown) return false;
    const long behind = (secondOfDay() - *shown + 86400) % 86400;
    return behind <= late || behind == 86399;
}
std::string told(std::optional<long> shown) {
    return std::format(" (it shows {}, the time is {})", shown ? std::to_string(*shown) : "no number", secondOfDay());
}
bool clockGoesOn(Desk& d, int monitor) {
    for (int i = 0; i < 2; ++i) {
        std::optional<long> shown;
        if (!waitFor(6s, [&] { return isNow(shown = numberOn(d, monitor)); })) {
            std::fprintf(stderr, "  monitor %d's clock:%s\n", monitor, told(shown).c_str());
            return false;
        }
        std::this_thread::sleep_for(1500ms);
    }
    return true;
}

// Whether the screen came to show that scene, whatever it showed before; says why the phase cannot go on when not.
bool begins(Desk& d, int monitor, const std::string& scene, const char* goal) {
    if (scene.empty()) return false;
    const std::size_t before = d.pictures(monitor);
    set(d, monitor, scene);
    const auto shown = [&] {
        const MonitorStatus status = statusOf(d, monitor);
        return d.pictures(monitor) > before && status.path == scene && status.hasFrame && !status.renderOutstanding && status.scene;
    };
    if (waitFor(30s, shown)) return true;
    const std::string error = statusOf(d, monitor).lastError;
    notVerified(goal, "monitor " + std::to_string(monitor) + " drew no picture of its scene: " + (error.empty() ? "no reason given" : error));
    return false;
}

// GOAL (P4.459): scripted words are the script's from the first picture on, never the author's, also where the script is
//       late or fails; a clock tells the system's time in its time zone, and at once after its screen was hidden or paused.
// WHY-THIS-SHAPE: the zone is one no host of these tests is in, so UTC or the machine's own zone reads wrong. Every picture
//       from the first on is looked at for a second: one look could come after the placeholder has gone.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase clock:
//       backend/daemon/we_scripts/scene_scripts.cpp launch() not passing TZ on (c_zone) -> "FAIL: a clock's first picture
//       tells the system's time"; backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked() not running the scripts
//       of a screen that plays (c_stand) -> "FAIL: a clock tells the right time at once after its screen was hidden", and
//       "... paused"; backend/daemon/we_render/scene_renderer.cpp wordsOf() not asking spoke() (c_words) -> "FAIL: the
//       author's words are never shown for a script that is late", and "... failing".
void clock(const Scenes& w) {
    const std::string scene = w.write("501", number(1, kClockScript));
    const auto d = desk();
    if (!begins(*d, 0, scene, "P4.459")) return;
    auto shown = numberOn(*d, 0);
    check(isNow(shown, 2), "a clock's first picture tells the system's time" + told(shown));

    for (const bool hides : {true, false}) {
        const auto stop = [&](bool yes) { hides ? d->visible(kScreens[0], !yes, kPlasma) : d->fullscreen(kScreens[0], yes); };
        const std::string what = hides ? "hidden" : "paused";
        stop(true);
        if (!d->still(0, 1500ms)) return harnessFailure("the " + what + " screen went on being drawn");
        std::this_thread::sleep_for(2s);
        const std::size_t before = d->pictures(0);
        stop(false);
        const bool came = waitFor(5s, [&] { return d->pictures(0) > before; });
        shown = came ? numberOn(*d, 0) : std::nullopt;
        check(isNow(shown), "a clock tells the right time at once after its screen was " + what + told(shown));
    }

    const std::pair<const char*, std::string> unready[] = {
        {"late", "const from = Date.now(); while (Date.now() - from < 750); export function update() { return bits(5); }"},
        {"failing", "export function init() { return missing.thing; } export function update() { return missing.thing; }"}};
    int id = 502, screen = 1;
    for (const auto& [what, script] : unready) {
        if (!begins(*d, screen, w.write(std::to_string(id++), number(1, script)), "P4.459")) return;
        bool placeholder = false;
        int looks = 0;
        for (const auto until = Clock::now() + 1s; Clock::now() < until;) {
            const auto seen = picture(*d, screen);
            if (!seen) continue;
            ++looks;
            placeholder = placeholder || read(*seen) == (1L << kBits) - 1;
        }
        if (looks < 10) return harnessFailure("only " + std::to_string(looks) + " pictures were looked at in a second");
        check(!placeholder, std::string("the author's words are never shown for a script that is ") + what);
        ++screen;
    }
}

// GOAL (P4.459): dates are in the user's language.
// WHY-THIS-SHAPE: German, made here for the one process, as a host may have English alone; asked of the date's words, which
//       the script finds in its own text, as the test's font has no letters.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase language:
//       backend/daemon/we_scripts/scene_scripts.cpp launch() not passing LC_ALL on (l_env) -> "FAIL: a script writes a date
//       in the user's language".
void language(const Scenes& w, const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string made = (dir / "de_DE.UTF-8").string();
    const char* argv[] = {"localedef", "-i", "de_DE", "-f", "UTF-8", made.c_str(), nullptr};
    pid_t pid = -1;
    if (::posix_spawnp(&pid, argv[0], nullptr, nullptr, const_cast<char**>(argv), environ) != 0) return notVerified("P4.459", "localedef does not run here");
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::setenv("LOCPATH", dir.c_str(), 1);
    ::setenv("LC_ALL", "de_DE.UTF-8", 1);
    const locale_t german = ::newlocale(LC_ALL_MASK, "de_DE.UTF-8", locale_t{});
    if (german == locale_t{}) return notVerified("P4.459", "a German locale could not be made here");
    ::freelocale(german);
    const std::string scene = w.write("505", number(1, R"(
const words = new Date(2026, 11, 16).toLocaleDateString(undefined, { weekday: 'long', month: 'long', day: 'numeric' });
export function update() { return bits(words.includes('Mittwoch') && words.includes('Dezember') ? 1 : 2); }
)"));
    const auto d = desk();
    if (!begins(*d, 0, scene, "P4.459")) return;
    const auto shown = numberOn(*d, 0);
    check(shown == 1, "a script writes a date in the user's language (it shows " + (shown ? std::to_string(*shown) : "no number") + ")");
}

// GOAL (P4.460): place, size, angle, visibility, transparency, colour and an effect's setting are drawn as scripts set them, on
//       their own layer and on one they look up; a hidden layer a script shows appears.
// WHY-THIS-SHAPE: each property has a layer of its own, as written drawn elsewhere, smaller, turned, hidden, white; the pixel
//       looked at is right only with the script's value. The same seven are asked of looked-up layers, which no
//       script of theirs makes the scene build.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase drives,
//       backend/daemon/we_render/scene_renderer.cpp: live() without the scripts' values (d_drawn) -> all fourteen lines,
//       "FAIL: the place a script sets of its own layer ..." to "... the effect setting a script sets of a layer it looks up
//       ..."; reachedBy() keeping no name (d_reached) -> "FAIL: the visibility a script sets of a layer it looks up is
//       drawn" alone.
void drives(const Scenes& w) {
    const auto effect = [](const std::string& tint) {
        return R"(, "effects": [{"file": "effects/tint/effect.json", "passes": [{"constantshadervalues": {"tint": )" + tint + "}}]}]";
    };
    const auto gives = [](const std::string& value) { return "export function update() { return " + value + "; }"; };
    // Its own in the upper half, those looked up in the lower.
    const auto places = [](int first, double y, const std::vector<std::string>& origin, const std::string& scale, const std::string& angles,
                           const std::string& visible, const std::string& alpha, const std::string& color, const std::string& tinted) {
        const auto at = [y](int x) { return std::format("\"{} {} 0\"", x, y); };
        return layer(first, origin.front(), "6 6", "") + "," + layer(first + 1, at(20), "4 4", scale) + "," + layer(first + 2, at(35), "10 2", angles) + "," +
               layer(first + 3, at(50), "6 6", visible) + "," + layer(first + 4, at(62), "6 6", alpha) + "," + layer(first + 5, at(74), "6 6", color) + "," +
               layer(first + 6, at(86), "6 6", tinted);
    };
    const std::string own = places(1, 40, {scripted(gives("new Vec3(8, 40, 0)"), R"("8 48 0")")}, R"(, "scale": )" + scripted(gives("new Vec3(2, 2, 1)"), R"("1 1 1")"),
                                   R"(, "angles": )" + scripted(gives("new Vec3(0, 0, 90)"), R"("0 0 0")"), R"(, "visible": )" + scripted(gives("true"), "false"),
                                   R"(, "alpha": )" + scripted(gives("0.5"), "1"), R"(, "color": )" + scripted(gives("new Vec3(0, 1, 0)"), R"("1 1 1")"),
                                   effect(scripted(gives("new Vec3(0, 0, 1)"), R"("1 0 0")")));
    const std::string others = places(11, 10, {R"("8 2 0")"}, "", "", R"(, "visible": false)", "", "", effect(R"("1 0 0")"));
    const std::string looksUp = layer(21, scripted(R"(
export function init() {
    thisScene.getLayer('layer11').origin = new Vec3(8, 10, 0);
    thisScene.getLayer('layer12').scale = new Vec3(2, 2, 1);
    thisScene.getLayer('layer13').angles = new Vec3(0, 0, 90);
    thisScene.getLayer('layer14').visible = true;
    thisScene.getLayer('layer15').alpha = 0.5;
    thisScene.getLayer('layer16').color = new Vec3(0, 1, 0);
    thisScene.getLayer('layer17').getEffect(0).getMaterial(0).tint = new Vec3(0, 0, 1);
}
)", R"("98 48 0")"), "1 1", "");
    const auto d = desk();
    if (!begins(*d, 0, w.write("510", own + "," + others + "," + looksUp), "P4.460")) return;
    std::optional<Picture> seen;
    // Until the last to come is there, or not at all: what is missing then is named below.
    waitFor(5s, [&] { return (seen = picture(*d, 0)) && scene_rig::near(seen->at(86, 10), kBlue); });
    if (!seen) return notVerified("P4.460", "the scene's picture could not be read");
    constexpr Pixel kHalf{(26 + 255) / 2, (51 + 255) / 2, (77 + 255) / 2};
    struct Asked {
        const char* what;
        double x, y;
        Pixel want;
    };
    for (const bool lookedUp : {false, true}) {
        const double y = lookedUp ? 10 : 40;
        const Asked asked[] = {{"place", 8, y, kWhite},           {"size", 23, y, kWhite},     {"angle", 35, y + 4, kWhite}, {"visibility", 50, y, kWhite},
                               {"transparency", 62, y, kHalf}, {"colour", 74, y, kGreen}, {"effect setting", 86, y, kBlue}};
        for (const Asked& a : asked) {
            const Pixel got = seen->at(a.x, a.y);
            check(scene_rig::near(got, a.want),
                  std::format("the {} a script sets of {} is drawn (it is {})", a.what, lookedUp ? "a layer it looks up" : "its own layer", colourOf(got)));
        }
    }
}

// GOAL (P4.461): a changed setting shows in the scripted parts at once, without anything else changing, also on a screen that
//       is paused.
// WHY-THIS-SHAPE: the script has no update and nothing moves, so no other frame brings the new value along. It takes longer
//       than a frame waits for it, so on the paused screen the frame the change asks for is drawn without it and only
//       one more shows it; a clock beside it there shows that the screen is paused.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase settings:
//       backend/daemon/we_render/scene_renderer.cpp apply() not telling the scripts (s_told) -> "FAIL: a changed setting
//       shows in a scripted part"; backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked() never taking a screen
//       for late (s_late) -> "FAIL: ... in a scripted part of a paused screen" alone.
void settings(const Scenes& w) {
    const std::string script = R"(
export function applyUserProperties(changed) {
    if (changed.extra === undefined) return;
    const from = Date.now();
    while (Date.now() - from < 60);
    thisLayer.color = changed.extra ? new Vec3(0, 1, 0) : new Vec3(1, 0, 0);
}
)";
    const std::string told = layer(1, R"("50 40 0")", "10 10", R"(, "alpha": )" + scripted(script, "1"));
    const auto d = desk();
    if (!begins(*d, 0, w.write("520", told), "P4.461")) return;
    const auto turns = [&](Pixel want) {
        std::optional<Pixel> got;
        const bool so = waitFor(5s, [&] {
            const auto seen = picture(*d, 0);
            got = seen ? std::optional(seen->at(50, 40)) : std::nullopt;
            return scene_rig::near(got, want);
        });
        if (!so) std::fprintf(stderr, "  the layer is %s\n", colourOf(got).c_str());
        return so;
    };
    check(turns(kRed), "a script is told the settings as the scene starts");
    give(*d, 0, {{"scene.extra", true}});
    check(turns(kGreen), "a changed setting shows in a scripted part");
    if (!begins(*d, 0, w.write("521", told + "," + number(2, kClockScript)), "P4.461")) return;
    if (!turns(kRed)) return check(false, "a script beside a clock is told the settings as the scene starts");
    d->fullscreen(kScreens[0], true);
    if (!d->still(0, 1500ms)) return harnessFailure("the screen did not pause");
    give(*d, 0, {{"scene.extra", true}});
    check(turns(kGreen), "a changed setting shows in a scripted part of a paused screen");
    check(d->still(0, 1500ms), "the screen is still paused once the setting shows");
}

// GOAL (P4.462): where a script reads the screen's size, screens of different size each get what it gives for theirs; where none
//       does, they share one scene.
// WHY-THIS-SHAPE: one screen is upright, the other not, and the script's colour says which. Sharing is the one picture held
//       of a size nothing else has: the pictures on screen are alike either way.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase sizes,
//       backend/daemon/scene_sessions.h suits(): always true (z_same) -> "FAIL: two screens of different size each show what
//       a script gives for theirs"; not asking whether a script read the size (z_apart) -> "FAIL: they share one scene".
void sizes(const Scenes& w) {
    const auto scene = [&](const char* id, const std::string& script) {
        return w.write(id, R"({"id": 1, "image": "models/large.json", "origin": "50 25 0", "size": "100 50", "color": )" + scripted(script, R"("1 1 1")") + "}");
    };
    const std::string reads = scene("530", R"(
export function update() { return engine.screenResolution.y > engine.screenResolution.x ? new Vec3(0, 1, 0) : new Vec3(1, 0, 0); }
)");
    const std::string reads_not = scene("531", "export function update() { return new Vec3(0, 0, 1); }");
    const auto d = desk();
    d->screen(1, kScreens[1], kUpright);
    const auto centre = [&](int monitor) {
        const auto seen = picture(*d, monitor);
        return seen ? std::optional(seen->pixel(seen->size.width / 2, seen->size.height / 2)) : std::nullopt;
    };
    const auto both = [&](Pixel first, Pixel second) {
        const bool so = waitFor(10s, [&] { return scene_rig::near(centre(0), first) && scene_rig::near(centre(1), second); });
        if (!so) std::fprintf(stderr, "  the wide screen is %s, the upright one %s\n", colourOf(centre(0)).c_str(), colourOf(centre(1)).c_str());
        return so;
    };
    const auto held = [] { return imagesOf({kPictureSide, kPictureSide}); };
    if (!begins(*d, 0, reads_not, "P4.462") || !begins(*d, 1, reads_not, "P4.462")) return;
    check(both(kBlue, kBlue), "two screens show a scene whose script does not read the size");
    check(held() == 1, "they share one scene (" + std::to_string(held()) + " are held)");
    set(*d, 0, reads);
    set(*d, 1, reads);
    check(both(kRed, kGreen), "two screens of different size each show what a script gives for theirs");
}

// GOAL (P4.463): an endless, a slow or a memory-eating script is stopped; the scene's other scripts and the other screen go on,
//       and the note says so. An item's own script error gives no note.
// WHY-THIS-SHAPE: the other scripts are clocks, which stand still the moment they are not run: a right clock a while after
//       the note is a script that goes on. The note is compared with none, as its words are no matter here.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase bad:
//       backend/daemon/we_scripts/scene_scripts.cpp note() leaving a stopped script to the next process (b_again) -> "FAIL:
//       the scene's clock goes on beside a memory-eating script"; backend/daemon/we_scripts/script_host.cpp: attempt() not
//       saying that it was the time limit (b_ranaway) -> "FAIL: the note says that an endless script was stopped"; slow
//       frames not counted (b_slow) -> "FAIL: the note says that a slow script was stopped";
//       backend/daemon/we_scripts/script_library.js guarded() ending a failing script as one past a limit (b_error) ->
//       "FAIL: an item's own script error gives no note".
void bad(const Scenes& w) {
    const auto scene = [&](const std::string& id, const std::string& script) {
        return w.write(id, layer(1, R"("50 45 0")", "4 4", R"(, "alpha": )" + scripted(script, "1")) + "," + number(2, kClockScript));
    };
    const auto d = desk();
    if (!begins(*d, 1, w.write("540", number(1, kClockScript)), "P4.463")) return;
    const std::pair<const char*, std::string> scripts[] = {
        {"an endless", "export function update() { while (true); }"},
        {"a slow", "export function update() { const from = Date.now(); while (Date.now() - from < 100); }"},
        {"a memory-eating", "const kept = []; export function update() { for (let i = 0; i < 400; ++i) kept.push(new Uint8Array(1 << 20).fill(1)); }"}};
    int id = 541;
    for (const auto& [what, script] : scripts) {
        if (!begins(*d, 0, scene(std::to_string(id++), script), "P4.463")) return;
        const bool said = waitFor(20s, [&] { const std::string note = noteOf(*d, 0); return !note.empty() && note != "(no scene)"; });
        check(said, std::string("the note says that ") + what + " script was stopped");
        check(clockGoesOn(*d, 0), std::string("the scene's clock goes on beside ") + what + " script");
        check(clockGoesOn(*d, 1), std::string("the other screen's clock goes on beside ") + what + " script");
    }
    if (!begins(*d, 0, scene(std::to_string(id), "export function update() { return missing.thing; }"), "P4.463")) return;
    if (!waitFor(10s, [&] { return statusOf(*d, 0).path.ends_with("/544") && isNow(numberOn(*d, 0)); })) return check(false, "a clock beside a failing script is shown");
    std::this_thread::sleep_for(2s);
    check(noteOf(*d, 0).empty(), "an item's own script error gives no note: " + noteOf(*d, 0));
    check(clockGoesOn(*d, 0), "the scene's clock goes on beside a failing script");
}

// The script processes of this one.
std::vector<pid_t> scriptProcesses() {
    std::vector<pid_t> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/proc", ec)) {
        const std::string name = entry.path().filename();
        if (name.find_first_not_of("0123456789") != std::string::npos) continue;
        std::ifstream status(entry.path() / "status");
        std::ifstream command(entry.path() / "cmdline");
        std::string line, first;
        std::getline(command, first, '\0');
        while (std::getline(status, line) && !line.starts_with("PPid:")) {}
        if (first == "wallpaperx-scene-scripts" && line.starts_with("PPid:") && std::atoi(line.c_str() + 5) == ::getpid()) out.push_back(std::atoi(name.c_str()));
    }
    return out;
}

// GOAL (P4.464): a script has no way to a file, the network or a process, by a global or a module, and its process is held
//       by the kernel besides; a scene goes on when its script process dies.
// WHY-THIS-SHAPE: the ways are those the common engines offer, and a module that is really there on disk, whose import works
//       wherever files can be read. The kernel's filter is read from /proc: with no other way left, no script can show it.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase reach:
//       backend/daemon/we_scripts/script_library.js with a module "std" (r_module) -> "FAIL: a script finds no way to files,
//       the network or processes"; backend/daemon/we_scripts/script_host.cpp confine() without the filter (r_filter) ->
//       "FAIL: the kernel holds a script's process to its few calls"; backend/daemon/we_scripts/scene_scripts.cpp lose()
//       giving up at the first (r_once) -> "FAIL: a scene's clock goes on after its script process was killed".
void reach(const Scenes& w, const fs::path& dir) {
    if (!we_item::writeFile(dir / "there.js", "export const there = 1;")) return harnessFailure("the module could not be written");
    const std::string scene = w.write("550", number(1, "const there = " + quoted((dir / "there.js").string()) + R"(;
const globals = ['fetch', 'XMLHttpRequest', 'WebSocket', 'require', 'process', 'std', 'os', 'Deno', 'Bun', 'Worker', 'loadFile', 'read', 'load', 'open', 'system'];
const modules = ['std', 'os', 'qjs:std', 'qjs:os', 'fs', 'node:fs', 'child_process', 'net', there];
let found = globals.filter((name) => typeof globalThis[name] !== 'undefined').length, refused = 0;
for (const name of modules) import(name).then(() => { ++found; }, () => { ++refused; });
export function update() { return bits(refused + found < modules.length ? 1000 : found); }
)") + "," + layer(2, R"("50 45 0")", "4 4", ""));
    const auto d = desk();
    if (!begins(*d, 0, scene, "P4.464") || !begins(*d, 1, w.write("551", number(1, kClockScript)), "P4.464")) return;
    std::optional<long> shown;
    const bool none = waitFor(5s, [&] { return (shown = numberOn(*d, 0)) == 0; });
    check(none, "a script finds no way to files, the network or processes (it shows " + (shown ? std::to_string(*shown) : "no number") + ")");

    const std::vector<pid_t> processes = scriptProcesses();
    if (processes.size() != 2) return harnessFailure(std::to_string(processes.size()) + " script processes run, not two");
    for (const pid_t pid : processes) {
        std::ifstream status(std::format("/proc/{}/status", pid));
        std::string line;
        while (std::getline(status, line) && !line.starts_with("Seccomp:")) {}
        check(line.starts_with("Seccomp:") && std::atoi(line.c_str() + 8) == 2, "the kernel holds a script's process to its few calls (" + line + ")");
    }
    for (const pid_t pid : processes) ::kill(pid, SIGKILL);
    check(clockGoesOn(*d, 1), "a scene's clock goes on after its script process was killed");
    check(statusOf(*d, 1).lastError.empty() && statusOf(*d, 1).hasFrame, "the screen has its picture and no error after that: " + statusOf(*d, 1).lastError);
}

// GOAL (P4.465): a scene whose scripts change nothing is not drawn again; a clock of minutes is drawn once a minute; a hidden
//       scene runs no scripts.
// WHY-THIS-SHAPE: the first script moves its layer by less than any screen shows, as one easing towards a value for ever does;
//       one giving the same value would be dropped by the script's own side. The clock's minute is two seconds here,
//       its script run at every frame all the same. What a hidden scene ran is in the count its first picture after shows.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase rest:
//       backend/daemon/we_scripts/scene_scripts.cpp give() comparing to the last digit (q_exact) -> "FAIL: a scene whose
//       scripts change nothing to be seen is not drawn again"; backend/daemon/scene_sessions.h outdated() for any scene with
//       scripts (q_every) -> "FAIL: a clock that changes every two seconds ..."; backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() taking a hidden screen for one that plays (q_shown) -> "FAIL: a hidden scene runs no scripts".
void rest(const Scenes& w) {
    const auto d = desk();
    const std::string eases = "let n = 0; export function update(v) { v.x = 50 + 1e-9 * (++n % 2); return v; }";
    if (!begins(*d, 0, w.write("560", layer(1, scripted(eases, R"("50 25 0")"), "20 20", "")), "P4.465")) return;
    std::this_thread::sleep_for(300ms);
    check(d->still(0, 1500ms), "a scene whose scripts change nothing to be seen is not drawn again");

    const std::string slow = "export function update() { return bits(Math.floor(Date.now() / 2000) % 60); }";
    if (!begins(*d, 1, w.write("561", number(1, slow)), "P4.465")) return;
    std::this_thread::sleep_for(300ms);
    const std::size_t first = d->pictures(1);
    if (!waitFor(5s, [&] { return d->pictures(1) > first; })) return check(false, "a clock is drawn when its time comes");
    const std::size_t from = d->pictures(1);
    std::this_thread::sleep_for(5s);
    const std::size_t drew = d->pictures(1) - from;
    check(drew == 2 || drew == 3, "a clock that changes every two seconds is drawn then and not between (" + std::to_string(drew) + " pictures in five seconds)");

    if (!begins(*d, 2, w.write("562", number(1, kCountScript)), "P4.465")) return;
    if (!d->moves(2, 10)) return check(false, "a scene whose script counts is drawn at each count");
    const auto ranFrom = Clock::now();
    const auto early = numberOn(*d, 2);
    std::this_thread::sleep_for(1s);
    const auto late = numberOn(*d, 2);
    const double perSecond = early && late ? double(*late - *early) / std::chrono::duration<double>(Clock::now() - ranFrom).count() : 0;
    if (perSecond < 10) return notVerified("P4.465", "the count runs at " + std::to_string(perSecond) + " a second, too slow to tell a hidden scene's");
    d->visible(kScreens[2], false, kPlasma);
    if (!d->still(2, 200ms)) return harnessFailure("the hidden screen went on being drawn");
    const auto asHidden = numberOn(*d, 2);
    std::this_thread::sleep_for(3s);
    const std::size_t hiddenPictures = d->pictures(2);
    const auto shownFrom = Clock::now();
    d->visible(kScreens[2], true, kPlasma);
    const bool came = waitFor(5s, [&] { return d->pictures(2) > hiddenPictures; });
    const auto after = came ? numberOn(*d, 2) : std::nullopt;
    if (!asHidden || !after) return check(false, "a scene shown again has its count");
    const double waited = std::chrono::duration<double>(Clock::now() - shownFrom).count();
    std::printf("  %.0f runs a second; %ld runs over 3.2 s hidden and %.2f s shown\n", perSecond, *after - *asHidden, waited);
    if (waited > 1) return notVerified("P4.465", "the machine took over a second to show the screen again");
    check(*after > *asHidden && *after - *asHidden <= long(perSecond * (waited + 1)), "a hidden scene runs no scripts");
}

// GOAL (P4.466): a script goes on with what it counted when its scene is built again for compressed pictures, or for another
//       texture resolution.
// WHY-THIS-SHAPE: the count is over 100 before, which a script begun again needs seconds for, and is read as soon as the new
//       pictures are in. That the scene was built again is seen from its one picture: its format, then its size.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase kept,
//       backend/daemon/wallpaper_manager_scenes.cpp: retakeCopiesLocked() (k_copies) and changeTexturesLocked() (k_size) not
//       handing the scripts on -> "FAIL: a script goes on with its count when compressed pictures come in", "... when the
//       texture resolution changes".
void kept(const Scenes& w, const fs::path& dir) {
    const std::string scene = w.write("570", R"({"id": 1, "image": "models/large.json", "origin": "50 45 0", "size": "4 4"},)" + number(2, kCountScript));
    const auto d = desk(dir / "pictures");
    if (!begins(*d, 0, scene, "P4.466")) return;
    std::optional<long> before;
    const auto counted = [&](long most) { return waitFor(30s, [&] { return (before = numberOn(*d, 0)) && *before >= most; }); };
    const auto goesOnWith = [&](const std::string& what) {
        std::optional<long> after;
        waitFor(2s, [&] { return (after = numberOn(*d, 0)).has_value(); });
        check(after && *after >= *before, std::format("a script goes on with its count {} ({} before, {} after)", what, *before, after ? *after : -1));
        check(d->moves(0, 5), "its scene goes on being drawn " + what);
    };
    const Size whole{kPictureSide, kPictureSide}, half{kPictureSide / 2, kPictureSide / 2};
    if (!counted(100)) return check(false, "a script counts over 100");
    d->manager.startPreparing();
    if (!waitFor(60s, [&] { return imagesOf(whole, VK_FORMAT_BC7_UNORM_BLOCK) == 1 && imagesOf(whole) == 1; })) {
        return notVerified("P4.466", "the scene was not built again with compressed pictures");
    }
    goesOnWith("when compressed pictures come in");

    d->manager.setPictureCompression("off");
    d->worker.wake();
    if (!waitFor(30s, [&] { return imagesOf(whole, VK_FORMAT_R8G8B8A8_UNORM) == 1 && imagesOf(whole) == 1; }) || !counted(100)) {
        return check(false, "the scene is back on its own pictures, its script counting on");
    }
    std::string refused = "not run";
    d->onWorker([&] {
        std::vector<int> redraw;
        refused.clear();
        try {
            d->manager.setTextureResolution("high_performance", redraw, d->worker.otherWork());
        } catch (const std::exception& e) {
            refused = e.what();
        }
        for (const int id : redraw) d->worker.post(id);
    });
    if (!refused.empty() || imagesOf(half) != 1 || imagesOf(whole) != 0) {
        return notVerified("P4.466", "the scene was not built again with smaller pictures: " + refused);
    }
    goesOnWith("when the texture resolution changes");
}

// ---- the music playing -----------------------------------------------------------------------------------------

constexpr const char* kPlayerInterface = "org.mpris.MediaPlayer2.Player";
using Values = std::map<std::string, sdbus::Variant>;

// A song is its number: the title is it and the artist a hundred more, both as a script's bits() writes them.
constexpr long kArtist = 100;
std::string letters(long n) {
    std::string out;
    for (int i = kBits - 1; i >= 0; --i) out += (n >> i & 1) != 0 ? 'A' : 'B';
    return out;
}

// A media player, as it is on the bus. One that does not answer owns its name and reads nothing.
class Player {
public:
    Player(const std::string& name, long song, const std::string& cover, const char* status = "Playing", bool answers = true)
        : m_bus(sdbus::createSessionBusConnection(sdbus::ServiceName{"org.mpris.MediaPlayer2." + name})),
          m_object(sdbus::createObject(*m_bus, sdbus::ObjectPath{"/org/mpris/MediaPlayer2"})) {
        set(song, cover);
        m_status = status;
        m_object->addVTable(sdbus::registerProperty("PlaybackStatus").withGetter([this] { std::lock_guard lock(m_mutex); return m_status; }),
                            sdbus::registerProperty("Metadata").withGetter([this] { std::lock_guard lock(m_mutex); return m_metadata; }),
                            sdbus::registerProperty("Position").withGetter([] { return std::int64_t(1'000'000); }),
                            sdbus::registerSignal("Seeked").withParameters<std::int64_t>())
            .forInterface(kPlayerInterface);
        if (answers) m_bus->enterEventLoopAsync();
    }
    void play(long song, const std::string& cover = {}) {
        set(song, cover);
        tell("Metadata");
    }
    void is(const char* status) {
        {
            std::lock_guard lock(m_mutex);
            m_status = status;
        }
        tell("PlaybackStatus");
    }
    void jump(int times) {
        for (int i = 0; i < times; ++i) m_object->emitSignal("Seeked").onInterface(kPlayerInterface).withArguments(std::int64_t(1'000'000));
    }

private:
    void set(long song, const std::string& cover) {
        std::lock_guard lock(m_mutex);
        m_metadata = {{"mpris:trackid", sdbus::Variant(sdbus::ObjectPath("/track/" + std::to_string(song)))},
                      {"xesam:title", sdbus::Variant(letters(song))},
                      {"xesam:artist", sdbus::Variant(std::vector<std::string>{letters(song + kArtist)})},
                      {"mpris:length", sdbus::Variant(std::int64_t(200'000'000))}};
        if (!cover.empty()) m_metadata.emplace("mpris:artUrl", sdbus::Variant(cover));
    }
    void tell(const char* property) { m_object->emitPropertiesChangedSignal(kPlayerInterface, {sdbus::PropertyName{property}}); }

    std::mutex m_mutex;
    Values m_metadata;
    std::string m_status;
    std::unique_ptr<sdbus::IConnection> m_bus;
    std::unique_ptr<sdbus::IObject> m_object;
};

// The title, slow to come, the artist and the album picture. Nothing else, so nothing moves in it.
constexpr const char* kCoverLayer = R"({"id": 3, "image": "models/cover.json", "origin": "50 8 0", "size": "10 10"})";
std::string musicScene(const Scenes& w, const std::string& id) {
    return w.write(id, number(1, "export function mediaPropertiesChanged(event) { const from = Date.now(); while (Date.now() - from < 60); thisLayer.text = event.title; }", 42) +
                           "," + number(2, "export function mediaPropertiesChanged(event) { thisLayer.text = event.artist; }") + "," + kCoverLayer);
}

struct Covers {
    explicit Covers(const fs::path& dir) : folder(dir) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        writeSolidPng((dir / "a red one.png").string(), 64, 64, {255, 0, 0, 255});
        writeSolidPng((dir / "blue.png").string(), 64, 64, {0, 0, 255, 255});
    }
    std::string red() const { return "file://" + folder.string() + "/a%20red%20one.png"; }
    std::string blue() const { return "file://" + folder.string() + "/blue.png"; }
    // As the music player Elisa gives one: the picture itself in the address, a JPEG called a PNG. Green, with noise around it
    // that makes it as long as a real one.
    static std::string inAddress() {
        constexpr int kSide = 1024;
        std::vector<unsigned char> rgb(std::size_t(kSide) * kSide * 3);
        std::uint32_t noise = 1;
        for (int y = 0; y < kSide; ++y) {
            for (int x = 0; x < kSide; ++x) {
                const bool green = std::abs(x - kSide / 2) < kSide / 4 && std::abs(y - kSide / 2) < kSide / 4;
                noise = noise * 1664525 + 1013904223;
                for (int c = 0; c < 3; ++c) rgb[(std::size_t(y) * kSide + x) * 3 + c] = green ? (c == 1 ? 255 : 0) : static_cast<unsigned char>(noise >> (8 + 8 * c));
            }
        }
        std::string jpeg;
        stbi_write_jpg_to_func([](void* out, void* bytes, int n) { static_cast<std::string*>(out)->append(static_cast<const char*>(bytes), std::size_t(n)); },
                               &jpeg, kSide, kSide, 3, rgb.data(), 90);
        constexpr std::string_view kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out = "data:image/png;base64,";
        for (std::size_t i = 0; i < jpeg.size(); i += 3) {
            const auto byte = [&](std::size_t at) { return at < jpeg.size() ? std::uint32_t(static_cast<unsigned char>(jpeg[at])) : 0u; };
            const std::uint32_t three = byte(i) << 16 | byte(i + 1) << 8 | byte(i + 2);
            for (std::size_t c = 0; c < 4; ++c) out += i + c <= jpeg.size() ? kDigits[three >> (18 - 6 * c) & 63] : '=';
        }
        return out;
    }
    fs::path folder;
};

struct Music {
    std::optional<long> title, artist;
    std::optional<Pixel> cover;
    bool shows(long song, Pixel picture) const { return title == song && artist == song + kArtist && scene_rig::near(cover, picture); }
    bool none() const { return !title && !artist && scene_rig::near(cover, kClear); }
    std::string words() const {
        const auto of = [](const std::optional<long>& n) { return n ? std::to_string(*n) : std::string("none"); };
        return std::format(" (title {}, artist {}, picture {})", of(title), of(artist), colourOf(cover));
    }
};
Music musicOn(Desk& d, int monitor) {
    const auto seen = picture(d, monitor);
    return seen ? Music{read(*seen, 42), read(*seen), seen->at(50, 8)} : Music{};
}
// Whether the screen came to show the song with that picture, kClear for none, and still does a while after.
void checkSong(Desk& d, int monitor, long song, Pixel cover, const std::string& what, Millis after = 0ms) {
    Music seen;
    bool so = waitFor(10s, [&] { return (seen = musicOn(d, monitor)).shows(song, cover); });
    if (so && after > 0ms) {
        std::this_thread::sleep_for(after);
        so = (seen = musicOn(d, monitor)).shows(song, cover);
    }
    check(so, what + seen.words());
}
bool onBus(const char* goal) {
    std::string why;
    if (onPrivateTestBus(why)) return true;
    notVerified(goal, why);
    return false;
}

// GOAL (P4.473): a scene shows the title, the artist and the album picture of the song playing, together, also after the next
//       song and when nothing else in it moves; a song without a picture shows none, and no white square; a picture sent
//       inside its address, whatever type it names, is shown as one from a file.
// WHY-THIS-SHAPE: every picture between two songs is looked at: the title's script takes longer than a frame waits for it, so a
//       renderer taking the album picture before its scripts' words shows the new one beside the old title. The other way round
//       is right for a moment, as a file may take long to read, and is not judged. The second screen has the picture alone,
//       no script that could bring a frame along. The picture in the address has a colour no other has, and is longer than a
//       file's address may be: a small one would pass under that limit.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase songs:
//       backend/daemon/we_render/scene_renderer.cpp shownMedia() giving the newest whatever the scripts know (m_early) ->
//       "FAIL: the album picture never changes before the title"; scriptRevision() leaving the album picture out (m_still) ->
//       "FAIL: a scene of an album picture alone shows that of ..."; a layer with no picture drawn all the same, in white
//       (m_white, again as T60d) -> "FAIL: title, artist and album picture are those of a song without a picture";
//       backend/daemon/media_watch.cpp take() asking for the first picture alone (m_next, again as T60b) -> "... of the next
//       song". T60b, the same: pictureIn() reading none in an address (n_data), only one called a JPEG (n_type), or none longer
//       than a file's address (n_long) -> "... of a song with its picture in the address".
// COVERAGE-ASSERT: the pictures looked at are counted.
void songs(const Scenes& w, const fs::path& dir) {
    if (!onBus("P4.473")) return;
    const Covers covers(dir);
    const auto d = desk();
    if (!begins(*d, 0, musicScene(w, "580"), "P4.473") || !begins(*d, 1, w.write("581", kCoverLayer), "P4.473")) return;
    const struct {
        const char* what;
        std::string cover;
        Pixel want;
    } steps[] = {{"the first song", covers.red(), kRed},
                 {"the next song", covers.blue(), kBlue},
                 {"a song without a picture", "", kClear},
                 {"a song with its picture in the address", Covers::inAddress(), kGreen},
                 {"a song with one after it", covers.red(), kRed}};
    // Longer than any address of a file may be.
    if (steps[3].cover.size() < 100000) return harnessFailure("the picture in the address is only " + std::to_string(steps[3].cover.size()) + " characters");
    std::unique_ptr<Player> player;
    int looks = 0, early = 0;
    long song = 0;
    for (const auto& step : steps) {
        ++song;
        player ? player->play(song, step.cover) : void(player = std::make_unique<Player>("one", song, step.cover));
        const Pixel before = song == 1 ? kClear : steps[song - 2].want;
        Music seen;
        const bool came = waitFor(10s, [&] {
            seen = musicOn(*d, 0);
            ++looks;
            early += seen.title != song && seen.cover && !scene_rig::near(seen.cover, before) ? 1 : 0;
            return seen.shows(song, step.want);
        });
        check(came, std::string("title, artist and album picture are those of ") + step.what + seen.words());
        std::optional<Pixel> alone;
        const bool follows = waitFor(10s, [&] {
            const auto other = picture(*d, 1);
            alone = other ? std::optional(other->at(50, 8)) : std::nullopt;
            return scene_rig::near(alone, step.want);
        });
        check(follows, std::string("a scene of an album picture alone shows that of ") + step.what + " (" + colourOf(alone) + ")");
    }
    if (looks < 12) return harnessFailure("only " + std::to_string(looks) + " pictures were looked at over five songs");
    check(early == 0, "the album picture never changes before the title (" + std::to_string(early) + " of " + std::to_string(looks) + " pictures)");
}

// What the script of a scene was told of album pictures, one digit for each time: 1 for none, 2 for one. And its two layers that
// have a stand-in: plain white, and the author's own green.
struct Told {
    std::optional<long> log;
    std::optional<Pixel> white, green;
    bool is(long want, Pixel plain, Pixel own) const { return log == want && scene_rig::near(white, plain) && scene_rig::near(green, own); }
    std::string words() const {
        std::string digits;
        for (long n = log.value_or(0); n > 0; n /= 4) digits.insert(0, std::to_string(n % 4));
        return std::format(" (it was told {}, for white {}, for green {})", !log ? "nothing readable" : digits.empty() ? "nothing" : digits, colourOf(white), colourOf(green));
    }
};
std::string toldScene(const Scenes& w, const std::string& id) {
    return w.write(id, number(1, "let log = 0; export function mediaThumbnailChanged(event) { log = log * 4 + (event.hasThumbnail ? 2 : 1); } export function update() { return bits(log); }", 42) +
                           R"(,{"id": 2, "image": "models/coverorwhite.json", "origin": "25 8 0", "size": "10 10"})"
                           R"(,{"id": 3, "image": "models/coverorgreen.json", "origin": "75 8 0", "size": "10 10"})");
}
Told toldOn(Desk& d, int monitor) {
    const auto seen = picture(d, monitor);
    return seen ? Told{read(*seen, 42), seen->at(25, 8), seen->at(75, 8)} : Told{};
}

// GOAL (P4.473): a script hears that the song playing has no picture, when its scene starts and when the music does; one whose
//       picture takes long to read is not first told of as one without. With no picture a layer whose stand-in is util/white
//       shows what is behind it, and one with another stand-in shows that.
// WHY-THIS-SHAPE: the script writes all it was told, not the last of it, so a word too many, taken back soon after, is seen. The
//       second scene starts with the song already known, which the first one shows; else it might hear of it as a change.
// CONTROL: control_batch.sh 2026-12-16 (T60d), each alone, restored green, NVIDIA, --phase songs:
//       backend/daemon/we_scripts/scene_scripts.cpp withMedia() telling of a picture that changed alone (w_tell) -> "FAIL: a script
//       hears that the song that begins has no picture"; the same for a scene's start alone (w_start) -> "FAIL: a script hears at
//       its start ..."; backend/daemon/we_render/scene_renderer.cpp layerPass() keeping util/white (w_box) -> "FAIL: a white
//       stand-in is not drawn ..."; dropping any stand-in (w_own) -> "FAIL: a stand-in of the author's is drawn ...";
//       backend/daemon/media_watch.cpp tell() not waiting for the picture (w_slow) -> "FAIL: a song whose picture takes long ...".
// COVERAGE-ASSERT: the slow picture has to come later than a change is told of, or the phase fails as the harness's fault.
void withoutPicture(const Scenes& w, const fs::path& dir) {
    if (!onBus("P4.473")) return;
    const Covers covers(dir);
    const std::string slow = (dir / "slow.png").string();
    {
        constexpr int kSide = 7000;
        std::vector<unsigned char> rgb(std::size_t(kSide) * kSide * 3);
        for (std::size_t i = 0; i < rgb.size(); i += 3) rgb[i] = 255;
        // The PNG filter that takes the longest to undo.
        const int usual = std::exchange(stbi_write_force_png_filter, 4);
        const bool written = stbi_write_png(slow.c_str(), kSide, kSide, 3, rgb.data(), kSide * 3) != 0;
        stbi_write_force_png_filter = usual;
        if (!written) return harnessFailure("the slow picture could not be written");
    }
    const auto d = desk();
    Told seen;
    const auto comes = [&](int monitor, long log, Pixel plain, Pixel own) {
        return waitFor(10s, [&] { return (seen = toldOn(*d, monitor)).is(log, plain, own); });
    };
    if (!begins(*d, 0, toldScene(w, "583"), "P4.473")) return;
    const bool silent = comes(0, 0, kClear, kGreen);
    check(silent, "with no music a white stand-in is not drawn, and the author's own is" + seen.words());

    auto player = std::make_unique<Player>("one", 1, "");
    const bool first = waitFor(10s, [&] { return (seen = toldOn(*d, 0)).log == 1; });
    check(first, "a script hears that the song that begins has no picture" + seen.words());
    check(scene_rig::near(seen.white, kClear), "a white stand-in is not drawn for a song without a picture" + seen.words());
    check(scene_rig::near(seen.green, kGreen), "a stand-in of the author's is drawn for a song without a picture" + seen.words());
    if (!begins(*d, 1, toldScene(w, "584"), "P4.473")) return;
    const bool atStart = waitFor(10s, [&] { return (seen = toldOn(*d, 1)).log == 1; });
    check(atStart, "a script hears at its start that the song playing has no picture" + seen.words());

    player->play(2, covers.red());
    const bool red = waitFor(10s, [&] { return scene_rig::near((seen = toldOn(*d, 0)).white, kRed) && scene_rig::near(seen.green, kRed); });
    check(red, "either layer shows the picture of a song that has one" + seen.words());
    player.reset();
    const bool gone = waitFor(10s, [&] { return scene_rig::near((seen = toldOn(*d, 0)).white, kClear) && scene_rig::near(seen.green, kGreen); });
    check(gone, "either layer is as before once the player quit" + seen.words());
    if (!red || !gone || !seen.log) return notVerified("P4.473", "a slow picture was not tried, as the scene does not show what came before it");

    // Past the time in which a further change would wait anyway.
    std::this_thread::sleep_for(500ms);
    const long before = *seen.log;
    const auto from = Clock::now();
    player = std::make_unique<Player>("two", 3, "file://" + slow);
    const bool came = waitFor(10s, [&] { return scene_rig::near((seen = toldOn(*d, 0)).white, kRed); });
    const auto took = std::chrono::duration_cast<Millis>(Clock::now() - from);
    if (came && took < 250ms) return harnessFailure("the slow picture was there after " + std::to_string(took.count()) + " ms" + seen.words());
    check(came && seen.log == before * 4 + 2, "a song whose picture takes long to read is not first told of as one without (" +
                                                  std::to_string(took.count()) + " ms)" + seen.words());
}

// A listener on loopback; how many have connected.
struct Listener {
    Listener() : fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof at;
        if (fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr*>(&at), size) == 0 && ::listen(fd, 8) == 0 &&
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&at), &size) == 0) {
            port = ntohs(at.sin_port);
        }
    }
    ~Listener() {
        if (fd >= 0) ::close(fd);
    }
    int connections() const {
        int n = 0;
        for (int one; (one = ::accept(fd, nullptr, nullptr)) >= 0; ++n) ::close(one);
        return n;
    }
    int fd;
    int port = 0;
};

// GOAL (P4.474): of several players the one playing is shown, else the last one paused; one that quits, hangs, floods or names a
//       bad picture file leaves the scene, and the daemon's stop, as they were; nothing is fetched from the network.
// WHY-THIS-SHAPE: each song has a number of its own, so a picture names its player. What must not change is looked at again
//       a while later than a change is told of. A bad picture file comes after a good one, which would otherwise stay. The
//       player that answers nothing is there through all the rest, the daemon's stop included.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase players,
//       backend/daemon/media_watch.cpp: chosen() not asking who plays (p_rank) -> "FAIL: the one playing is shown beside one
//       that came later, paused"; nor who was last (p_last) -> "FAIL: with none playing the last one paused is shown"; follow()
//       telling nothing of one that quit (p_quit) -> "FAIL: no song is shown once the last player quit"; askEverything()
//       waiting for its answer (p_hang) -> "FAIL: a player is shown beside one that does not answer"; serve() waiting for its
//       answers at the end (p_stop) -> "FAIL: the daemon stops at once beside a player that hangs"; wait() keeping the picture
//       before for a file that is none (p_bad) -> "FAIL: a song whose picture file is none ..."; pictureIn() connecting to a http
//       address (p_net) -> "FAIL: nothing is fetched from the network"; kMaxSignals past reach (p_flood) -> "FAIL: one that
//       floods the bus is left for the other". p_hang, p_bad, p_net and p_flood again as T60b, their code having changed.
void players(const Scenes& w, const fs::path& dir) {
    if (!onBus("P4.474")) return;
    const Covers covers(dir);
    const std::string text = (dir / "words.png").string(), pipe = (dir / "pipe.png").string();
    const Listener web;
    if (!we_item::writeFile(text, "no picture") || ::mkfifo(pipe.c_str(), 0600) != 0 || web.port == 0) return harnessFailure("the bad pictures could not be made");
    auto d = desk();
    if (!begins(*d, 0, musicScene(w, "582"), "P4.474")) return;
    constexpr Millis kLater = 800ms;
    const std::string red = covers.red(), blue = covers.blue();
    {
        auto one = std::make_unique<Player>("one", 1, red);
        checkSong(*d, 0, 1, kRed, "a player that plays is shown");
        auto two = std::make_unique<Player>("two", 2, blue, "Paused");
        checkSong(*d, 0, 1, kRed, "the one playing is shown beside one that came later, paused", kLater);
        two->is("Playing");
        one->is("Paused");
        checkSong(*d, 0, 2, kBlue, "the one that plays now is shown beside one paused", kLater);
        two->is("Paused");
        checkSong(*d, 0, 2, kBlue, "with none playing the last one paused is shown", kLater);
        two.reset();
        checkSong(*d, 0, 1, kRed, "when it quits the other one paused is shown");
        one.reset();
        Music seen;
        const bool gone = waitFor(10s, [&] { return (seen = musicOn(*d, 0)).none(); });
        check(gone, "no song is shown once the last player quit" + seen.words());
    }
    const Player hangs("hangs", 3, red, "Playing", false);
    Player good("good", 4, red);
    checkSong(*d, 0, 4, kRed, "a player is shown beside one that does not answer");
    good.play(5, "file://" + text);
    checkSong(*d, 0, 5, kClear, "a song whose picture file is none shows no picture", kLater);
    good.play(6, red);
    checkSong(*d, 0, 6, kRed, "a good picture is shown after a bad one");
    good.play(11, "file://" + pipe);
    checkSong(*d, 0, 11, kClear, "a song whose picture file is a pipe nobody writes to shows none", kLater);
    good.play(7, std::format("http://127.0.0.1:{}/cover.png", web.port));
    checkSong(*d, 0, 7, kClear, "a song whose picture is on the network shows none", kLater);
    check(web.connections() == 0, "nothing is fetched from the network");
    good.play(8, red);
    checkSong(*d, 0, 8, kRed, "the song before the flood is shown");
    Player floods("floods", 9, blue);
    checkSong(*d, 0, 9, kBlue, "a player that began to play last is shown");
    floods.jump(3000);
    checkSong(*d, 0, 8, kRed, "one that floods the bus is left for the other", kLater);
    const auto from = Clock::now();
    d.reset();
    const auto took = std::chrono::duration_cast<Millis>(Clock::now() - from);
    check(took < 3s, "the daemon stops at once beside a player that hangs (" + std::to_string(took.count()) + " ms)");
}

// GOAL (P4.475): with "Show the music playing" off no song is shown, also in a paused scene, and on again it is, also in a pause
//       for another screen's application; the choice is kept over a restart.
// WHY-THIS-SHAPE: the song is on the paused screen when the setting goes off, and comes back when it goes on, so the pause is not
//       what keeps it away. Both pauses are tried, as the daemon takes the second for a screen out of sight; that it is in
//       force is asked first, since a scene that plays shows the song too. After the restart the player still plays, and the
//       pictures are looked at for longer than a song took to come before.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase musicOff,
//       backend/daemon/wallpaper_manager.cpp unless named: the setting not asked by settleMediaLocked() and mediaToTellLocked()
//       (o_off) -> "FAIL: no song is shown once the setting is off"; setMediaIntegration() asking for no pass (o_paused) ->
//       "FAIL: ... in a paused scene once the setting is off"; backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() not telling a paused scene what came after its pass (o_on, again as T60b) -> "FAIL: the song is
//       shown in a paused scene once it is on again"; telling only one paused in its own right (o_view, T60b) -> "FAIL: ... in a
//       scene paused for another screen once it is on again", and o_paused (T60b) its line for off; the setting not read at the
//       start (o_kept) -> "FAIL: the setting is still off after a restart".
void musicOff(const Scenes& w, const fs::path& dir) {
    if (!onBus("P4.475")) return;
    const Covers covers(dir / "covers");
    const std::string scene = musicScene(w, "583");
    const Player player("one", 1, covers.red());
    const auto choose = [](Desk& d, const char* action) {
        std::vector<int> redraw;
        d.manager.setMediaIntegration(action, redraw);
        for (const int id : redraw) d.worker.post(id);
        d.worker.wake();
    };
    const auto away = [](Desk& d, const std::string& what) {
        Music seen;
        const bool gone = waitFor(10s, [&] { seen = musicOn(d, 0); return seen.title != 1 && seen.artist != 1 + kArtist && scene_rig::near(seen.cover, kClear); });
        check(gone, what + seen.words());
    };
    {
        const auto d = desk({}, dir / "config.json");
        if (!begins(*d, 0, scene, "P4.475")) return;
        checkSong(*d, 0, 1, kRed, "the song is shown with the setting as it comes");
        choose(*d, "off");
        away(*d, "no song is shown once the setting is off");
        choose(*d, "on");
        checkSong(*d, 0, 1, kRed, "the song is shown once it is on again");
        // Paused by its user, and not for a window that covers it: one in sight.
        d->manager.setMonitorPause(0, "always_paused");
        d->worker.wake();
        if (!d->settle()) return;
        choose(*d, "off");
        away(*d, "no song is shown in a paused scene once the setting is off");
        choose(*d, "on");
        checkSong(*d, 0, 1, kRed, "the song is shown in a paused scene once it is on again");
        // Paused for an application that fills another screen, so this one is in sight too.
        d->manager.setMonitorPause(0, "play");
        d->fullscreen(kScreens[1], true);
        if (!d->settle()) return;
        if (!d->manager.snapshot().pause[0].paused) return notVerified("P4.475", "an application filling another screen does not pause this one");
        checkSong(*d, 0, 1, kRed, "the song stays in a scene paused for another screen");
        // What it was told while it played between the two pauses may still be on its way, and would bring a picture of its own.
        if (!waitFor(10s, [&] { return d->still(0); })) return notVerified("P4.475", "the paused scene did not come to rest");
        choose(*d, "off");
        away(*d, "no song is shown in a scene paused for another screen once the setting is off");
        choose(*d, "on");
        checkSong(*d, 0, 1, kRed, "the song is shown in a scene paused for another screen once it is on again");
        choose(*d, "off");
    }
    const auto d = desk({}, dir / "config.json");
    if (!begins(*d, 0, scene, "P4.475")) return;
    int looks = 0, shown = 0;
    waitFor(2s, [&] {
        const Music seen = musicOn(*d, 0);
        ++looks;
        shown += seen.title == 1 || seen.artist == 1 + kArtist || !scene_rig::near(seen.cover, kClear) ? 1 : 0;
        return false;
    });
    if (looks < 10) return harnessFailure("only " + std::to_string(looks) + " pictures were looked at in two seconds");
    check(shown == 0 && d->manager.snapshot().sceneQuality.mediaIntegration == wallpaperx::MediaIntegration::Off,
          std::format("the setting is still off after a restart, and no song is shown ({} of {} pictures show one)", shown, looks));
}

// GOAL (P4.477): a scene that follows the music costs no frames while nothing changes, and follows the next song after its
//       screen was hidden and shown.
// WHY-THIS-SHAPE: the song has a length and plays, so it has a time that moves on, which no script of the scene asks for. The
//       screen is hidden for longer than its scene is kept, so showing it has to notice that a song was missed.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase calm:
//       backend/daemon/we_render/scene_renderer.cpp orSooner() asking for a frame while an album picture is seen (c_cost) ->
//       "FAIL: a scene that shows the song is not drawn again ..."; backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() building no scene again for the music (c_missed) -> "FAIL: the song that began while the screen
//       was hidden is shown"; telling a scene the first state alone (c_next) -> "FAIL: the song after that is shown too".
//       T62b: c_missed again held; resumeCreditStands() without the music (c_credit) stays green here, since this rig never
//       counts a screen unwatched; freedSong is the check for that.
void calm(const Scenes& w, const fs::path& dir) {
    if (!onBus("P4.477")) return;
    const Covers covers(dir);
    const auto d = desk({}, {}, 500ms);
    Player player("one", 1, covers.red());
    if (!begins(*d, 0, musicScene(w, "584"), "P4.477")) return;
    checkSong(*d, 0, 1, kRed, "the song is shown");
    std::this_thread::sleep_for(500ms);
    check(d->still(0, 2s), "a scene that shows the song is not drawn again while nothing changes");
    d->visible(kScreens[0], false, kPlasma);
    std::this_thread::sleep_for(2s);
    player.play(2, covers.blue());
    std::this_thread::sleep_for(1s);
    d->visible(kScreens[0], true, kPlasma);
    checkSong(*d, 0, 2, kBlue, "the song that began while the screen was hidden is shown");
    player.play(3, covers.red());
    checkSong(*d, 0, 3, kRed, "the song after that is shown too");
    std::this_thread::sleep_for(500ms);
    check(d->still(0, 1500ms), "nor is it drawn again after that");
}

// GOAL (P4.483): a scene that shows the song and nothing else that moves, freed while its screen was hidden, draws the song that
//       began meanwhile as soon as its screen is shown again, before anybody has taken a picture of it.
// WHY-THIS-SHAPE: unlike calm, the rig waits a second, not an hour, for a picture nobody takes, and one is left untaken before
//       the screen is hidden, as a desktop that stopped looking leaves it. Only then does the daemon have to rely on the screen
//       having been shown again (its resume credit) to count the scene as watched. The new picture is waited for by count,
//       without taking one: taking it would count as watching, and build the scene again whatever the daemon decided.
// CONTROL: control_batch.sh, scene_scripts --phase '^freedSong$', T62b, NVIDIA, each restored green:
//       backend/daemon/wallpaper_manager.cpp resumeCreditStands() leaving out the music (c_credit, as before P4-34P) -> "FAIL: a
//       scene freed while hidden draws again once shown, for the song that began meanwhile"; backend/daemon/
//       wallpaper_manager_scenes.cpp advanceScenesLocked() building no freed scene again for the music (c_rebuild) -> the same.
void freedSong(const Scenes& w, const fs::path& dir) {
    if (!onBus("P4.483")) return;
    const Covers covers(dir);
    WallpaperManager::Config c = config();
    c.idleSessionRelease = 500ms;
    c.unwatchedAfter = 1s;
    c.sceneScripts = WALLPAPERX_SCENE_SCRIPTS_PATH;
    const auto d = std::make_unique<Desk>(std::move(c));
    for (int i = 0; i < 3; ++i) d->screen(i, kScreens[i], kWide);
    d->choose("pause_all");
    Player player("one", 1, covers.red());
    if (!begins(*d, 0, musicScene(w, "585"), "P4.483")) return;
    checkSong(*d, 0, 1, kRed, "the song is shown before the screen is hidden");
    // A picture left untaken.
    std::size_t before = d->pictures(0);
    player.play(2, covers.blue());
    if (!waitFor(10s, [&] { return d->pictures(0) > before; })) return notVerified("P4.483", "the next song drew no picture before the screen was hidden");
    d->visible(kScreens[0], false, kPlasma);
    std::this_thread::sleep_for(2s);
    player.play(3, covers.red());
    std::this_thread::sleep_for(1s);
    if (!d->settle()) return;
    before = d->pictures(0);
    d->visible(kScreens[0], true, kPlasma);
    const bool drew = waitFor(5s, [&] { return d->pictures(0) > before; });
    check(drew, "a scene freed while hidden draws again once shown, for the song that began meanwhile");
    if (drew) checkSong(*d, 0, 3, kRed, "a scene freed while hidden shows the song that began meanwhile once shown");
}

// ---- animations that scripts start and stop ----------------------------------------------------------------------

// A white layer whose transparency is an animation's at 10 frames a second, 0 at its first frame and 1 from frame `full` on.
std::string fading(int id, int x, const std::string& options, int full = 20, int length = 20) {
    return std::format(R"({{"id": {0}, "name": "layer{0}", "image": "models/colour.json", "origin": "{1} 42 0", "size": "8 8", "alpha": {{"animation": {{
                           "c0": [{{"frame": 0, "value": 0}}, {{"frame": {3}, "value": 1}}],
                           "options": {{"fps": 10, "length": {4}, {2}}}}}, "value": 0}}}})", id, x, options, full, length);
}
// The frame such a layer is at, by its red, with `full` at 20.
double frameAt(const Picture& seen, int x) { return (seen.at(x, 42).r - double(kClear.r)) / (255 - kClear.r) * 20; }

// GOAL (P4.476): a script that starts an animation is seen to: it plays from its start, ends, and stands, and does so again;
//       script and drawing agree on its frame; an animation no script touches plays as before.
// WHY-THIS-SHAPE: the layer's shade and the number the script writes are read from the same picture. They may be one frame
//       apart while it plays, a script's answer being late by one at times, and are the same once it stands. Started later
//       than it lasts, one counted from the scene's start would be at its end at once, so the frames in between are counted.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase animations:
//       backend/daemon/we_scripts/script_library.js, Run.play() counting from the scene's start (a_start), or not going back
//       from the end (a_again) -> "FAIL: an animation plays from its start to its end the first time ...", "... the second time
//       ..."; backend/daemon/we_render/scene_renderer.cpp not asking the scripts how it plays (a_ignored) -> "... the first
//       time ..."; backend/daemon/we_scripts/script_host.cpp playheadAt() half a second ahead (a_agree) -> "FAIL: the script
//       and the picture agree on its frame ..."; backend/daemon/we_compat/scene_values.h playbackOf() always playing (a_waits)
//       -> "FAIL: one that waits for its script stands at its start", never playing (a_alone) -> "FAIL: an animation no script
//       touches plays to its end"; backend/daemon/we_compat/playback.h playhead() never ending one (a_stands) -> "FAIL: once at
//       its end it stands ...".
// COVERAGE-ASSERT: at least five different frames between the first and the last are seen of each.
void animations(const Scenes& w) {
    const std::string script = R"(
let fade;
export function init() { fade = thisScene.getLayer('layer1').getAnimation('fade'); }
export function applyUserProperties(changed) { if (changed.extra) fade.play(); }
export function update() { return bits(Math.round(fade.getFrame())); }
)";
    const auto d = desk();
    if (!begins(*d, 0, w.write("590", fading(1, 10, R"("mode": "single", "startpaused": true, "name": "fade")") + "," + fading(2, 50, R"("mode": "single")") + "," +
                                          number(3, script)), "P4.476")) return;
    std::set<int> between;
    double own = -1, started = -1;
    // Until the layer at `x` is at its last frame.
    const auto plays = [&](int x, const std::function<void(const Picture&)>& look) {
        between.clear();
        return waitFor(8s, [&] {
            const auto seen = picture(*d, 0);
            if (!seen) return false;
            const double frame = frameAt(*seen, x);
            if (frame > 0.6 && frame < 19.4) between.insert(int(std::lround(frame)));
            look(*seen);
            return frame > 19.6;
        });
    };
    const bool alone = plays(50, [&](const Picture& seen) { own = std::max(own, frameAt(seen, 10)); });
    check(alone && between.size() >= 5, "an animation no script touches plays to its end (" + std::to_string(between.size()) + " frames seen between)");
    check(own < 0.4, std::format("one that waits for its script stands at its start (it was at frame {:.1f})", own));
    for (const std::string time : {"first", "second"}) {
        std::this_thread::sleep_for(500ms);
        int apart = 0;
        give(*d, 0, {{"scene.extra", true}});
        const bool ended = plays(10, [&](const Picture& seen) {
            started = frameAt(seen, 10);
            const auto says = read(seen);
            // On the second time it stands at its end until the script has started it.
            if (started < 19.4 && (!says || std::abs(double(*says) - started) > 1.3)) ++apart;
        });
        // The second time the wait above may end before it began.
        const bool again = time == "first" || between.size() >= 5 || plays(10, [](const Picture&) {});
        check(ended && again && between.size() >= 5,
              std::format("an animation plays from its start to its end the {} time a script starts it ({} frames seen between, it is at {:.1f})", time, between.size(), started));
        check(apart == 0, std::format("the script and the picture agree on its frame the {} time ({} pictures apart)", time, apart));
        std::optional<Picture> seen;
        const bool stands = d->still(0, 1500ms) && (seen = picture(*d, 0)) && frameAt(*seen, 10) > 19.6 && read(*seen) == 20;
        check(stands, "once at its end it stands, for the script too, and nothing is drawn the " + time + " time");
        give(*d, 0, {{"scene.extra", false}});
    }
}

// GOAL (P4.511): a script that holds a puppet's animation layer drives what is drawn of it: pause() stands it, setFrame()
//       puts it at that frame, play() lets it go on from there; getFrame() is the frame drawn; and what a script does with
//       the animation layers of a copy it made of that layer leaves the layer as it was.
// WHY-THIS-SHAPE: bone 1 turns part B two degrees a frame, so the middle of B's pixels says which frame was drawn, to a
//       fraction, and the number the script writes in the same picture is what getFrame() answered, in tenths. A colour at one
//       place would not tell a frame from its neighbours. The two may be a frame and a half apart while it plays, an
//       answer being late by one at times. Paused, it is given longer to move than the whole animation lasts.
// CONTROL: control_batch.sh 2026-12-20 (T68a), NVIDIA, each held and restored green: backend/daemon/we_render/scene_renderer.cpp
//       puppetLayer() asking no script how it plays (p_ignored) -> "FAIL: a puppet's animation a script paused and put at frame 20
//       is drawn there"; in backend/daemon/we_scripts/script_library.js: AnimationLayer.setFrame() stopping at 20 (p_frame) ->
//       "FAIL: setFrame(30) draws the puppet at frame 30"; play() doing nothing (p_play) -> "FAIL: play() lets the puppet go on";
//       pause() doing nothing once it plays (p_pause) -> "FAIL: pause() and setFrame(12) stand a playing puppet at frame 12";
//       getFrame() four frames ahead while it plays (p_get) -> "FAIL: getFrame() is the frame drawn while it plays"; detached()
//       giving a copy the source's animation layers (p_copy) -> "FAIL: a copy a script made of the layer ..." (drawn at 3, not 12).
//       Not controlled by a break of its own: setFrame(5)
// COVERAGE-ASSERT: at least five different frames are seen while it plays.
void puppetScripts(const Scenes& w) {
    using namespace puppet_file;
    constexpr double kDegrees = 2, kFrames = 40;
    const std::string mdl = puppetFile(kFigureBones, figureSquares(),
                                       {turning(5, 10, std::uint32_t(kFrames), [](std::uint32_t f) { return float(f * kDegrees * M_PI / 180); })}, {});
    we_item::Files files = {{"shaders/puppet.vert", kSkinnedVertex}, {"shaders/puppet.frag", we_item::kPlain}, {"models/p.mdl", mdl},
                            {"models/puppet.json", R"({"material": "materials/puppet.json", "puppet": "models/p.mdl"})"},
                            {"materials/puppet.json", R"({"passes": [{"shader": "puppet", "blending": "translucent", "textures": ["white"]}]})"}};
    const std::string script = R"(
let bend, last = false, step = 0;
const steps = [
    () => { bend.setFrame(30); },
    () => { bend.setFrame(5); },
    () => { bend.play(); },
    () => { bend.pause(); bend.setFrame(12); },
    () => { const copy = thisScene.duplicateLayer('layer1').getAnimationLayer(0); copy.setFrame(33); copy.play(); },
];
export function init() { bend = thisScene.getLayer('layer1').getAnimationLayer(0); bend.pause(); bend.setFrame(20); }
export function applyUserProperties(changed) {
    if (changed.extra === undefined || changed.extra === last) return;
    last = changed.extra;
    steps[step++]();
}
export function update() { return bits(step * 1000 + Math.round(bend.getFrame() * 10)); }
)";
    const std::string figure = R"({"id": 1, "name": "layer1", "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40",
                                   "animationlayers": [{"id": 9, "name": "bend", "animation": 5, "visible": true, "blend": 1, "rate": 1}]})";
    const auto d = desk();
    if (!begins(*d, 0, w.write("591", figure + "," + number(2, script, 6), "", files), "P4.511")) return;

    // The frame B is drawn at, by the middle of its pixels; and the step and the frame the script tells.
    struct Seen {
        double drawn = -1, told = -1;
        long step = -1;
    };
    const auto look = [&]() -> std::optional<Seen> {
        const auto seen = picture(*d, 0);
        if (!seen) return std::nullopt;
        double x = 0, y = 0, n = 0;
        // Right of part A, above the number.
        for (uint32_t py = 0; py < 76; ++py) {
            for (uint32_t px = 86; px < seen->size.width; ++px) {
                if (seen->pixel(px, py).r < 200) continue;
                x += px + 0.5, y += py + 0.5, ++n;
            }
        }
        const auto says = read(*seen, 6);
        if (n < 200 || !says) return std::nullopt;
        return Seen{std::atan2(50 - y / n, x / n - 100) * 180 / M_PI / kDegrees, double(*says % 1000) / 10, *says / 1000};
    };
    const auto text = [](const std::optional<Seen>& seen) {
        return seen ? std::format("drawn at {:.1f}, told {:.1f} at step {}", seen->drawn, seen->told, seen->step) : std::string("no figure seen");
    };
    // Whether it stands at `frame` from `step` on, drawn and told, for longer than the animation lasts.
    const auto standsAt = [&](long step, double frame, const std::string& what) {
        std::optional<Seen> seen;
        const auto there = [&] { return (seen = look()) && seen->step == step && std::abs(seen->drawn - frame) <= 0.5 && std::abs(seen->told - frame) <= 0.1; };
        const bool came = waitFor(5s, there);
        bool stayed = came;
        for (const auto until = std::chrono::steady_clock::now() + 1200ms; stayed && std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(100ms);
            stayed = there();
        }
        check(stayed, what + " (" + text(seen) + ")");
        return stayed;
    };
    bool extra = false;
    const auto next = [&] { give(*d, 0, {{"scene.extra", extra = !extra}}); };

    if (!standsAt(0, 20, "a puppet's animation a script paused and put at frame 20 is drawn there")) return;
    next();
    standsAt(1, 30, "setFrame(30) draws the puppet at frame 30");
    next();
    standsAt(2, 5, "setFrame(5) draws the puppet at frame 5");
    next();
    std::set<int> frames;
    int apart = 0;
    std::optional<Seen> seen;
    const bool plays = waitFor(8s, [&] {
        if (!(seen = look()) || seen->step != 3) return false;
        frames.insert(int(std::lround(seen->drawn)));
        if (std::abs(seen->drawn - seen->told) > 1.6) ++apart;
        return seen->drawn > 25 && seen->drawn < 38;
    });
    check(plays && frames.size() >= 5, std::format("play() lets the puppet go on ({} frames seen, {})", frames.size(), text(seen)));
    check(apart == 0, std::format("getFrame() is the frame drawn while it plays ({} pictures apart)", apart));
    next();
    if (!standsAt(4, 12, "pause() and setFrame(12) stand a playing puppet at frame 12")) return;
    next();
    standsAt(5, 12, "a copy a script made of the layer, put elsewhere and played, leaves the puppet at frame 12");
}

// GOAL (P4.476): a value a script sets beside an animation that plays gives way to it, so two songs within one fade leave nothing
//       invisible; beside one that stands, the set value is the last word.
// WHY-THIS-SHAPE: the fade is full early and then holds, as in the items it was seen in, and the second change comes while it
//       holds. During the rise the animation's next step takes the value back by itself, so a fade that rises to its end passes
//       with the rule taken out. The script writes how often it was told, times ten, and how often the animation played then.
// CONTROL: control_batch.sh 2026-12-16 (T60c), each alone, restored green, NVIDIA, --phase animations,
//       backend/daemon/we_scripts/script_library.js: no value ever giving way (g_out) -> "FAIL: a layer faded in twice within
//       one fade is seen at the end"; every set value dropped, also where the animation stands (g_always) -> "FAIL: a value a
//       script sets beside an animation that stands is the last word".
void givesWay(const Scenes& w) {
    const auto d = desk();
    if (!begins(*d, 0, w.write("593", fading(1, 10, R"("mode": "single", "startpaused": true, "name": "fade")", 5, 30) + "," + number(2, R"(
let faded, fade, told = 0, playing = 0;
export function init() {
    faded = thisScene.getLayer('layer1');
    fade = faded.getAnimation('fade');
    faded.alpha = 1;
}
export function applyUserProperties() {
    if (told > 0) {
        if (fade.isPlaying()) ++playing;
        faded.alpha = 0;
        fade.play();
    }
    thisLayer.text = bits(10 * told++ + playing);
}
)")), "P4.476")) return;
    double frame = -1;
    std::optional<long> says;
    const auto look = [&] {
        const auto seen = picture(*d, 0);
        if (!seen) return false;
        frame = frameAt(*seen, 10);
        says = read(*seen);
        return true;
    };
    const bool stands = waitFor(5s, [&] { return look() && says == 0; }) && d->still(0, 500ms) && look();
    check(stands && frame > 19.6, std::format("a value a script sets beside an animation that stands is the last word (the layer is at {:.1f} of 20)", frame));
    give(*d, 0, {{"scene.extra", true}});
    if (!waitFor(5s, [&] { return look() && says == 10 && frame > 19.6; })) return notVerified("P4.476", "the first fade was not seen to become full");
    give(*d, 0, {{"scene.extra", false}});
    if (!waitFor(5s, [&] { return look() && says == 21; })) return notVerified("P4.476", "the script was not told again while the first fade played");
    // Past the end of the fade.
    std::this_thread::sleep_for(3500ms);
    check(look() && frame > 19.6, std::format("a layer faded in twice within one fade is seen at the end (it is at {:.1f} of 20)", frame));
}

// GOAL (P4.476): an animation that a script stopped goes on once that script has failed.
// WHY-THIS-SHAPE: it is first seen to stand, so that the script did stop it; the script runs away some seconds later. The note
//       says that it was stopped, so it is not the script that lets the animation go on.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase failedStop,
//       backend/daemon/we_scripts/script_library.js: a stopped script's animations not restored (f_restore) -> "FAIL: the
//       animation goes on once the script that stopped it has failed"; pause() doing nothing (f_pause) -> "FAIL: a script stops
//       an animation".
void failedStop(const Scenes& w) {
    const auto d = desk();
    if (!begins(*d, 0, w.write("591", fading(1, 10, R"("mode": "mirror", "name": "fade")") + "," + number(2, R"(
let at = 0;
export function applyUserProperties(changed) {
    if (!changed.extra) return;
    thisScene.getLayer('layer1').getAnimation('fade').pause();
    at = Date.now();
}
export function update() { if (at > 0 && Date.now() - at > 3000) while (true); return bits(at > 0 ? 1 : 0); }
)")), "P4.476")) return;
    const auto moves = [&](Millis span) {
        std::set<int> frames;
        waitFor(span, [&] {
            if (const auto seen = picture(*d, 0)) frames.insert(int(std::lround(frameAt(*seen, 10))));
            return frames.size() > 3;
        });
        return frames.size();
    };
    check(moves(5s) > 3, "an animation plays until a script stops it");
    give(*d, 0, {{"scene.extra", true}});
    if (!waitFor(2s, [&] { return numberOn(*d, 0) == 1; })) return notVerified("P4.476", "the script was not seen to stop the animation in time");
    const std::size_t stood = moves(1s);
    check(stood == 1, "a script stops an animation (" + std::to_string(stood) + " frames seen)");
    if (!waitFor(20s, [&] { return !noteOf(*d, 0).empty(); })) return notVerified("P4.476", "the script that stopped the animation did not fail");
    check(moves(5s) > 3, "the animation goes on once the script that stopped it has failed");
}

// GOAL (P4.478): the daemon gives freed memory back after a load.
// WHY-THIS-SHAPE: asked of the allocator's call, counted in this process. What the process holds is no measure of it: the driver and
//       the threads of this test take and free as much meanwhile. The first scene takes no other's place, so the load is the
//       only reason to ask.
// CONTROL: control_batch.sh 2026-12-16 (T60a), each alone, restored green, NVIDIA, --phase memoryBack:
//       backend/daemon/wallpaper_manager_scenes.cpp buildSceneLocked() not noting that it took memory (r_back) -> "FAIL: the
//       daemon gives freed memory back once a scene is loaded".
void memoryBack(const Scenes& w) {
    const auto d = desk();
    d->settle();
    std::this_thread::sleep_for(300ms);
    const int before = g_trims;
    if (!begins(*d, 0, w.write("592", layer(1, R"("50 25 0")", "20 20", "")), "P4.478")) return;
    check(waitFor(5s, [&] { return g_trims > before; }), "the daemon gives freed memory back once a scene is loaded");
}

// ---- the pointer over the desktop (P4.491 to P4.496) ----------------------------------------------------------------

// Camera parallax at amount 0.5 and full mouse influence: the pointer at a screen's right edge moves a layer 25 units left,
// at its left edge 25 right, easing in 50 ms.
constexpr const char* kParallax =
    R"("cameraparallax": true, "cameraparallaxamount": 0.5, "cameraparallaxdelay": 0.05, "cameraparallaxmouseinfluence": 1, )";
// White, 20 units wide, full height, at the middle: 40 to 60 with the pointer in the middle or unknown, 15 to 35 at the right.
std::string band(int id) { return layer(id, R"("50 25 0")", "20 50", ""); }
// Over `monitor` at (x, y) in fractions of the screen, or away; as DbusService::setOutputPointer() does it.
void pointAt(Desk& d, int monitor, std::optional<double> x, double y = 0.5, bool down = false) {
    const wallpaperx::we::Pointer p = x ? wallpaperx::we::Pointer(wallpaperx::we::PointerOver{*x, y, down}) : std::nullopt;
    if (d.manager.setOutputPointer(kScreens[monitor], p)) d.worker.wake();
}
bool white(const std::optional<Pixel>& p) { return p && p->r > 200 && p->g > 200 && p->b > 200; }
std::optional<Pixel> pixelAt(Desk& d, int monitor, double x, double y = 25) {
    const auto seen = picture(d, monitor);
    return seen ? std::optional(seen->at(x, y)) : std::nullopt;
}
// The band's picture on `monitor` comes to have it white at x `in` and not at `out`, within 5 s.
bool bandAt(Desk& d, int monitor, double in, double out) {
    std::optional<Pixel> a, b;
    if (waitFor(5s, [&] { return white(a = pixelAt(d, monitor, in)) && !white(b = pixelAt(d, monitor, out)); })) return true;
    std::fprintf(stderr, "  monitor %d: at %g it is %s, at %g %s\n", monitor, in, colourOf(a).c_str(), out, colourOf(b).c_str());
    return false;
}

// GOAL (P4.491): a parallax scene's picture moves with the pointer, and the first pointer report after the daemon starts is
//       acted on, though the scene stands still until then.
// WHY-THIS-SHAPE: a fresh manager that has never been told of the pointer, and the scene seen still first, so only the report
//       can bring the next picture; the report is woken on exactly as the D-Bus handler does, by setOutputPointer()'s answer.
// CONTROL: NOT HELD for the first-report half. control_batch.sh 2026-12-19 (T63a), NVIDIA, --phase pointerMoves, twice:
//       backend/daemon/wallpaper_manager.h PointerReports::wanted starting false (c1_wanted) left the phase green -- some later
//       round of this in-process rig takes the report within the 3 s anyway, so this phase shows the picture follows the
//       pointer, not that the report alone wakes a round. The wake is ungraded here.
void pointerMoves(const Scenes& w) {
    const auto d = desk();
    if (!begins(*d, 0, w.write("600", band(1), kParallax), "P4.491")) return;
    if (!d->still(0)) return harnessFailure("a parallax scene went on being drawn with no pointer reported");
    if (!bandAt(*d, 0, 50, 25)) return harnessFailure("the parallax band is not drawn in the middle before the pointer is reported");
    // Nothing reads a picture until one is drawn: handing one over runs on the render thread, which would bring a round too.
    const std::size_t before = d->pictures(0);
    pointAt(*d, 0, 1.0);
    const bool drawn = waitFor(3s, [&] { return d->pictures(0) > before; });
    check(drawn && bandAt(*d, 0, 25, 50), "the first pointer report after the daemon starts moves a parallax scene's picture");
    pointAt(*d, 0, 0.0);
    check(bandAt(*d, 0, 75, 50), "a parallax scene's picture follows the pointer to the other side");
}

// GOAL (P4.493): a scene set while the pointer rests over the screen starts at the pointer, with no move after it is set.
// WHY-THIS-SHAPE: the report comes while a scene that ignores the pointer is shown, and a round passes, so the trail of moves is
//       empty when the parallax scene is built: only where the pointer rests can place it. Screen 1, never pointed at, shows
//       the same scene in the middle, so a band that is simply drawn there would read as not followed.
// CONTROL: control_batch.sh 2026-12-19 (T63a), NVIDIA, restored green, --phase pointerRests: backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() not adding where the pointer rests to an empty trail (c2_rests) -> "FAIL: a parallax scene set while
//       the pointer rests over its screen starts where the pointer is".
void pointerRests(const Scenes& w) {
    const auto d = desk();
    if (!begins(*d, 0, w.write("601", band(1)), "P4.493")) return;
    pointAt(*d, 0, 1.0);
    if (!d->settle() || !d->still(0)) return harnessFailure("a scene that ignores the pointer was drawn again for it");
    const std::string scene = w.write("602", band(1), kParallax);
    if (!begins(*d, 0, scene, "P4.493") || !begins(*d, 1, scene, "P4.493")) return;
    if (!bandAt(*d, 1, 50, 25)) return harnessFailure("the parallax band is not in the middle of the screen never pointed at");
    check(bandAt(*d, 0, 25, 50), "a parallax scene set while the pointer rests over its screen starts where the pointer is");
}

// GOAL (P4.492): a script's cursor down, up and click reach the layer under the pointer, judged where the camera parallax
//       draws it, not where it stands unshifted.
// WHY-THIS-SHAPE: the pointer at a quarter of the screen (canvas x 25) shifts the button, written over 0 to 20, to 12.5 to 32.5:
//       under the pointer only as drawn. Each event lights its own colour, so a lost down, up or click each shows.
// CONTROL: control_batch.sh 2026-12-19 (T63a), NVIDIA, restored green, --phase pointerClicks: backend/daemon/we_scripts/script_library.js
//       placeOn() without the parallax shift (c3_shift) -> "FAIL: a press over a layer where the parallax draws it reaches its
//       script (0 0 0)" and "FAIL: the release and the click over it reach its script too (0 0 0)".
void pointerClicks(const Scenes& w) {
    const std::string button = layer(1, R"("10 25 0")", "20 50", R"(, "color": )" + scripted(R"(
let down = 0, up = 0, click = 0;
export function cursorDown() { down = 1; }
export function cursorUp() { up = 1; }
export function cursorClick() { click = 1; }
export function update() { return new Vec3(down, up, click); }
)", R"("0.5 0.5 0.5")"));
    const auto d = desk();
    if (!begins(*d, 0, w.write("603", button, kParallax), "P4.492")) return;
    pointAt(*d, 0, 0.25);
    std::optional<Pixel> on, off;
    const auto shown = [&](Pixel want) {
        return waitFor(5s, [&] { return scene_rig::near(on = pixelAt(*d, 0, 22), want, 8) && !scene_rig::near(off = pixelAt(*d, 0, 5), want, 8); });
    };
    if (!shown({0, 0, 0})) {
        return harnessFailure("the button is not drawn shifted by the parallax: at 22 " + colourOf(on) + ", at 5 " + colourOf(off));
    }
    pointAt(*d, 0, 0.25, 0.5, true);
    check(shown(kRed), "a press over a layer where the parallax draws it reaches its script (" + colourOf(on) + ")");
    pointAt(*d, 0, 0.25, 0.5, false);
    check(shown(kWhite), "the release and the click over it reach its script too (" + colourOf(on) + ")");
}

// GOAL (P4.495): a following scene paused while the pointer rests over it is not told the pointer left.
// WHY-THIS-SHAPE: the script counts leaves into red, half for each. After the pause a real departure is reported, and the phase
//       waits for that one to show: a spurious leave told in the pause is then certainly in, and shows as full red. Waiting
//       instead for a spurious leave to appear would pass on the wait running out.
// CONTROL: control_batch.sh 2026-12-19 (T63a), NVIDIA, restored green, --phase pointerPaused: backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() taking a paused screen's pointer without reading where it is (c4_paused) -> "FAIL: a scene paused
//       while the pointer rests over it is told of no departure (255 255 0: two leaves)".
void pointerPaused(const Scenes& w) {
    const std::string scene = w.write("604", layer(1, R"("50 25 0")", "100 50", R"(, "color": )" + scripted(R"(
let entered = 0, left = 0;
export function cursorEnter() { entered = 1; }
export function cursorLeave() { left += 0.5; }
export function update() { return new Vec3(left, entered, 0); }
)", R"("0 0 1")")));
    const auto d = desk();
    if (!begins(*d, 0, scene, "P4.495")) return;
    pointAt(*d, 0, 0.5);
    std::optional<Pixel> seen;
    if (!waitFor(5s, [&] { return scene_rig::near(seen = pixelAt(*d, 0, 50), kGreen, 8); })) {
        return harnessFailure("the scene's script did not see the pointer arrive: " + colourOf(seen));
    }
    d->fullscreen(kScreens[0], true);
    if (!d->still(0)) return harnessFailure("the paused screen went on being drawn");
    pointAt(*d, 0, 0.6);
    for (int i = 0; i < 3; ++i) {
        d->worker.wake();
        if (!d->settle()) return;
        std::this_thread::sleep_for(100ms);
    }
    d->fullscreen(kScreens[0], false);
    pointAt(*d, 0, std::nullopt);
    const bool came = waitFor(5s, [&] { seen = pixelAt(*d, 0, 50); return seen && seen->r > 60; });
    if (!came) return check(false, "a departure reported after a pause reaches the scene's script (" + colourOf(seen) + ")");
    check(seen->r < 170, "a scene paused while the pointer rests over it is told of no departure (" + colourOf(seen) + ": two leaves)");
}

// GOAL (P4.494, P4.496): /config gives a pointer rate for a screen whose scene follows the pointer and none for one that does
//       not, a scripted scene whose scripts do not read the cursor included once they answered; the same slow scripted
//       scene that ignores the pointer, on two screens, is built once and shared, and one whose scripts read the cursor gets
//       one copy for each screen and is never built shared and then split.
// WHY-THIS-SHAPE: the rate is read from the snapshot /config is written from. The scripts load for 800 ms, past the 500 ms a
//       build waits for them, so the second screen is decided before they answer. Copies are counted by the 300-pixel picture
//       only these scenes hold. Shared then split is told by screen 1's first picture coming while one copy is held: a split
//       leaves two in the end, and a run count does not restart where screen 0 had no picture yet, so neither tells it.
// CONTROL: control_batch.sh 2026-12-19 (T63a), NVIDIA, each alone, restored green, --phase pointerShares:
//       backend/daemon/scene_sessions.h kShareScriptsWait 0 (c5_sharewait) -> "FAIL: the same slow scripted scene that ignores the
//       pointer is shared by two screens (2 held)"; backend/daemon/wallpaper_manager.cpp snapshot() rate for every built scene
//       (c7_rate_all) -> "FAIL: no pointer rate for a scene without parallax or scripts" and "... whose scripts do not read the
//       cursor, once they answered"; for none (c9_rate_none) -> "FAIL: a pointer rate for a parallax scene" and "... whose scripts
//       read the cursor"; backend/daemon/we_scripts/scene_scripts.cpp answers always following (c8_scripts_follow) -> "FAIL: no
//       pointer rate for a scripted scene whose scripts do not read the cursor, once they answered".
void pointerShares(const Scenes& w) {
    const std::string slow = "const from = Date.now(); while (Date.now() - from < 800);\n";
    const auto held = [] { return imagesOf({kPictureSide, kPictureSide}); };
    {
        const std::string ignores = w.write("610", R"({"id": 1, "image": "models/large.json", "origin": "50 25 0", "size": "100 50", "color": )" +
                                                       scripted(slow + "export function update() { return new Vec3(0, 0, 1); }", R"("1 1 1")") + "}");
        const std::string parallax = w.write("611", band(1), kParallax);
        const std::string plain = w.write("612", band(1));
        const auto d = desk();
        set(*d, 0, ignores);
        set(*d, 1, ignores);
        if (!begins(*d, 2, parallax, "P4.494")) return;
        const auto blue = [&](int m) { return waitFor(10s, [&] { return scene_rig::near(pixelAt(*d, m, 50), kBlue); }); };
        if (!blue(0) || !blue(1)) return harnessFailure("the slow scripted scene was not shown on both screens");
        check(held() == 1, "the same slow scripted scene that ignores the pointer is shared by two screens (" + std::to_string(held()) + " held)");
        const auto r = [&](int m) { return statusOf(*d, m).pointerRate; };
        check(waitFor(5s, [&] { return !r(0) && !r(1); }), "no pointer rate for a scripted scene whose scripts do not read the cursor, once they answered");
        check(r(2).has_value() && *r(2) > 0, "a pointer rate for a parallax scene");
        if (!begins(*d, 2, plain, "P4.494")) return;
        check(!r(2), "no pointer rate for a scene without parallax or scripts");
    }
    {
        const std::string reads = w.write("613", number(1, slow + "export function cursorMove() {}\n" + kCountScript) + "," +
                                                     R"({"id": 2, "image": "models/large.json", "origin": "50 45 0", "size": "4 4"})");
        const auto d = desk();
        set(*d, 0, reads);
        set(*d, 1, reads);
        if (!waitFor(15s, [&] { return d->pictures(1) > 0; })) return harnessFailure("the slow cursor scene was not shown on screen 1");
        const int atFirst = held();
        if (!waitFor(15s, [&] { return numberOn(*d, 0) && numberOn(*d, 1); })) {
            return harnessFailure("the slow cursor scene was not shown on both screens");
        }
        check(atFirst == 2, "a scene whose scripts read the cursor is never built shared and then split (screen 1's first picture came with " +
                                std::to_string(atFirst) + " copies held)");
        check(held() == 2, "a scene whose scripts read the cursor gets a copy for each screen (" + std::to_string(held()) + " held)");
        check(statusOf(*d, 0).pointerRate.has_value(), "a pointer rate for a scene whose scripts read the cursor");
    }
}

}  // namespace

int main() {
    g_testName = "scene_scripts_test";
    // Before any thread: what the script processes take the time by.
    ::setenv("TZ", "Asia/Kathmandu", 1);
    ::tzset();
    ScratchDir scratch("scene-scripts");
    const ScratchStateHome stateHome;
    const Scenes w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else {
        if (phaseSelected("clock")) guardedPhase("clock", [&] { clock(w); });
        if (phaseSelected("drives")) guardedPhase("drives", [&] { drives(w); });
        if (phaseSelected("settings")) guardedPhase("settings", [&] { settings(w); });
        if (phaseSelected("sizes")) guardedPhase("sizes", [&] { sizes(w); });
        if (phaseSelected("bad")) guardedPhase("bad", [&] { bad(w); });
        if (phaseSelected("reach")) guardedPhase("reach", [&] { reach(w, scratch.path() / "reach"); });
        if (phaseSelected("rest")) guardedPhase("rest", [&] { rest(w); });
        if (phaseSelected("kept")) guardedPhase("kept", [&] { kept(w, scratch.path() / "kept"); });
        if (phaseSelected("songs")) guardedPhase("songs", [&] {
                songs(w, scratch.path() / "songs");
                withoutPicture(w, scratch.path() / "without");
            });
        if (phaseSelected("players")) guardedPhase("players", [&] { players(w, scratch.path() / "players"); });
        if (phaseSelected("musicOff")) guardedPhase("musicOff", [&] { musicOff(w, scratch.path() / "music-off"); });
        if (phaseSelected("calm")) guardedPhase("calm", [&] { calm(w, scratch.path() / "calm"); });
        if (phaseSelected("freedSong")) guardedPhase("freedSong", [&] { freedSong(w, scratch.path() / "freed-song"); });
        if (phaseSelected("animations")) guardedPhase("animations", [&] {
            animations(w);
            givesWay(w);
        });
        if (phaseSelected("puppetScripts")) guardedPhase("puppetScripts", [&] { puppetScripts(w); });
        if (phaseSelected("failedStop")) guardedPhase("failedStop", [&] { failedStop(w); });
        if (phaseSelected("memoryBack")) guardedPhase("memoryBack", [&] { memoryBack(w); });
        if (phaseSelected("pointerMoves")) guardedPhase("pointerMoves", [&] { pointerMoves(w); });
        if (phaseSelected("pointerRests")) guardedPhase("pointerRests", [&] { pointerRests(w); });
        if (phaseSelected("pointerClicks")) guardedPhase("pointerClicks", [&] { pointerClicks(w); });
        if (phaseSelected("pointerPaused")) guardedPhase("pointerPaused", [&] { pointerPaused(w); });
        if (phaseSelected("pointerShares")) guardedPhase("pointerShares", [&] { pointerShares(w); });
        // Last, as it changes the language of this process.
        if (phaseSelected("language")) guardedPhase("language", [&] { language(w, scratch.path() / "locale"); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in scene_scripts_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
