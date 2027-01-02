// SPDX-License-Identifier: GPL-3.0-or-later

// Scenes with scripts on screen (goals P4.459 to P4.466), and those that show the music playing or start animations (P4.473 to
// P4.478), judged by the pictures handed to the desktop. The players are stand-ins on the private bus.
//
// In process, as texture_change_test: the manager and its worker, with the real script program. A number a script has is
// read from the words it writes: 17 characters of block_font.h, a full square for a 1 and a lower half for a 0.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "daemon/we_scripts/pointer.h"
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
#include <array>
#include <atomic>
#include <cerrno>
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
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/inotify.h>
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

// How often the render thread went to sleep up to a set moment, as the wallpapers' clock asks it to; with nothing due it waits
// without one.
std::atomic<bool> g_clockWatched{false};
std::atomic<pthread_t> g_renderThread{};
std::atomic<int> g_clockSleeps{0};
extern "C" int pthread_cond_clockwait(pthread_cond_t* condition, pthread_mutex_t* mutex, clockid_t clock, const timespec* until) {
    static const auto real =
        reinterpret_cast<int (*)(pthread_cond_t*, pthread_mutex_t*, clockid_t, const timespec*)>(::dlsym(RTLD_NEXT, "pthread_cond_clockwait"));
    if (g_clockWatched && ::pthread_equal(g_renderThread, ::pthread_self())) g_clockSleeps.fetch_add(1);
    return real != nullptr ? real(condition, mutex, clock, until) : ENOSYS;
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
    // `settings`: its settings besides `extra`, each with a comma before it.
    std::string write(const std::string& id, const std::string& objects, const std::string& general = "", const we_item::Files& more = {},
                      const std::string& settings = "") const {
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
        const std::string project = R"({"type": "scene", "file": "scene.json", "title": "Scripts", "general": {"properties": {
            "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1})" + settings + "}}}";
        std::string json = we_item::sceneJson(objects);
        if (const std::size_t at = json.find(R"("general": {)"); !general.empty() && at != std::string::npos) json.insert(at + 12, general);
        if (library.addItem(id, project, files, json)) return library.item(id).string();
        harnessFailure("the scene " + id + " could not be written");
        return {};
    }

    we_item::Library library;
    bool ok = false;
};

// `state`: the daemon's own folder, where what scripts save is kept.
std::unique_ptr<Desk> desk(const fs::path& pictures = {}, const fs::path& settings = {}, Millis idle = 0ms, const fs::path& state = {}) {
    WallpaperManager::Config c = config();
    c.stateDir = state;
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
//       of a screen that plays (c_stand, again 2026-12-26, T82c, Lavapipe) -> "FAIL: a clock tells the right time at once after its screen was hidden", and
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
//       for late (s_late, again 2026-12-26, T82c, Lavapipe) -> "FAIL: ... in a scripted part of a paused screen" alone.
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
// WHY-THIS-SHAPE: one screen is upright, the other not, and the script's colour says which. Sharing is told by the scenes
//       held: the pictures on screen are alike either way, and two scenes hold their package's picture once. The same count
//       is seen to be two once the script reads the size.
// CONTROL: control_batch.sh 2026-12-16 (T55a), NVIDIA, each alone, restored green, --phase sizes,
//       backend/daemon/scene_sessions.h suits(): always true (z_same) -> "FAIL: two screens of different size each show what
//       a script gives for theirs"; not asking whether a script read the size (z_apart) -> "FAIL: they share one scene".
//       2027-01-01 (T90d), software driver: z_same -> also "FAIL: they have a scene each ... (1 are held)"; findOrBuildSceneSessionLocked()
//       in backend/daemon/wallpaper_manager_scenes.cpp finding none to share -> "FAIL: they share one scene (2 are held)".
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
    if (!begins(*d, 0, reads_not, "P4.462") || !begins(*d, 1, reads_not, "P4.462")) return;
    check(both(kBlue, kBlue), "two screens show a scene whose script does not read the size");
    check(scenesHeld() == 1, "they share one scene (" + std::to_string(scenesHeld()) + " are held)");
    set(*d, 0, reads);
    set(*d, 1, reads);
    check(both(kRed, kGreen), "two screens of different size each show what a script gives for theirs");
    check(waitFor(5s, [] { return scenesHeld() == 2; }), "they have a scene each once its script reads the size (" + std::to_string(scenesHeld()) + " are held)");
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
//       backend/daemon/we_scripts/scene_scripts.cpp give() comparing to the last digit (q_exact, again 2027-01-01, T93c, Lavapipe) -> "FAIL: a scene whose
//       scripts change nothing to be seen is not drawn again"; backend/daemon/scene_sessions.h outdated() for any scene with
//       scripts (q_every, again 2027-01-01, T93c, Lavapipe) -> "FAIL: a clock that changes every two seconds ..."; backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() taking a hidden screen for one that plays (q_hidden, 2026-12-26, T82c, and 2027-01-01, T93c, Lavapipe) -> "FAIL: a hidden scene runs no scripts".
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
// CONTROL: control_batch.sh 2026-12-26 (T82c), Lavapipe, each alone, restored green, --phase kept,
//       again 2026-12-30 (T89b), backend/daemon/wallpaper_manager_scenes.cpp: retakeCopiesLocked() (k_copies) and changeTexturesLocked() (k_size) not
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
//       backend/daemon/we_scripts/scene_scripts.cpp withMedia() telling of a picture that changed alone (w_tell, again 2026-12-26, T82c, and 2027-01-01, T93c, Lavapipe) -> "FAIL: a script
//       hears that the song that begins has no picture"; the same for a scene's start alone (w_start, again 2027-01-01, T93c, Lavapipe) -> "FAIL: a script hears at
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
//       giving a copy the source's animation layers (p_copy, again 2026-12-30, T89b, Lavapipe) -> "FAIL: a copy a script made of the layer ..." (drawn at 3, not 12).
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
// CONTROL: control_batch.sh, each alone, restored green, --phase failedStop,
//       backend/daemon/we_scripts/script_library.js: 2026-12-26 (T82c), Lavapipe, a stopped script's animations not
//       restored with what else it was the last to write (f_restore) -> "FAIL: the animation goes on once the script
//       that stopped it has failed"; 2026-12-16 (T60a), NVIDIA, pause() doing nothing (f_pause) -> "FAIL: a script stops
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
//       the pointer rests over its screen starts where the pointer is". Again 2026-12-26 (T82c), Lavapipe.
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
//       drawnAt() without the parallax shift (c3_shift, again 2026-12-27, T84, and 2027-01-01, T93c, Lavapipe) -> "FAIL: a press over a layer where the parallax draws it reaches its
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

// GOAL (P4.766): a part of a figure the user takes with the mouse is drawn where the mouse is, with what hangs from it, and in its place again once let go.
// WHY-THIS-SHAPE: the whole way, from the pointer's reports to the pictures handed out: that it is held exactly, and swings, is graded by we_render's bonesHeld. Held still for half a second, so a part that only passes there does not do.
// GOAL (P4.767): pushed in every turn while it is hidden, in a scene that otherwise stands still, a figure stands still when it is shown.
// WHY-THIS-SHAPE: only the daemon says when a push of a hidden figure is to be forgotten, and only a scene that asks for no frame keeps one waiting, so the script changes nothing else. Shown by the user's setting, as
//       no turn comes between that and the picture. Every picture of the first second is looked at, and a push made later is seen to move it, or a figure that cannot move would pass.
// CONTROL: control_batch.sh 2027-01-01 (T93a), Lavapipe, restored green, --phase puppetBones. backend/daemon/we_render/scene_renderer.cpp asScripted() passing over what is set (d_held) -> "FAIL: a part taken with the mouse ...". backend/daemon/we_scripts/scene_scripts.cpp takeBones() keeping what an answer no longer says (d_kept) -> "... the mouse lets go ...".
//       backend/daemon/wallpaper_manager_scenes.cpp runSceneScriptsLocked() not calling dropUnseenPushes() after update() (d_hidden) -> "... pushed while it was hidden ..."; backend/daemon/we_render/scene_renderer.cpp dropUnseenPushes() dropping those of figures that are seen too (d_never) -> "... pushed once it is shown moves".
// COVERAGE-ASSERT: the looks are counted, of which several may see one picture.
void puppetBones(const Scenes& w) {
    using namespace puppet_file;
    // Parts 6 units wide: one 10 to the right of the middle, which springs, and one 10 below it.
    const auto files = [](const std::string& spring) {
        const std::vector<MdlBone> bones = {{-1, {0, 0}, {}}, {0, {10, 0}, {}, spring}, {1, {0, -10}, {}}};
        return we_item::Files{{"shaders/puppet.vert", kSkinnedVertex}, {"shaders/puppet.frag", we_item::kPlain},
                              {"models/p.mdl", puppetFile(bones, {{1, 7, -3, 13, 3, 0.5f, 0.5f}, {2, 7, -13, 13, -7, 0.5f, 0.5f}}, {}, {})},
                              {"models/puppet.json", R"({"material": "materials/puppet.json", "puppet": "models/p.mdl"})"},
                              {"materials/puppet.json", R"({"passes": [{"shader": "puppet", "blending": "translucent", "textures": ["white"]}]})"}};
    };
    const auto figure = [](const std::string& more) { return R"({"id": 1, "name": "figure", "image": "models/puppet.json", "origin": "50 25 0", "size": "40 40")" + more + "}"; };
    const auto d = desk();
    // Both parts there, and not where they would otherwise be.
    const auto stands = [](const std::optional<Picture>& seen, double x, double y, double notX, double notY) {
        return seen && white(seen->at(x, y)) && white(seen->at(x, y - 10)) && !white(seen->at(notX, notY)) && !white(seen->at(notX, notY - 10));
    };
    const auto comesTo = [&](double x, double y, double notX, double notY) { return waitFor(5s, [&] { return stands(picture(*d, 0), x, y, notX, notY); }); };

    const std::string drag = R"(
let holds = false;
export function cursorDown() { holds = true; }
export function cursorUp() { holds = false; }
export function update(value) {
    if (holds) thisLayer.setBoneTransform(1, Mat4.fromTranslation(new Vec3(input.cursorWorldPosition.x, input.cursorWorldPosition.y, 0)));
    return value;
}
)";
    if (!begins(*d, 0, w.write("593", figure(R"(, "alpha": )" + scripted(drag, "1")), "", files(R"({"se": true, "t": true, "ts": 200, "tf": 10, "tm": 200})")), "P4.766")) return;
    pointAt(*d, 0, 0.6, 0.5);
    if (!comesTo(60, 25, 40, 38)) return harnessFailure("the figure is not drawn in its place before it is taken");
    pointAt(*d, 0, 0.6, 0.5, true);
    pointAt(*d, 0, 0.4, 0.24, true);
    bool held = comesTo(40, 38, 60, 25);
    for (const auto until = Clock::now() + 500ms; held && Clock::now() < until;) held = stands(picture(*d, 0), 40, 38, 60, 25);
    check(held, "a part taken with the mouse is drawn where the mouse is, with what hangs from it");
    pointAt(*d, 0, 0.4, 0.24, false);
    check(comesTo(60, 25, 40, 38), "a part the mouse lets go is drawn in its place again");

    const std::string pushes = R"(
let shown = false, since = null, again = false;
export function applyUserProperties(changed) { if (changed.extra !== undefined) shown = changed.extra; }
export function update(value) {
    if (!shown) thisLayer.applyBonePhysicsImpulse(1, new Vec3(60, 0, 0));
    else since ??= engine.runtime;
    if (since !== null && !again && engine.runtime > since + 3) {
        again = true;
        thisLayer.applyBonePhysicsImpulse(1, new Vec3(600, 0, 0));
    }
    return value;
}
)";
    const std::string hidden = figure(R"(, "visible": {"user": "extra", "value": false}, "alpha": )" + scripted(pushes, "1"));
    if (!begins(*d, 0, w.write("594", hidden, "", files(R"({"se": true, "t": true, "ts": 40, "tf": 2, "tm": 200})")), "P4.767")) return;
    if (!d->still(0, 1500ms)) return harnessFailure("the scene of a hidden figure went on being drawn");
    give(*d, 0, {{"scene.extra", true}});
    int looks = 0, away = 0;
    std::optional<Clock::time_point> first;
    const auto inPlace = [](const Picture& seen) { return white(seen.at(58, 25)) && white(seen.at(62, 25)) && white(seen.at(60, 15)); };
    const auto any = [](const Picture& seen) {
        for (std::size_t i = 0; i < seen.bgra.size(); i += 4) if (seen.bgra[i] > 200 && seen.bgra[i + 2] > 200) return true;
        return false;
    };
    for (const auto until = Clock::now() + 8s; Clock::now() < until && (!first || Clock::now() < *first + 1s);) {
        const auto seen = picture(*d, 0);
        if (!seen) continue;
        const MonitorStatus status = statusOf(*d, 0);
        // Flung off the picture, it is not seen either: the setting has been drawn once nothing is owed for it.
        if (!first && !any(*seen) && (status.renderOutstanding || Clock::now() < until - 5s)) continue;
        if (!first) first = Clock::now();
        ++looks, away += !inPlace(*seen);
    }
    if (looks < 10) return harnessFailure("only " + std::to_string(looks) + " pictures were looked at once the figure was shown");
    check(away == 0, std::format("a figure pushed while it was hidden stands still when it is shown (away in {} of {} pictures)", away, looks));
    check(waitFor(6s, [&] { const auto seen = picture(*d, 0); return seen && !inPlace(*seen); }), "the same figure pushed once it is shown moves");
}

