// SPDX-License-Identifier: GPL-2.0-or-later

// Scenes with scripts on screen (goals P4.459 to P4.466), judged by the pictures handed to the desktop.
//
// In process, as texture_change_test: the manager and its worker, with the real script program. A number a script has is
// read from the words it writes: 17 characters of block_font.h, a full square for a 1 and a lower half for a 0.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "tests/block_font.h"
#include "tests/client/scratch_dir.h"
#include "tests/other_app_rig.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <nlohmann/json.hpp>

#include <algorithm>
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
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <locale.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
using scene_rig::Pixel;
using wallpaperx::MonitorStatus;
using wallpaperx::WallpaperManager;
using wallpaperx::WallpaperProperties;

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
// Words in a row from the left edge on. As its author wrote it, the layer has a 1 in every place.
std::string number(int id, const std::string& script) {
    return std::format(R"({{"id": {}, "text": {}, "font": "fonts/block.ttf", "pointsize": 1.2, "origin": "5 25 0", "horizontalalign": "left",
                           "verticalalign": "center", "color": "1 1 1"}})",
                       id, scripted(kBitsFunction + script, quoted(std::string(kBits, 'A'))));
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
    std::string write(const std::string& id, const std::string& objects) const {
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
        constexpr const char* kProject = R"({"type": "scene", "file": "scene.json", "title": "Scripts", "general": {"properties": {
            "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1}}}})";
        if (library.addItem(id, kProject, files, we_item::sceneJson(objects))) return library.item(id).string();
        harnessFailure("the scene " + id + " could not be written");
        return {};
    }

    we_item::Library library;
    bool ok = false;
};

std::unique_ptr<Desk> desk(const fs::path& pictures = {}) {
    WallpaperManager::Config c = config();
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

// The number number() wrote; nothing where its 17 characters are not all there.
std::optional<long> read(const Picture& seen) {
    long out = 0;
    for (int i = 0; i < kBits; ++i) {
        const double x = 7.5 + 5 * i;
        if (seen.at(x, 23.5).r < 200) return std::nullopt;
        out = out * 2 + (seen.at(x, 26.5).r > 200 ? 1 : 0);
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
        // Last, as it changes the language of this process.
        if (phaseSelected("language")) guardedPhase("language", [&] { language(w, scratch.path() / "locale"); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in scene_scripts_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