// GOAL (P4.771, P4.772): with the mouse's own reports, in a scene that stands still, a picture attached to a figure's hand is pressed where it is drawn; and a part that a press has the script put elsewhere is found there by the next, by its number, with the picture on it, and not in the old place.
// WHY-THIS-SHAPE: the whole way, from the reports to the pictures handed out: which place is which bone's is graded by we_render's bonesPressed and attachedPressed. Nothing asks for frames in the first scene, so what the scripts know of the figure is from before the press. The picture's colour counts the presses it
//       heard, and each place pressed in vain is followed by one that counts: nothing else tells that the first was heard of. The colour is to stay for half a second, as it passes through the right one where too many are counted.
// CONTROL: control_batch.sh 2027-01-01 (T93b), Lavapipe, restored green, --phase puppetPressed. backend/daemon/we_scripts/script_library.js: Layer's world place without the point (d_point) -> "FAIL: a picture attached to a figure that stands still is pressed where it is drawn"; placeOn() inside everywhere (d_any) -> "... is not pressed beside it";
//       at() giving the number as it is and not as text (d_index) -> "... tells its number ..."; the bones back at their animation before the press is looked for (d_sets, d_old) -> "... is not found in its old place" and "... is found there by the next press".
//       backend/daemon/we_scripts/scene_scripts.cpp pins() taking the first place only (d_once, d_left) -> "... attached to a part a script put elsewhere is pressed there" and "... is not pressed where the part was".
void puppetPressed(const Scenes& w) {
    using namespace puppet_file;
    // A part 6 units wide, 10 to the right of the middle, with a point 9 above it.
    const we_item::Files files = {{"shaders/puppet.vert", kSkinnedVertex}, {"shaders/puppet.frag", we_item::kPlain},
                                  {"models/p.mdl", puppetFile({{-1, {0, 0}, {}}, {0, {10, 0}, {}}}, {{1, 7, -3, 13, 3, 0.5f, 0.5f}}, {}, {{"grip", 1, {0, 9}}})},
                                  {"models/puppet.json", R"({"material": "materials/puppet.json", "puppet": "models/p.mdl"})"},
                                  {"materials/puppet.json", R"({"passes": [{"shader": "puppet", "blending": "translucent", "textures": ["white"]}]})"}};
    const auto figure = [](const std::string& more) { return R"({"id": 1, "name": "figure", "image": "models/puppet.json", "origin": "50 25 0", "size": "100 50")" + more + "}, "; };
    // Red, and green, blue and yellow after one, two and three presses.
    const std::string held = R"({"id": 2, "name": "held", "image": "models/colour.json", "parent": 1, "attachment": "grip", "origin": "0 0 0", "size": "8 6", "color": )" + scripted(R"(
let heard = 0;
export function cursorDown() { thisLayer.color = [new Vec3(0, 1, 0), new Vec3(0, 0, 1), new Vec3(1, 1, 0)][heard++] ?? new Vec3(1, 0, 1); }
)", R"("1 0 0")") + "}";
    const auto d = desk();
    std::optional<Pixel> seen;
    const auto comes = [&](double x, double y, Pixel want) { return waitFor(5s, [&] { return scene_rig::near(seen = pixelAt(*d, 0, x, y), want, 8); }); };
    const auto stays = [&](double x, double y, Pixel want) {
        bool held = comes(x, y, want);
        for (const auto until = Clock::now() + 500ms; held && Clock::now() < until;) held = scene_rig::near(seen = pixelAt(*d, 0, x, y), want, 8);
        return held;
    };
    const auto press = [&](double x, double y) {
        for (const bool down : {false, true, false}) pointAt(*d, 0, x / 100, 1 - y / 50, down);
    };
    if (!begins(*d, 0, w.write("595", figure("") + held, "", files), "P4.772")) return;
    if (!comes(60, 34, kRed)) return harnessFailure("the attached picture is not drawn in its place: " + colourOf(seen));
    if (!d->still(0)) return harnessFailure("a scene that only waits for a press went on being drawn");
    press(60, 34);
    check(stays(60, 34, kGreen), "a picture attached to a figure that stands still is pressed where it is drawn (" + colourOf(seen) + ")");
    press(50, 25);
    press(60, 34);
    check(stays(60, 34, kBlue), "a picture attached to a figure that stands still is not pressed beside it (" + colourOf(seen) + ")");

    const std::string moves = R"(
let at = null;
export function cursorDown(event) { if (event.hitBox === '1') at = at === null ? 30 : 70; }
export function update(value) { if (at !== null) thisLayer.setBoneTransform(1, Mat4.fromTranslation(new Vec3(at, 30, 0))); return value; }
)";
    if (!begins(*d, 0, w.write("596", figure(R"(, "alpha": )" + scripted(moves, "1")) + held, "", files), "P4.771")) return;
    if (!comes(60, 34, kRed)) return harnessFailure("the attached picture is not drawn in its place before the part is moved: " + colourOf(seen));
    press(60, 25);
    const bool there = comes(30, 39, kRed);
    check(there && white(pixelAt(*d, 0, 30, 30)) && !white(pixelAt(*d, 0, 60, 25)), "a press on a part without a name tells its number, which has the script put it elsewhere (" + colourOf(seen) + ")");
    if (!there) return;
    press(30, 39);
    check(stays(30, 39, kGreen), "a picture attached to a part a script put elsewhere is pressed there (" + colourOf(seen) + ")");
    press(60, 34);
    press(30, 39);
    check(stays(30, 39, kBlue), "a picture attached to a part a script put elsewhere is not pressed where the part was (" + colourOf(seen) + ")");
    // Found in its old place, the part would be gone from under the second of these.
    press(60, 25);
    press(30, 39);
    check(stays(30, 39, {255, 255, 0}), "a part a script put elsewhere is not found in its old place (" + colourOf(seen) + ")");
    press(30, 30);
    check(stays(70, 39, {255, 255, 0}), "a part a script put elsewhere is found there by the next press (" + colourOf(seen) + ")");
}

// Under all else, a layer that hears each click and counts it in its blue.
std::string clickCounter() { return layer(1, R"("50 25 0")", "100 50", R"(, "color": )" + scripted(R"(
let n = 0;
export function cursorClick() { ++n; }
export function update() { return new Vec3(0, 0, n / 8); }
)", R"("0 0 0")")); }
// Clicks each place in turn: a layer that is white there turns red if it hears the click. The counting layer is looked at in column `clear`.
struct Click {
    std::string what;
    bool hears;
    double x, y;    // where, in the screen's pixels
    uint32_t shows; // a pixel of the text, at that height
};
void clickEach(Desk& d, Size size, uint32_t clear, const std::vector<Click>& all) {
    std::optional<Pixel> seen;
    const auto at = [&](uint32_t x, uint32_t y, Pixel want) {
        return waitFor(5s, [&] {
            const auto shown = picture(d, 0);
            return scene_rig::near(seen = shown ? std::optional(shown->pixel(x, y)) : std::nullopt, want, 8);
        });
    };
    int told = 0;
    for (const Click& click : all) {
        const auto y = uint32_t(click.y);
        if (!at(click.shows, y, kWhite)) return harnessFailure(click.what + ": the text is not drawn there, or was clicked before: " + colourOf(seen));
        for (const bool down : {false, true, false}) pointAt(d, 0, click.x / size.width, click.y / size.height, down);
        ++told;
        if (!at(clear, y, {0, 0, uint8_t(255 * told / 8)})) return check(false, (click.what + ": the layer under it hears the click (" + colourOf(seen) + ")").c_str());
        const bool right = at(click.shows, y, click.hears ? kRed : kWhite);
        check(right, (click.what + " (" + colourOf(seen) + ")").c_str());
    }
}

// GOAL (P4.707): a click lands on a text where it is seen: moved by its anchor on a screen of another shape, on the side of a right-aligned text that only its words reach, with padding too, and on words that came later; not beside it.
// WHY-THIS-SHAPE: under every text lies a layer that hears each click and counts it in its blue, so a click beside a text is known to have been told before the text is found not to have heard it. The padding is on the side the words end at: an area of the right size put to the left of the origin
//       would hear the click beside.
// CONTROL: control_batch.sh 2026-12-27 (T84), each restored green, Lavapipe, --phase textClicks. backend/daemon/we_scripts/script_library.js: keptToSide() never moving (k_sides) -> "FAIL: a click on an anchored text ...", everything taken to be under the pointer (k_any) -> "FAIL: a click beside an anchored text ...". backend/daemon/we_render/scene_renderer.cpp tellTextBoxes(): the area centred on the origin
//       (k_centred) -> "FAIL: a click beside a right-aligned text ...", its first half left out (k_half) -> "FAIL: a click on the side of a right-aligned text ...", all of it put left of the origin (k_padleft) -> "FAIL: a click beside a padded text ...", put too far right (k_padmiss) -> "FAIL: a click on the words of a padded text ...", too wide (k_wide) ->
//       "FAIL: a click beside words that came later ...", told once (k_once) -> "FAIL: a click on words that came later ..."; backend/daemon/wallpaper_manager_scenes.cpp runSceneScriptsLocked() not calling it (k_daemon) -> the same. backend/daemon/we_scripts/scene_scripts.cpp layersJson() giving no layer a size (k_under) -> "... the layer under it hears the click". k_sides, k_any, k_daemon and k_under again 2027-01-01, T93c.
void textClicks(const Scenes& w) {
    // White, and red once clicked.
    const auto text = [](int id, const std::string& words, const std::string& origin, const std::string& more) {
        return std::format(R"(,{{"id": {}, "text": {}, "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "{} 0", "color": {}{}}})", id, words, origin, scripted(R"(
let n = 0;
export function cursorClick() { ++n; }
export function update() { return n > 0 ? new Vec3(1, 0, 0) : new Vec3(1, 1, 1); }
)", R"("1 1 1")"), more);
    };
    {
        const auto d = desk();
        d->screen(0, kScreens[0], kUpright);
        // Seen from 60 to 100 across and 0 to 40 down.
        if (!begins(*d, 0, w.write("625", clickCounter() + text(2, "\"A\"", "95 45", R"(, "anchor": "topright")")), "P4.707")) return;
        clickEach(*d, kUpright, 5, {{"a click beside an anchored text is not heard", false, 50, 20, 80}, {"a click on an anchored text of an upright screen is heard where it is seen", true, 90, 20, 80}});
    }
    const auto d = desk();
    // Two pixels to a unit: the first two from 40 to 120, the third from 40 on, to 60 at first and then to 160.
    if (!begins(*d, 0, w.write("626", clickCounter() + text(2, "\"AAAA\"", "60 42", R"(, "horizontalalign": "right")") + text(3, "\"AAAA\"", "60 25", R"(, "horizontalalign": "right", "padding": "10 0")") +
                                          text(4, scripted("export function update() { return engine.runtime < 1 ? 'A' : 'AAAAAA'; }", "\"A\""), "20 8", R"(, "horizontalalign": "left")")),
                "P4.707")) return;
    clickEach(*d, kWide, 190, {{"a click beside a right-aligned text is not heard", false, 150, 16, 60},
                            {"a click on the side of a right-aligned text that only its words reach is heard", true, 45, 16, 60},
                            {"a click beside a padded text is not heard", false, 10, 50, 60},
                            {"a click on the words of a padded text is heard", true, 45, 50, 60},
                            {"a click beside words that came later is not heard", false, 175, 84, 150},
                            {"a click on words that came later is heard", true, 150, 84, 150}});
}

// GOAL (P4.725): of a layer attached to a composition layer a click counts on the part that is seen and not on the part that is cut off, also where the rectangle that cuts it is that of a composition layer further out.
// WHY-THIS-SHAPE: both kinds in one scene, and the click on the cut-off part first: the layer under it hears it, so it is known to have been told before the attached one is found not to have heard it.
// CONTROL: control_run.sh 2026-12-28 (T87), each restored green, Lavapipe, --phase cutClicks; backend/daemon/we_scripts/script_library.js seenAt(): only the layer's own rectangle asked (p_whole) -> "FAIL: a click on the cut-off part of an attached layer is not heard", the nearest composition layer's too (p_near) ->
//       "a click on a part cut off by the composition layer further out is not heard", no attached layer ever hearing (p_none) -> "a click on the part that is seen is heard" and "... seen in both is heard". All three again 2027-01-01, T93c.
void cutClicks(const Scenes& w) {
    // White, and red once clicked.
    const auto hears = [](int id, const std::string& origin, int parent) {
        return "," + layer(id, "\"" + origin + " 0\"", "40 20", std::format(R"(, "parent": {}, "color": {})", parent, scripted(R"(
let n = 0;
export function cursorClick() { ++n; }
export function update() { return n > 0 ? new Vec3(1, 0, 0) : new Vec3(1, 1, 1); }
)", R"("1 1 1")")));
    };
    const auto holds = [](int id, const std::string& more) { return std::format(R"(,{{"id": {}, "image": "models/holds.json", "alpha": 0.99, "copybackground": false{}}})", id, more); };
    // As the install's: its own picture is what is behind it, over the whole of its canvas.
    const we_item::Files files = {{"models/holds.json", R"({"material": "materials/holds.json", "passthrough": true})"},
                                  {"materials/holds.json", R"({"passes": [{"shader": "behind", "blending": "translucent"}]})"},
                                  {"shaders/behind.vert", R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec3 v_ScreenCoord;
void main() {
    gl_Position = vec4(a_TexCoord * 2.0 - 1.0, 0.0, 1.0);
    v_ScreenCoord = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix).xyw;
}
)"},
                                  {"shaders/behind.frag", R"(
uniform sampler2D g_Texture0; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
varying vec3 v_ScreenCoord;
void main() { gl_FragColor = vec4(texSample2D(g_Texture0, v_ScreenCoord.xy / v_ScreenCoord.z * 0.5 + 0.5).rgb, 1.0); }
)"}};
    const auto d = desk();
    // Seen from 20 to 60 across; the upper layer from 40 to 80, and so the lower one, in a composition layer as wide as the screen in that one.
    if (!begins(*d, 0, w.write("627", clickCounter() + holds(10, R"(, "origin": "40 25 0", "size": "40 50")") + hears(2, "20 15", 10) + holds(20, R"(, "origin": "20 0 0", "size": "80 50", "parent": 10)") + hears(3, "0 -15", 20), "", files), "P4.725")) return;
    if (!scene_rig::near(pixelAt(*d, 0, 90), {0, 0, 0}, 8)) return harnessFailure("the ground is not black beside the composition layer");
    clickEach(*d, kWide, 190, {{"a click on the cut-off part of an attached layer is not heard", false, 140, 20, 100},
                               {"a click on the part that is seen is heard", true, 100, 20, 100},
                               {"a click on a part cut off by the composition layer further out is not heard", false, 140, 80, 100},
                               {"a click on the part seen in both is heard", true, 100, 80, 100}});
}

// GOAL (P4.495): a following scene paused while the pointer rests over it is not told the pointer left.
// WHY-THIS-SHAPE: the script counts leaves into red, half for each, and shows in blue that it heard of the place the pointer went to
//       in the pause. States are told in order, so a false leave of the pause is in once blue shows. Waiting for a real departure
//       instead ended at the first leave of the two, the false one, since such a leave is told only after the pause.
// CONTROL: control_batch.sh 2026-12-22 (T70d), NVIDIA, restored green, --phase pointerPaused: backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() taking a paused screen's pointer without reading where it is (c4_paused) -> "FAIL: a scene paused
//       while the pointer rests over it is told of no departure (127 255 255)"; a scene that plays again not told where the pointer
//       is now (g_nottold) -> "FAIL: where the pointer went in a pause ...". backend/daemon/we_render/scene_renderer.cpp point() passing
//       no departure on (g_noleave) -> "FAIL: a departure reported after a pause ...". All again 2026-12-26 (T78a), c4_paused also (T82c), Lavapipe.
void pointerPaused(const Scenes& w) {
    const std::string scene = w.write("604", layer(1, R"("50 25 0")", "100 50", R"(, "color": )" + scripted(R"(
let entered = 0, left = 0, there = 0;
export function cursorEnter() { entered = 1; }
export function cursorLeave() { left += 0.5; }
export function cursorMove(event) { if (event.worldPosition.x > 55) there = 1; }
export function update() { return new Vec3(left, entered, there); }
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
    const bool told = waitFor(5s, [&] { seen = pixelAt(*d, 0, 50); return seen && seen->b > 200; });
    if (!told) return check(false, "where the pointer went in a pause reaches the scene's script after it (" + colourOf(seen) + ")");
    check(seen->r < 60, "a scene paused while the pointer rests over it is told of no departure (" + colourOf(seen) + ")");
    pointAt(*d, 0, std::nullopt);
    check(waitFor(5s, [&] { seen = pixelAt(*d, 0, 50); return seen && seen->r > 60; }),
          "a departure reported after a pause reaches the scene's script (" + colourOf(seen) + ")");
}

// How often the clock woke the render thread over `span`, asked nothing meanwhile; -1, as a harness fault, when it does not answer.
int clockWakes(Desk& d, Millis span) {
    if (!d.settle() || !d.onWorker([] { g_renderThread = ::pthread_self(); })) return -1;
    const int before = g_clockSleeps;
    g_clockWatched = true;
    std::this_thread::sleep_for(span);
    g_clockWatched = false;
    const int woken = g_clockSleeps - before;
    std::printf("scene_scripts_test: the clock woke the render thread %d times in %lld ms\n", woken, static_cast<long long>(span.count()));
    return woken;
}

// GOAL (P4.540): a playing scene whose only script hears presses and releases, with no update(), timer, music or animation, is drawn
//       again for each of them, and between them its daemon sleeps.
// WHY-THIS-SHAPE: the lamp is shown by the press and hidden by the release, and each is waited for before the other is made, so one heard
//       only when the next comes leaves the lamp dark or lit. That a turn is owed and never run shows in no picture: the render
//       thread then wakes at every frame, so its waits up to a set moment are counted. An idle daemon has a few in seconds, not
//       one a frame, whatever else the machine does.
// CONTROL: control_batch.sh 2026-12-22 (T70e), NVIDIA, restored green, --phase clickOnly: backend/daemon/we_scripts/scene_scripts.cpp due()
//       hearing the last state only while the scene stands still, together with backend/daemon/we_scripts/script_library.js turn() not
//       asking for the next frame while a state is still to be heard (j_both) -> "FAIL: press 1 is drawn ... (0 0 255)" and "FAIL:
//       the daemon sleeps after a click ... (woken 50 times in 2 s)"; 0 times unbroken. Either break alone (j_due, j_library): NOT
//       RED, since each of the two brings the turn by itself.
void clickOnly(const Scenes& w) {
    const std::string objects = layer(1, R"("50 25 0")", "100 50", R"(, "color": "0 0 1", "alpha": )" + scripted(R"(
export function cursorDown() { thisScene.getLayer("layer2").visible = true; }
export function cursorUp() { thisScene.getLayer("layer2").visible = false; }
)", "1")) + "," + layer(2, R"("50 25 0")", "20 20", R"(, "visible": false)");
    const auto d = desk();
    if (!begins(*d, 0, w.write("626", objects), "P4.540")) return;
    std::optional<Pixel> seen;
    const auto lamp = [&](Pixel want) { return waitFor(5s, [&] { return scene_rig::near(seen = pixelAt(*d, 0, 50), want, 8); }); };
    pointAt(*d, 0, 0.5);
    if (!lamp(kBlue)) return harnessFailure("the scene with a dark lamp is not drawn: " + colourOf(seen));
    for (int click = 1; click <= 2; ++click) {
        pointAt(*d, 0, 0.5, 0.5, true);
        const bool pressed = lamp(kWhite);
        check(pressed, std::format("press {} is drawn in a scene that only hears clicks ({})", click, colourOf(seen)));
        pointAt(*d, 0, 0.5, 0.5, false);
        const bool released = lamp(kBlue);
        check(released, std::format("release {} is drawn in a scene that only hears clicks ({})", click, colourOf(seen)));
    }
    const int woken = clockWakes(*d, 2s);
    check(woken >= 0 && woken < 10, std::format("the daemon sleeps after a click in a scene that only hears clicks (woken {} times in 2 s)", woken));
}

// GOAL (P4.541): the pointer is matched against the layers where the frame showing it drew them, and handlers run before update():
//       a quick press and release while moving on a small layer its script moves to the pointer gives down, up and click and no
//       false leave; of a property a handler and update() both write, update()'s value is drawn; a layer a playing animation holds
//       is hit where it is drawn, not where its script put it beside that.
// WHY-THIS-SHAPE: all states are sent back to back and further apart than the layer is wide, so one matched a frame early or late
//       misses it. update() writes its colour in the handler's own turn and never after, so the wrong order stays on screen; written
//       at every frame, it would show for one frame no picture need catch. The click beside the held layer comes before the one on
//       it, so once the second is counted the first has been told.
// CONTROL: control_batch.sh 2026-12-22 (T70d), NVIDIA, each alone, restored green, --phase pointerRule: in
//       backend/daemon/we_scripts/script_library.js turn(): the layers matched before update() moves them (r_sameturn) -> "FAIL: three
//       quick clicks ..."; the handlers run after update() (r_lastword) -> "FAIL: of a colour ... (255 0 0)"; the layers matched
//       before they give way to an animation (r_beforegive) -> "FAIL: a layer a playing animation holds is hit where it is drawn (100)"
//       and "... is not hit where its script put it (100)". backend/daemon/we_scripts/scene_scripts.cpp withPointer() telling the first
//       state waiting and dropping the rest (r_onlyfirst, again 2026-12-27, T84, Lavapipe) -> "FAIL: three quick clicks ... (11000)". script_library.js eventsOf()
//       giving no cursorEnter (g_noarrive) -> "FAIL: a small layer that follows the pointer hears it arrive".
//       Those of turn() and eventsOf() again 2027-01-01, T93c, Lavapipe.
void pointerRule(const Scenes& w) {
    const auto d = desk();
    std::optional<long> says;
    const auto counted = [&] { const auto seen = picture(*d, 0); return seen ? read(*seen, 10) : std::nullopt; };
    const auto comesTo = [&](long want) { return waitFor(5s, [&] { return (says = counted()) == want; }); };
    const auto shown = [&] { return says ? std::to_string(*says) : std::string("no number"); };
    {
        const std::string follower = layer(1, scripted(R"(
const n = shared.n = { enter: 0, down: 0, up: 0, click: 0, leave: 0 };
export function cursorEnter() { ++n.enter; }
export function cursorDown() { ++n.down; }
export function cursorUp() { ++n.up; }
export function cursorClick() { ++n.click; }
export function cursorLeave() { ++n.leave; }
export function update() { return new Vec3(input.cursorWorldPosition.x, input.cursorWorldPosition.y, 0); }
)", R"("10 40 0")"), "4 4", "");
        const std::string count = "export function update() { const n = shared.n; return bits(n.enter * 10000 + n.down * 1000 + n.up * 100 + n.click * 10 + n.leave); }";
        if (!begins(*d, 0, w.write("620", follower + "," + number(2, count, 10)), "P4.541")) return;
        // Where input has the pointer until it arrives, and so where the layer is: it hears the arrival in whatever order.
        pointAt(*d, 0, 0.5, 0.5);
        if (!comesTo(10000)) return check(false, "a small layer that follows the pointer hears it arrive (it counts " + shown() + ")");
        for (const auto& [press, release] : {std::pair(0.3, 0.7), std::pair(0.4, 0.6), std::pair(0.8, 0.3)}) {
            pointAt(*d, 0, press, 0.2, true);
            pointAt(*d, 0, release, 0.2, false);
        }
        bool all = comesTo(13330);
        std::this_thread::sleep_for(300ms);
        all = all && (says = counted()) == 13330;
        check(all, "three quick clicks while moving on a small layer that follows the pointer give down, up and click with no leave (enter, down, up, "
                   "click, leave: " + shown() + ")");
    }
    {
        const std::string both = layer(1, R"("50 25 0")", "100 50", R"(, "color": )" + scripted(R"(
let at = null;
export function cursorDown() { at = engine.runtime; thisLayer.color = new Vec3(1, 0, 0); }
export function update() {
    if (at === null) thisLayer.color = new Vec3(0, 0, 1);
    else if (at === engine.runtime) thisLayer.color = new Vec3(0, 1, 0);
}
)", R"("1 1 1")"));
        if (!begins(*d, 0, w.write("621", both), "P4.541")) return;
        std::optional<Pixel> seen;
        if (!waitFor(5s, [&] { return scene_rig::near(seen = pixelAt(*d, 0, 50), kBlue, 8); })) {
            return harnessFailure("the layer update() colours is not drawn blue: " + colourOf(seen));
        }
        pointAt(*d, 0, 0.5);
        pointAt(*d, 0, 0.5, 0.5, true);
        const bool changed = waitFor(5s, [&] { return (seen = pixelAt(*d, 0, 50)) && !scene_rig::near(seen, kBlue, 8); });
        check(changed && scene_rig::near(seen, kGreen, 8), "of a colour a handler and update() both write, update()'s is drawn (" + colourOf(seen) + ")");
        pointAt(*d, 0, 0.5);
    }
    {
        const std::string held = layer(1, R"({"animation": {"c0": [{"frame": 0, "value": 74}, {"frame": 5, "value": 76}, {"frame": 10, "value": 74}],
                                               "options": {"fps": 10, "length": 10, "mode": "loop"}}, "value": "75 25 0"})",
                                       "20 20", R"(, "color": )" + scripted(R"(
shared.hits = 0;
export function cursorDown(event) { shared.hits += event.worldPosition.x < 50 ? 100 : 1; }
export function update() { thisLayer.origin = new Vec3(25, 25, 0); }
)", R"("1 1 1")"));
        if (!begins(*d, 0, w.write("622", held + "," + number(2, "export function update() { return bits(shared.hits); }", 10)), "P4.541")) return;
        if (!bandAt(*d, 0, 75, 25)) return harnessFailure("the layer its animation holds is not drawn where the animation has it");
        for (const double x : {0.25, 0.75}) {
            pointAt(*d, 0, x);
            pointAt(*d, 0, x, 0.5, true);
            pointAt(*d, 0, x);
        }
        waitFor(5s, [&] { return (says = counted()) && *says % 100 == 1; });
        check(says && *says % 100 == 1, "a layer a playing animation holds is hit where it is drawn (" + shown() + ")");
        check(says && *says / 100 == 0, "a layer a playing animation holds is not hit where its script put it (" + shown() + ")");
    }
}

// GOAL (P4.542): a scene paused with pointer states waiting is run once more, for its layers to hear the last state it was shown, and
//       then not again until it plays; the states still waiting are told after that, none lost.
// WHY-THIS-SHAPE: 16 presses and releases at 15 frames a second, one a turn, are paused after the first few. update() counts those it
//       is shown and the layer those it hears, one behind while it plays, so the two are equal on the paused picture only if the last
//       was heard. The script itself says how many turns it had run before its longest rest, which is the pause: a turn run in the
//       pause without a picture is in that count too, and no time is asserted.
// CONTROL: control_batch.sh 2026-12-22 (T70d), NVIDIA, each alone, restored green, --phase pausedWaiting, all in
//       backend/daemon/we_scripts/scene_scripts.cpp: due() running nothing for the last state while still (w_unheard) -> "FAIL: the last
//       state shown before a pause is heard at the pause (2 shown, 1 heard ...)"; due() and withPointer() telling waiting states while
//       still (w_drains, again 2026-12-26, T82c, Lavapipe) -> "FAIL: a paused scene is told of no state still waiting" and "FAIL: a paused scene with states waiting is
//       not run again"; ask() dropping several states waiting as the scene goes on (w_lost) -> "FAIL: the states waiting at a pause
//       are told once the scene plays again". backend/daemon/we_render/scene_renderer.cpp point() passing no button on (g_nopress) ->
//       "FAIL: a playing scene is told of presses". 2026-12-22 (T70e): backend/daemon/we_scripts/scene_scripts.cpp due() running nothing for
//       the last state while still (w_deaf), the same with scene_scripts.h owes() counting the states waiting while still (w_both) ->
//       "FAIL: the daemon sleeps while a scene with states waiting is paused (woken 30 times in 2 s)"; 0 times unbroken.
//       owes() alone (w_owes): NOT RED, the turn the pause runs being the answer the screen then waits for.
// COVERAGE-ASSERT: more than 12 of the 16 shown before the pause is not verified, and fewer than 16 on the paused picture is asserted.
void pausedWaiting(const Scenes& w) {
    const std::string counts = layer(1, R"("50 25 0")", "100 50", R"(, "color": )" + scripted(R"(
const s = shared.s = { here: 0, shown: 0, heard: 0, runs: 0, before: 0 };
let was = false, last = 0, longest = 0;
export function cursorEnter() { s.here = 1; }
export function cursorDown() { ++s.heard; }
export function cursorUp() { ++s.heard; }
export function update() {
    if (input.cursorLeftDown !== was) { was = !was; ++s.shown; }
    const now = Date.now();
    if (s.shown > 1 && now - last > longest) { longest = now - last; s.before = s.runs; }
    last = now;
    ++s.runs;
}
)", R"("0 0 0")"));
    const auto d = desk();
    d->manager.setFrameRate(15);
    if (!begins(*d, 0, w.write("623", counts + "," + number(2, "export function update() { const s = shared.s; return bits(s.here * 10000 + s.shown * 100 + s.heard); }", 40) +
                                          "," + number(3, "export function update() { return bits(shared.s.runs); }", 25) + "," +
                                          number(4, "export function update() { return bits(shared.s.before); }", 10)), "P4.542")) return;
    struct Told {
        long shown = -1, heard = -1, runs = -1, before = -1;
        bool operator==(const Told&) const = default;
    };
    const auto look = [&] {
        const auto seen = picture(*d, 0);
        const auto events = seen ? read(*seen, 40) : std::nullopt, runs = seen ? read(*seen, 25) : std::nullopt, before = seen ? read(*seen, 10) : std::nullopt;
        return events && runs && before && *events >= 10000 ? Told{*events % 10000 / 100, *events % 100, *runs, *before} : Told{};
    };
    const auto text = [](const Told& t) { return std::format("{} shown, {} heard, {} turns, {} before the longest rest", t.shown, t.heard, t.runs, t.before); };
    Told now;
    pointAt(*d, 0, 0.5);
    if (!waitFor(5s, [&] { return (now = look()).shown == 0; })) return harnessFailure("the counting scene did not hear the pointer arrive");
    for (int i = 0; i < 8; ++i) {
        pointAt(*d, 0, 0.5, 0.5, true);
        pointAt(*d, 0, 0.5, 0.5, false);
    }
    if (!waitFor(5s, [&] { return (now = look()).shown >= 2; })) return check(false, "a playing scene is told of presses (" + text(now) + ")");
    if (now.shown > 12) return notVerified("P4.542", "the scene had been told nearly all before it could be paused: " + text(now));
    d->fullscreen(kScreens[0], true);
    const bool heard = waitFor(3s, [&] { return (now = look()).shown > 0 && now.heard == now.shown; });
    check(heard, "the last state shown before a pause is heard at the pause (" + text(now) + ")");
    const Told paused = now = look();
    const int woken = clockWakes(*d, 2s);
    now = look();
    check(woken >= 0 && woken < 10, std::format("the daemon sleeps while a scene with states waiting is paused (woken {} times in 2 s)", woken));
    check(now == paused && now.shown < 16, "a paused scene is told of no state still waiting (" + text(paused) + ", then " + text(now) + ")");
    d->fullscreen(kScreens[0], false);
    const bool rest = waitFor(5s, [&] { return (now = look()).shown == 16 && now.heard == 16; });
    check(rest, "the states waiting at a pause are told once the scene plays again (" + text(now) + ")");
    check(now.before == paused.runs, "a paused scene with states waiting is not run again (" + text(paused) + ", then " + text(now) + ")");
}

// GOAL (P4.538): what a script gives a particle layer's instance while the scene plays -- alpha, size, colour, brightness, count, a
//       control point, speed, lifetime, rate -- reaches its new particles, where the scene file writes that member and where it
//       leaves it out. (P4.558) So does the angle of a control point, in degrees: what is given off beside the point goes round it.
// WHY-THIS-SHAPE: a layer for each member, its particles living a fifth of a second, judged at one place that only that member changes:
//       beside the dot for the size and the control point, past the end of its track for speed and lifetime. The rate is told by a dot
//       that comes and goes: held at 0 it does neither. Each place is first seen as the scene has it, so none passes by standing still.
// CONTROL: control_batch.sh 2026-12-22 (T70d), NVIDIA, each alone, restored green, --phase particleMembers:
//       backend/daemon/we_render/scene_renderer.cpp ParticleLayer::Values::read() never reading a member the file leaves out (m_unset) ->
//       each of the ten lines ending "where the scene file leaves it out"; valuesOf() not asking the scripts for one it writes
//       (m_written) -> each of the ten ending "where the scene file writes it".
//       Both again for the angle's lines 2026-12-22 (T71b); and its own, held alike: backend/daemon/we_scripts/scene_scripts.cpp not taking
//       it in degrees (a_degrees) -> "... controlpointangle0 ... where the scene file writes it"; backend/daemon/we_render/scene_renderer.cpp
//       ParticleLayer::Values::at() not reading angles (a_unread) -> "... where the scene file leaves it out".
// COVERAGE-ASSERT: the coming and going dot is looked at 20 times or more once its rate is 0.
void particleMembers(const Scenes& w) {
    constexpr const char* kVertex = R"(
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
    constexpr const char* kFragment = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
varying vec4 v_Color;
void main() { gl_FragColor = texSample2D(g_Texture0, v_TexCoord) * v_Color; }
)";
    // White dots 4 units wide, so many a second, living 0.2 s and going right at `speed` units a second.
    const auto dots = [](double rate, int speed, const char* from = "0 0 0") {
        return std::format(R"({{"material": "materials/dot.json", "maxcount": 500, "controlpoint": [{{"id": 0, "offset": "0 0 0"}}],
            "emitter": [{{"name": "sphererandom", "rate": {}, "distancemin": 0, "distancemax": 0, "origin": "{}", "controlpoint": 0}}],
            "initializer": [{{"name": "lifetimerandom", "min": 0.2, "max": 0.2}}, {{"name": "sizerandom", "min": 4, "max": 4}},
                {{"name": "colorrandom", "min": "255 255 255", "max": "255 255 255"}}, {{"name": "velocityrandom", "min": "{} 0 0", "max": "{} 0 0"}}],
            "operator": [{{"name": "movement"}}], "renderer": [{{"name": "sprite"}}]}})", rate, from, speed, speed);
    };
    const we_item::Files files = {{"shaders/dot.vert", kVertex}, {"shaders/dot.frag", kFragment},
                                  {"materials/dot.json", R"({"passes": [{"shader": "dot", "blending": "translucent", "textures": ["white"]}]})"},
                                  {"particles/stands.json", dots(100, 0)}, {"particles/goes.json", dots(100, 40)}, {"particles/blinks.json", dots(2.5, 0)},
                                  {"particles/beside.json", dots(100, 0, "8 0 0")}};
    struct Member {
        const char *name, *file, *asWritten, *given;
        // Where the layer is, and how far right of it to look.
        int x, y, right;
        Pixel before, after;
        int up = 0;
    };
    constexpr Pixel kBlack{0, 0, 0};
    const Member members[] = {
        {"alpha", "stands", "1", "0", 10, 40, 0, kWhite, kClear},
        {"size", "stands", "1", "3", 30, 40, 4, kClear, kWhite},
        {"colorn", "stands", R"("1 1 1")", "new Vec3(0, 1, 0)", 50, 40, 0, kWhite, kGreen},
        {"brightness", "stands", "1", "0", 70, 40, 0, kWhite, kBlack},
        {"count", "stands", "1", "0", 90, 40, 0, kWhite, kClear},
        {"controlpoint0", "stands", R"("0 0 0")", "new Vec3(8, 0, 0)", 10, 25, 8, kClear, kWhite},
        {"speed", "goes", "1", "3", 30, 25, 16, kClear, kWhite},
        {"lifetime", "goes", "1", "3", 60, 25, 16, kClear, kWhite},
        {"controlpointangle0", "beside", R"("0 0 0")", "new Vec3(0, 0, 90)", 60, 8, 0, kClear, kWhite, 8},
        {"rate", "blinks", "1", "0", 10, 10, 0, kWhite, kWhite},
    };
    for (const bool written : {false, true}) {
        std::string objects, script = "export function applyUserProperties(changed) {\n    if (!changed.extra) return;\n";
        int id = 0;
        for (const Member& m : members) {
            objects += std::format(R"({{"id": {}, "name": "{}", "particle": "particles/{}.json", "origin": "{} {} 0"{}}},)", ++id, m.name, m.file, m.x, m.y,
                                   written ? std::format(R"(, "instanceoverride": {{"{}": {}}})", m.name, m.asWritten) : "");
            script += std::format("    thisScene.getLayer('{}').instance.{} = {};\n", m.name, m.name, m.given);
        }
        objects += layer(20, R"("97 3 0")", "2 2", R"(, "color": )" + scripted(script + "}", R"("1 1 1")"));
        const std::string where = written ? "the scene file writes it" : "the scene file leaves it out";
        const auto d = desk();
        if (!begins(*d, 0, w.write(written ? "625" : "624", objects, "", files), "P4.538")) return;

        const auto at = [&](const Member& m) { return pixelAt(*d, 0, m.x + m.right, m.y + m.up); };
        std::optional<Pixel> seen;
        for (const Member& m : members) {
            if (!waitFor(5s, [&] { return scene_rig::near(seen = at(m), m.before, 8); })) {
                return harnessFailure(std::format("the particles for {} are not drawn as the scene has them: {}", m.name, colourOf(seen)));
            }
        }
        const Member& rate = members[std::size(members) - 1];
        if (!waitFor(5s, [&] { return scene_rig::near(at(rate), kClear, 8); })) return harnessFailure("the dot that comes and goes does not go");

        give(*d, 0, {{"scene.extra", true}});
        for (const Member& m : members) {
            if (&m == &rate) continue;
            const bool came = waitFor(3s, [&] { return scene_rig::near(seen = at(m), m.after, 8); });
            check(came, std::format("a script's {} reaches new particles where {} ({})", m.name, where, colourOf(seen)));
        }
        // Three times as long as it takes to come and go.
        int looks = 0, lit = 0;
        for (const auto until = std::chrono::steady_clock::now() + 1200ms; std::chrono::steady_clock::now() < until || looks < 20; ++looks) {
            lit += white(at(rate)) ? 1 : 0;
            std::this_thread::sleep_for(10ms);
        }
        check(lit == 0 || lit == looks, std::format("a script's rate reaches the particles where {} (lit at {} of {} looks)", where, lit, looks));
    }
}

// GOAL (P4.555): the daemon's status says of a scene with more than 32 refracting particle systems that some particles are not drawn, and
//       nothing of one with 32.
// WHY-THIS-SHAPE: we_render particleCopies looks at which are drawn; this at the sentence the application shows. The scene of 32 differs by
//       one layer alone, so that a sentence for any refracting system fails.
// CONTROL: control_batch.sh 2026-12-22 (T71b), NVIDIA, restored green, --phase particleLimit; both in backend/daemon/we_render/scene_renderer.cpp
//       particleLayer(): no limit (c_nolimit2) -> "... with 33 refracting systems names some ..."; a limit of 31 (c_sooner) -> "... with 32 ... names no ...".
void particleLimit(const Scenes& w) {
    const we_item::Files files = {{"shaders/bends.vert", R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec4 a_TexCoordVec4;
varying vec3 v_ScreenCoord;
void main() {
    vec3 p = a_Position + vec3((a_TexCoordVec4.x * 2.0 - 1.0) * a_TexCoordVec4.w, (a_TexCoordVec4.y * 2.0 - 1.0) * a_TexCoordVec4.w, 0.0);
    gl_Position = mul(vec4(p, 1.0), g_ModelViewProjectionMatrix);
    v_ScreenCoord = gl_Position.xyw;
}
)"},
                                  {"shaders/bends.frag", R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
varying vec3 v_ScreenCoord;
void main() {
    vec2 at = v_ScreenCoord.xy / v_ScreenCoord.z * vec2(0.5, 0.5) + vec2(0.5, 0.5);
    gl_FragColor = vec4(1.0 - texSample2D(g_Texture1, at).rgb, 1.0) * texSample2D(g_Texture0, vec2(0.5, 0.5));
}
)"},
                                  {"materials/bends.json", R"({"passes": [{"shader": "bends", "blending": "translucent", "textures": ["white"], "combos": {"REFRACT": 1}}]})"},
                                  {"particles/drop.json", R"({"material": "materials/bends.json", "maxcount": 1, "emitter": [{"name": "sphererandom", "rate": 0,
            "instantaneous": 1, "distancemin": 0, "distancemax": 0}], "initializer": [{"name": "lifetimerandom", "min": 100, "max": 100},
            {"name": "sizerandom", "min": 4, "max": 4}], "renderer": [{"name": "sprite"}]})"}};
    for (const int systems : {32, 33}) {
        std::string objects;
        for (int i = 0; i < systems; ++i) {
            objects += std::format(R"({}{{"id": {}, "particle": "particles/drop.json", "origin": "{} {} 0"}})", i ? ", " : "", i + 1, 5 + 10 * (i % 10), 44 - 12 * (i / 10));
        }
        const auto d = desk();
        if (!begins(*d, 0, w.write(systems == 32 ? "626" : "627", objects, "", files), "P4.555")) return;
        const std::string note = noteOf(*d, 0);
        check(note.contains("some particles") == (systems > 32),
              std::format("the status of a scene with {} refracting systems {} particles as not drawn (\"{}\")", systems, systems > 32 ? "names some" : "names no", note));
    }
}

// GOAL (P4.494, P4.496): /config gives a pointer rate for a screen whose scene follows the pointer and none for one that does
//       not, a scripted scene whose scripts do not read the cursor included once they answered; the same slow scripted
//       scene that ignores the pointer, on two screens, is built once and shared, and one whose scripts read the cursor gets
//       one copy for each screen and is never built shared and then split.
// WHY-THIS-SHAPE: the rate is read from the snapshot /config is written from. The scripts load for 800 ms, past the 500 ms a
//       build waits for them, so the second screen is decided before they answer. The scenes held are counted,
//       not their package's picture, which they hold once between them. Shared then split is told by screen 1's first picture coming while one scene is held: a split
//       leaves two in the end, and a run count does not restart where screen 0 had no picture yet, so neither tells it.
// CONTROL: control_batch.sh 2026-12-19 (T63a), NVIDIA, each alone, restored green, --phase pointerShares:
//       backend/daemon/scene_sessions.h kShareScriptsWait 0 (c5_sharewait, again 2027-01-01, T90d, software driver) -> "FAIL: the same slow
//       scripted scene that ignores the pointer is shared by two screens (3 scenes held ...)"; backend/daemon/wallpaper_manager.cpp snapshot() rate for every built scene
//       (c7_rate_all) -> "FAIL: no pointer rate for a scene without parallax or scripts" and "... whose scripts do not read the
//       cursor, once they answered"; for none (c9_rate_none) -> "FAIL: a pointer rate for a parallax scene" and "... whose scripts
//       read the cursor"; backend/daemon/we_scripts/scene_scripts.cpp answers always following (c8_scripts_follow) -> "FAIL: no
//       pointer rate for a scripted scene whose scripts do not read the cursor, once they answered".
//       2027-01-01 (T90d), software driver: backend/daemon/wallpaper_manager_scenes.cpp findOrBuildSceneSessionLocked() finding none to
//       share -> "FAIL: the same slow scripted scene ... (3 scenes held ...)"; joining a scene that follows the pointer -> "FAIL: a
//       scene whose scripts read the cursor is never built shared and then split (... with 1 copies held)";
//       backend/daemon/we_render/scene_renderer.cpp followsPointer() not asking the scripts -> "FAIL: a scene whose scripts read the cursor
//       gets a copy for each screen (1 held)".
void pointerShares(const Scenes& w) {
    const std::string slow = "const from = Date.now(); while (Date.now() - from < 800);\n";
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
        check(scenesHeld() == 2, "the same slow scripted scene that ignores the pointer is shared by two screens (" + std::to_string(scenesHeld()) +
                                     " scenes held with the third screen's)");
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
        const int atFirst = scenesHeld();
        if (!waitFor(15s, [&] { return numberOn(*d, 0) && numberOn(*d, 1); })) {
            return harnessFailure("the slow cursor scene was not shown on both screens");
        }
        check(atFirst == 2, "a scene whose scripts read the cursor is never built shared and then split (screen 1's first picture came with " +
                                std::to_string(atFirst) + " copies held)");
        check(scenesHeld() == 2, "a scene whose scripts read the cursor gets a copy for each screen (" + std::to_string(scenesHeld()) + " held)");
        check(statusOf(*d, 0).pointerRate.has_value(), "a pointer rate for a scene whose scripts read the cursor");
    }
}

// GOAL (P4.539): pointer states between two turns of the scripts, however many, reach them in order: every press keeps its
//       release and the other way round, none is doubled, a press keeps where it happened, and the last state is the last told.
// WHY-THIS-SHAPE: the trail is driven as SceneScripts drives it (add() per report, one state taken per turn), with 7 clicks
//       and their moves and a last move (29 reports) between two turns and then 24 clicks with no moves (48), past the 16 places either way.
//       Counting presses alone would pass a trail that kept presses and dropped releases.
// CONTROL: control_batch.sh 2026-12-22 (T70c), --phase pointerTrail, each restored green, backend/daemon/we_scripts/pointer.h:
//       add() overwriting the last when full (pt_lastwins) and makeRoom() dropping the oldest whatever it is (pt_dropfirst) ->
//       "FAIL: 7 clicks ... are all told (... 4 presses)"; makeRoom() dropping a release alone (pt_halfpair) -> "FAIL: every press
//       keeps its own release"; add() merging a press into the drag after it (pt_mergebuttons) -> "FAIL: presses come in the order".
// COVERAGE-ASSERT: the drained states are counted; fewer than 16 fails.
void pointerTrail(const Scenes&) {
    struct At {
        int place = 0;
        bool leftDown = false;
    };
    using wallpaperx::we::PointerTrail;
    const auto drain = [](PointerTrail<At>& trail) {
        std::vector<std::optional<At>> out;
        while (!trail.empty()) {
            out.push_back(trail.states().front());
            trail.dropFirst();
        }
        return out;
    };
    // Each click: a press at 1000 + i, a drag, a release at 2000 + i, a move.
    for (const bool moves : {true, false}) {
        PointerTrail<At> trail;
        trail.add(At{0, false});
        trail.dropFirst();
        const int clicks = moves ? 7 : 24;
        for (int i = 0; i < clicks; ++i) {
            trail.add(At{1000 + i, true});
            if (moves) trail.add(At{1500 + i, true});
            trail.add(At{2000 + i, false});
            if (moves) trail.add(At{2500 + i, false});
        }
        trail.add(At{9999, false});
        const auto told = drain(trail);
        bool paired = true, ordered = true;
        int presses = 0, releases = 0, lastClick = -1;
        bool down = false;
        for (const auto& state : told) {
            if (!state) continue;
            if (state->leftDown && !down) {
                ++presses;
                const int click = state->place - 1000;
                ordered = ordered && click > lastClick && click < clicks;
                lastClick = click;
            } else if (!state->leftDown && down) {
                ++releases;
                paired = paired && state->place == 2000 + lastClick;
            }
            down = state->leftDown;
        }
        const std::string what = std::format("{} clicks{}: {} states, {} presses, {} releases", clicks, moves ? " with moves" : "", told.size(), presses,
                                             releases);
        check(told.size() >= 16, ("the trail is drained in full (" + what + ")").c_str());
        check(paired && presses == releases && !down, ("every press keeps its own release, where it happened (" + what + ")").c_str());
        check(ordered, ("presses come in the order they were made, none doubled (" + what + ")").c_str());
        if (moves) check(presses == clicks, ("7 clicks with their moves and a last move, 29 reports between two turns, are all told (" + what + ")").c_str());
        check(!told.empty() && told.back() && told.back()->place == 9999, ("the last state is told last (" + what + ")").c_str());
    }
}

// ---- the pointer while a scene is built again (P4.675 to P4.677) -----------------------------------------------------

// A picture setting, which only a scene built again shows; the layer it stands on is white until one is chosen.
constexpr const char* kCardSetting = R"(, "card": {"type": "scenetexture", "text": "Card", "value": "", "order": 2})";
we_item::Files cardFiles() {
    we_item::Files files;
    we_item::addLayerKind(files, "card", R"("shader": "coloured", "blending": "translucent", "textures": ["white"], "usertextures": ["card"])");
    return files;
}
std::string card(int id, const std::string& origin) {
    return std::format(R"({{"id": {}, "image": "models/card.json", "origin": "{}", "size": "10 10"}})", id, origin);
}

// The render thread's work done by hand, so what comes between a setting and the picture for it is the test's to say. Used inside
// Desk::onWorker() alone: the thread itself does nothing meanwhile.
struct ByHand {
    Desk& d;
    std::vector<Picture> seen;
    std::string unread;
    int number = 0;

    explicit ByHand(Desk& on) : d(on) {}
    void look() {
        const std::string client = ":1." + std::to_string(4000 + ++number);
        const wallpaperx::FrameExport exported = exportDelivered(d.manager, 0, client);
        if (!exported.handle) return void(unread = "no picture to hand over");
        const wallpaperx::ExportedFrame& frame = exported.handle->frame;
        Desk::Handed handed;
        Desk::read(*exported.handle, handed);
        if (frame.fd >= 0) ::close(frame.fd);
        if (exported.handle->acquireFd >= 0) ::close(exported.handle->acquireFd);
        d.manager.forgetHeldBuffers(client);
        if (handed.bgra.empty()) return void(unread = handed.unread);
        seen.push_back({{frame.width, frame.height}, std::move(handed.bgra)});
    }
    // The clock's round after a job; whether it drew.
    bool round() {
        const wallpaperx::ClockRound done = d.manager.advanceVideo(std::chrono::steady_clock::now());
        const bool drew = std::ranges::any_of(done.shown, [](const auto& shown) { return shown.monitorId == 0; });
        if (drew) look();
        return drew;
    }
    // The pass the screen is owed, and every picture of the next `span`.
    void build(Millis span) {
        if (!d.manager.renderPending(0).rendered) unread = "the pass owed drew nothing";
        else look();
        for (const auto until = std::chrono::steady_clock::now() + span; std::chrono::steady_clock::now() < until;) {
            if (!round()) std::this_thread::sleep_for(3ms);
        }
    }
    void point(double x, double y, bool down) {
        d.manager.setOutputPointer(kScreens[0], wallpaperx::we::Pointer(wallpaperx::we::PointerOver{x, y, down}));
    }
};

// GOAL (P4.675): a click made while a scene waits to be built again for a picture just chosen is shown as one push, in one picture, and
//       its script hears one press, one release and one click.
// GOAL (P4.676): one made on a wallpaper just before another is applied is not heard by the other.
// WHY-THIS-SHAPE: the wait is a few milliseconds and a click seldom falls into it, so the render thread's steps are made by hand: the
//       setting, a round, the click, a round, and only then the pass. A round in the wait is what used to throw the click away. The
//       push is what shaders are told in g_PointerState's third number, drawn as red, and every picture drawn is read, so one push
//       too many counts as well as one too few. The click has no move before it: a renderer that has not taken over what the last one
//       knew then cannot tell it from a button found held. Whether the other wallpaper shows a push is only printed: none could be made to come there.
// CONTROL: control_batch.sh 2026-12-26 (T78a; click_past, click_again and handover again T82c), each red on its own line and restored green, Lavapipe, --phase clickWaits:
//       backend/daemon/wallpaper_manager_scenes.cpp, advanceScenesLocked() dropping the trail while a pass is owed (click_past) ->
//       "FAIL: a click while a scene waits to be built again is shown once" and "... is heard once"; the trail told and not taken
//       away (click_again) -> the same two; putToUseLocked() handing nothing over (handover) -> "... is shown once";
//       backend/daemon/wallpaper_manager.cpp, dropPointerTrail() dropping nothing (click_next) -> "FAIL: a click on one wallpaper is
//       not heard by the next".
void clickWaits(const Scenes& w) {
    we_item::Files files = cardFiles();
    files.emplace_back("shaders/effects/press.vert", we_item::kVertex);
    files.emplace_back("shaders/effects/press.frag", "uniform vec4 g_PointerState;\nvoid main() { gl_FragColor = vec4(g_PointerState.z, 0.0, 1.0, 1.0); }\n");
    files.emplace_back("materials/effects/press.json", R"({"passes": [{"shader": "effects/press", "blending": "normal"}]})");
    files.emplace_back("effects/press/effect.json", R"({"passes": [{"material": "materials/effects/press.json"}]})");
    const std::string objects = layer(1, R"("80 40 0")", "20 10", R"(, "effects": [{"file": "effects/press/effect.json"}])") + "," +
                                layer(2, R"("50 30 0")", "20 10", R"(, "color": )" + scripted(R"(
const n = shared.n = { down: 0, up: 0, click: 0 };
export function cursorDown() { ++n.down; }
export function cursorUp() { ++n.up; }
export function cursorClick() { ++n.click; }
)", R"("0 0 1")")) + "," + card(3, "10 40 0") + "," +
                                number(4, "export function update() { const n = shared.n; return bits(n.down * 100 + n.up * 10 + n.click); }", 10);
    const std::string first = w.write("640", objects, "", files, kCardSetting), second = w.write("641", objects, "", files, kCardSetting);
    const fs::path green = w.library.item("640").parent_path() / "green.png";
    writeSolidPng(green, 16, 16, {0, 255, 0, 255});
    const auto d = desk();
    if (second.empty() || !begins(*d, 0, first, "P4.675")) return;
    pointAt(*d, 0, 0.5, 0.4);
    if (!d->still(0)) return harnessFailure("the scene went on being drawn with the pointer at rest");
    struct Told {
        int pushes = 0;
        std::optional<long> heard;
        std::optional<Pixel> card;
    };
    const auto toldOf = [](const std::vector<Picture>& seen) {
        Told out;
        for (const Picture& picture : seen) out.pushes += picture.at(80, 40).r > 200 ? 1 : 0;
        if (!seen.empty()) {
            out.heard = read(seen.back(), 10);
            out.card = seen.back().at(10, 40);
        }
        return out;
    };
    const auto said = [](const Told& told, std::size_t pictures) {
        return std::format(" ({} pushes in {} pictures; down, up, click: {})", told.pushes, pictures, told.heard ? std::to_string(*told.heard) : "no number");
    };
    ByHand waited(*d);
    if (!d->onWorker([&] {
            d->manager.setWallpaperProperties(0, {{"scene.card", green.string()}});
            waited.round();
            waited.point(0.5, 0.4, true);
            waited.point(0.5, 0.4, false);
            waited.round();
            waited.build(1s);
        })) return;
    Told told = toldOf(waited.seen);
    if (!told.card) return harnessFailure("no picture of the scene built again could be read: " + waited.unread);
    if (!scene_rig::near(told.card, kGreen, 8)) return harnessFailure("the scene was not built again for the picture chosen: " + colourOf(told.card));
    check(told.pushes == 1, "a click while a scene waits to be built again is shown once" + said(told, waited.seen.size()));
    check(told.heard == 111, "a click while a scene waits to be built again is heard once" + said(told, waited.seen.size()));

    ByHand applied(*d);
    if (!d->onWorker([&] {
            applied.point(0.51, 0.4, false);
            applied.point(0.51, 0.4, true);
            applied.point(0.51, 0.4, false);
            d->manager.requestWallpaper("scene", second, 0);
            // No round before the pass: that one would find the wallpaper gone and drop the click itself.
            applied.build(1s);
        })) return;
    told = toldOf(applied.seen);
    if (!told.card || !told.heard) return harnessFailure("no picture of the wallpaper applied next could be read: " + applied.unread);
    check(told.heard == 0, "a click on one wallpaper is not heard by the next" + said(told, applied.seen.size()));
}

// GOAL (P4.677): with camera parallax and the pointer resting at the edge, choosing another picture leaves everything where it was.
// WHY-THIS-SHAPE: a camera that began in the middle again would ease back within a second, so the last picture is right either way:
//       every picture from the first of the scene built again on is read, and none may have the band elsewhere. The card's own colour
//       tells that it was built again.
// CONTROL: control_batch.sh 2026-12-26 (T78a; handover again T82c), each red on its own line and restored green, Lavapipe, --phase restsAtRebuild: backend/daemon/wallpaper_manager_scenes.cpp,
//       putToUseLocked() handing nothing over (handover), and backend/daemon/we_render/scene_renderer.cpp, goOnFrom() leaving the camera
//       out (camera) -> "FAIL: choosing a picture moves nothing while the pointer rests at the edge".
void restsAtRebuild(const Scenes& w) {
    constexpr const char* kSlow =
        R"("cameraparallax": true, "cameraparallaxamount": 0.5, "cameraparallaxdelay": 0.5, "cameraparallaxmouseinfluence": 1, )";
    const std::string scene = w.write("642", band(1) + "," + card(2, "75 25 0"), kSlow, cardFiles(), kCardSetting);
    const fs::path green = w.library.item("642").parent_path() / "green.png";
    writeSolidPng(green, 16, 16, {0, 255, 0, 255});
    const auto d = desk();
    if (!begins(*d, 0, scene, "P4.677")) return;
    pointAt(*d, 0, 1.0);
    if (!bandAt(*d, 0, 17, 38) || !waitFor(10s, [&] { return d->still(0, 300ms); })) {
        return harnessFailure("the parallax scene did not come to rest at the pointer");
    }
    ByHand hand(*d);
    if (!d->onWorker([&] {
            d->manager.setWallpaperProperties(0, {{"scene.card", green.string()}});
            hand.round();
            hand.build(1s);
        })) return;
    if (hand.seen.empty()) return harnessFailure("no picture of the scene built again could be read: " + hand.unread);
    int elsewhere = 0;
    for (const Picture& picture : hand.seen) {
        const bool there = white(picture.at(17, 25)) && white(picture.at(33, 25)) && !white(picture.at(38, 25)) && scene_rig::near(picture.at(50, 25), kGreen, 8);
        if (!there) ++elsewhere;
    }
    const Picture& begun = hand.seen.front();
    check(elsewhere == 0, std::format("choosing a picture moves nothing while the pointer rests at the edge ({} of {} pictures; the first has {} at 17, {} at 38, {} at 50)", elsewhere,
                                      hand.seen.size(), colourOf(begun.at(17, 25)), colourOf(begun.at(38, 25)), colourOf(begun.at(50, 25))));
}

// ---- what scripts keep with localStorage ------------------------------------------------------------------------

// A setting the script takes for an order; 0, its value as the wallpaper is set, is none.
constexpr const char* kStepSetting = R"(, "step": {"type": "slider", "text": "Step", "value": 0, "min": 0, "max": 9, "order": 3})";
fs::path keptIn(const fs::path& state) { return state / "scene-storage"; }

// Until the screen shows a number that will do; the last one it showed, for the line that says so.
std::optional<long> awaitNumber(Desk& d, int monitor, const std::function<bool(long)>& wanted, Millis limit = 10s) {
    std::optional<long> shown;
    waitFor(limit, [&] { return (shown = numberOn(d, monitor)) && wanted(*shown); });
    return shown;
}
std::string shows(std::optional<long> number) { return " (it shows " + (number ? std::format("{:05}", *number) : std::string("no number")) + ")"; }
// As the daemon does when it is told to stop.
void stop(std::unique_ptr<Desk>& d) {
    d->worker.stop();
    d->manager.flushConfig();
    d.reset();
}

// GOAL (P4.709, P4.710): what a script saves is there in init() after the daemon ended and began again: for its screen, and what is for all on every screen; deleted and cleared values stay gone. Each screen has its own, and reads at once what another saves for all.
// WHY-THIS-SHAPE: the script shows five digits: a, b and g as init() read them, and a and g as they are now. Read in update() alone, a value told a moment late would pass. The other screen's own value is read once it has heard of the common one, with which a wrong own one would have come. b stays where a is deleted, so the
//       file is written and not only removed; the third screen never showed the scene before.
// CONTROL: control_batch.sh 2026-12-27 (T85a), each restored green, Lavapipe, --phase storageKept. backend/daemon/scene_storage.cpp: no file read (k_nodisk), and backend/daemon/we_scripts/scene_scripts.cpp withStorage() telling what is kept only after init() (k_late) -> "FAIL: after a restart each screen's script has in init() what was saved for it"; the file for all screens passed over (k_oneall) -> "FAIL: after a restart every
//       screen's has in init() ..."; one store for every screen, by its file's name (k_shared) or as it is opened (k_others) -> "FAIL: each screen has what it saved for itself" and "FAIL: what one screen deletes the other keeps"; scene_scripts.cpp: news of others not told while the scripts run (k_untold) -> "FAIL: what one screen saves for all of them another ...", a value taken out not passed on (k_delete) ->
//       "FAIL: a value a script deleted is still gone ..."; backend/daemon/we_scripts/script_library.js clear() telling nobody (k_clear) -> "FAIL: what a script cleared for all is still gone ...".
void storageKept(const Scenes& w, const fs::path& state) {
    const std::string scene = w.write("700", number(1, R"(
let began = 0;
const held = (name, where) => localStorage.get(name, where) ?? 0;
export function init(value) {
    began = 10000 * held('a') + 1000 * held('b') + 100 * held('g', localStorage.LOCATION_GLOBAL);
    return value;
}
export function applyUserProperties({ step }) {
    const all = localStorage.LOCATION_GLOBAL;
    if (step === 1 || step === 2) { localStorage.set('a', step); localStorage.set('b', 5); }
    if (step === 3) { localStorage.set('g', 3, all); localStorage.set('h', 4, all); }
    if (step === 4) localStorage.delete('a');
    if (step === 5) localStorage.clear(all);
}
export function update() { return bits(began + 10 * held('a') + held('g', localStorage.LOCATION_GLOBAL)); }
)"), "", {}, kStepSetting);
    const auto is = [](long wanted) { return [wanted](long shown) { return shown == wanted; }; };
    const auto step = [](Desk& d, int monitor, double order) { give(d, monitor, {{"scene.step", order}}); };
    auto d = desk({}, {}, 0ms, state);
    for (const int monitor : {0, 1}) {
        if (!begins(*d, monitor, scene, "P4.709, P4.710")) return;
    }
    step(*d, 1, 2);
    if (const auto seen = awaitNumber(*d, 1, is(20)); seen != 20) return check(false, "a script reads back what it saved" + shows(seen));
    step(*d, 0, 1);
    awaitNumber(*d, 0, is(10));
    step(*d, 0, 3);
    const auto first = awaitNumber(*d, 0, is(13));
    const auto other = awaitNumber(*d, 1, [](long shown) { return shown % 10 == 3; });
    check(other && *other % 10 == 3, "what one screen saves for all of them another, running, reads too" + shows(other));
    check(first == 13 && other && *other / 10 == 2, "each screen has what it saved for itself" + shows(first) + shows(other));
    stop(d);

    d = desk({}, {}, 0ms, state);
    for (const int monitor : {0, 1, 2}) {
        if (!begins(*d, monitor, scene, "P4.709")) return;
    }
    std::optional<long> seen[3];
    for (const int monitor : {0, 1, 2}) seen[monitor] = awaitNumber(*d, monitor, is(monitor == 0 ? 15313 : monitor == 1 ? 25323 : 303), 5s);
    const auto digits = [](std::optional<long> shown, long from, long count) { return shown ? *shown / from % count : -1; };
    check(digits(seen[0], 1000, 100) == 15 && digits(seen[1], 1000, 100) == 25, "after a restart each screen's script has in init() what was saved for it" + shows(seen[0]) + shows(seen[1]));
    check(digits(seen[0], 100, 10) == 3 && digits(seen[1], 100, 10) == 3 && digits(seen[2], 100, 1000) == 3,
          "after a restart every screen's has in init() what was saved for all" + shows(seen[0]) + shows(seen[1]) + shows(seen[2]));

    // One after the other: a setting changed twice before the script is told is told once.
    step(*d, 0, 4);
    if (const auto left = awaitNumber(*d, 0, [](long shown) { return shown / 10 % 10 == 0; }); !left || *left / 10 % 10 != 0) return check(false, "a script deletes what is kept" + shows(left));
    step(*d, 0, 5);
    if (const auto left = awaitNumber(*d, 0, [](long shown) { return shown % 100 == 0; }); !left || *left % 100 != 0) return check(false, "a script clears what is kept" + shows(left));
    stop(d);
    d = desk({}, {}, 0ms, state);
    for (const int monitor : {0, 1}) {
        if (!begins(*d, monitor, scene, "P4.709")) return;
    }
    seen[0] = awaitNumber(*d, 0, is(5000), 5s);
    seen[1] = awaitNumber(*d, 1, is(25020), 5s);
    check(digits(seen[0], 1000, 100) == 5, "a value a script deleted is still gone after a restart, the one beside it not" + shows(seen[0]));
    check(digits(seen[0], 100, 10) == 0 && digits(seen[1], 100, 10) == 0, "what a script cleared for all is still gone after a restart" + shows(seen[0]) + shows(seen[1]));
    check(digits(seen[1], 1000, 100) == 25, "what one screen deletes the other keeps" + shows(seen[1]));
}

// GOAL (P4.711): what a script saves in every frame is written now and then only, and the last of it is not lost at an ordinary stop.
// WHY-THIS-SHAPE: the script counts its saves on screen. Writes are counted over the time that really passed, against twice as many as are meant to be, so a slow machine has no more of them. The folder is copied as soon as the daemon has ended: its writing thread, which ends with the real daemon, lives on in this process
//       and would save late what the stop had lost. What was counted for some seconds is unwritten by then.
// CONTROL: control_batch.sh 2026-12-27 (T85a), each restored green, Lavapipe, --phase storageOften. backend/daemon/scene_storage.cpp: flush() doing nothing (o_noflush) -> "FAIL: a value set right before an ordinary stop ..."; each change putting the write off (o_putoff) -> "FAIL: what a script saves in every frame is written while it goes on"; backend/daemon/scene_storage.h: written at each change (o_each) or each second (o_second) ->
//       "FAIL: what a script saves in every frame is written only now and then".
// COVERAGE-ASSERT: at least 60 saves, and 5 seconds, were watched.
void storageOften(const Scenes& w, const fs::path& dir) {
    const std::string scene = w.write("701", number(1, R"(
let n = 0;
export function init(value) { n = localStorage.get('n') ?? 0; return value; }
export function update() { localStorage.set('n', ++n); return bits(n); }
)"));
    const fs::path state = dir / "state", after = dir / "after";
    std::error_code ec;
    fs::create_directories(keptIn(state), ec);
    const int watch = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ec || watch < 0 || ::inotify_add_watch(watch, keptIn(state).c_str(), IN_MOVED_TO) < 0) return harnessFailure("the folder of what is saved could not be watched");
    int writes = 0;
    const auto count = [&] {
        alignas(inotify_event) char events[4096];
        for (ssize_t got; (got = ::read(watch, events, sizeof(events))) > 0;) {
            for (ssize_t at = 0; at < got; at += ssize_t(sizeof(inotify_event) + reinterpret_cast<const inotify_event*>(events + at)->len)) ++writes;
        }
        return writes;
    };
    auto d = desk({}, {}, 0ms, state);
    const auto from = Clock::now();
    if (!begins(*d, 0, scene, "P4.711")) return;
    if (!waitFor(15s, [&] { return count() > 0; })) return check(false, "what a script saves in every frame is written while it goes on");
    std::optional<long> last;
    if (!waitFor(60s, [&] { return Clock::now() - from > 5s && (last = numberOn(*d, 0)) && *last >= 60; })) {
        return notVerified("P4.711", "the script did not come to save 60 times" + shows(last));
    }
    const double watched = std::chrono::duration<double>(Clock::now() - from).count();
    const int most = 1 + int(watched / 5);
    count();
    check(writes <= most, std::format("what a script saves in every frame is written only now and then ({} writes for {} saves in {:.1f} s)", writes, *last, watched));
    stop(d);
    ::close(watch);
    fs::copy(state, after, fs::copy_options::recursive, ec);
    if (ec) return harnessFailure("what was saved could not be copied: " + ec.message());
    d = desk({}, {}, 0ms, after);
    if (!begins(*d, 0, scene, "P4.711")) return;
    const auto next = awaitNumber(*d, 0, [](long) { return true; });
    check(next && *next > *last, std::format("a value set right before an ordinary stop is there after it (the last seen is {}){}", *last, shows(next)));
}

// GOAL (P4.712, P4.651): a scene is drawn, its script running and saving, with a damaged file, one whose values make no sense, and a folder that cannot be written; at 100,000 bytes set() throws, and what was saved stays, also over a restart. With no folder at all the status says that it is forgotten.
// WHY-THIS-SHAPE: the file is one the daemon wrote, spoiled after. A file in the folder's place cannot be written into by root either. The full store is filled to its last byte first, so a limit too low is seen too, and one value more and one byte more are asked for: neither may take away what was there.
// CONTROL: control_batch.sh 2026-12-27 (T85a), each restored green, Lavapipe, --phase storageSpoiled. backend/daemon/scene_storage.cpp: valuesIn() throwing at what is no JSON (s_cut) -> "FAIL: a scene is drawn with a file cut short"; open() throwing where the folder cannot be made (s_folder) -> "... with a folder that cannot be written"; nothing saved any more after a damaged file (s_after) -> "FAIL: what is saved after it takes the place of ...";
//       files of over 64 KiB passed over (s_file) -> "FAIL: after a restart a full store has all ...". backend/daemon/we_scripts/script_library.js: a value that is no JSON throwing (s_senseless) -> "... with a file whose values make no sense"; twice as much let in (s_more) -> "FAIL: past 100,000 bytes set() throws"; the value there dropped before it throws (s_dropped) -> "FAIL: a set() that throws
//       takes nothing away ...". backend/daemon/we_scripts/script_protocol.h: one byte less (s_less) -> "FAIL: a script saves 100,000 bytes for its screen".
//       T85b: backend/daemon/wallpaper_manager_scenes.cpp statusOf() not asking the scripts (n_nowhere) -> "FAIL: with no folder at all, once a script saves the status says it is forgotten".
void storageSpoiled(const Scenes& w, const fs::path& dir) {
    // Shows what init() read, and after it what is there now.
    const std::string scene = w.write("702", number(1, R"(
let began = 0;
export function init(value) { began = localStorage.get('a') ?? 0; return value; }
export function applyUserProperties({ step }) { if (step > 0) localStorage.set('a', step); }
export function update() { return bits(10 * began + (localStorage.get('a') ?? 0)); }
)"), "", {}, kStepSetting);
    const auto is = [](long wanted) { return [wanted](long shown) { return shown == wanted; }; };
    const auto saves = [&](Desk& d, double value) {
        give(d, 0, {{"scene.step", value}});
        return awaitNumber(d, 0, [&](long shown) { return shown % 10 == long(value); });
    };
    enum class Spoiled { Cut, Senseless, Folder };
    for (const auto& [how, name] : {std::pair(Spoiled::Cut, "a file cut short"), std::pair(Spoiled::Senseless, "a file whose values make no sense"), std::pair(Spoiled::Folder, "a folder that cannot be written")}) {
        const fs::path state = dir / std::to_string(int(how));
        std::error_code ec;
        fs::create_directories(state, ec);
        if (how == Spoiled::Folder) {
            std::ofstream(keptIn(state)) << "in its place";
        } else {
            auto d = desk({}, {}, 0ms, state);
            if (!begins(*d, 0, scene, "P4.712")) return;
            if (const auto seen = saves(*d, 7); seen != 7) return check(false, "a script saves a value to be spoiled" + shows(seen));
            stop(d);
            int spoiled = 0;
            for (const auto& file : fs::directory_iterator(keptIn(state), ec)) {
                std::ifstream in(file.path());
                std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (how == Spoiled::Cut) {
                    text.resize(text.size() / 2);
                } else {
                    nlohmann::json held = nlohmann::json::parse(text, nullptr, false);
                    if (!held.is_object() || !held.contains("values") || held["values"].empty()) return harnessFailure("the file of what is saved is not as expected: " + text);
                    for (auto& value : held["values"]) value = "{{{";
                    text = held.dump();
                }
                std::ofstream(file.path(), std::ios::trunc) << text;
                ++spoiled;
            }
            if (spoiled != 1) return harnessFailure(std::format("{} files were saved, not one", spoiled));
        }
        auto d = desk({}, {}, 0ms, state);
        set(*d, 0, scene);
        const auto shown = awaitNumber(*d, 0, is(0), 30s);
        check(shown == 0, std::string("a scene is drawn with ") + name + shows(shown) + " " + statusOf(*d, 0).lastError);
        // That it goes on once a write has failed is notesTold's, in scene_wallpaper_test.
        if (shown != 0 || how == Spoiled::Folder) continue;
        const auto now = saves(*d, 4);
        stop(d);
        d = desk({}, {}, 0ms, state);
        if (!begins(*d, 0, scene, "P4.712")) return;
        const auto next = awaitNumber(*d, 0, is(44), 5s);
        check(now == 4 && next == 44, std::string("what is saved after it takes the place of ") + name + shows(now) + shows(next));
    }

    {
        const auto forgets = [](const Desk& d) {
            const MonitorStatus status = statusOf(d, 0);
            return status.scene && status.scene->choicesForgotten;
        };
        const auto d = desk();
        if (!begins(*d, 0, scene, "P4.651")) return;
        const bool before = forgets(*d);
        const auto now = saves(*d, 4);
        const bool after = waitFor(5s, [&] { return forgets(*d); });
        check(!before && now == 4 && after, std::format("with no folder at all, once a script saves the status says it is forgotten (before {}, after {}){}", before, after, shows(now)));
    }

    // What init() read, each 1 where it is whole; then 1 where the last byte was taken; then how many of two were refused, and 4 more where nothing was lost by it.
    const std::string full = w.write("703", number(1, R"(
const kBig = 99997;
let began = 0, fits = 0, refused = 0;
const whole = () => localStorage.get('a') === 1 && localStorage.get('big')?.length === kBig;
export function init(value) {
    began = 10000 * (localStorage.get('a') ?? 0) + 1000 * (localStorage.get('big')?.length === kBig) + 100 * (localStorage.get('c') ?? 0);
    return value;
}
const takes = (name, value) => { try { localStorage.set(name, value); return true; } catch { return false; } };
export function applyUserProperties({ step }) {
    if (step === 1) fits = takes('a', 1) && takes('big', 'x'.repeat(kBig)) ? 1 : 2;
    if (step === 2) refused = !takes('c', 1) + !takes('big', 'x'.repeat(kBig + 1)) + 4 * whole();
}
export function update() { return bits(began + 10 * fits + refused); }
)"), "", {}, kStepSetting);
    auto d = desk({}, {}, 0ms, dir / "full");
    if (!begins(*d, 0, full, "P4.712")) return;
    give(*d, 0, {{"scene.step", 1.0}});
    const auto filled = awaitNumber(*d, 0, [](long shown) { return shown >= 10; });
    check(filled == 10, "a script saves 100,000 bytes for its screen" + shows(filled));
    give(*d, 0, {{"scene.step", 2.0}});
    const auto more = awaitNumber(*d, 0, [](long shown) { return shown % 10 != 0; });
    check(more && *more % 10 % 4 == 2, "past 100,000 bytes set() throws" + shows(more));
    check(more && *more % 10 >= 4, "a set() that throws takes nothing away of what was saved" + shows(more));
    stop(d);
    d = desk({}, {}, 0ms, dir / "full");
    if (!begins(*d, 0, full, "P4.712")) return;
    const auto again = awaitNumber(*d, 0, is(11000), 5s);
    check(again == 11000, "after a restart a full store has all that was saved, and nothing of what was refused" + shows(again));
}

// As the daemon does it for a call of the app's "Reset to defaults".
void forget(Desk& d, int monitor, const std::string& scene) {
    std::vector<int> redraw;
    d.manager.forgetSceneData(scene, kScreens[monitor], redraw);
    for (const int id : redraw) d.worker.post(id);
}

// How often a number that only grows fell back on a screen, and what it came to.
struct Falls {
    int times = 0;
    long last = -1;
    bool early = false;  // it fell to more than was possible since
    Clock::time_point at{};
};
// Looks at screens 0 and 1 until `enough`.
using Reading = std::function<std::optional<long>(const Picture&)>;
void watchFalls(Desk& d, const Reading& reading, std::array<Falls, 2>& seen, Clock::time_point since, Millis limit, const std::function<bool()>& enough) {
    waitFor(limit, [&] {
        for (const int monitor : {0, 1}) {
            const auto shown = picture(d, monitor);
            const auto now = shown ? reading(*shown) : std::nullopt;
            if (!now) continue;
            Falls& one = seen[std::size_t(monitor)];
            if (*now < one.last) {
                ++one.times;
                one.at = Clock::now();
                one.early = one.early || double(*now) / 10 > std::chrono::duration<double>(one.at - since).count();
            }
            one.last = *now;
        }
        return enough();
    });
}
// A square whose red grows with the scene's clock, full at 10 s, in a corner; and that clock in tenths of a second, never too much.
constexpr const char* kClockSquare = R"(,{"id": 2, "image": "models/clock.json", "origin": "95 45 0", "size": "8 8"})";
we_item::Files clockFiles() {
    we_item::Files files = {{"shaders/clock.vert", we_item::kVertex}, {"shaders/clock.frag", we_item::kClock}};
    we_item::addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
    return files;
}
std::optional<long> clockIn(const Picture& seen) { return long(std::max(0, seen.at(95, 45).r - 1) / 2.55); }

// GOAL (P4.714, P4.715): after a Reset for one screen, that screen's own value and the one for all are gone, the other screen's own is kept, in the running scenes and after a restart; nothing comes back: not by a script that knew the value and goes on saving it, nor with an Apply or a stop at once after it. The scene starts over from its beginning on both screens, once;
//       one that saves nothing goes on.
// WHY-THIS-SHAPE: the scripts save what init() read in every frame, a little different each time, as the same again is no change, and take 30 ms over it, or no answer would be under way as the scene ends (r_late was green without that); a daemon that takes that after the Reset has it back at the next start, so each is looked at there too. The clock is read off the picture, as engine.runtime begins anew with the scripts wherever the picture is. It cannot show more than the time since the Reset if it began anew, which holds on a slow machine as well; the wait for
//       1.5 s before makes going on show more. One built again and again falls back again, or never comes to a second. The scene that saves nothing counts its script's runs, as its clock would go on over a rebuild.
// CONTROL: control_batch.sh 2026-12-27 (T85b), each restored green, Lavapipe, --phase storageReset. backend/daemon/scene_storage.cpp forget(): only the value for all (r_own) or only the screen's own (r_common) -> "FAIL: after a Reset that screen's own value and the one for all are gone"; SCR-1's too (r_other) -> "... the other screen has its own still"; the files left (r_files) ->
//       "FAIL: after a Reset, and a restart, that screen's own ..."; the old file read again for a moment (r_apply) -> "FAIL: after a Reset and an Apply at once that screen's own ..."; the old store given out again (r_again) -> "FAIL: after a Reset it starts over once and then goes on"; a retired store taking values and saving them, there and in backend/daemon/we_scripts/script_store.cpp
//       (r_late) -> "FAIL: after a Reset and a stop at once, and a restart, that screen's own ...". backend/daemon/we_scripts/script_store.h: the other screen's scene not asked about (r_there), and backend/daemon/wallpaper_manager_scenes.cpp: going on where it was (r_place) -> "FAIL: ... starts over from its beginning on every screen"; there, every scene counted as saving (r_nothing) ->
//       "FAIL: after a Reset a scene that saves nothing goes on and is not built again".
void storageReset(const Scenes& w, const fs::path& dir) {
    const std::string scene = w.write("704", number(1, R"(
let hadOwn = 0, hadAll = 0, runs = 0;
const all = localStorage.LOCATION_GLOBAL;
const own = () => (localStorage.get('a') ?? 0) % 4, common = () => (localStorage.get('g', all) ?? 0) % 4;
export function init(value) { hadOwn = own(); hadAll = common(); return value; }
export function applyUserProperties({ step }) {
    if (step === 1 || step === 2) localStorage.set('a', step);
    if (step === 3) localStorage.set('g', 3, all);
}
export function update() {
    // So long that an answer is under way at nearly any moment, and waited for as the scene ends; not so long that it is stopped.
    for (const until = Date.now() + 30; hadAll && Date.now() < until;);
    const turn = 4 * (++runs % 2);
    if (hadOwn) localStorage.set('a', hadOwn + turn);
    if (hadAll) localStorage.set('g', hadAll + turn, all);
    return bits(1000 * hadOwn + 100 * hadAll + 10 * own() + common());
}
)", 35) + kClockSquare, "", clockFiles(), kStepSetting);
    const auto shown = [](Desk& d, int monitor, long wanted, Millis limit = 10s) {
        std::optional<long> seen;
        waitFor(limit, [&] {
            const auto now = picture(d, monitor);
            return (seen = now ? read(*now, 35) : std::nullopt) == wanted;
        });
        return seen;
    };
    const auto runs = [&](Desk& d) { return begins(d, 0, scene, "P4.714, P4.715") && begins(d, 1, scene, "P4.714, P4.715"); };
    std::error_code ec;
    auto d = desk({}, {}, 0ms, dir / "seed");
    if (!runs(*d)) return;
    give(*d, 0, {{"scene.step", 1.0}});
    give(*d, 1, {{"scene.step", 2.0}});
    if (shown(*d, 0, 10) != 10 || shown(*d, 1, 20) != 20) return check(false, "two screens save what a Reset is to forget");
    give(*d, 0, {{"scene.step", 3.0}});
    if (shown(*d, 0, 13) != 13 || shown(*d, 1, 23) != 23) return check(false, "a screen saves for all what a Reset is to forget");
    stop(d);

    enum class Then { Nothing, Apply, Stop };
    for (const auto& [then, name] : {std::pair(Then::Nothing, "a Reset"), std::pair(Then::Apply, "a Reset and an Apply at once"), std::pair(Then::Stop, "a Reset and a stop at once")}) {
        const std::string after = std::string("after ") + name;
        const fs::path state = dir / std::to_string(int(then)), copy = state.string() + "-ended";
        fs::copy(dir / "seed", state, fs::copy_options::recursive, ec);
        if (ec) return harnessFailure("what was saved could not be copied: " + ec.message());
        const auto look = [&](const std::string& when) {
            const auto first = shown(*d, 0, 0), other = shown(*d, 1, 2020);
            check(first == 0 && other && *other / 100 % 10 == 0 && *other % 10 == 0, when + " that screen's own value and the one for all are gone" + shows(first) + shows(other));
            check(other && *other / 1000 == 2 && *other / 10 % 10 == 2, when + " the other screen has its own still" + shows(other));
        };
        d = desk({}, {}, 0ms, state);
        if (!runs(*d)) return;
        std::array<Falls, 2> clocks;
        const auto had = shown(*d, 0, 1313), otherHad = shown(*d, 1, 2323);
        if (had != 1313 || otherHad != 2323) return check(false, "what was saved is there before a Reset" + shows(had) + shows(otherHad));
        // So long that going on from there is told from a new beginning.
        watchFalls(*d, clockIn, clocks, Clock::now(), 20s, [&] { return clocks[0].last >= 15 && clocks[1].last >= 15; });
        if (std::ranges::any_of(clocks, [](const Falls& one) { return one.last < 15; })) return harnessFailure("the scene's clock did not come to 1.5 s");
        clocks[0].times = clocks[1].times = 0;

        const auto asked = Clock::now();
        forget(*d, 0, scene);
        if (then == Then::Apply) set(*d, 0, scene);
        if (then == Then::Nothing) {
            watchFalls(*d, clockIn, clocks, asked, 15s, [&] { return std::ranges::all_of(clocks, [](const Falls& one) { return one.times > 0 && Clock::now() - one.at > 1500ms && one.last >= 10; }); });
            const std::string how = std::format(" (its clock fell back {} and {} times, and is at {} and {} tenths)", clocks[0].times, clocks[1].times, clocks[0].last, clocks[1].last);
            check(std::ranges::all_of(clocks, [](const Falls& one) { return one.times > 0 && !one.early; }), "after a Reset a scene that saves something starts over from its beginning on every screen" + how);
            check(std::ranges::all_of(clocks, [](const Falls& one) { return one.times <= 1 && one.last >= 10; }), "after a Reset it starts over once and then goes on" + how);
        }
        if (then != Then::Stop) look(after);
        stop(d);
        // At once, as storageOften does.
        fs::copy(state, copy, fs::copy_options::recursive, ec);
        if (ec) return harnessFailure("what was left could not be copied: " + ec.message());
        d = desk({}, {}, 0ms, copy);
        if (!runs(*d)) return;
        look(after + ", and a restart,");
        stop(d);
    }

    const std::string plays = w.write("705", number(1, kCountScript, 35) + kClockSquare, "", clockFiles());
    const Reading runsIn = [](const Picture& seen) { return read(seen, 35); };
    d = desk({}, {}, 0ms, dir / "plays");
    for (const int monitor : {0, 1}) {
        if (!begins(*d, monitor, plays, "P4.715")) return;
    }
    std::array<Falls, 2> builds, clocks;
    const auto began = Clock::now();
    watchFalls(*d, clockIn, clocks, began, 20s, [&] { return clocks[0].last >= 15 && clocks[1].last >= 15; });
    watchFalls(*d, runsIn, builds, began, 10s, [&] { return builds[0].last > 0 && builds[1].last > 0; });
    if (clocks[0].last < 15 || clocks[1].last < 15 || builds[0].last <= 0 || builds[1].last <= 0) return harnessFailure("the scene that saves nothing did not run for 1.5 s");
    builds[0].times = builds[1].times = 0;
    const long from = builds[0].last;
    forget(*d, 0, plays);
    const auto asked = Clock::now();
    watchFalls(*d, runsIn, builds, asked, 15s, [&] { return Clock::now() - asked > 1500ms && builds[0].last > from + 5; });
    check(builds[0].times == 0 && builds[1].times == 0 && builds[0].last > from + 5,
          std::format("after a Reset a scene that saves nothing goes on and is not built again (its scripts ran {} times before, {} now, and began anew {} and {} times)", from, builds[0].last, builds[0].times, builds[1].times));
}

// GOAL (P4.716): a scene whose file was missing is drawn on each of its screens once the file is back and it was Reset; one that goes on failing is tried once for each Reset.
// WHY-THIS-SHAPE: a try is seen by the file being opened. A Reset may have it opened as often as setting the scene on both screens would, which is a little more than one try of each: a second one at once would pass, one after another would not. One screen had drawn the scene before its file was spoiled, the other never did: they are asked for in different places of the code. The file is damaged, not missing, while tries are counted: one that is not there cannot be seen opened.
// CONTROL: control_batch.sh 2026-12-27 (T85b), each restored green, Lavapipe, --phase storageFailed. backend/daemon/wallpaper_manager.cpp forgetSceneData(): asking for no failed screen (f_never) -> "FAIL: a Reset has a scene that failed tried again", or for the named one alone (f_named) -> "FAIL: a scene whose file was missing and is back is drawn after a Reset, on each of its screens";
//       backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked() asking for one with no picture too (f_loop) -> "FAIL: one that goes on failing is tried once for each Reset".
void storageFailed(const Scenes& w, const fs::path& state) {
    const std::string scene = w.write("706", number(1, "export function update() { return bits(1 + (localStorage.get('a') ?? 0)); }"));
    if (scene.empty()) return;
    const fs::path file = fs::path(scene) / "scene.pkg", whole = fs::path(scene) / "whole";
    std::error_code ec;
    fs::copy_file(file, whole, ec);
    const int watch = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ec || watch < 0 || ::inotify_add_watch(watch, scene.c_str(), IN_OPEN) < 0) return harnessFailure("the scene's file could not be watched");
    int opens = 0;
    const auto opened = [&] {
        alignas(inotify_event) char events[4096];
        for (ssize_t got; (got = ::read(watch, events, sizeof(events))) > 0;) {
            for (ssize_t at = 0; at < got;) {
                const auto* one = reinterpret_cast<const inotify_event*>(events + at);
                opens += one->len > 0 && std::string_view(one->name) == "scene.pkg" ? 1 : 0;
                at += ssize_t(sizeof(inotify_event) + one->len);
            }
        }
        return opens;
    };
    const auto d = desk({}, {}, 0ms, state);
    if (!begins(*d, 0, scene, "P4.716")) return;
    fs::resize_file(file, 64, ec);
    if (ec) return harnessFailure("the scene's file could not be cut short");
    opened();
    const int first = opens;
    set(*d, 1, scene);
    const auto failed = [&](int monitor) {
        const MonitorStatus status = statusOf(*d, monitor);
        return !status.renderOutstanding && !status.hasFrame && !status.lastError.empty();
    };
    if (!waitFor(15s, [&] { return failed(1); })) return harnessFailure("the damaged scene did not fail");
    const int most = 2 * (opened() - first);
    // The first one takes the picture of the screen that still had one.
    for (const int nth : {1, 2, 3}) {
        d->settle();
        const int before = opened();
        forget(*d, 0, scene);
        const bool tried = waitFor(15s, [&] { return opened() > before && failed(0) && failed(1); }) && d->settle();
        const int then = opened();
        std::this_thread::sleep_for(1s);
        const int later = opened();
        check(tried, std::format("a Reset has a scene that failed tried again (Reset {}; the file was opened {} times)", nth, then - before));
        check(then - before <= most && later == then && failed(0) && failed(1),
              std::format("one that goes on failing is tried once for each Reset (Reset {}; the file was opened {} times, no more than {} are allowed, and {} times in the second after)", nth, then - before, most, later - then));
        if (!tried) break;
    }
    fs::remove(file, ec);
    forget(*d, 0, scene);
    if (!waitFor(15s, [&] { return failed(0) && failed(1); })) return harnessFailure("the scene with no file did not fail");
    fs::rename(whole, file, ec);
    if (ec) return harnessFailure("the scene's file could not be put back");
    d->settle();
    if (!failed(0) || !failed(1)) return notVerified("P4.716", "the scene was drawn before the Reset");
    forget(*d, 0, scene);
    const auto one = awaitNumber(*d, 0, [](long shown) { return shown == 1; }, 15s), other = awaitNumber(*d, 1, [](long shown) { return shown == 1; }, 15s);
    check(one == 1 && other == 1, "a scene whose file was missing and is back is drawn after a Reset, on each of its screens" + shows(one) + shows(other));
    ::close(watch);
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
        if (phaseSelected("puppetBones")) guardedPhase("puppetBones", [&] { puppetBones(w); });
        if (phaseSelected("puppetPressed")) guardedPhase("puppetPressed", [&] { puppetPressed(w); });
        if (phaseSelected("failedStop")) guardedPhase("failedStop", [&] { failedStop(w); });
        if (phaseSelected("memoryBack")) guardedPhase("memoryBack", [&] { memoryBack(w); });
        if (phaseSelected("pointerMoves")) guardedPhase("pointerMoves", [&] { pointerMoves(w); });
        if (phaseSelected("pointerRests")) guardedPhase("pointerRests", [&] { pointerRests(w); });
        if (phaseSelected("pointerClicks")) guardedPhase("pointerClicks", [&] { pointerClicks(w); });
        if (phaseSelected("textClicks")) guardedPhase("textClicks", [&] { textClicks(w); });
        if (phaseSelected("cutClicks")) guardedPhase("cutClicks", [&] { cutClicks(w); });
        if (phaseSelected("pointerPaused")) guardedPhase("pointerPaused", [&] { pointerPaused(w); });
        if (phaseSelected("clickOnly")) guardedPhase("clickOnly", [&] { clickOnly(w); });
        if (phaseSelected("pointerRule")) guardedPhase("pointerRule", [&] { pointerRule(w); });
        if (phaseSelected("pausedWaiting")) guardedPhase("pausedWaiting", [&] { pausedWaiting(w); });
        if (phaseSelected("particleMembers")) guardedPhase("particleMembers", [&] { particleMembers(w); });
        if (phaseSelected("particleLimit")) guardedPhase("particleLimit", [&] { particleLimit(w); });
        if (phaseSelected("pointerShares")) guardedPhase("pointerShares", [&] { pointerShares(w); });
        if (phaseSelected("clickWaits")) guardedPhase("clickWaits", [&] { clickWaits(w); });
        if (phaseSelected("restsAtRebuild")) guardedPhase("restsAtRebuild", [&] { restsAtRebuild(w); });
        if (phaseSelected("pointerTrail")) guardedPhase("pointerTrail", [&] { pointerTrail(w); });
        if (phaseSelected("storageKept")) guardedPhase("storageKept", [&] { storageKept(w, scratch.path() / "storage-kept"); });
        if (phaseSelected("storageOften")) guardedPhase("storageOften", [&] { storageOften(w, scratch.path() / "storage-often"); });
        if (phaseSelected("storageSpoiled")) guardedPhase("storageSpoiled", [&] { storageSpoiled(w, scratch.path() / "storage-spoiled"); });
        if (phaseSelected("storageReset")) guardedPhase("storageReset", [&] { storageReset(w, scratch.path() / "storage-reset"); });
        if (phaseSelected("storageFailed")) guardedPhase("storageFailed", [&] { storageFailed(w, scratch.path() / "storage-failed"); });
        // Last, as it changes the language of this process.
        if (phaseSelected("language")) guardedPhase("language", [&] { language(w, scratch.path() / "locale"); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in scene_scripts_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
