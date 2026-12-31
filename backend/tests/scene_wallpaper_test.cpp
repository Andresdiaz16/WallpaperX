// SPDX-License-Identifier: GPL-3.0-or-later

// A Wallpaper Engine scene as a wallpaper type, system level: the real daemon, spawned, on the
// private bus ctest gives this entry, given item folders in a synthetic Steam library
// (we_item_fixture.h) and, in the real-items mode, the user's own under WALLPAPERX_TEST_STEAMAPPS,
// read in place.
//
// A CONTROL line that says "none run" marks checks not yet seen failing: the coder's proof that the
// change works, not graded coverage.

#include "daemon/dbus_service.h"
#include "daemon/http_server.h"
#include "daemon/ring_depth.h"
#include "support/decoder_message_id.h"
#include "support/test_image.h"
#include "tests/block_font.h"
#include "tests/client/daemon_client.h"
#include "tests/client/http_probe.h"
#include "tests/client/scratch_dir.h"
#include "tests/gif_file.h"
#include "tests/name_watcher.h"
#include "tests/scene_rig.h"
#include "tests/served_pixels.h"
#include "tests/spawned_daemon.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include "frame_rate_setting.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/inotify.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using wallpaperx::DbusService;
using wallpaperx::testing::check;
using wallpaperx::testing::Frame;
using wallpaperx::testing::FrameReadyLog;
using wallpaperx::testing::getStatus;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::NameWatcher;
using wallpaperx::testing::SpawnedDaemon;
using wallpaperx::testing::StatusReply;
using wallpaperx::testing::WireProperties;
namespace we_item = wallpaperx::testing::we_item;
using namespace wallpaperx::testing::scene_rig;

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kTintProject = R"({"type": "scene", "file": "scene.json", "title": "Tint",
  "general": {"properties": {
    "tint": {"type": "color", "text": "Tint", "value": "1 0 0", "order": 1},
    "mode": {"type": "combo", "text": "Mode", "value": "a", "order": 2,
             "options": [{"label": "A", "value": "a"}, {"label": "B", "value": "b"}, {"label": "C", "value": "#AABBCC"}]},
    "caption": {"type": "textinput", "text": "Caption", "value": "hello", "order": 3},
    "speed": {"type": "slider", "text": "Speed", "value": 1, "min": 0, "max": 10, "order": 4},
    "extra": {"type": "bool", "text": "Extra", "value": false, "order": 5}}}})";
constexpr const char* kClockProject = R"({"type": "scene", "file": "scene.json", "title": "Clock"})";
// Moves, and has settings: a white square over the clock while `extra` is set.
constexpr const char* kKeptProject = R"({"type": "scene", "file": "scene.json", "title": "Kept",
  "general": {"properties": {
    "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1},
    "caption": {"type": "textinput", "text": "Caption", "value": "hello", "order": 2}}}})";

constexpr const char* kTintItem = "1001";
constexpr const char* kClockItem = "1002";
constexpr const char* kNoPackageItem = "1003";
constexpr const char* kKeptItem = "1004";
constexpr const char* kTrailItem = "1005";
constexpr const char* kLargeItem = "1006";
// As kKeptItem, with a picture a lower texture resolution makes smaller.
constexpr const char* kPictureItem = "1007";
constexpr const char* kNotesItem = "1008";
constexpr const char* kFrameItem = "1009";
constexpr const char* kSavesItem = "1010";
constexpr int kMovingItems = 9;
std::string movingItem(int i) { return std::to_string(2001 + i); }

// The library every synthetic phase uses: the tinted layer's shader is the install's, so drawing
// it at all shows the assets folder was found from the item's place.
std::optional<we_item::Library> makeLibrary(const fs::path& root) {
    const we_item::Library library(root);
    we_item::Files tint = {{"shaders/plain.vert", we_item::kVertex},
                           {"shaders/plain.frag", we_item::kPlain},
                           {"materials/white.tex", we_item::texture({255, 255, 255, 255})},
                           {"materials/yellow.tex", we_item::texture({255, 255, 0, 255})},
                           {"materials/magenta.tex", we_item::texture({255, 0, 255, 255})},
                           {"materials/cyan.tex", we_item::texture({0, 255, 255, 255})}};
    we_item::addLayerKind(tint, "tinted",
                          R"("shader": "tinted", "textures": ["white"], "constantshadervalues": {"tint": {"user": "tint", "value": "0 0 1"}})");
    we_item::addLayerKind(tint, "yellow", R"("shader": "plain", "blending": "translucent", "textures": ["yellow"])");
    we_item::addLayerKind(tint, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
    we_item::addLayerKind(tint, "magenta", R"("shader": "plain", "blending": "translucent", "textures": ["magenta"])");
    we_item::addLayerKind(tint, "cyan", R"("shader": "plain", "blending": "translucent", "textures": ["cyan"])");
    we_item::Files kept = {{"shaders/clock.vert", we_item::kVertex},
                           {"shaders/clock.frag", we_item::kClock},
                           {"shaders/plain.vert", we_item::kVertex},
                           {"shaders/plain.frag", we_item::kPlain},
                           {"materials/white.tex", we_item::texture({255, 255, 255, 255})}};
    we_item::addLayerKind(kept, "clock", R"("shader": "clock", "blending": "normal")");
    we_item::addLayerKind(kept, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
    const bool written =
        library.addAsset("shaders/tinted.vert", we_item::kVertex) && library.addAsset("shaders/tinted.frag", we_item::kTinted) &&
        library.addItem(kTintItem, kTintProject, tint,
                        we_item::sceneJson(R"({"id": 1, "image": "models/tinted.json", "origin": "50 25 0", "size": "100 50"},
                                              {"id": 2, "image": "models/yellow.json", "origin": "50 25 0", "size": "20 20",
                                               "visible": {"user": {"name": "mode", "condition": "b"}, "value": false}},
                                              {"id": 3, "image": "models/white.json", "origin": "50 25 0", "size": "10 10",
                                               "visible": {"user": "extra", "value": false}},
                                              {"id": 4, "image": "models/white.json", "origin": "50 25 0", "size": "20 20",
                                               "visible": {"user": {"name": "mode", "condition": "#AABBCC"}, "value": false}},
                                              {"id": 5, "image": "models/magenta.json", "origin": "50 25 0", "size": "20 20",
                                               "visible": {"user": {"name": "speed", "condition": "3"}, "value": false}},
                                              {"id": 6, "image": "models/cyan.json", "origin": "50 25 0", "size": "20 20",
                                               "visible": {"user": {"name": "caption", "condition": "show"}, "value": false}})")) &&
        library.addItem(kKeptItem, kKeptProject, kept,
                        we_item::sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50"},
                                              {"id": 2, "image": "models/white.json", "origin": "50 25 0", "size": "10 10",
                                               "visible": {"user": "extra", "value": false}})")) &&
        we_item::addClockItem(library, kClockItem) && we_item::writeFile(library.item(kNoPackageItem) / "project.json", kClockProject);
    // The clock layer passed through a target its effect keeps ("unique"): a scene of kept canvases,
    // whose picture still reads the scene's clock.
    we_item::Files trail = {{"shaders/clock.vert", we_item::kVertex},
                            {"shaders/clock.frag", we_item::kClock},
                            {"shaders/effects/keep.vert", we_item::kVertex},
                            {"shaders/effects/keep.frag", we_item::kPlain},
                            {"materials/effects/keep.json", R"({"passes": [{"shader": "effects/keep", "blending": "normal"}]})"},
                            {"effects/keep/effect.json",
                             R"({"passes": [{"material": "materials/effects/keep.json", "target": "_rt_Keep",
                                             "bind": [{"name": "previous", "index": 0}]},
                                            {"material": "materials/effects/keep.json", "bind": [{"name": "_rt_Keep", "index": 0}]}],
                                 "fbos": [{"name": "_rt_Keep", "unique": true}]})"}};
    we_item::addLayerKind(trail, "clock", R"("shader": "clock", "blending": "normal")");
    const bool trailWritten =
        library.addAsset("shaders/genericimage2.vert", we_item::kVertex) && library.addAsset("shaders/genericimage2.frag", we_item::kPlain) &&
        library.addItem(kTrailItem, R"({"type": "scene", "file": "scene.json", "title": "Trail"})", trail,
                        we_item::sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50",
                                              "effects": [{"file": "effects/keep/effect.json"}]})"));
    // The clock layer again, of 16000 x 8000 units under an effect: its two canvases take next to nothing on
    // the tests' small screens and 976.6 MiB to cover one of 8000 x 8000, past the limit of any card.
    we_item::Files large = {{"shaders/clock.vert", we_item::kVertex},
                            {"shaders/clock.frag", we_item::kClock},
                            {"shaders/plain.vert", we_item::kVertex},
                            {"shaders/plain.frag", we_item::kPlain},
                            {"materials/white.tex", we_item::texture({255, 255, 255, 255})},
                            {"shaders/effects/pass.vert", we_item::kVertex},
                            {"shaders/effects/pass.frag", we_item::kPlain},
                            {"materials/effects/pass.json", R"({"passes": [{"shader": "effects/pass", "blending": "normal"}]})"},
                            {"effects/pass/effect.json", R"({"passes": [{"material": "materials/effects/pass.json"}]})"}};
    we_item::addLayerKind(large, "clock", R"("shader": "clock", "blending": "normal")");
    we_item::addLayerKind(large, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
    const bool largeWritten =
        library.addItem(kLargeItem, kKeptProject, large,
                        we_item::sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "16000 8000",
                                               "scale": "0.00625 0.00625 1", "effects": [{"file": "effects/pass/effect.json"}]},
                                              {"id": 2, "image": "models/white.json", "origin": "50 25 0", "size": "10 10",
                                               "visible": {"user": "extra", "value": false}})"));
    we_item::Files pictured = kept;
    pictured.emplace_back("materials/large.tex", we_item::texture({255, 255, 255, 255}, 300));
    we_item::addLayerKind(pictured, "large", R"("shader": "plain", "blending": "translucent", "textures": ["large"])");
    const bool pictureWritten =
        library.addItem(kPictureItem, kKeptProject, pictured,
                        we_item::sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50"},
                                              {"id": 2, "image": "models/white.json", "origin": "50 25 0", "size": "10 10",
                                               "visible": {"user": "extra", "value": false}},
                                              {"id": 3, "image": "models/large.json", "origin": "90 25 0", "size": "10 10"})"));
    // Nine moving items of their own folders: nine scenes no two screens can share.
    bool moving = trailWritten && largeWritten && pictureWritten;
    for (int i = 0; i < kMovingItems; ++i) moving = moving && we_item::addClockItem(library, movingItem(i));
    if (!written || !moving) {
        harnessFailure("could not write the synthetic Steam library under " + root.string());
        return std::nullopt;
    }
    return library;
}

// The daemon's processor time so far, in clock ticks, and its resident memory now and at its peak.
struct Usage {
    long ticks = 0;
    long rssKb = 0;
    long peakKb = 0;
};

Usage usageOf(pid_t pid) {
    Usage usage;
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    const std::string text((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    std::istringstream fields(text.substr(text.rfind(')') + 1));
    std::string skip;
    long utime = 0, stime = 0;
    for (int i = 0; i < 11; ++i) fields >> skip;
    fields >> utime >> stime;
    usage.ticks = utime + stime;
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    for (std::string line; std::getline(status, line);) {
        if (line.rfind("VmRSS:", 0) == 0) usage.rssKb = std::atol(line.c_str() + 6);
        if (line.rfind("VmHWM:", 0) == 0) usage.peakKb = std::atol(line.c_str() + 6);
    }
    return usage;
}

// One "scene given back" line of the daemon's log: whose scene, why, and how long after its last
// draw (nothing for "never drawn").
struct GivenBack {
    std::string monitors;
    std::string reason;
    std::optional<double> after;
};

std::vector<GivenBack> givenBack(const std::string& output) {
    static const std::regex line(
        R"(monitor ([0-9,]+) scene given back: ([a-z ]+), (never drawn|([0-9]+\.[0-9]{3}) s after its last draw), item )");
    std::vector<GivenBack> found;
    for (std::sregex_iterator it(output.begin(), output.end(), line), end; it != end; ++it) {
        GivenBack entry{(*it)[1].str(), (*it)[2].str(), std::nullopt};
        if ((*it)[4].matched) entry.after = std::stod((*it)[4].str());
        found.push_back(std::move(entry));
    }
    return found;
}

std::vector<GivenBack> givenBack(const std::string& output, const std::string& reason) {
    std::vector<GivenBack> found = givenBack(output);
    std::erase_if(found, [&](const GivenBack& entry) { return entry.reason != reason; });
    return found;
}

void printGivenBack(const std::string& output) {
    for (const GivenBack& entry : givenBack(output)) {
        std::fprintf(stderr, "  given back: monitor %s, %s, %s\n", entry.monitors.c_str(), entry.reason.c_str(),
                     entry.after ? (std::to_string(*entry.after) + " s after its last draw").c_str() : "never drawn");
    }
}

constexpr const char* kBuiltLine = "scene built in";
constexpr const char* kInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";
const Pixel kRed{255, 0, 0}, kGreen{0, 255, 0}, kYellow{255, 255, 0};

// Gives `item` to `monitors` one right after another, none of which has shown a picture yet: each is asked for before
// the first has one, so before the scene's clock has left 0, and all of them then share one build. False, a harness
// fault, where this host was too slow to ask in time.
bool applyTogether(Rig& rig, const std::string& item, const std::vector<int>& monitors) {
    for (const int monitor : monitors) wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, monitor, {});
    if (!rig.wallpaper(monitors.front()).value("has_frame", false)) return true;
    harnessFailure("the first screen had its picture before the scene was asked for on the last; too slow a run to grade");
    return false;
}

// The scene's clock on `monitor`, for a scene painting it (red = seconds * 25.5, full at 10 s): read left of the middle,
// where kKeptItem shows its square. Nothing where its frame cannot be read.
std::optional<int> clockOn(Rig& rig, int monitor) {
    const std::optional<Rig::Served> frame = rig.served(monitor, "a scene's clock");
    if (!frame || frame->bgra.empty()) return std::nullopt;
    return frame->bgra[(std::size_t(frame->height / 2) * frame->width + frame->width / 8) * 4 + 2];
}
std::string clockText(const std::optional<int>& clock) { return clock ? std::to_string(*clock) : "unreadable"; }

// Collects the first `n` screens for `span`.
void playFor(Rig& rig, int n, std::chrono::milliseconds span) {
    for (const auto until = Clock::now() + span; Clock::now() < until; std::this_thread::sleep_for(10ms)) rig.watch(n);
}

// Whether the clock of `monitor` came to under half of `before`, the first `n` screens collected: one that plays on
// never does, so only a scene started over ends the wait early.
bool startedOver(Rig& rig, int n, int monitor, int before) {
    for (const auto until = Clock::now() + 15s; Clock::now() < until; std::this_thread::sleep_for(10ms)) {
        rig.watch(n);
        if (const auto now = clockOn(rig, monitor); now && *now < before / 2) return true;
    }
    return false;
}

// GOAL: a scene item set through SetWallpaperWithProperties is drawn from its folder with its own
//       setting values, the install's files found from where the item is; SetWallpaperProperties
//       changes a colour, a choice and back on the next frame with nothing rebuilt; a value of the
//       wrong kind leaves the item's own; an item setting named like a daemon key does not collide
//       with it; GetStatus and /config carry the scene's status; and a scene nothing moves in is
//       drawn once and not again. Text is taken only under scene.* keys, 64 bytes a value and 2048
//       a wallpaper, the limit itself accepted (P4.174-P4.180, P4.190).
// WHY-THIS-SHAPE: the spawned daemon and its served frames, since the property mapping, the pass
//       and the session are only joined there. "Nothing rebuilt" is the count of the daemon's own
//       "scene built" lines, not a timing; a frame alone cannot tell an applied value from a rebuild.
// CONTROL: each seen red through control_batch.sh, phase settings, and green restored:
//       backend/daemon/wallpaper_manager_scenes.cpp without `session.renderer->apply(wanted)` -> "a
//       colour setting changed ..."; its single-member branch made `if (false)` -> "... build the
//       scene once"; drawSceneLocked() recording `at` as the next change -> "a scene nothing moves in
//       is not drawn again"; toJson(SceneStatus) always saying it moves (T60b, 2026-12-16,
//       NVIDIA) -> "GetStatus carries ...";
//       shared/we_project.cpp settingValue()'s Bool case returning nothing (re-run 2026-12-09, T33b,
//       NVIDIA) -> "a checkbox setting ..."; backend/daemon/wallpaper_properties.cpp: the 64 and 2048 comparisons moved one
//       up and one down -> the four limit lines, `key.ends_with(kSpeed)` -> "an item setting named
//       like a daemon key is accepted"; text allowed under any key there AND in
//       backend/daemon/dbus_service.cpp's reading of the call (either alone refuses it, and that
//       break alone was not red) -> "text under a key ...". The size, /config, wrong-kind, slider
//       and text checks and upper-case hex have blocks of their own below.
//       With pictures left uncompressed (T52d), the single-member branch again -> "... build the scene once".
void settings(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const std::string item = library.item(kTintItem).string();
    screen(rig, 0, "SCN-A", 200, 100);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    check(rig.awaitFrame(0, 0), "a scene item set as a wallpaper produces a frame");
    uint32_t width = 0, height = 0;
    checkPixel(rig.centre(0, &width, &height), kRed, "the scene is drawn with the item's own setting values");
    // GOAL: the scene's frame has the size the screen reported, not the daemon's default.
    // WHY-THIS-SHAPE: the size from GetFrame's reply, taken before the pixel read so it is graded
    //       even where the pixels cannot be mapped; 200x100 is not the configured default size.
    // CONTROL: seen red through control_batch.sh, phase settings, and green restored:
    //       backend/daemon/wallpaper_manager.cpp targetSizeLocked() ignoring the reported size ->
    //       this line. The break is in the sizing every wallpaper type shares; no scene-only site sizes.
    check(width == 200 && height == 100, "the scene is drawn at the size its screen reported");

    nlohmann::json entry = rig.wallpaper(0);
    const nlohmann::json scene = entry.contains("scene") && entry["scene"].is_object() ? entry["scene"] : nlohmann::json::object();
    check(entry.value("type", "") == "scene" && scene.value("moving", true) == false &&
              scene.value("partly_supported", "x").empty(),
          "GetStatus carries a still, fully drawn scene's status");
    {
        // GOAL: /config carries the scene status GetStatus does (P4.190).
        // CONTROL: seen red through control_batch.sh, phase settings, and green restored:
        //       backend/daemon/http_server.cpp without the `out["scene"] = toJson(...)` line -> this line.
        httplib::Client http = wallpaperx::testing::makeClient(wallpaperx::HttpServer::kDefaultPort);
        const wallpaperx::testing::HttpReply reply = wallpaperx::testing::get(http, "/config?monitor=0");
        check(reply.hasJsonObject() && reply.json.value("type", "") == "scene" && reply.json.contains("scene") &&
                  reply.json["scene"].is_object() && reply.json["scene"].value("moving", true) == false,
              "/config carries the scene's status");
    }

    uint64_t at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.tint", sdbus::Variant(std::string("#00ff00"))}});
    check(rig.awaitFrame(0, at), "changing a scene's setting draws a new frame");
    checkPixel(rig.centre(0), kGreen, "a colour setting changed through SetWallpaperProperties changes the drawing");

    // scene.speed 7 is no playback speed: accepted only if the item's setting is not read as the
    // daemon's `speed`, which is set beside it.
    at = rig.generation(0);
    const std::string collided = wallpaperx::testing::errorNameFrom([&] {
        wallpaperx::testing::setWallpaperProperties(
            rig.proxy(), 0,
            {{"scene.tint", sdbus::Variant(std::string("#00ff00"))},
             {"scene.mode", sdbus::Variant(std::string("b"))},
             {"scene.caption", sdbus::Variant(std::string("two words"))},
             {"scene.speed", sdbus::Variant(7.0)},
             {"speed", sdbus::Variant(2.0)}});
    });
    check(collided.empty(), "an item setting named like a daemon key is accepted beside that key");
    if (!collided.empty()) return;
    check(rig.awaitFrame(0, at), "changing a scene's choice draws a new frame");
    checkPixel(rig.centre(0), kYellow, "a choice setting's text value shows the layer bound to that option");
    entry = rig.wallpaper(0);
    const nlohmann::json stored = entry.contains("properties") && entry["properties"].is_object() ? entry["properties"]
                                                                                                 : nlohmann::json::object();
    check(stored.value("scene.caption", "") == "two words" && stored.value("scene.speed", 0.0) == 7.0 &&
              stored.value("speed", 0.0) == 2.0,
          "text and an item setting named like a daemon key are stored beside the daemon's own key");

    at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.extra", sdbus::Variant(true)}});
    check(rig.awaitFrame(0, at), "changing a scene's checkbox draws a new frame");
    checkPixel(rig.centre(0), Pixel{255, 255, 255}, "a checkbox setting shows the layer bound to it");

    // GOAL: a value of the wrong kind for its setting leaves the item's own value (red), and the
    //       other values of the call still apply.
    // WHY-THIS-SHAPE: the call before set the checkbox, so a red centre also shows the call replaced
    //       the set rather than being dropped whole.
    // CONTROL: seen red through control_batch.sh, phase settings, and green restored:
    //       shared/we_project.cpp settingValue()'s Color case taking any other kind as black
    //       (re-run 2026-12-09, T33b, NVIDIA) -> this line.
    at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.tint", sdbus::Variant(true)}});
    check(rig.awaitFrame(0, at), "a property set of another kind is still drawn");
    checkPixel(rig.centre(0), kRed, "a value that is not of its setting's kind leaves the item's own");

    // GOAL: a slider's value and a text setting's value reach the picture: each shows the layer
    //       whose visibility the item binds to that value (magenta at speed 3, cyan at "show").
    // WHY-THIS-SHAPE: the item binds a layer to each through a condition, the only route by which
    //       this stand-in's drawing can depend on a number or on text; values the phase sets
    //       elsewhere (speed 7, other captions) leave both layers hidden, so no earlier check reads
    //       them. Storing the value alone is checked above and would pass with the apply path cut.
    // CONTROL: each seen red through control_batch.sh, phase settings, and green restored, both in
    //       shared/we_project.cpp settingValue() (re-run 2026-12-09, T33b, NVIDIA): the Slider case
    //       answering nothing -> "a slider setting's value ..."; the TextInput case answering nothing ->
    //       "a text setting's value ...".
    at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.speed", sdbus::Variant(3.0)}});
    check(rig.awaitFrame(0, at), "changing a scene's slider draws a new frame");
    checkPixel(rig.centre(0), Pixel{255, 0, 255}, "a slider setting's value shows the layer bound to it");
    at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.caption", sdbus::Variant(std::string("show"))}});
    check(rig.awaitFrame(0, at), "changing a scene's text draws a new frame");
    checkPixel(rig.centre(0), Pixel{0, 255, 255}, "a text setting's value shows the layer bound to it");

    // GOAL: a colour setting given upper-case hex is applied, and so is a choice whose option value
    //       is itself upper-case hex text; status reports both as they were sent (P4.224).
    // WHY-THIS-SHAPE: two steps, since the layer the choice shows covers the centre the colour is
    //       read at. The choice's value is colour-shaped on purpose: read as a colour it would no
    //       longer equal the option's text.
    // CONTROL: each seen red through control_batch.sh, phase settings, and green restored, both in
    //       what is now shared/we_project.cpp settingValue() (not re-run since that move): the Color case answering nothing for text
    //       with a letter A-F -> "a colour setting given upper-case hex is applied"; the Combo case
    //       the same -> "a choice value in upper-case hex is applied". The status half: seen red the
    //       same way with backend/daemon/wallpaper_properties.cpp propertyFromText(key, text) reading
    //       colour-shaped text under a scene key as a colour -> "status reports upper-case hex values
    //       as they were sent" (the choice line goes red with it: such a value no longer matches).
    at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.tint", sdbus::Variant(std::string("#00FF00"))}});
    check(rig.awaitFrame(0, at), "a colour in upper-case hex draws a new frame");
    checkPixel(rig.centre(0), kGreen, "a colour setting given upper-case hex is applied");
    at = rig.generation(0);
    wallpaperx::testing::setWallpaperProperties(
        rig.proxy(), 0, {{"scene.tint", sdbus::Variant(std::string("#00FF00"))}, {"scene.mode", sdbus::Variant(std::string("#AABBCC"))}});
    check(rig.awaitFrame(0, at), "a choice in upper-case hex draws a new frame");
    checkPixel(rig.centre(0), Pixel{255, 255, 255}, "a choice value in upper-case hex is applied");
    {
        const nlohmann::json sent = rig.wallpaper(0);
        const nlohmann::json& properties = sent.contains("properties") && sent["properties"].is_object() ? sent["properties"] : sent;
        check(properties.value("scene.tint", "") == "#00FF00" && properties.value("scene.mode", "") == "#AABBCC",
              "status reports upper-case hex values as they were sent");
    }

    const std::string refused = wallpaperx::testing::errorNameFrom([&] {
        wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"caption", sdbus::Variant(std::string("two words"))}});
    });
    check(refused == kInvalidArgs, "text under a key that is not a scene setting is refused as before");

    // Nothing moves, so nothing is drawn again. The processor time is printed and not graded: clock
    // ticks cannot tell a daemon that spins from one that answered this test's own calls.
    const uint64_t stillAt = rig.generation(0);
    const long before = usageOf(rig.daemon().pid()).ticks;
    std::this_thread::sleep_for(3s);
    const long spent = usageOf(rig.daemon().pid()).ticks - before;
    check(stillAt > 0 && rig.generation(0) == stillAt, "a scene nothing moves in is not drawn again");
    std::printf("MEASURED scene idle: %ld clock ticks of daemon processor time in 3 s with a still scene applied; "
                "resident memory %ld MiB with a scene of no texture to speak of at 200x100\n",
                spent, usageOf(rig.daemon().pid()).rssKb / 1024);

    // The limits, at and one past, last in the phase: each is graded by the call's answer alone,
    // and whether such a call draws a frame is left open.
    const auto textAnswer = [&](std::size_t values, std::size_t bytesEach, std::size_t lastBytes) {
        WireProperties properties;
        for (std::size_t i = 0; i < values; ++i) {
            const std::size_t bytes = i + 1 == values ? lastBytes : bytesEach;
            properties["scene.t" + std::to_string(100 + i)] = sdbus::Variant(std::string(bytes, 'x'));
        }
        return wallpaperx::testing::errorNameFrom(
            [&] { wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, properties); });
    };
    check(textAnswer(1, 64, 64).empty(), "a text value of the 64 bytes allowed is accepted");
    check(textAnswer(1, 65, 65) == kInvalidArgs, "a text value one byte past the 64 allowed is refused");
    check(textAnswer(32, 64, 64).empty(), "text values of 2048 bytes together, the most allowed, are accepted");
    check(textAnswer(33, 64, 1) == kInvalidArgs, "text values one byte past the 2048 allowed together are refused");

    const std::string output = rig.stop();
    check(count(output, kBuiltLine) == 1, "setting changes on one screen build the scene once");
}

// GOAL: two screens of different sizes showing one item with the same setting values are drawn by
//       one build of the scene, each at its own size; a screen given other values gets a build of
//       its own and leaves the other's picture alone; given the same values again it shares again.
//       (P4.181-P4.183)
// WHY-THIS-SHAPE: builds counted from the daemon's log after each step, since sharing has no pixel
//       of its own and one count at the end cannot tell "never joined again" from "joined": a screen
//       alone in its session has new values applied in place, so only giving it other values a
//       second time (one more build if it had joined, none if not) shows the join.
// CONTROL: control_batch.sh 2026-12-26 (T82c), Lavapipe, reverted, each alone, phase sharing, all in
//       backend/daemon/wallpaper_manager_scenes.cpp findOrBuildSceneSessionLocked(): showsSame() never finding the item
//       the same (its sameItem()) -> "two screens with the same item and values share one build"; `alone` made
//       `members.size() >= 1` -> "other values cost the screen given them exactly one more build"; without the
//       `sharing(session.opened, wanted, in.id)` join -> "a screen given the shared values again joined ...". Earlier:
//       backend/daemon/wallpaper_manager.cpp targetSizeLocked() ignoring the reported size -> "each screen is drawn at
//       its own size". Not controlled: the placement rounds.
void sharing(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const std::string item = library.item(kTintItem).string();
    screen(rig, 0, "SCN-A", 200, 100);
    screen(rig, 1, "SCN-B", 100, 100);
    if (!applyTogether(rig, item, {0, 1})) return;
    check(rig.awaitFrame(0, 0) && rig.awaitFrame(1, 0), "both screens get a frame of the scene");
    uint32_t w0 = 0, h0 = 0, w1 = 0, h1 = 0;
    checkPixel(rig.centre(0, &w0, &h0), kRed, "the first screen shows the scene");
    checkPixel(rig.centre(1, &w1, &h1), kRed, "the second screen shows the scene");
    check(w0 == 200 && h0 == 100 && w1 == 100 && h1 == 100, "each screen is drawn at its own size");
    check(rig.built(0) + rig.built(1) == 1, "two screens with the same item and values share one build");

    const uint64_t first = rig.generation(0);
    uint64_t at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {{"scene.tint", sdbus::Variant(std::string("#00ff00"))}});
    check(rig.awaitFrame(1, at), "the screen given other values is drawn again");
    checkPixel(rig.centre(1), kGreen, "the screen given other values shows them");
    checkPixel(rig.centre(0), kRed, "the screen whose values did not change keeps its picture");
    check(rig.generation(0) == first, "the screen whose values did not change is not drawn again");
    check(rig.built(0) + rig.built(1) == 2, "other values cost the screen given them exactly one more build");

    at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {});
    check(rig.awaitFrame(1, at), "the screen given the shared values again is drawn again");
    checkPixel(rig.centre(1), kRed, "the screen given the shared values again shows them");
    const std::size_t joined = rig.built(0) + rig.built(1);
    at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {{"scene.tint", sdbus::Variant(std::string("#00ff00"))}});
    check(rig.awaitFrame(1, at), "the screen given other values a second time is drawn again");
    checkPixel(rig.centre(1), kGreen, "the screen given other values a second time shows them");
    checkPixel(rig.centre(0), kRed, "the first screen keeps its picture through the second change");
    check(joined == 2 && rig.built(0) + rig.built(1) == 3,
          "a screen given the shared values again joined the other's scene: other values then cost a build again");
    at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {});
    check(rig.awaitFrame(1, at), "the screen is drawn with the shared values once more");

    // Each screen drawn again after the other, at its own size: what each size needs is kept.
    for (int round = 0; round < 3; ++round) {
        for (const int monitor : {0, 1}) {
            at = rig.generation(monitor);
            const std::string mode = round % 2 == 0 ? "fit" : "cover";
            wallpaperx::testing::setWallpaperProperties(rig.proxy(), monitor, {{"position", sdbus::Variant(mode)}});
            check(rig.awaitFrame(monitor, at), "a placement change on a shared scene draws that screen again");
        }
    }
    checkPixel(rig.centre(0), kRed, "the first screen still shows the scene after both were laid out again");

    const std::string output = rig.stop();
    check(count(output, kBuiltLine) == 3, "the placement rounds and the last join build nothing more");

    // GOAL: each time the screen with values of its own returns to the shared scene, the session
    //       built for it is given back and the daemon says so, as "last screen left" for that screen
    //       (P4.194).
    // WHY-THIS-SHAPE: counted against the two returns this phase makes, not "at least one": the
    //       other screen's session is never left, so a line for monitor 0 or a third line is a fault.
    // CONTROL: control_batch.sh 2026-12-26 (T82c), Lavapipe, reverted, phase sharing:
    //       backend/daemon/wallpaper_manager_scenes.cpp leaveSceneSessionLocked() not calling logSceneGivenBack() ->
    //       this line.
    const std::vector<GivenBack> left = givenBack(output, "last screen left");
    const bool leftOk = left.size() == 2 && givenBack(output).size() == 2 && left[0].monitors == "1" && left[1].monitors == "1" &&
                        left[0].after && left[1].after;
    check(leftOk, "each return to the shared scene gives back the screen's own, logged as 'last screen left'");
    if (!leftOk) printGivenBack(output);
}

// GOAL (P4.263, P4.519): a scene whose effects keep canvases is built once per screen showing it, never shared; applied
//       to a second screen, it starts over on the first too; a screen whose session was given back while hidden carries
//       on from its own time when shown, not from the other screen's, which has run on -- unless the scene was applied
//       to the other screen meanwhile: it is then shown in step with that one.
// WHY-THIS-SHAPE: the item's layer paints its clock (red = seconds * 25.5) through a kept target, so a frame says what its
//       session's clock read. The hidden screen stays hidden 6.5 s, past the five after which its scene goes. The second
//       time, the applied scene plays 6.5 s meanwhile, so the hidden screen's own old time, the start and the other's
//       time are each at least 50 apart.
// CONTROL: control_batch.sh 2026-12-20 (T68a), NVIDIA, --phase keptCanvases, each held and restored green, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: restartAppliedSceneLocked() not forgetting the screens' places
//       (k_forget, again 2026-12-26 (T82c), Lavapipe) -> "FAIL: a kept-canvas scene applied to a second screen starts
//       over on the first"; findOrBuildSceneSessionLocked()'s
//       placeInScene taking 0 for a peer's time (k_peer: 39 hidden, 0 shown, the other 166) -> "FAIL: a screen hidden while its
//       kept-canvas scene was applied elsewhere is shown in step ..."; not asking for the screen's own place (k_own: 39, then
//       210) -> "FAIL: a screen built again ... carries on from its own time ..."; joining kept-canvas sessions too (k_shared)
//       -> "FAIL: a kept-canvas scene on two screens is built once for each"
// COVERAGE-ASSERT: each clock comparison requires the reading it is held against to be past a floor, so two clocks both at
//       nothing cannot pass as two in step.
void keptCanvases(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const std::string item = library.item(kTrailItem).string();
    screen(rig, 0, "SCN-K0", 64, 32);
    screen(rig, 1, "SCN-K1", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    check(rig.awaitFrame(0, 0), "the kept-canvas scene is drawn on the first screen");
    rig.collectFor(0, 2500ms);
    const std::optional<int> first = clockOn(rig, 0);
    if (!first) return;
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 1, {});
    check(rig.awaitFrame(1, 0), "the kept-canvas scene is drawn on the second screen");
    const bool over = *first >= 40 && startedOver(rig, 2, 0, *first);
    check(over, "a kept-canvas scene applied to a second screen starts over on the first");
    playFor(rig, 2, 1500ms);
    check(rig.built(0) == 2 && rig.built(1) == 1, "a kept-canvas scene on two screens is built once for each");

    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K1", false);
    std::this_thread::sleep_for(200ms);
    const std::optional<int> hidden = clockOn(rig, 1);
    rig.collectFor(0, 6500ms);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K1", true);
    check(rig.collectUntilNew(1), "the hidden screen is drawn again once shown");
    const std::optional<int> shown = clockOn(rig, 1), other = clockOn(rig, 0);
    check(rig.built(1) == 2, "the hidden screen's session was given back and is built again when shown");
    const bool own = hidden && shown && *hidden >= 30 && *shown >= *hidden && *shown - *hidden <= 45;
    check(own, "a screen built again for a kept-canvas scene carries on from its own time, not the other screen's");
    std::printf("  red %s when hidden, %s when shown again; the other screen %s\n", clockText(hidden).c_str(), clockText(shown).c_str(),
                clockText(other).c_str());

    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K1", false);
    std::this_thread::sleep_for(200ms);
    const std::optional<int> left = clockOn(rig, 1);
    const std::optional<int> running = clockOn(rig, 0);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    check(running && startedOver(rig, 1, 0, *running), "a kept-canvas scene applied to the first screen again starts over there");
    rig.collectFor(0, 6500ms);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K1", true);
    check(rig.collectUntilNew(1), "the hidden screen is drawn again once shown a second time");
    const std::optional<int> after = clockOn(rig, 1), with = clockOn(rig, 0);
    const bool step = left && after && with && *with >= *left + 50 && std::abs(*after - *with) <= 25;
    check(step, "a screen hidden while its kept-canvas scene was applied elsewhere is shown in step with that screen");
    std::printf("  red %s when hidden, %s when shown after the apply; the applied screen %s\n", clockText(left).c_str(), clockText(after).c_str(),
                clockText(with).c_str());
    rig.stop();
}

// GOAL (P4.518, P4.519, P4.520): applying the scene a screen already shows starts it over at 0, and with it every other
//       screen showing it with the same values, all of them in one session built once; a screen showing it with other
//       values plays on. Applied to two screens one right after the other, it is built once.
// WHY-THIS-SHAPE: the scene paints its clock, so a frame says what it read. A clock that plays on never falls, so waiting for
//       one under half of what it was cannot be ended by a slow host, and the wait running out fails. Builds and what was
//       given back are counted from the daemon's log: a second build in step with the first looks the same.
// CONTROL: control_batch.sh, --phase startsOver, each held and restored green. 2026-12-20 (T68a), NVIDIA:
//       backend/daemon/wallpaper_manager.cpp requestWallpaper() owing no restart (s_never) -> "FAIL: a scene applied to
//       the screen already showing it starts over", with the other screen's and "... in one session, built once";
//       backend/daemon/scene_sessions.h atStartSince() never true (s_twice) -> "FAIL: a scene applied to two screens one
//       right after the other is built once". 2026-12-26 (T82c), Lavapipe, backend/daemon/wallpaper_manager_scenes.cpp:
//       no session given back and the applied screen building its own at 0 (s_other) -> "FAIL: the other screen showing
//       it with the same values starts over with it"; restartAppliedSceneLocked() taking every session and screen of the
//       item, whatever the values (s_values) -> "FAIL: a screen showing it with other values plays on".
//       Not controlled by a break of its own: the two screens being in step
// COVERAGE-ASSERT: every clock is required to be past 60 before an apply.
void startsOver(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const std::string item = library.item(kKeptItem).string();
    const WireProperties own = {{"scene.extra", sdbus::Variant(true)}};
    for (int i = 0; i < 3; ++i) screen(rig, i, "SCN-O" + std::to_string(i), 64, 32);
    const auto builds = [&] { return count(rig.daemon().output(), kBuiltLine); };
    if (!applyTogether(rig, item, {0, 1})) return;
    const bool drawn = rig.awaitFrame(0, 0) && rig.awaitFrame(1, 0);
    check(drawn, "a scene applied to two screens is drawn on both");
    if (!drawn) return;
    playFor(rig, 2, 200ms);
    check(builds() == 1 && givenBack(rig.daemon().output()).empty(), "a scene applied to two screens one right after the other is built once");
    if (builds() != 1) printGivenBack(rig.daemon().output());

    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 2, own);
    check(rig.awaitFrame(2, 0), "the scene is drawn with other values on a third screen");
    playFor(rig, 3, 3000ms);
    std::optional<int> before[3];
    const auto readAll = [&] {
        for (int i = 0; i < 3; ++i) before[i] = clockOn(rig, i);
        const bool played = std::ranges::all_of(before, [](const auto& clock) { return clock && *clock >= 60; });
        if (!played) {
            harnessFailure("the scenes' clocks were at " + clockText(before[0]) + ", " + clockText(before[1]) + " and " + clockText(before[2]) +
                           " before the apply, too early to see one start over");
        }
        return played;
    };
    if (!readAll()) return;
    const std::size_t builtBefore = builds(), givenBefore = givenBack(rig.daemon().output()).size();

    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 1, {});
    check(startedOver(rig, 3, 1, *before[1]), "a scene applied to the screen already showing it starts over");
    check(startedOver(rig, 3, 0, *before[0]), "the other screen showing it with the same values starts over with it");
    playFor(rig, 3, 300ms);
    std::optional<int> now[3];
    for (int i = 0; i < 3; ++i) now[i] = clockOn(rig, i);
    check(now[0] && now[1] && std::abs(*now[0] - *now[1]) <= 13, "the two screens are in step after it");
    check(now[2] && *now[2] >= *before[2] && rig.built(2) == 1, "a screen showing it with other values plays on");
    std::printf("  red %d, %d and %d before the apply to screen 1; %s, %s and %s after\n", *before[0], *before[1], *before[2],
                clockText(now[0]).c_str(), clockText(now[1]).c_str(), clockText(now[2]).c_str());
    const std::vector<GivenBack> given = givenBack(rig.daemon().output());
    const bool once = builds() == builtBefore + 1 && given.size() == givenBefore + 1 && given.back().reason == "restarted";
    check(once, "both screens start over in one session, built once");
    if (!once) printGivenBack(rig.daemon().output());

    playFor(rig, 3, 2500ms);
    if (!readAll()) return;
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 2, own);
    check(startedOver(rig, 3, 2, *before[2]), "a scene applied to the only screen showing it with its values starts over");
    playFor(rig, 3, 200ms);
    for (int i = 0; i < 2; ++i) now[i] = clockOn(rig, i);
    check(now[0] && now[1] && *now[0] >= *before[0] && *now[1] >= *before[1], "the screens showing it with other values than that one's play on");
    rig.stop();
}

// GOAL (P4.521): a change of the texture resolution, a pause and its end, and a change of a setting do not start a scene
//       over on any screen showing it.
// WHY-THIS-SHAPE: a clock is read again after each and must not have fallen; the texture change and the setting each build
//       the scene again, counted, since one that built nothing has nothing to carry on.
// CONTROL: control_batch.sh 2026-12-20 (T68a), NVIDIA, --phase carriesOn, each held and restored green:
//       backend/daemon/wallpaper_manager_scenes.cpp building for a texture change at 0 (c_texture, again 2026-12-26
//       (T82c), Lavapipe) -> "FAIL: the scene
//       goes on after a change of the texture resolution"; findOrBuildSceneSessionLocked() not asking for the screen's own place
//       (c_setting: 64, then 6) -> "FAIL: ... after a change of a setting"; backend/daemon/scene_sessions.h stop() putting the
//       clock at 0 with a frame due there (c_pause: 59, then 5) -> "FAIL: ... after a pause". stop() putting the clock alone at 0
//       was NOT red: the picture then stands until the clock is back where it was, a freeze and not a start over
// COVERAGE-ASSERT: the clocks are required to be past 40 before the first change, and only rise after it.
void carriesOn(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    for (int i = 0; i < 2; ++i) screen(rig, i, "SCN-C" + std::to_string(i), 64, 32);
    if (!applyTogether(rig, library.item(kPictureItem).string(), {0, 1})) return;
    const bool drawn = rig.awaitFrame(0, 0) && rig.awaitFrame(1, 0);
    check(drawn, "the scene is drawn on both screens");
    if (!drawn) return;
    playFor(rig, 2, 2000ms);
    std::optional<int> before[2] = {clockOn(rig, 0), clockOn(rig, 1)};
    if (!before[0] || !before[1] || *before[0] < 40 || *before[1] < 40) {
        return harnessFailure("the scene's clocks were at " + clockText(before[0]) + " and " + clockText(before[1]) + ", too early to see one start over");
    }
    const auto builds = [&] { return count(rig.daemon().output(), kBuiltLine); };
    // After `change`, both screens drawn again and collected for a while.
    const auto goesOn = [&](const char* what, std::size_t built, const std::function<void()>& change) {
        const std::size_t builtBefore = builds();
        const uint64_t at[2] = {rig.generation(0), rig.generation(1)};
        change();
        bool again = false;
        for (const auto until = Clock::now() + 15s; !again && Clock::now() < until; std::this_thread::sleep_for(10ms)) {
            rig.watch(2);
            again = builds() >= builtBefore + built && rig.generation(0) > at[0] && rig.generation(1) > at[1];
        }
        playFor(rig, 2, 200ms);
        const std::optional<int> now[2] = {clockOn(rig, 0), clockOn(rig, 1)};
        check(again && builds() == builtBefore + built, (std::string("both screens are drawn after ") + what + ", with the builds it takes").c_str());
        check(now[0] && now[1] && *now[0] >= *before[0] && *now[1] >= *before[1], (std::string("the scene goes on after ") + what).c_str());
        std::printf("  red %d and %d before %s, %s and %s after\n", *before[0], *before[1], what, clockText(now[0]).c_str(), clockText(now[1]).c_str());
        for (int i = 0; i < 2; ++i) before[i] = now[i] ? now[i] : before[i];
    };
    goesOn("a change of the texture resolution", 1, [&] {
        rig.proxy().callMethod("SetTextureResolution").onInterface(DbusService::kInterface).withTimeout(60s).withArguments(std::string("high_performance"));
    });
    goesOn("a pause", 0, [&] {
        for (const int monitor : {0, 1}) wallpaperx::testing::setMonitorPause(rig.proxy(), monitor, "always_paused");
        std::this_thread::sleep_for(500ms);
        for (const int monitor : {0, 1}) wallpaperx::testing::setMonitorPause(rig.proxy(), monitor, "play");
    });
    goesOn("a change of a setting", 1, [&] {
        wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {{"scene.extra", sdbus::Variant(true)}});
    });
    rig.stop();
}

// GOAL (P4.522): an apply that fails leaves the other screens showing the scene alone, and so does a later pass of that
//       screen nobody applied anything with -- here a new size for it, once the item can be read again.
// WHY-THIS-SHAPE: a project.json that is not JSON passes the request's check, which only opens it, and fails the pass before
//       it starts anything over: the state in which a restart left owed would be done by the next pass. That pass must be
//       seen to draw the scene, or nothing had the chance.
// CONTROL: control_batch.sh 2026-12-20 (T68a), NVIDIA, --phase failedApply, held and restored green:
//       backend/daemon/wallpaper_manager.cpp renderPassLocked() not settling the restart after a pass that failed (f_owed: 63,
//       then 12) -> "FAIL: a redraw of the screen whose apply failed does not start the scene over on the other"
void failedApply(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const fs::path project = library.item(kPictureItem) / "project.json";
    const std::string item = library.item(kPictureItem).string();
    for (int i = 0; i < 2; ++i) screen(rig, i, "SCN-F" + std::to_string(i), 64, 32);
    if (!applyTogether(rig, item, {0, 1})) return;
    const bool drawn = rig.awaitFrame(0, 0) && rig.awaitFrame(1, 0);
    check(drawn, "the scene is drawn on both screens before the failed apply");
    if (!drawn) return;
    playFor(rig, 2, 2500ms);
    const std::optional<int> before = clockOn(rig, 1);
    if (!before || *before < 40) return harnessFailure("the scene's clock was at " + clockText(before) + " before the failed apply, too early to see it start over");

    const bool broken = we_item::writeFile(project, "{");
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    const std::string failure = rig.awaitOutcome(0, rig.generation(0) + 1000000, 15s);
    const bool mended = we_item::writeFile(project, kKeptProject);
    if (!broken || !mended) return harnessFailure("the item's project.json could not be written");
    check(failure.find("project.json") != std::string::npos, ("an apply of an item that cannot be read fails: " + failure).c_str());

    wallpaperx::testing::setOutputSize(rig.proxy(), "SCN-F0", 128, 64);
    bool back = false;
    for (const auto until = Clock::now() + 15s; !back && Clock::now() < until; std::this_thread::sleep_for(10ms)) {
        rig.watch(2);
        const nlohmann::json entry = rig.wallpaper(0);
        back = entry.value("has_frame", false) && !entry.contains("last_error");
    }
    check(back, "the screen whose apply failed is drawn once it is given another size");
    playFor(rig, 2, 500ms);
    const std::optional<int> now = clockOn(rig, 1);
    check(back && now && *now >= *before && givenBack(rig.daemon().output(), "restarted").empty(),
          "a redraw of the screen whose apply failed does not start the scene over on the other");
    std::printf("  red %d on the other screen before the failed apply, %s after the redraw\n", *before, clockText(now).c_str());
    rig.stop();
}

// GOAL: a scene that moves is drawn as its frames come due while something collects them, never
//       above the frame-rate cap, and its clock is the daemon's: under the wallpaper's Paused
//       property, the screen's own pause setting and a hidden screen alike, no frame is drawn, the
//       clock stands, and play carries on from where it stood (P4.184-P4.186).
// WHY-THIS-SHAPE: the scene's shader paints its own time (red = seconds * 25.5), so a frame says
//       what the clock read. Each stop lasts 1.7 s, 43 of 255, against a bound of 25 on what the
//       first frame after it may have gained; a clock set back to nothing reads below the reading
//       before, which a second of play has put over 20. "Drawn again" waits for the first new frame with a long
//       patience and no fixed window, which a slow first frame would fail; "none while stopped" has
//       to be a window, after 200 ms for a frame in flight at the call.
// CONTROL: each seen red through control_batch.sh, phase pausing, and green restored:
//       backend/daemon/scene_sessions.h SceneSession::stop() keeping runningSince -> "the scene's clock stood still
//       while the wallpaper is paused"; backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked() with a quarter
//       of the interval (2026-12-26 (T82c), Lavapipe) -> "... drawn at the frame-rate cap, not faster";
//       backend/daemon/wallpaper_manager.cpp motionLocked() without pausedLocked() -> "no frame is drawn while the
//       wallpaper is paused" (dropping only the clock round's own `motion != Motion::Playing` test was not red:
//       playingSeqLocked() stops the draw as well); backend/daemon/wallpaper_manager.cpp setOutputVisible() recording
//       every report as shown -> "no frame is drawn while the screen is hidden" (the pause break never reaches that
//       path; re-run 2026-12-13). Not controlled: the lower bound of 15 frames, the unwatched stop.
// COVERAGE-ASSERT: each clock comparison requires a reading of at least 20 before the stop, so a
//       clock set back to nothing cannot pass as one that stood.
void pausing(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    screen(rig, 0, "SCN-P", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kClockItem).string(), 0, {});
    check(rig.awaitFrame(0, 0), "a moving scene produces a frame");
    const nlohmann::json entry = rig.wallpaper(0);
    check(entry.contains("scene") && entry["scene"].value("moving", false), "GetStatus says the scene moves");

    const uint64_t playing = rig.collectFor(0, 1000ms);
    std::printf("MEASURED scene pacing: %llu frames in 1 s at the default 25 a second cap\n",
                static_cast<unsigned long long>(playing));
    check(playing >= 15 && playing <= 28, "a scene whose shader moves with the time is drawn at the frame-rate cap, not faster");

    const auto redNow = [&] {
        const std::optional<Pixel> pixel = rig.centre(0);
        return pixel ? pixel->r : -1;
    };
    const auto stands = [&](const std::string& how, const std::function<void()>& stop, const std::function<void()>& resume) {
        stop();
        std::this_thread::sleep_for(200ms);
        const int before = redNow();
        check(rig.collectFor(0, 1500ms) == 0, ("no frame is drawn while " + how).c_str());
        resume();
        check(rig.collectUntilNew(0), ("frames are drawn again after " + how).c_str());
        const int after = redNow();
        const bool stood = before >= 20 && after >= before && after - before <= 25;
        check(stood, ("the scene's clock stood still while " + how).c_str());
        if (!stood) std::fprintf(stderr, "  red %d before, %d after\n", before, after);
    };
    stands(
        "the wallpaper is paused",
        [&] { wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"paused", sdbus::Variant(true)}}); },
        [&] { wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {}); });
    stands(
        "the screen's own pause setting holds",
        [&] { wallpaperx::testing::setMonitorPause(rig.proxy(), 0, "always_paused"); },
        [&] { wallpaperx::testing::setMonitorPause(rig.proxy(), 0, "play"); });
    stands(
        "the screen is hidden",
        [&] { wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-P", false); },
        [&] { wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-P", true); });

    // Nothing collects: the frames stop of themselves, as a video's do.
    std::this_thread::sleep_for(3s);
    const uint64_t unwatched = rig.generation(0);
    std::this_thread::sleep_for(1s);
    check(rig.generation(0) == unwatched, "a moving scene nothing collects stops being drawn");
    rig.stop();
}

// Collects one screen's pictures as the Plasma plugin does, on a connection and a thread of its own: an acquire
// timeline where the daemon has one, the memory it holds named so it is not sent again, and each picture given
// back when the next arrives.
class PluginClient {
public:
    explicit PluginClient(int monitor)
        : m_monitor(monitor),
          m_proxy(sdbus::createProxy(sdbus::ServiceName{DbusService::kBusName}, sdbus::ObjectPath{DbusService::kObjectPath})),
          m_signals(wallpaperx::testing::subscribeFrameReady(m_log)) {
        try {
            m_timeline = wallpaperx::testing::getAcquireTimeline(*m_proxy);
        } catch (const std::exception& e) {
            std::printf("  monitor %d collects without an acquire timeline: %s\n", m_monitor, e.what());
        }
        m_thread = std::jthread([this](std::stop_token stop) { collect(stop); });
    }

    // Pictures a second the daemon drew over 1.5 s, 0.4 s after the call, from the numbers of the pictures
    // collected. Nothing when fewer than two came or a fetch failed, the reason printed.
    std::optional<double> rate() {
        std::this_thread::sleep_for(400ms);
        const Sample from = last();
        std::this_thread::sleep_for(1500ms);
        const Sample to = last();
        if (!to.error.empty() || from.generation == 0 || to.generation == from.generation) {
            std::fprintf(stderr, "  monitor %d: no rate, pictures %llu to %llu; %s\n", m_monitor,
                         static_cast<unsigned long long>(from.generation), static_cast<unsigned long long>(to.generation),
                         to.error.empty() ? "no error" : to.error.c_str());
            return std::nullopt;
        }
        return static_cast<double>(to.generation - from.generation) / std::chrono::duration<double>(to.at - from.at).count();
    }

private:
    struct Sample {
        uint64_t generation = 0;
        Clock::time_point at;
        std::string error;
    };
    Sample last() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_last;
    }
    void collect(std::stop_token stop) {
        wallpaperx::testing::FrameRequest request;
        request.onTimeline = m_timeline.isValid();
        std::vector<sdbus::UnixFd> memory;
        std::optional<Frame> held;
        uint64_t seen = 0;
        try {
            while (!stop.stop_requested()) {
                if (!m_log.waitPast(m_monitor, seen, 20ms)) continue;
                Frame frame = wallpaperx::testing::getFrame(*m_proxy, m_monitor, request);
                seen = std::max(seen, frame.generation);
                if (frame.fd.isValid() && std::ranges::find(request.knownBuffers, frame.bufferId) == request.knownBuffers.end()) {
                    // The daemon takes no more names than this: the oldest goes.
                    if (memory.size() == wallpaperx::kMaxKnownBuffers) {
                        memory.erase(memory.begin());
                        request.knownBuffers.erase(request.knownBuffers.begin());
                    }
                    memory.push_back(std::move(frame.fd));
                    request.knownBuffers.push_back(frame.bufferId);
                }
                if (held) wallpaperx::testing::releaseFrame(*m_proxy, m_monitor, *held);
                held = std::move(frame);
                std::lock_guard<std::mutex> lock(m_mutex);
                m_last.generation = seen;
                m_last.at = Clock::now();
            }
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_last.error = e.what();
        }
    }

    const int m_monitor;
    std::unique_ptr<sdbus::IProxy> m_proxy;
    FrameReadyLog m_log;
    std::unique_ptr<sdbus::IProxy> m_signals;
    sdbus::UnixFd m_timeline;
    std::mutex m_mutex;
    Sample m_last;
    std::jthread m_thread;  // last: joined before anything it uses goes
};

// GOAL: P4.387 -- a moving scene is drawn at 25 a second with nothing set, at 15 when set so, and for "as fast as the
//       screen" at 60 while the refresh rate is unknown and at the rate reported, following a change of it up and
//       down; two screens sharing one scene each reach their own rate, however the other's compares.
// WHY-THIS-SHAPE: PluginClient and no validation, since a client that takes new descriptors every time, or the
//       layer's cost, holds the daemon below these rates by itself. Pictures over 1.5 s from the daemon's own
//       numbering, so a picture this client was too slow to fetch still counts. 165 and 170 are the rates of the
//       desktop this was written for; 165 beside 60 is what tells one screen's rate from the other's.
// CONTROL: control_batch.sh 2026-12-13 (T44b), NVIDIA, --phase '^frameRates$', restored. shared/frame_rate_setting.h:
//       a setting on a screen of unknown rate drawn at 60 -> "nothing set" and "set to 15"; kUnknownScreenRate 120 ->
//       "its rate unknown". backend/daemon/wallpaper_manager.cpp: targetRateLocked() passing no refresh rate on -> every line
//       with one reported but those at 60; setOutputRefreshRate() keeping the first rate reported -> "changed to 50".
//       backend/daemon/wallpaper_manager_scenes.cpp: advanceScenesLocked() giving every screen of a scene the highest
//       of their rates -> the line of the 60 screen beside 165, either way round.
//       T68a, 2026-12-20: findOrBuildSceneSessionLocked()'s `sharing` finding nothing -> "FAIL: the two screens share one scene (the premise)".
// COVERAGE-ASSERT: the two screens are required to share one build, or the pair grades two scenes.
void frameRates(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names, {}, false);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const std::string item = library.item(kClockItem).string();
    screen(rig, 0, "SCN-R0", 64, 32);
    screen(rig, 1, "SCN-R1", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    if (!rig.awaitFrame(0, 0)) return check(false, "the moving scene is drawn (the premise)");
    {
        PluginClient first(0);
        const auto grade = [](const std::optional<double>& rate, const std::string& what, double expected) {
            std::printf("MEASURED scene rate: %s: %.1f a second, %g expected\n", what.c_str(), rate.value_or(0.0), expected);
            check(rate && *rate >= 0.9 * expected && *rate <= 1.06 * expected, ("a moving scene is drawn at its rate: " + what).c_str());
        };
        const auto draws = [&](PluginClient& client, const std::string& what, double expected) { grade(client.rate(), what, expected); };
        draws(first, "nothing set", 25);
        wallpaperx::testing::setFrameRate(rig.proxy(), 15);
        draws(first, "set to 15", 15);
        wallpaperx::testing::setFrameRate(rig.proxy(), wallpaperx::kScreenFrameRate);
        draws(first, "as the screen, its rate unknown", 60);
        wallpaperx::testing::setOutputRefreshRate(rig.proxy(), "SCN-R0", 165.0);
        draws(first, "as the screen, 165 reported", 165);
        wallpaperx::testing::setOutputRefreshRate(rig.proxy(), "SCN-R0", 50.0);
        draws(first, "as the screen, changed to 50", 50);

        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 1, {});
        if (!rig.awaitFrame(1, 0)) return check(false, "the second screen is drawn the scene (the premise)");
        PluginClient second(1);
        for (const auto& [a, b] : {std::pair{165.0, 60.0}, {60.0, 165.0}, {165.0, 170.0}}) {
            wallpaperx::testing::setOutputRefreshRate(rig.proxy(), "SCN-R0", a);
            wallpaperx::testing::setOutputRefreshRate(rig.proxy(), "SCN-R1", b);
            const std::string pair = std::to_string(static_cast<int>(a)) + " beside " + std::to_string(static_cast<int>(b));
            // Both over the same stretch.
            std::optional<double> rateOfSecond;
            std::optional<double> rateOfFirst;
            {
                const std::jthread beside([&] { rateOfSecond = second.rate(); });
                rateOfFirst = first.rate();
            }
            grade(rateOfFirst, "shared, the first screen of " + pair, a);
            grade(rateOfSecond, "shared, the second screen of " + pair, b);
        }
        // The first screen's own, and the one the second's apply started both over with.
        check(rig.built(0) + rig.built(1) == 2, "the two screens share one scene (the premise)");
    }
    rig.stop();
}

// GOAL: what a scene holds is given back once nothing is due for it -- five seconds after its screen
//       is hidden, thirty after a scene nothing moves in was last drawn -- with the picture left on
//       screen; a moving scene is built again when its screen is shown and carries on from the time
//       it stopped at, and a still one is built again only when a setting changes.
//       (P4.187-P4.189)
// WHY-THIS-SHAPE: the daemon's own waits, since a spawned daemon takes no others. That a release
//       happened is read from the "scene built" line of the next use: each wait is followed by a
//       per-screen build count that fails, by name, if the release had not happened by then -- a
//       late timer reads as a failure, never as a pass. When it happened is read at the phase's end
//       from the daemon's "scene given back" lines, which the build counts cannot say. The
//       moving scene plays 3 s before it is hidden (red about 80) so that a clock started again from
//       nothing, a few of 255 at the first frame, reads below it; with the 0.5 s of play this had,
//       it read above. The still scene is changed once about 11 s in, past the 5 s an unwatched or
//       hidden scene is kept and short of its own 30 s: no build then, one after 32 s more.
// CONTROL: control_batch.sh 2026-12-26 (T82c), Lavapipe, reverted, each alone, phase release, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: the scene built again started at 0, not at placeInScene() -> "a
//       scene built again carries on from the time it stopped at"; advanceScenesLocked()'s releaseSceneSessionLocked()
//       call for a watched still scene replaced by a later wake -> "a still scene is built again by the first change
//       after its thirty seconds"; T82d, the same day: advanceScenesLocked() giving a watched still scene back at
//       idleReleaseAt() too -> "a still scene on a watched screen is kept past the five seconds ...".
// COVERAGE-ASSERT: the carried-clock check requires a reading of at least 60 before the hide and a
//       second build for that screen, so it cannot pass with nothing rebuilt or nothing to compare.
void release(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    screen(rig, 0, "SCN-M", 64, 32);
    screen(rig, 1, "SCN-S", 200, 100);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kClockItem).string(), 0, {});
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kTintItem).string(), 1, {});
    check(rig.awaitFrame(0, 0) && rig.awaitFrame(1, 0), "both scenes are drawn");
    checkPixel(rig.centre(1), kRed, "the still scene is drawn");

    rig.collectFor(0, 3000ms);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-M", false);
    std::this_thread::sleep_for(200ms);
    const std::optional<Pixel> hidden = rig.centre(0);
    std::this_thread::sleep_for(6500ms);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-M", true);
    check(rig.collectUntilNew(0), "a moving scene freed while hidden is drawn again once its screen is shown");
    const std::optional<Pixel> shown = rig.centre(0);
    check(rig.built(0) == 2, "a moving scene hidden for longer than five seconds was given back and is built again when shown");
    const bool carried = hidden && shown && hidden->r >= 60 && shown->r >= hidden->r && shown->r - hidden->r <= 45;
    check(carried, "a scene built again carries on from the time it stopped at");
    if (hidden && shown) std::printf("  red %d when hidden, %d at the first frame after it was shown again\n", hidden->r, shown->r);

    uint64_t at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {{"scene.tint", sdbus::Variant(std::string("#00ff00"))}});
    check(rig.awaitFrame(1, at), "a setting changed on the kept still scene draws a new frame");
    checkPixel(rig.centre(1), kGreen, "the kept still scene shows the new value");
    const auto stillDrawn = Clock::now();
    check(rig.built(1) == 1, "a still scene on a watched screen is kept past the five seconds a hidden one is: a change then builds nothing");

    const uint64_t stillAt = rig.generation(1);
    std::this_thread::sleep_until(stillDrawn + 32s);
    check(rig.generation(1) == stillAt, "a still scene is not drawn again while it waits, kept or given back");
    at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {});
    check(rig.awaitFrame(1, at), "a setting changed after the still scene was freed draws a new frame");
    checkPixel(rig.centre(1), kRed, "a still scene built again for a setting change shows the new value");
    check(rig.built(1) == 2, "a still scene is built again by the first change after its thirty seconds");

    const std::string output = rig.stop();
    check(count(output, kBuiltLine) == 4, "each scene is built once, and once more after it was freed");

    // GOAL: the still scene on a watched screen is given back thirty seconds after its last draw and
    //       not sooner, logged as "still kept"; the hidden moving scene five seconds after its last
    //       draw and not sooner, logged as "idle" (P4.195, P4.196).
    // WHY-THIS-SHAPE: the time is the daemon's own figure on its "scene given back" line. The build
    //       counts above cannot bound it from below: a still scene given back at 20 s builds nothing
    //       at 11 s and builds again at 32 s, as one given back at 30 s does. The upper bounds are
    //       the waits this phase already makes (the screen is shown 6.7 s after it was hidden, the
    //       setting changed 32 s after the still frame), not a guess at the scheduler. A second
    //       "idle" line may follow, for the moving scene once nothing collects it; only its lower
    //       bound is graded.
    // CONTROL: each seen red through control_batch.sh, phase release, and green restored, all in
    //       backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked(): 2026-12-26 (T82c), Lavapipe, a watched
    //       still scene kept `std::chrono::seconds(20)` in place of `m_config.stillKeptFor` -> "... thirty seconds after
    //       its last draw, not sooner"; idleReleaseAt()'s answer less 3 s -> "... five seconds after its last draw, not
    //       sooner". Earlier: SceneGivenBack::Idle passed for both -> both lines; releaseSceneSessionLocked() logging a
    //       second, "failed", line after its own -> "nothing else is given back in this phase".
    // COVERAGE-ASSERT: exactly one "still kept" line and at least one "idle" line are required, so
    //       neither bound passes over an empty list.
    const std::vector<GivenBack> kept = givenBack(output, "still kept");
    const bool keptOk = kept.size() == 1 && kept[0].monitors == "1" && kept[0].after && *kept[0].after >= 29.95 && *kept[0].after <= 32.0;
    check(keptOk, "the watched still scene is given back thirty seconds after its last draw, not sooner, as 'still kept'");
    const std::vector<GivenBack> idle = givenBack(output, "idle");
    bool idleOk = !idle.empty() && idle[0].after && *idle[0].after <= 6.7;
    for (const GivenBack& entry : idle) idleOk = idleOk && entry.monitors == "0" && entry.after && *entry.after >= 4.95;
    check(idleOk, "the hidden moving scene is given back five seconds after its last draw, not sooner, as 'idle'");
    check(givenBack(output).size() == kept.size() + idle.size(), "nothing else is given back in this phase");
    if (!keptOk || !idleOk || givenBack(output).size() != kept.size() + idle.size()) printGivenBack(output);
}

// GOAL: with eight scenes built and nothing due for any of them, a ninth is drawn: exactly one of
//       the eight is given back, logged as "scene limit", and its screen keeps its picture, its
//       frame and reports no error (P4.197).
// WHY-THIS-SHAPE: eight screens showing one still item with eight different colours, which is eight
//       scenes; which of them is given back depends on the order the clock found them idle, so the
//       screen is read from the daemon's line and not assumed. The line is written before the ninth
//       is built, so it is in the output once the ninth's frame is seen.
// CONTROL: each seen red through control_batch.sh, phase ninthScene, and green restored, both in
//       backend/daemon/wallpaper_manager_scenes.cpp findOrBuildSceneSessionLocked(): the
//       releaseIdleSceneSessionLocked() call at the limit made `false &&` -> "a ninth scene is drawn
//       by giving back one nothing was due for"; SceneGivenBack::Idle passed there -> "exactly one
//       scene is given back for the ninth, logged as 'scene limit'"; in the same file
//       releaseSceneSessionLocked() marking its screens as holding no frame -> "the screen whose scene
//       was given back for the ninth keeps its frame and reports no error". Not controlled by a
//       break of its own: the picture line, which reads the same frame.
void ninthScene(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    const std::string item = library.item(kTintItem).string();
    const char* const tints[8] = {"#ff0000", "#00ff00", "#0000ff", "#ffff00", "#ff00ff", "#00ffff", "#ffffff", "#000000"};
    const Pixel shown[8] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255}, {0, 0, 0}};
    bool drawn = true;
    for (int i = 0; i < 8; ++i) {
        screen(rig, i, "SCN-L" + std::to_string(i), 64, 32);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, i, {{"scene.tint", sdbus::Variant(std::string(tints[i]))}});
        drawn = drawn && rig.awaitFrame(i, 0);
    }
    std::size_t builds = 0;
    uint64_t generations[8] = {};
    for (int i = 0; i < 8; ++i) {
        builds += rig.built(i);
        generations[i] = rig.generation(i);
    }
    check(drawn && builds == 8 && givenBack(rig.daemon().output()).empty(), "eight scenes of different values are built and all are held");
    if (!drawn || builds != 8) return;

    screen(rig, 8, "SCN-L8", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 8, {{"scene.mode", sdbus::Variant(std::string("b"))}});
    const std::string ninth = rig.awaitOutcome(8, 0);
    check(ninth.empty(), "a ninth scene is drawn by giving back one nothing was due for");
    if (!ninth.empty()) std::fprintf(stderr, "  the ninth screen: %s\n", ninth.c_str());

    const std::string soFar = rig.daemon().output();
    const std::vector<GivenBack> freed = givenBack(soFar, "scene limit");
    const bool one = freed.size() == 1 && givenBack(soFar).size() == 1 && freed[0].after && freed[0].monitors.size() == 1 &&
                     freed[0].monitors[0] >= '0' && freed[0].monitors[0] <= '7';
    check(one, "exactly one scene is given back for the ninth, logged as 'scene limit'");
    if (!one) {
        printGivenBack(soFar);
    } else {
        const int monitor = freed[0].monitors[0] - '0';
        const nlohmann::json entry = rig.wallpaper(monitor);
        check(entry.value("has_frame", false) && !entry.contains("last_error") &&
                  entry.value("generation", uint64_t{0}) == generations[monitor],
              "the screen whose scene was given back for the ninth keeps its frame and reports no error");
        checkPixel(rig.centre(monitor), shown[monitor], "the screen whose scene was given back for the ninth keeps its picture");
    }
    rig.stop();
}

// GOAL: with eight scenes each being drawn, a ninth is refused with the limit's own sentence, none
//       of the eight is given back for it, and they go on being drawn (P4.198).
// WHY-THIS-SHAPE: eight moving items, every one collected by this test throughout -- an uncollected
//       scene stops and is then free to be given back, which is the other case. That all eight are
//       in use is itself checked, by their frame counts over half a second, before the ninth is
//       asked for: without it a refusal that never came would read as a fault in the limit.
// CONTROL: seen red through control_batch.sh, phase scenesInUse, and green restored:
//       backend/daemon/wallpaper_manager_scenes.cpp releaseIdleSceneSessionLocked() taking a session
//       with no idleSince as idle from the start -> "a ninth scene is refused while all eight are
//       being drawn" and "no scene in use is given back for a ninth"; findOrBuildSceneSessionLocked()'s
//       releaseIdleSceneSessionLocked() call at the limit made `false &&` -> "a ninth scene is drawn
//       once one of the eight has nothing due". Not controlled: that the eight, and later the seven,
//       go on being drawn afterwards (no break found that stops them without also failing the
//       refusal or giving one back, which the lines before already catch).
// COVERAGE-ASSERT: "eight moving scenes are all being drawn" must hold before and after the ninth.
void scenesInUse(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    // Takes and gives back the newest frame of the first `n` screens, as their consumers do.
    const auto watch = [&](int n) {
        for (int i = 0; i < n; ++i) {
            try {
                const Frame frame = wallpaperx::testing::getFrame(rig.proxy(), i);
                wallpaperx::testing::releaseFrame(rig.proxy(), i, frame);
            } catch (const std::exception&) {
                // No frame yet, or the screen has failed: read from its status by the caller.
            }
        }
    };
    // Whether every one of the first `n` screens drew a new frame within `span`, all of them watched.
    const auto allDrawn = [&](std::chrono::milliseconds span, int n = 8) {
        uint64_t before[8] = {};
        for (int i = 0; i < n; ++i) before[i] = rig.generation(i);
        const auto until = Clock::now() + span;
        while (Clock::now() < until) {
            watch(n);
            std::this_thread::sleep_for(10ms);
        }
        bool all = true;
        for (int i = 0; i < n; ++i) {
            const nlohmann::json entry = rig.wallpaper(i);
            const bool moved = entry.value("generation", uint64_t{0}) > before[i] && !entry.contains("last_error");
            if (!moved) std::fprintf(stderr, "  monitor %d drew nothing new: %s\n", i, entry.dump().c_str());
            all = all && moved;
        }
        return all;
    };
    // What screen `monitor` came to while the first `watched` screens are collected: nothing for a
    // frame, its last_error, or "(no answer)".
    const auto outcomeWatched = [&](int monitor, int watched) -> std::string {
        const auto deadline = Clock::now() + 30s;
        while (Clock::now() < deadline) {
            watch(watched);
            const nlohmann::json entry = rig.wallpaper(monitor);
            if (entry.contains("last_error")) return entry["last_error"].is_string() ? entry["last_error"].get<std::string>() : "(a last_error that is no text)";
            if (entry.value("has_frame", false)) return {};
            std::this_thread::sleep_for(10ms);
        }
        return "(no answer)";
    };

    for (int i = 0; i < 8; ++i) {
        screen(rig, i, "SCN-U" + std::to_string(i), 64, 32);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(i)).string(), i, {});
        const std::string outcome = outcomeWatched(i, i);
        if (!outcome.empty()) {
            std::fprintf(stderr, "  monitor %d: %s\n", i, outcome.c_str());
            check(false, "eight moving scenes are built");
            return;
        }
    }
    const bool inUse = allDrawn(500ms) && givenBack(rig.daemon().output()).empty();
    check(inUse, "eight moving scenes are all being drawn before the ninth is asked for");
    if (!inUse) {
        printGivenBack(rig.daemon().output());
        return;
    }

    screen(rig, 8, "SCN-U8", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(8)).string(), 8, {});
    const std::string ninth = outcomeWatched(8, 8);
    const bool refused = ninth.find("draws at most 8 scenes at once and every one of them is in use") != std::string::npos;
    check(refused, "a ninth scene is refused while all eight are being drawn");
    if (!refused) std::fprintf(stderr, "  the ninth screen: %s\n", ninth.empty() ? "(was drawn)" : ninth.c_str());
    check(allDrawn(500ms), "eight moving scenes are all being drawn after the ninth was refused");
    const std::string soFar = rig.daemon().output();
    check(givenBack(soFar).empty(), "no scene in use is given back for a ninth");
    if (!givenBack(soFar).empty()) printGivenBack(soFar);
    if (!refused) return;

    // GOAL: with seven scenes being drawn and one nothing is due for, the ninth is drawn by giving
    //       back that one and no other, and its screen keeps its frame (P4.199).
    // WHY-THIS-SHAPE: the eighth screen is given a still item, so its scene is the only one with
    //       nothing due; the seven are collected for half a second after its frame, in which the
    //       scene clock, running for them at their frame rate, finds it so. The ninth is asked for
    //       on a screen of its own: the one refused above keeps its error until set again.
    // CONTROL: seen red through control_batch.sh, phase scenesInUse, and green restored:
    //       backend/daemon/wallpaper_manager_scenes.cpp releaseIdleSceneSessionLocked() giving back
    //       its first session whenever it found an idle one -> "the scene given back for the ninth
    //       is the one nothing was due for" (the lines named monitors 0 to 6, the moving ones).
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kTintItem).string(), 7, {});
    const uint64_t replaced = rig.generation(7);
    const bool stillDrawn = rig.awaitFrame(7, replaced) && allDrawn(500ms, 7);
    const uint64_t stillAt = rig.generation(7);
    check(stillDrawn, "a still scene replaces one of the eight while the other seven are drawn");
    if (!stillDrawn) return;
    screen(rig, 9, "SCN-U9", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(8)).string(), 9, {});
    const std::string tenth = outcomeWatched(9, 7);
    check(tenth.empty(), "a ninth scene is drawn once one of the eight has nothing due");
    if (!tenth.empty()) std::fprintf(stderr, "  the screen asking for a ninth scene: %s\n", tenth.c_str());
    const std::string after = rig.daemon().output();
    const std::vector<GivenBack> freed = givenBack(after, "scene limit");
    const nlohmann::json entry = rig.wallpaper(7);
    const bool idleOne = freed.size() == 1 && freed[0].monitors == "7" && freed[0].after && entry.value("has_frame", false) &&
                         !entry.contains("last_error") && entry.value("generation", uint64_t{0}) == stillAt;
    check(idleOne, "the scene given back for the ninth is the one nothing was due for, and its screen keeps its frame");
    if (!idleOne) printGivenBack(after);
    check(allDrawn(500ms, 7), "the seven scenes in use are still drawn after the ninth was built");
    rig.stop();
}

// GOAL: a screen sharing a scene that is given other setting values while all eight scenes are in
//       use keeps its frame with no last_error and says so in `settings_not_applied` (GetStatus
//       and /config), announced once; passes that leave its values alone attempt no build; a changed
//       value does; a slot freed by another screen builds its scene with no call naming it; the
//       shared values given back remove the note; and the daemon logs "keeps its scene" once per
//       stay (P4.212-P4.222). Also: one hand-over line per consumer and per session joined (P4.223).
// WHY-THIS-SHAPE: nine screens on eight moving scenes, every one collected throughout, because the
//       limit refuses only while all eight are in use. A build attempt at the limit that fails
//       leaves no trace, so "no build attempted" is staged where an attempt WOULD succeed: another
//       screen is hidden, which leaves its scene free for the taking for five seconds without the
//       daemon having given anything back yet; an attempt in that window takes it ("scene limit"
//       in the log) and builds, no attempt leaves both alone. If the window is missed the phase
//       stops as a harness fault. ConfigChanged is counted after 400 ms of quiet each time: a late
//       signal can only make a count too high, never hide one.
// CONTROL: each seen red through control_batch.sh, phase keptScreen, and green restored. In
//       backend/daemon/wallpaper_manager_scenes.cpp: sceneSessionLocked() rethrowing where it
//       falls back -> "... keeps its frame and reports no last_error"; toJson(SceneStatus) without
//       settings_not_applied -> "... says so in settings_not_applied"; findOrBuildSceneSessionLocked()'s
//       not-tried test made false (re-run T50a) -> "passes that leave the kept screen's values alone
//       attempt no build ..."; the same test without `kept->wanted == own.wanted` (re-run T50a) -> "a changed value
//       attempts the build again"; the "keeps its scene" line written at every failure -> "failing
//       attempts in one stay log one line ..."; `kept.reset()` removed -> "the shared values given
//       back remove the note ..."; advanceScenesLocked()'s closing loop never owing a kept screen
//       a pass (re-run 2026-12-26, T82c, Lavapipe) -> "a slot freed by another screen builds the kept screen's scene ...";
//       joinedSceneSessionLocked() not clearing `served` -> "one hand-over line per consumer ..."
//       (1 line for each screen); findOrBuildSceneSessionLocked()'s `alone` made
//       false (re-run T50a) -> "a kept screen left alone in its scene has its values applied in place ...";
//       the fallback also recording DaemonHealth::shaders as failed -> "/health is unchanged ..."
//       (recording DaemonHealth::gpu as failed was NOT red: the next frame drawn sets it right).
//       In backend/daemon/wallpaper_manager.cpp: renderPending()'s scene commit setting
//       `m_pictureReportOwed = true` at every pass (re-run 2026-12-09, T33b, NVIDIA) -> "no ConfigChanged
//       for passes that leave the note unchanged". In
//       backend/daemon/dbus_service.cpp: the hand-over line written whatever handoverDelivered()
//       says -> "one hand-over line per consumer ..." (271 lines); the scene-note callback
//       announcing nothing -> "exactly one ConfigChanged for the note appearing".
//       Also seen red the same way: wallpaper_manager_scenes.cpp the note's opening reworded -> "the
//       note begins with the daemon's fixed opening ..."; backend/daemon/http_server.cpp /config
//       leaving settings_not_applied out -> "/config carries the kept screen's note ..."; the frame
//       commit in wallpaper_manager.cpp announcing only a note that appears -> "exactly one
//       ConfigChanged for the note going" (and "the other screen's SetWallpaper, its new scene status
//       ..." with it; that count was +2 then, before a first build was announced too); the "keeps its scene" line written once per process ->
//       "a screen kept a second time is logged a second time". Not controlled: the other screen
//       having no note (a break giving every member the note was NOT red: the other screen is not
//       drawn by a pass of its own while kept), the pictures, and the remaining later counts.
//       T52d: backend/daemon/wallpaper_manager.cpp setPictureCompression() choosing on whatever was asked -> "FAIL:
//       eight scenes, one shared by two screens, are all being drawn ...", a scene built again for its copies.
//       T68a, 2026-12-20, the counts of builds changed since an apply starts a scene over: findOrBuildSceneSessionLocked()'s
//       `alone` made false -> "FAIL: a kept screen left alone in its scene has its values applied in place ...".
//       T76c, 2026-12-24, renderPassLocked()'s commit of a scene in backend/daemon/wallpaper_manager.cpp being rewritten, again:
//       a notice at every pass -> "FAIL: no ConfigChanged for passes that leave the note unchanged"; only a note that appears
//       announced -> "FAIL: exactly one ConfigChanged for the note going".
// COVERAGE-ASSERT: the hand-over count requires at least 50 frames drawn for the first screen.
void keptScreen(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    std::atomic<int> notices{0};
    const std::unique_ptr<sdbus::IProxy> listener =
        sdbus::createProxy(sdbus::ServiceName{DbusService::kBusName}, sdbus::ObjectPath{DbusService::kObjectPath});
    listener->uponSignal("ConfigChanged").onInterface(DbusService::kInterface).call([&notices] { ++notices; });

    const auto watchFor = [&](std::chrono::milliseconds span, int n = 9) {
        const auto until = Clock::now() + span;
        while (Clock::now() < until) {
            rig.watch(n);
            std::this_thread::sleep_for(10ms);
        }
    };
    const auto settledNotices = [&](int n = 9) {
        watchFor(400ms, n);
        return notices.load();
    };
    const auto noteOf = [&](int monitor) {
        const nlohmann::json entry = rig.wallpaper(monitor);
        return entry.contains("scene") && entry["scene"].is_object() ? entry["scene"].value("settings_not_applied", std::string())
                                                                     : std::string();
    };
    // "(no scene)" when /config has no scene object for the screen, so absence is not read as "no note".
    const auto configNoteOf = [&](int monitor) {
        httplib::Client http = wallpaperx::testing::makeClient(wallpaperx::HttpServer::kDefaultPort);
        const wallpaperx::testing::HttpReply reply = wallpaperx::testing::get(http, "/config?monitor=" + std::to_string(monitor));
        if (!reply.hasJsonObject() || !reply.json.contains("scene") || !reply.json["scene"].is_object()) return std::string("(no scene)");
        return reply.json["scene"].value("settings_not_applied", std::string());
    };
    const auto healthNow = [&] {
        httplib::Client http = wallpaperx::testing::makeClient(wallpaperx::HttpServer::kDefaultPort);
        const wallpaperx::testing::HttpReply reply = wallpaperx::testing::get(http, "/health");
        return reply.hasJsonObject() ? reply.json.value("status", std::string("(no status)")) : std::string("(no answer)");
    };
    const auto allDrawn = [&](int n) {
        uint64_t before[9] = {};
        for (int i = 0; i < n; ++i) before[i] = rig.generation(i);
        watchFor(500ms, n);
        bool all = true;
        for (int i = 0; i < n; ++i) {
            const nlohmann::json entry = rig.wallpaper(i);
            const bool moved = entry.value("generation", uint64_t{0}) > before[i] && !entry.contains("last_error");
            if (!moved) std::fprintf(stderr, "  monitor %d drew nothing new: %s\n", i, entry.dump().c_str());
            all = all && moved;
        }
        return all;
    };
    // What `monitor` came to while the first `n` screens are collected: nothing once `reached`
    // holds for its status, "error: " and its last_error, or "(no answer)".
    const auto await = [&](int monitor, int n, const std::function<bool(const nlohmann::json&)>& reached,
                           std::optional<Clock::time_point> until = std::nullopt) -> std::string {
        const auto deadline = until.value_or(Clock::now() + 15s);
        while (Clock::now() < deadline) {
            rig.watch(n);
            const nlohmann::json entry = rig.wallpaper(monitor);
            if (entry.contains("last_error")) return "error: " + entry["last_error"].dump();
            if (reached(entry)) return {};
            std::this_thread::sleep_for(10ms);
        }
        return "(no answer)";
    };
    const auto noted = [](const nlohmann::json& entry) {
        return entry.contains("scene") && entry["scene"].is_object() && entry["scene"].contains("settings_not_applied");
    };
    const auto notNoted = [&](const nlohmann::json& entry) { return entry.contains("scene") && !noted(entry); };
    const auto builtFor = [&](std::size_t builds) {
        return [&rig, &noted, builds](const nlohmann::json& entry) { return !noted(entry) && rig.built(1) >= builds; };
    };
    const auto keepsLines = [&] { return count(rig.daemon().output(), "monitor 1 keeps its scene"); };
    const auto give = [&](const WireProperties& properties) { wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, properties); };
    const auto shows = [&](int monitor, bool own) {
        const std::optional<Pixel> pixel = rig.centre(monitor);
        return pixel && (own ? pixel->g >= 250 && pixel->b >= 250 : pixel->g <= 5 && pixel->b <= 5);
    };
    const WireProperties own = {{"scene.extra", sdbus::Variant(true)}};
    const auto ownWith = [](const char* key, const std::string& value) {
        return WireProperties{{"scene.extra", sdbus::Variant(true)}, {key, sdbus::Variant(value)}};
    };

    // Screens 0 and 1 share the item with settings; 2 to 8 have a moving item each: eight scenes.
    const std::string shared = library.item(kKeptItem).string();
    for (int i = 0; i < 9; ++i) screen(rig, i, "SCN-K" + std::to_string(i), 64, 32);
    if (!applyTogether(rig, shared, {0, 1})) return;
    for (int i = 0; i < 9; ++i) {
        if (i >= 2) wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(i - 2)).string(), i, {});
        const std::string outcome = await(i, i, [](const nlohmann::json& entry) { return entry.value("has_frame", false); });
        if (!outcome.empty()) {
            std::fprintf(stderr, "  monitor %d: %s\n", i, outcome.c_str());
            check(false, "nine screens are drawn by eight moving scenes");
            return;
        }
    }
    const auto builds = [&] { return count(rig.daemon().output(), kBuiltLine); };
    const bool inUse = allDrawn(9) && builds() == 8 && rig.built(1) == 0 && givenBack(rig.daemon().output()).empty();
    check(inUse, "eight scenes, one shared by two screens, are all being drawn before a screen is given other values");
    if (!inUse) return;
    const std::string health = healthNow();
    int heard = settledNotices();

    // Kept: its own scene would be the ninth.
    give(own);
    std::string outcome = await(1, 9, noted);
    check(outcome.rfind("error: ", 0) != 0, "a screen whose own scene cannot be built keeps its frame and reports no last_error");
    check(outcome.empty(), "a screen whose own scene cannot be built says so in settings_not_applied");
    if (!outcome.empty()) {
        std::fprintf(stderr, "  monitor 1: %s\n", outcome.c_str());
        return;
    }
    const std::string note = noteOf(1);
    check(note.rfind("this screen's setting values are not applied", 0) == 0 &&
              note.find("draws at most 8 scenes at once and every one of them is in use") != std::string::npos,
          "the note begins with the daemon's fixed opening and names the limit of eight scenes");
    check(allDrawn(9) && rig.wallpaper(1).value("has_frame", false) && shows(1, false),
          "the kept screen goes on being drawn, with the values of the screens it shares with");
    check(configNoteOf(1) == note, "/config carries the kept screen's note as GetStatus does");
    check(noteOf(0).empty() && configNoteOf(0).empty(), "the screen it shares the scene with has no such note");
    // Read after the screen has been drawn again: a drawn frame sets the GPU's own entry right,
    // so what this can see is a fault recorded against anything else. A status must have been read.
    check(health.front() != '(' && healthNow() == health, "/health is unchanged by a screen being kept");
    check(settledNotices() == heard + 1, "exactly one ConfigChanged for the note appearing");
    check(keepsLines() == 1, "the daemon logs that the screen keeps its scene, once");

    // A scene free for the taking, with nothing given back yet: an attempt now would succeed.
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K8", false);
    const auto hiddenAt = Clock::now();
    watchFor(600ms, 8);
    heard = settledNotices(8);
    give(own);
    for (int pass = 0; pass < 6; ++pass) {
        watchFor(100ms, 8);
        give(ownWith("position", pass % 2 == 0 ? "fit" : "cover"));
    }
    const int afterPasses = settledNotices(8);
    if (!givenBack(rig.daemon().output(), "idle").empty()) {
        harnessFailure("the hidden screen's scene was given back before the passes on the kept screen were made; too slow a run to grade them");
        return;
    }
    const bool untried = rig.built(1) == 0 && givenBack(rig.daemon().output()).empty() && noteOf(1) == note &&
                         rig.wallpaper(1).value("properties", nlohmann::json::object()).value("position", "") == "cover";
    check(untried, "passes that leave the kept screen's values alone attempt no build and leave its note as it was");
    if (!untried) printGivenBack(rig.daemon().output());
    check(afterPasses == heard, "no ConfigChanged for passes that leave the note unchanged");
    if (!untried) return;

    // An attempt is made by the call's own pass; waiting past the window would let the scene's idle
    // release build it instead, which is the other route and not this check's.
    if (Clock::now() > hiddenAt + 3500ms) {
        harnessFailure("too slow a run to change the kept screen's value inside the hidden scene's five seconds");
        return;
    }
    give(ownWith("scene.caption", "other words"));
    outcome = await(1, 8, builtFor(1), hiddenAt + 4500ms);
    const std::vector<GivenBack> taken = givenBack(rig.daemon().output());
    if (!givenBack(rig.daemon().output(), "idle").empty()) {
        harnessFailure("the hidden screen's scene was given back before the kept screen's changed value was answered; too slow a run to grade it");
        return;
    }
    const bool retried = outcome.empty() && taken.size() == 1 && taken[0].reason == "scene limit" && taken[0].monitors == "8";
    check(retried, "a changed value attempts the build again");
    if (!retried) {
        std::fprintf(stderr, "  monitor 1: %s\n", outcome.empty() ? "(built)" : outcome.c_str());
        printGivenBack(rig.daemon().output());
        return;
    }
    check(configNoteOf(1).empty() && shows(1, true), "once its scene is built the screen shows its own values and /config has no note");
    check(settledNotices(8) == heard + 1, "exactly one ConfigChanged for the note going");

    // Back to the shared scene, the hidden screen shown again: eight in use once more.
    give({});
    outcome = await(1, 8, [&](const nlohmann::json&) { return givenBack(rig.daemon().output(), "last screen left").size() == 1; });
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K8", true);
    const std::string again = await(8, 9, [&](const nlohmann::json&) { return rig.built(8) == 2; });
    const bool full = outcome.empty() && again.empty() && allDrawn(9) && builds() == 10;
    check(full, "eight scenes are in use again before the screen is given other values a second time");
    if (!full) {
        std::fprintf(stderr, "  monitor 1: %s; monitor 8: %s; %zu builds\n", outcome.c_str(), again.c_str(), builds());
        return;
    }
    heard = settledNotices();
    give(own);
    outcome = await(1, 9, noted);
    check(outcome.empty() && keepsLines() == 2, "a screen kept a second time is logged a second time");
    if (!outcome.empty()) return;
    give(ownWith("scene.caption", "a"));
    watchFor(300ms);
    give(ownWith("scene.caption", "b"));
    watchFor(300ms);
    check(noteOf(1) == note && keepsLines() == 2, "failing attempts in one stay log one line and leave the note's text as it was");
    check(settledNotices() == heard + 1, "one ConfigChanged for the second note and none for attempts that fail the same way");

    give({});
    outcome = await(1, 9, notNoted);
    check(outcome.empty() && configNoteOf(1).empty() && builds() == 10,
          "the shared values given back remove the note while the limit still holds, with nothing built");
    if (!outcome.empty()) {
        std::fprintf(stderr, "  monitor 1: %s\n", outcome.c_str());
        return;
    }
    give(own);
    outcome = await(1, 9, noted);
    check(outcome.empty() && keepsLines() == 3, "a screen kept a third time is logged a third time");
    if (!outcome.empty()) return;
    heard = settledNotices();

    // Screen 8 takes screen 7's item, started over for both: its own scene goes, and nothing names screen 1.
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(5)).string(), 8, {});
    outcome = await(1, 9, builtFor(2));
    check(outcome.empty(), "a slot freed by another screen builds the kept screen's scene and removes its note, with no call naming it");
    if (!outcome.empty()) {
        std::fprintf(stderr, "  monitor 1: %s\n", outcome.c_str());
        return;
    }
    check(configNoteOf(1).empty() && noteOf(0).empty() && shows(1, true), "the screen then shows its own values and neither screen has a note");
    // The other screen's call, its scene status appearing for its new wallpaper, and the note going.
    check(settledNotices() == heard + 3,
          "the other screen's SetWallpaper, its new scene status and the note going are one ConfigChanged each");
    const uint64_t frames = rig.generation(0);

    // Kept a fourth time, then left alone in the shared scene by the other screen taking another
    // item (one already drawn, so no slot is needed; the one build is that item started over): its values are applied where it is.
    give({});
    outcome = await(1, 9, [&](const nlohmann::json&) { return givenBack(rig.daemon().output(), "last screen left").size() == 3; });
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(6)).string(), 8, {});
    const std::string eighth = await(8, 9, [&](const nlohmann::json&) { return rig.built(8) == 4; });
    const bool fullAgain = outcome.empty() && eighth.empty() && allDrawn(9) && builds() == 13;
    check(fullAgain, "eight scenes are in use again before the screen is kept a last time");
    if (!fullAgain) {
        std::fprintf(stderr, "  monitor 1: %s; monitor 8: %s; %zu builds\n", outcome.c_str(), eighth.c_str(), builds());
        return;
    }
    give(own);
    outcome = await(1, 9, noted);
    check(outcome.empty() && keepsLines() == 4, "a screen kept a fourth time is logged a fourth time");
    if (!outcome.empty()) return;
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(0)).string(), 0, {});
    outcome = await(1, 9, notNoted);
    const bool inPlace = outcome.empty() && builds() == 14 && rig.built(1) == 2 && shows(1, true);
    check(inPlace, "a kept screen left alone in its scene has its values applied in place, with nothing built for it");
    if (!inPlace) std::fprintf(stderr, "  monitor 1: %s; %zu builds\n", outcome.empty() ? "(no note)" : outcome.c_str(), builds());
    check(allDrawn(9), "all nine screens are still drawn at the end");

    // One client took every frame: for the first screen one line and one more for the wallpaper it
    // was given at the end; for the second one more for each session it joined after its first
    // (its own, the shared one, its own, the shared one). Counted here, before the last steps join
    // more; both hand-over breaks above were run again after the count moved here, and held.
    const std::string handedSoFar = rig.daemon().output();
    const std::size_t first = count(handedSoFar, "(monitor=0) served generation"),
                      second = count(handedSoFar, "(monitor=1) served generation");

    // GOAL: a kept screen's note names its item's path with a control character escaped, never raw
    //       (P4.222, "a path with a control character appears escaped in the note").
    // WHY-THIS-SHAPE: the whole library copied under a folder whose name holds BEL, so the item is
    //       still in a Steam library and is drawn; screen 0 leaves the only scene it was in for it
    //       (a slot freed and taken), screen 1 joins with the same values, then is given the item's
    //       own values, a ninth scene: kept, with the limit's sentence naming the path in its note.
    // CONTROL: seen red through control_batch.sh, phase keptScreen, and green restored:
    //       backend/daemon/wallpaper_manager_scenes.cpp sceneSessionLocked() building the note
    //       without sanitizeForLog() -> this line.
    const auto keptAtOddPath = [&] {
        const fs::path steamapps = fs::path(shared).parent_path().parent_path().parent_path().parent_path();
        const fs::path odd = steamapps.parent_path().parent_path() / "ctl\x07lib" / "steamapps";
        std::error_code ec;
        fs::create_directories(odd.parent_path(), ec);
        if (!ec) fs::copy(steamapps, odd, fs::copy_options::recursive, ec);
        const std::string oddItem = (odd / "workshop/content/431960" / kKeptItem).string();
        if (ec || !fs::is_regular_file(fs::path(oddItem) / "scene.pkg", ec)) {
            harnessFailure("could not copy the library under a folder named with a control character");
            return;
        }
        const auto onOdd = [&oddItem](uint64_t after) {
            return [&oddItem, after](const nlohmann::json& entry) {
                return entry.value("path_literal", "") == oddItem && entry.value("generation", uint64_t{0}) > after;
            };
        };
        uint64_t at = rig.generation(0);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", oddItem, 0, own);
        std::string step = await(0, 9, onOdd(at));
        at = rig.generation(1);
        if (step.empty()) wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", oddItem, 1, own);
        if (step.empty()) step = await(1, 9, onOdd(at));
        if (step.empty()) give({});
        if (step.empty()) step = await(1, 9, noted);
        if (!step.empty()) {
            std::fprintf(stderr, "  setting up the kept screen at the odd path: %s; %zu builds\n", step.c_str(), builds());
            harnessFailure("the screen could not be kept at the item under the odd folder; the escaping was not graded");
            return;
        }
        const std::string oddNote = noteOf(1);
        const bool escaped = oddNote.find('\x07') == std::string::npos && oddNote.find("ctl\\x07lib") != std::string::npos;
        check(escaped, "a path with a control character appears escaped in the kept screen's note");
        if (!escaped) std::fprintf(stderr, "  note: %s\n", nlohmann::json(oddNote).dump().c_str());
    };

    // GOAL: a kept screen given another wallpaper loses its note: the note belongs to the values it
    //       could not have, not to the screen (P4.222, "replacing the wallpaper removes the note").
    // WHY-THIS-SHAPE: screen 0 is given screen 1's scene with the same values, started over for both (no slot needed), screen 1
    //       is then given the item's own values, which would be a ninth scene, so it is kept; its new
    //       wallpaper is an item another screen already draws, so it needs no slot either and the
    //       note can only go because the wallpaper was replaced.
    // CONTROL: seen red through control_batch.sh, phase keptScreen, and green restored:
    //       backend/daemon/wallpaper_manager_scenes.cpp dropStaleSceneSessionLocked() keeping a
    //       screen in its old scene whenever the new wallpaper is a scene -> this line.
    //       T68a, 2026-12-20: NOT seen red since an apply starts a scene over: that break now fails earlier checks and the phase
    //       ends before this one; kept to a kept screen alone it leaves the phase green.
    //       T76c, 2026-12-24, red: backend/daemon/wallpaper_manager.cpp renderPassLocked() committing a new scene without a
    //       note with the note of the one before -> this line.
    const uint64_t beforeJoin = rig.generation(0);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", shared, 0, own);
    outcome = await(0, 9, [&](const nlohmann::json& entry) {
        return entry.value("path_literal", "") == shared && entry.value("generation", uint64_t{0}) > beforeJoin;
    });
    give({});
    const std::string keptLast = outcome.empty() && builds() == 15 ? await(1, 9, noted) : "screen 0 did not join: " + outcome;
    check(keptLast.empty(), "a screen given values that would be a ninth scene is kept, before its wallpaper is replaced");
    if (!keptLast.empty()) {
        std::fprintf(stderr, "  monitor 1 before its wallpaper was replaced: %s; %zu builds\n", keptLast.c_str(), builds());
    } else {
        const std::string replacement = library.item(movingItem(1)).string();
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", replacement, 1, {});
        outcome = await(1, 9, [&](const nlohmann::json& entry) { return entry.value("path_literal", "") == replacement && notNoted(entry); });
        const bool gone = outcome.empty() && configNoteOf(1).empty() && builds() == 16;
        check(gone, "a kept screen given another wallpaper loses its note, with only that wallpaper started over");
        if (!gone) std::fprintf(stderr, "  monitor 1: %s; note %s; %zu builds\n", outcome.c_str(), noteOf(1).c_str(), builds());
        if (gone) keptAtOddPath();
    }

    rig.stop();
    const bool handed = frames >= 50 && first == 2 && second == 5;
    check(handed, "one hand-over line per consumer however many frames it takes, and one again for each session the screen joins");
    if (!handed) std::fprintf(stderr, "  %zu lines for monitor 0 over %llu frames, %zu for monitor 1\n", first, static_cast<unsigned long long>(frames), second);
}

// GOAL: a scene wallpaper, its colour and its text setting values are written to config.json and a
//       daemon started on that file alone draws the scene again with them (P4.191).
// WHY-THIS-SHAPE: two daemons on one scratch HOME and state folder, the second given nothing over
//       the bus but the screen it had: what it shows can only have come from the file.
// CONTROL: seen red through control_batch.sh, phase restart, and green restored:
//       backend/daemon/wallpaper_properties.cpp propertyFromText(key, text) answering nothing for a
//       scene.* key -> "the saved setting value is the one drawn after a restart".
void restart(NameWatcher& names, const we_item::Library& library) {
    wallpaperx::testing::ScratchDir home("scene-restart");
    if (!home.ok()) {
        harnessFailure("no scratch directory for the restart phase");
        return;
    }
    const std::vector<std::string> env = {home.env(), home.stateEnv()};
    const std::string item = library.item(kTintItem).string();
    {
        Rig rig(names, env);
        if (!rig.up()) return;
        screen(rig, 0, "SCN-R", 200, 100);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0,
                                                        {{"scene.tint", sdbus::Variant(std::string("#00ff00"))},
                                                         {"scene.caption", sdbus::Variant(std::string("kept words"))}});
        check(rig.awaitFrame(0, 0), "the scene is drawn before the restart");
        rig.stop();
    }
    Rig rig(names, env);
    if (!rig.up()) return;
    check(rig.awaitFrame(0, 0), "the saved scene is drawn again after a restart");
    const nlohmann::json entry = rig.wallpaper(0);
    check(entry.value("type", "") == "scene" && entry.value("path_literal", "") == item, "the saved wallpaper is the scene item");
    checkPixel(rig.centre(0), kGreen, "the saved setting value is the one drawn after a restart");
    check(entry.contains("properties") && entry["properties"].is_object() &&
              entry["properties"].value("scene.caption", "") == "kept words",
          "a saved text setting value comes back after a restart");
    rig.stop();
}

// GOAL: a scene that cannot be read or drawn fails as other wallpapers do, with its reason in
//       last_error and the daemon alive: a folder with no project.json is refused when set; an item
//       with no package and one outside steamapps/workshop/content/431960 each leave their own
//       reason; a missing shader compiler is the daemon's fault (P4.192, P4.193).
// WHY-THIS-SHAPE: the outside-a-library reason is matched on the words only that refusal has: the
//       next refusal down, for an install that is not there, also says "Steam library".
// CONTROL: each seen red through control_batch.sh, phase errors, and green restored:
//       backend/daemon/wallpaper_manager.cpp, the request check refusing nothing for a scene -> "a
//       folder with no project.json is refused when it is set"; backend/daemon/scene_wallpaper.cpp
//       steamappsHolding() answering a folder for any place (re-run 2026-12-22) -> "an item outside a Steam library says
//       so in last_error". Not controlled, left for the failure-handling round: the no-package
//       reason, the good scene after bad ones, the missing compiler and the health report.
void errors(NameWatcher& names, const we_item::Library& library, const fs::path& scratch) {
    const auto errorOf = [](Rig& rig, int monitor, const std::string& item) {
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, monitor, {});
        return rig.awaitOutcome(monitor, 0);
    };
    {
        Rig rig(names);
        if (!rig.up()) return;
        const std::string refused = wallpaperx::testing::errorNameFrom([&] {
            wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", (scratch / "nowhere").string(), 0, {});
        });
        check(refused == kInvalidArgs, "a folder with no project.json is refused when it is set");

        const std::string noPackage = errorOf(rig, 1, library.item(kNoPackageItem).string());
        check(noPackage.find("scene.pkg") != std::string::npos, "an item with no package says so in last_error");

        // The same item outside any Steam library: its install cannot be found from it.
        const fs::path loose = scratch / "loose";
        std::error_code ec;
        fs::create_directories(loose, ec);
        fs::copy(library.item(kTintItem), loose, fs::copy_options::recursive, ec);
        if (ec || !fs::is_regular_file(loose / "project.json", ec) || !fs::is_regular_file(loose / "scene.pkg", ec)) {
            harnessFailure("could not copy the item to " + loose.string() + " for the outside-a-library case");
        } else {
            const std::string outside = errorOf(rig, 2, loose.string());
            check(outside.find("not in a Steam library's Workshop folder") != std::string::npos,
                  "an item outside a Steam library says so in last_error");
            if (outside.find("not in a Steam library's Workshop folder") == std::string::npos) {
                std::fprintf(stderr, "  last_error: %s\n", outside.c_str());
            }
        }

        const std::string fine = errorOf(rig, 3, library.item(kTintItem).string());
        check(fine.empty(), "the daemon still draws a good scene after the bad ones");

        // GOAL: an item whose library folder is spelled SteamApps is drawn; one whose folder at that
        //       level has another name is refused with the Steam library sentence (P4.225).
        // WHY-THIS-SHAPE: real folders of those names, not links to the usual one: the daemon tests
        //       the real path, which a link would resolve back to "steamapps". Both are whole copies
        //       of the library, install included, so the other-named one can only be refused for its
        //       name: with the name test gone it would find its install and be drawn.
        // CONTROL: each seen red through control_batch.sh, phase errors, and green restored, both in
        //       backend/daemon/scene_wallpaper.cpp steamappsHolding(), 2026-12-22: the folder compared exactly
        //       with "steamapps" -> "an item in a library folder spelled SteamApps is drawn"; the
        //       folder's name not tested -> "an item under a folder of another name is refused ...".
        const fs::path steamapps = library.item(kTintItem).parent_path().parent_path().parent_path().parent_path();
        const fs::path capitals = scratch / "capitals" / "SteamApps", named = scratch / "named" / "steamstuff";
        const fs::path inside = fs::path("workshop/content/431960") / kTintItem;
        fs::create_directories(capitals.parent_path(), ec);
        fs::create_directories(named.parent_path(), ec);
        fs::copy(steamapps, capitals, fs::copy_options::recursive, ec);
        if (!ec) fs::copy(steamapps, named, fs::copy_options::recursive, ec);
        if (ec || !fs::is_regular_file(capitals / inside / "scene.pkg", ec) || !fs::is_regular_file(named / inside / "scene.pkg", ec) ||
            !fs::is_directory(named / "common/wallpaper_engine/assets", ec)) {
            harnessFailure("could not copy the library under " + scratch.string() + " for the folder-name cases");
        } else {
            const std::string spelled = errorOf(rig, 4, (capitals / inside).string());
            check(spelled.empty(), "an item in a library folder spelled SteamApps is drawn");
            if (!spelled.empty()) std::fprintf(stderr, "  last_error: %s\n", spelled.c_str());
            const std::string other = errorOf(rig, 5, (named / inside).string());
            check(other.find("not in a Steam library's Workshop folder") != std::string::npos,
                  "an item under a folder of another name is refused with the Steam library sentence");
            if (other.find("not in a Steam library's Workshop folder") == std::string::npos) {
                std::fprintf(stderr, "  monitor 5: %s\n", other.empty() ? "(was drawn)" : other.c_str());
            }
        }
        rig.stop();
    }
    Rig rig(names, {"WALLPAPERX_SHADER_COMPILER=" + (scratch / "no-such-compiler").string()});
    if (!rig.up()) return;
    const std::string noCompiler = errorOf(rig, 0, library.item(kTintItem).string());
    check(noCompiler.find("shader compiler") != std::string::npos, "a missing shader compiler is a clear error on the scene");
    {
        httplib::Client http = wallpaperx::testing::makeClient(wallpaperx::HttpServer::kDefaultPort);
        const wallpaperx::testing::HttpReply health = wallpaperx::testing::get(http, "/health");
        check(health.hasJsonObject() && health.json.value("status", "ok") != "ok",
              "a missing shader compiler is reported as the daemon's own fault");
    }
    rig.stop();
}

// Counts the times an item's scene.pkg is opened, which the daemon does once or more for every build it tries,
// refused ones too, and for nothing else.
class PackageOpens {
public:
    explicit PackageOpens(const fs::path& item) : m_fd(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC)) {
        if (m_fd < 0 || ::inotify_add_watch(m_fd, (item / "scene.pkg").c_str(), IN_OPEN) < 0) {
            harnessFailure("the opens of " + item.string() + "/scene.pkg cannot be watched");
        }
    }
    ~PackageOpens() {
        if (m_fd >= 0) ::close(m_fd);
    }
    PackageOpens(const PackageOpens&) = delete;
    PackageOpens& operator=(const PackageOpens&) = delete;

    // Since the one before.
    int taken() {
        int n = 0;
        alignas(inotify_event) char buffer[4096];
        for (ssize_t got; (got = ::read(m_fd, buffer, sizeof buffer)) > 0;) {
            for (ssize_t at = 0; at < got;) {
                const auto* event = reinterpret_cast<const inotify_event*>(buffer + at);
                n += (event->mask & IN_OPEN) != 0;
                at += ssize_t(sizeof(inotify_event)) + event->len;
            }
        }
        return n;
    }

private:
    int m_fd;
};

// Has `item`'s background preparation over before anything is shown, so that from then on only a build opens its
// package; with its pictures left as they are, so that it is never built again for compressed ones. False, a harness
// fault, when the daemon does not say so: `rig`'s needs a cache folder of its own, where the item is new.
bool preparedOnce(Rig& rig, const std::string& item) {
    setPictureCompression(rig, "off");
    rig.proxy().callMethod("PrepareScenes").onInterface(DbusService::kInterface).withTimeout(60s).withArguments(std::vector<std::string>{item}, false);
    const std::regex said("scene got ready in [^\n]*" + fs::path(item).filename().string());
    for (const auto deadline = Clock::now() + 30s; Clock::now() < deadline; std::this_thread::sleep_for(10ms)) {
        if (std::regex_search(rig.daemon().output(), said)) return true;
    }
    harnessFailure("the item was never got ready in the background");
    return false;
}

// As high quality, in force with nothing chosen, says it: it counts no picture.
// CONTROL: control_batch.sh, T50c, each restored green, backend/daemon/we_render/scene_renderer.cpp budget() refusing nothing at high
//       quality: --phase refusedRebuild -> "FAIL: a scene given back is judged as a new one ..."; refusedCopy -> "FAIL: a screen
//       whose own copy is refused says ..."; daemonLimit -> "FAIL: on a card of 8192 MiB the daemon gives ...".
constexpr const char* kRefusedFor = "this scene's effects and text need 976.6 MiB of graphics memory without its pictures";
constexpr const char* kLimitIs = "the limit for one scene on this graphics card is ";

bool refusedForMemory(const std::string& error) {
    return error.find(kRefusedFor) != std::string::npos && error.find(kLimitIs) != std::string::npos;
}

// GOAL (P4.395, P4.396): a running scene is kept when a screen is connected that it is too large for, through a
//       zoom and a setting too; given back and shown again it is refused with the reason in its status, as the
//       item's fault; it is not tried again by itself, and is when set again; after a restart it is refused at
//       once. Another screen's scene plays on throughout.
// WHY-THIS-SHAPE: the large screen is only named with its size, as one connected is, and shows nothing, so the
//       scene outgrows the limit with no large picture made. "Not tried again" counts opens of the item's
//       package while the other screen draws at least 30 more frames, each a round in which the daemon looks
//       for scenes to build; setting the scene again then has to count, or the counter sees nothing.
// CONTROL: control_batch.sh, T46a, each restored green, --phase refusedRebuild; the two about the limit, now given in
//       buildSceneLocked(), again T50a. In
//       backend/daemon/wallpaper_manager_scenes.cpp: a 4 GiB limit for a scene shown before -> "FAIL: a scene given
//       back is judged as a new one ..."; the same for the first build of a run -> "FAIL: a saved scene past the
//       limit is refused when the daemon starts"; advanceScenesLocked() owing a build to a screen that is not
//       playing -> "FAIL: a refused rebuild is not tried again by itself"; its frames throwing once a large screen
//       is named -> "FAIL: a running scene is kept ..."; findOrBuildSceneSessionLocked() refusing a running scene
//       then, at any pass -> "FAIL: a running scene past the limit is drawn at another zoom", or only where it has
//       new values to apply -> "FAIL: ... is drawn with a setting changed". In backend/daemon/wallpaper_manager.cpp:
//       recordFailureLocked() taking every screen's picture -> "FAIL: another screen's scene plays on ...";
//       classifyFailure() blaming the daemon for an item -> "FAIL: a scene past the limit is the item's fault ...".
//       T52d, the background preparation over first, so that it opens nothing later: findOrBuildSceneSessionLocked()'s
//       `alone` made false -> "FAIL: none of it builds the running scene again"; backend/daemon/we_render/scene_renderer.cpp
//       giving every scene a 4 GiB limit -> "FAIL: nothing was built after the larger screen was connected".
void refusedRebuild(NameWatcher& names, const we_item::Library& library) {
    wallpaperx::testing::ScratchDir home("scene-refused");
    if (!home.ok()) {
        harnessFailure("no scratch directory for the refused rebuild phase");
        return;
    }
    const std::vector<std::string> env = {home.env(), home.stateEnv(), "XDG_CACHE_HOME=" + (home.path() / "cache").string()};
    const std::string item = library.item(kLargeItem).string();
    const auto healthOf = [] {
        httplib::Client http = wallpaperx::testing::makeClient(wallpaperx::HttpServer::kDefaultPort);
        const wallpaperx::testing::HttpReply reply = wallpaperx::testing::get(http, "/health");
        return reply.hasJsonObject() ? reply.json.value("status", std::string("(no status)")) : std::string("(no answer)");
    };
    {
        Rig rig(names, env);
        if (!rig.up() || !preparedOnce(rig, item)) return;
        PackageOpens opens(library.item(kLargeItem));
        screen(rig, 0, "SCN-R0", 64, 32);
        screen(rig, 1, "SCN-R1", 64, 32);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kClockItem).string(), 1, {});
        const bool drawn = rig.awaitFrame(0, 0) && rig.awaitFrame(1, 0);
        check(drawn, "the large scene is drawn while only small screens are known");
        if (!drawn) return;
        check(opens.taken() > 0, "a build opens the item's package");

        screen(rig, 2, "SCN-LARGE", 8000, 8000);
        const uint64_t ranOn = rig.collectFor(0, 600ms);
        check(ranOn > 0 && !rig.wallpaper(0).contains("last_error"), "a running scene is kept when a screen it is too large for is connected");
        uint64_t at = rig.generation(0);
        wallpaperx::testing::setWallpaperProperties(
            rig.proxy(), 0, {{"position", sdbus::Variant(std::string("free"))}, {"position.zoom", sdbus::Variant(4.0)}});
        check(rig.awaitFrame(0, at), "a running scene past the limit is drawn at another zoom");
        at = rig.generation(0);
        wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, {{"scene.extra", sdbus::Variant(true)}});
        check(rig.awaitFrame(0, at), "a running scene past the limit is drawn with a setting changed");
        checkPixel(rig.centre(0), Pixel{255, 255, 255}, "a running scene past the limit shows the setting changed");
        check(rig.built(0) == 1 && opens.taken() == 0, "none of it builds the running scene again");

        wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-R0", false);
        rig.collectFor(1, 6500ms);
        check(givenBack(rig.daemon().output(), "idle").size() == 1, "the hidden scene was given back");
        opens.taken();
        wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-R0", true);
        const auto refusal = [&](uint64_t after) {
            const auto deadline = Clock::now() + 20s;
            std::string error = "(no answer)";
            while (Clock::now() < deadline && !refusedForMemory(error)) {
                rig.watch(2);
                error = rig.awaitOutcome(0, after, 100ms);
            }
            return error;
        };
        const std::string shown = refusal(rig.generation(0) + 1000000);
        check(refusedForMemory(shown), ("a scene given back is judged as a new one when built again: " + shown).c_str());
        const nlohmann::json entry = rig.wallpaper(0);
        check(!entry.value("has_frame", true), "a refused scene leaves no picture on its screen");
        check(healthOf() == "ok", "a scene past the limit is the item's fault, not the daemon's");
        check(opens.taken() > 0, "the refused rebuild was tried");

        const uint64_t others = rig.collectFor(1, 3000ms);
        const int again = opens.taken();
        check(others >= 30 && !rig.wallpaper(1).contains("last_error"), "another screen's scene plays on after a refusal");
        check(again == 0, "a refused rebuild is not tried again by itself");
        std::printf("  %llu frames on the other screen after the refusal, %d opens of the refused item; %s\n",
                    static_cast<unsigned long long>(others), again, shown.c_str());

        // The same call again: what it refuses is a new request, so the error it leaves is its own.
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
        bool tried = false;
        for (const auto deadline = Clock::now() + 10s; !tried && Clock::now() < deadline;) {
            rig.collectFor(1, 100ms);
            tried = opens.taken() > 0;
        }
        check(tried, "a refused scene set again is tried again");
        const std::string set = refusal(0);
        check(refusedForMemory(set), ("a refused scene set again is refused again: " + set).c_str());
        check(rig.built(0) == 1, "nothing was built after the larger screen was connected");
        rig.stop();
    }
    Rig rig(names, env);
    if (!rig.up()) return;
    const std::string login = rig.awaitOutcome(0, 0);
    check(refusedForMemory(login), ("a saved scene past the limit is refused when the daemon starts: " + login).c_str());
    check(rig.awaitFrame(1, 0), "the other screen's saved scene is drawn beside it");
    rig.stop();
}

// GOAL (P4.395, P4.396): of two screens sharing a scene past the limit, one given another setting value keeps the
//       shared picture, with the reason in its status and no error, and its own copy is not tried again, not even
//       by a pass of that screen; given back and shown again, both are refused.
// WHY-THIS-SHAPE: the shared picture is red and the setting would show white at its centre, so the pixel tells which
//       is drawn. A placement change makes a pass that asks for the screen's own values once more, which frames
//       alone do not.
// CONTROL: control_batch.sh, T46a, the last two again T50a, each restored green, --phase refusedCopy, in
//       backend/daemon/wallpaper_manager_scenes.cpp: sceneSessionLocked() passing the refusal on -> "FAIL: a screen
//       whose own copy is refused says ..."; findOrBuildSceneSessionLocked() building again for values that failed
//       -> "FAIL: a screen's own copy that was refused is not tried again"; a 4 GiB limit for a scene shown before,
//       but not for the copy -> "FAIL: both screens of a shared scene given back are refused ...".
//       T52d, the background preparation over first, again: building again for values that failed.
void refusedCopy(NameWatcher& names, const we_item::Library& library) {
    wallpaperx::testing::ScratchDir home("scene-copy-refused");
    if (!home.ok()) {
        harnessFailure("no scratch directory for the refused copy phase");
        return;
    }
    Rig rig(names, {"XDG_CACHE_HOME=" + (home.path() / "cache").string()});
    const std::string item = library.item(kLargeItem).string();
    if (!rig.up() || !preparedOnce(rig, item)) return;
    PackageOpens opens(library.item(kLargeItem));
    screen(rig, 0, "SCN-C0", 64, 32);
    screen(rig, 1, "SCN-C1", 64, 32);
    if (!applyTogether(rig, item, {0, 1})) return;
    for (const int monitor : {0, 1}) {
        const bool drawn = rig.awaitFrame(monitor, 0);
        check(drawn, "both screens are drawn before a larger one is known");
        if (!drawn) return;
    }
    check(rig.built(0) + rig.built(1) == 1, "the two screens share one build of the large scene");
    screen(rig, 2, "SCN-LARGE", 8000, 8000);
    opens.taken();

    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 1, {{"scene.extra", sdbus::Variant(true)}});
    const auto noteOf = [&](int monitor) {
        const nlohmann::json entry = rig.wallpaper(monitor);
        return entry.contains("scene") && entry["scene"].is_object() ? entry["scene"].value("settings_not_applied", std::string()) : std::string();
    };
    std::string note;
    for (const auto deadline = Clock::now() + 20s; note.empty() && Clock::now() < deadline;) {
        rig.watch(2);
        note = noteOf(1);
        std::this_thread::sleep_for(20ms);
    }
    check(note.starts_with("this screen's setting values are not applied") && refusedForMemory(note),
          ("a screen whose own copy is refused says its setting is not applied, and why: " + note).c_str());
    check(noteOf(0).empty(), "the other screen of the shared scene says nothing of it");
    check(opens.taken() > 0, "the screen's own copy was tried");

    uint64_t at = rig.generation(1);
    wallpaperx::testing::setWallpaperProperties(
        rig.proxy(), 1, {{"scene.extra", sdbus::Variant(true)}, {"position", sdbus::Variant(std::string("fit"))}});
    check(rig.awaitFrame(1, at), "the screen keeping the shared picture is drawn again when laid out anew");
    const uint64_t both[] = {rig.collectFor(0, 1500ms), rig.collectFor(1, 1500ms)};
    const int again = opens.taken();
    check(both[0] >= 10 && both[1] >= 10, "both screens of the shared scene play on after the refusal");
    check(again == 0, "a screen's own copy that was refused is not tried again");
    const std::optional<Pixel> centre = rig.centre(1);
    if (centre) check(centre->g < 40 && centre->b < 40, "the screen keeps the shared picture, not its own setting's");
    const nlohmann::json entry = rig.wallpaper(1);
    check(!entry.contains("last_error") && entry.value("has_frame", false), "keeping the shared picture is no error");
    std::printf("  %llu and %llu frames after the refusal, %d opens of the item\n", static_cast<unsigned long long>(both[0]),
                static_cast<unsigned long long>(both[1]), again);

    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-C0", false);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-C1", false);
    std::this_thread::sleep_for(6500ms);
    check(givenBack(rig.daemon().output(), "idle").size() == 1, "the shared scene was given back once both screens were hidden");
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-C0", true);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-C1", true);
    for (const int monitor : {0, 1}) {
        const std::string error = rig.awaitOutcome(monitor, rig.generation(monitor) + 1000000, 20s);
        check(refusedForMemory(error), ("both screens of a shared scene given back are refused when shown: " + error).c_str());
    }
    rig.stop();
}

// GOAL (P4.391): the daemon gives a scene the limit of the card it runs on.
// WHY-THIS-SHAPE: a library preloaded into the daemon tells it its card has 8 GiB, or 4: this card's own 12 give the
//       most any card gets, which a number written into the daemon would give too. The limit is read from the
//       refusal, the one place the daemon says it.
// CONTROL: control_batch.sh, T50a, each restored green, --phase daemonLimit:
//       backend/daemon/wallpaper_manager_scenes.cpp buildSceneLocked() building with 768 MiB ->
//       "FAIL: on a card of 8192 MiB the daemon gives ...".
void daemonLimit(NameWatcher& names, const we_item::Library& library) {
    for (const auto& [card, limit] : {std::pair{"8192", "512.0 MiB"}, {"4096", "320.0 MiB"}}) {
        const char* inherited = std::getenv("LD_PRELOAD");
        const std::string preload = (inherited != nullptr && *inherited != '\0' ? std::string(inherited) + ":" : std::string()) + WALLPAPERX_CARD_MEMORY_SHIM;
        Rig rig(names, {"LD_PRELOAD=" + preload, std::string("WALLPAPERX_TEST_CARD_MIB=") + card});
        if (!rig.up()) return;
        screen(rig, 0, "SCN-L0", 64, 32);
        screen(rig, 1, "SCN-LARGE", 8000, 8000);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kLargeItem).string(), 0, {});
        const std::string error = rig.awaitOutcome(0, 0);
        check(refusedForMemory(error) && error.find(std::string(kLimitIs) + limit) != std::string::npos,
              (std::string("on a card of ") + card + " MiB the daemon gives a scene " + limit + ": " + error).c_str());
        rig.stop();
    }
}

// Whether the package names nothing that moves a picture: no particle, keyframe, script or effect, no sprite sheet's frame table and
// no shader reading the time. JSON and shaders lie in it as they are written.
bool holdsStill(const std::string& package) {
    for (const char* moves : {"\"particle\"", "\"animation\"", "\"script\"", "TEXS000", "g_Time"}) {
        if (package.contains(moves)) return false;
    }
    constexpr std::string_view kEffects = "\"effects\"";
    for (std::size_t at = package.find(kEffects); at != std::string::npos; at = package.find(kEffects, at + 1)) {
        const std::size_t first = package.find_first_not_of(" \t\r\n:[", at + kEffects.size());
        if (first == std::string::npos || package[first] != ']') return false;
    }
    return true;
}

// The largest of the user's scenes that holdsStill(), so that its first frame is worth timing; empty without one.
std::string stillItem(const fs::path& workshop) {
    std::vector<std::pair<std::uintmax_t, fs::path>> packages;
    std::error_code ec;
    for (fs::directory_iterator it(workshop, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code none;
        const std::uintmax_t size = fs::file_size(it->path() / "scene.pkg", none);
        if (!none) packages.emplace_back(size, it->path());
    }
    std::ranges::sort(packages, std::greater<>());
    for (const auto& [size, item] : packages) {
        std::ifstream in(item / "scene.pkg", std::ios::binary);
        std::string package(size, '\0');
        if (in.read(package.data(), std::streamsize(size)) && holdsStill(package)) return item.filename().string();
    }
    return {};
}

// GOAL: the user's own items apply through the daemon: a still one is drawn once, a keyframed one
//       and a sprite-sheet one keep being drawn at the rate their motion asks. Reports how long the
//       first frame takes with the shader cache empty and filled, the frames drawn and the daemon's
//       processor share over 10 s, and its memory.
// WHY-THIS-SHAPE: validation off and a consumer collecting every frame, the first included (a still
//       scene has no other, and uncollected it is given back after 5 s, not 30), so the figures are
//       those of a desktop showing the wallpaper; each item starts from a shader cache folder of
//       its own, so "empty" is true of all three. Processor time and the memory after the textures
//       went back are printed, not graded: neither has a bound a correct daemon cannot cross.
//       The still item is the largest whose package holds nothing that moves (holdsStill()), read from the files and not asked of
//       the daemon, whose answer is what is graded; a named item stopped being still once its particles were drawn.
// CONTROL: the three still-scene checks below; the moving items' checks have none run. On the still item as now chosen, control_batch.sh
//       2026-12-22 (T70e), restored green, --phase realItems: "moving" always true (i_moving) and the frame's own time as the next
//       change (i_ever), both in backend/daemon/wallpaper_manager_scenes.cpp -> the same lines red.
void realItems(NameWatcher& names) {
    const char* root = std::getenv("WALLPAPERX_TEST_STEAMAPPS");
    const fs::path workshop = root ? fs::path(root) / "workshop/content/431960" : fs::path();
    std::error_code ec;
    if (!root || !*root || !fs::is_directory(workshop, ec)) {
        wallpaperx::testing::notVerified("the real-item phase", "WALLPAPERX_TEST_STEAMAPPS names no steamapps folder with Wallpaper Engine items");
        return;
    }
    struct Item {
        std::string id;
        const char* kind;
        bool moves;
    };
    const std::string still = stillItem(workshop);
    if (still.empty()) wallpaperx::testing::notVerified("a real still scene", "none of the user's scenes holds nothing that moves");
    std::printf("scene_wallpaper_test: the still scene is %s\n", still.empty() ? "none" : still.c_str());
    const Item items[] = {{still, "still", false}, {"3002120692", "keyframed", true}, {"2896906752", "sprite sheets", true}};
    const long tick = ::sysconf(_SC_CLK_TCK);
    for (const Item& item : items) {
        if (item.id.empty()) continue;
        const fs::path folder = workshop / item.id;
        if (!fs::is_directory(folder, ec)) {
            wallpaperx::testing::notVerified("a real item", item.id + " is not among the user's items");
            continue;
        }
        // A shader cache of the item's own, empty at its first start: what the install's shared
        // shaders cost is then counted for every item, not only the first.
        const char* cacheHome = std::getenv("XDG_CACHE_HOME");
        const fs::path cache = fs::path(cacheHome ? cacheHome : "") / ("real-item-" + item.id);
        if (!cacheHome || !*cacheHome || fs::exists(cache, ec)) {
            harnessFailure("no empty shader cache folder for the real item " + item.id);
            return;
        }
        const auto epoch = [] {
            return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        };
        double firstFrameMs[2] = {0, 0};
        for (int run = 0; run < 2; ++run) {
            Rig rig(names, {"XDG_CACHE_HOME=" + cache.string()}, false);
            if (!rig.up()) return;
            screen(rig, 0, "REAL", 2560, 1440);
            const Usage idle = usageOf(rig.daemon().pid());
            const auto asked = Clock::now();
            wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", folder.string(), 0, {});
            // To the frame in the client's hands, as the plugin takes it.
            const bool drawn = rig.collectFirst(0, 120s);
            firstFrameMs[run] = std::chrono::duration<double, std::milli>(Clock::now() - asked).count();
            check(drawn, (std::string("the real ") + item.kind + " scene " + item.id + " is drawn").c_str());
            if (!drawn) {
                std::fprintf(stderr, "  last_error: %s\n", rig.wallpaper(0).value("last_error", "").c_str());
                break;
            }
            if (run == 0) {
                // GOAL: the background preparation costs a still scene on screen one more picture, when its compressed
                //       pictures come, and no more; started again, it is drawn from them at once.
                // WHY-THIS-SHAPE: the first start is waited out until the preparation says it is done, so the second, which
                //       finds shaders and copies made, has nothing to change: its "never again" stays exactly that.
                // CONTROL: control_batch.sh, T52d, NVIDIA, restored green, phase realItems: backend/daemon/wallpaper_manager_scenes.cpp
                //       drawSceneLocked() recording the frame's own time as the next change (r_ever) -> "FAIL: a real still scene is
                //       drawn once more ..., and never again" and "... drawn once and never again"; backend/daemon/scene_preparer.cpp
                //       not telling of the copies, with the first build not taking them (r_noswap) -> "FAIL: ... is got ready while
                //       it is shown, and takes its compressed pictures" and "... started again is drawn from its compressed pictures".
                const auto said = [&](const char* what) { return rig.daemon().output().find(what) != std::string::npos; };
                const auto comes = [&](const char* what) {
                    for (const auto deadline = Clock::now() + 60s; Clock::now() < deadline;) {
                        if (said(what)) return true;
                        rig.collectFor(0, 50ms);
                    }
                    return false;
                };
                const bool ready = comes("scene got ready in");
                const bool copied = ready && !said(", 0 pictures compressed");
                const bool swapped = copied && comes("scene given back: compressed pictures");
                check(ready && swapped == copied, (std::string("the real ") + item.kind + " scene is got ready while it is shown, and takes its compressed pictures").c_str());
                if (!item.moves) {
                    rig.collectFor(0, 3s);
                    const bool once = copied && rig.generation(0) == 2 && rig.built(0) == 2;
                    check(once, "a real still scene is drawn once more for its compressed pictures, and never again");
                    if (!once) std::fprintf(stderr, "  picture %llu, %zu builds\n", static_cast<unsigned long long>(rig.generation(0)), rig.built(0));
                }
                continue;
            }

            const nlohmann::json entry = rig.wallpaper(0);
            const pid_t pid = rig.daemon().pid();
            const Usage start = usageOf(rig.daemon().pid());
            const double fromEpoch = epoch();
            const auto from = Clock::now();
            const uint64_t frames = rig.collectFor(0, 10s);
            const double seconds = std::chrono::duration<double>(Clock::now() - from).count();
            const Usage end = usageOf(rig.daemon().pid());
            const double share = 100.0 * static_cast<double>(end.ticks - start.ticks) / static_cast<double>(tick) / seconds;
            std::printf("MEASURED real scene %s: daemon pid %d collected from %.1f to %.1f (seconds since the epoch)\n", item.id.c_str(),
                        static_cast<int>(pid), fromEpoch, epoch());
            std::printf("MEASURED real scene %s (%s) at 2560x1440: first frame %.0f ms with an empty shader cache, %.0f ms with "
                        "it filled; %llu frames in %.1f s (%.1f a second); daemon processor %.2f%% of one core; resident "
                        "memory %ld MiB before, %ld MiB after, peak %ld MiB; %s\n",
                        item.id.c_str(), item.kind, firstFrameMs[0], firstFrameMs[1], static_cast<unsigned long long>(frames), seconds,
                        static_cast<double>(frames) / seconds, share, idle.rssKb / 1024, end.rssKb / 1024, end.peakKb / 1024,
                        entry.contains("scene") ? entry["scene"].dump().c_str() : "no scene status");
            // CONTROL (control_batch.sh, phase realItems, T36c; backend/daemon/wallpaper_manager_scenes.cpp):
            //       toJson() writing "moving": true -> "FAIL: the real still scene's status says whether
            //       it moves", the still item still built "still".
            check(entry.contains("scene") && entry["scene"].value("moving", !item.moves) == item.moves,
                  (std::string("the real ") + item.kind + " scene's status says whether it moves").c_str());
            if (item.moves) {
                check(frames >= 50 && frames <= 620, (std::string("the real ") + item.kind + " scene keeps being drawn, within the cap").c_str());
            } else {
                // CONTROL (control_batch.sh, phase realItems, T36c; backend/daemon/wallpaper_manager_scenes.cpp):
                //       drawSceneLocked() recording a next change at the frame's own time, not nextChange()
                //       -> this line and "...keeps its one frame..."; the sceneLeftAt->moves test dropped
                //       from the rebuild owed a scene with no session -> only "...keeps its one frame after
                //       its textures were given back", the item built a third time after "still kept".
                check(frames == 0, "a real still scene is drawn once and never again");
                check(count(rig.daemon().output(), "pictures compressed where there is a copy") == 1 && rig.built(0) == 1,
                      "a real still scene started again is drawn from its compressed pictures, built once");
                // Thirty seconds after its one frame its textures go back; the picture stays.
                std::this_thread::sleep_for(22s);
                const Usage freed = usageOf(rig.daemon().pid());
                std::printf("MEASURED real still scene %s: resident memory %ld MiB once its textures were given back, "
                            "%ld clock ticks of processor time in the 22 s before; given back by %.1f\n",
                            item.id.c_str(), freed.rssKb / 1024, freed.ticks - end.ticks, epoch());
                check(rig.generation(0) == 1, "a real still scene keeps its one frame after its textures were given back");
            }
            const std::string output = rig.stop();
            const auto lines = std::count(output.begin(), output.end(), '\n');
            std::size_t served = 0;
            for (std::size_t at = output.find("served generation"); at != std::string::npos;
                 at = output.find("served generation", at + 1)) {
                ++served;
            }
            std::printf("MEASURED real scene %s: the daemon wrote %lld log lines in all for %llu frames collected, %zu of them "
                        "a hand-over's\n",
                        item.id.c_str(), static_cast<long long>(lines), static_cast<unsigned long long>(frames) + 1, served);
        }
    }
}

// A box of a frame, [x0, x1) x [y0, y1).
struct Box {
    uint32_t x0, y0, x1, y1;
};

// The mean of R, G and B over each of `boxes` in the newest frame `monitor` serves, read as the plugin
// reads it; nothing when the frame cannot be fetched or read, or is not `width` x `height`.
std::optional<std::vector<double>> servedMeans(Rig& rig, int monitor, uint32_t width, uint32_t height,
                                               std::initializer_list<Box> boxes) {
    const auto frame = rig.served(monitor, "a real scene frame's pixels");
    if (!frame || frame->bgra.empty()) return std::nullopt;
    if (frame->width != width || frame->height != height) {
        check(false, "the real scene's frame is the screen's size");
        std::fprintf(stderr, "  served %ux%u, screen %ux%u\n", frame->width, frame->height, width, height);
        return std::nullopt;
    }
    const std::vector<unsigned char>& bgra = frame->bgra;
    std::vector<double> means;
    for (const Box& box : boxes) {
        double sum = 0;
        for (uint32_t y = box.y0; y < box.y1; ++y) {
            for (uint32_t x = box.x0; x < box.x1; ++x) {
                const unsigned char* p = bgra.data() + (std::size_t(y) * width + x) * 4;
                sum += (p[0] + p[1] + p[2]) / 3.0;
            }
        }
        means.push_back(sum / (double(box.x1 - box.x0) * (box.y1 - box.y0)));
    }
    return means;
}

// GOAL (P4.298): a real scene whose glow is on by its own setting's default -- Steam Summer Sale, 3000562427,
//       "enablebloom" on, no scene.* key sent, as the app sends it -- is served with the glow: the deck
//       chair's box is brighter than with the setting turned off, a dark part far from anything bright
//       the same.
// WHY-THIS-SHAPE: the spawned daemon and the frame the plugin would be handed, since the glow reaching the
//       screen depends on the daemon's own path (settings from the item, the session, the screen's view)
//       that an offscreen render skips. The same screen with the setting off is the reference, so the
//       check needs no picture stored. Read after two seconds of frames, so it is the scene as it plays,
//       not only its first frame. Wallpaper Engine's own glow adds about 8.6 of 255 on the chair
//       (docs/phase4/M3c); 3 levels on the box's mean is well under that and far over the noise between
//       frames on a part of the scene nothing moves (measured: 0.05). The "without" mark is read after
//       SetWallpaperProperties returns: the call raises the monitor's request number before it answers,
//       and a clock frame commits only while that number is serviced (wallpaper_manager.cpp's clock
//       round re-checks it under the commit's lock), so any later frame has the setting applied. A mark
//       read before the call could be passed by a glowing clock frame already in flight.
// CONTROL: control_batch.sh, scene_wallpaper_real_items --phase realGlow,
//       backend/daemon/we_render/scene_renderer.cpp (T39a, NVIDIA, each restored green): record()'s glow
//       block made `false && ...`
//       -> "FAIL: Steam Summer Sale's deck chair is served with its glow when no setting is sent";
//       glowDraws() giving the combine pass Blend::Add -> "FAIL: the glow leaves a dark part far from
//       anything bright as it is". The mark's order has no control: a glowing in-flight frame is a race
//       no deterministic break produces.
void realGlow(NameWatcher& names) {
    const char* root = std::getenv("WALLPAPERX_TEST_STEAMAPPS");
    const fs::path folder = root ? fs::path(root) / "workshop/content/431960/3000562427" : fs::path();
    std::error_code ec;
    if (!root || !*root || !fs::is_directory(folder, ec)) {
        wallpaperx::testing::notVerified("the real glow phase", "Steam Summer Sale (3000562427) is not among the user's items");
        return;
    }
    constexpr uint32_t kWidth = 2560, kHeight = 1440;
    // In a Cover frame of this size: the deck chair, and the dark water bed far below anything bright.
    constexpr Box kChair{930, 390, 1180, 575};
    constexpr Box kFar{1700, 1000, 1900, 1100};
    Rig rig(names);
    if (!rig.up()) return;
    screen(rig, 0, "REAL", kWidth, kHeight);
    const WireProperties position{{"position", sdbus::Variant(std::string("cover"))},
                                  {"position.zoom", sdbus::Variant(1.0)},
                                  {"position.x", sdbus::Variant(0.0)},
                                  {"position.y", sdbus::Variant(0.0)}};
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", folder.string(), 0, position);
    if (!rig.awaitFrame(0, 0, 120s)) {
        check(false, "Steam Summer Sale is drawn");
        rig.stop();
        return;
    }
    rig.collectFor(0, 2s);
    const auto on = servedMeans(rig, 0, kWidth, kHeight, {kChair, kFar});

    WireProperties off = position;
    off.emplace("scene.enablebloom", sdbus::Variant(false));
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, off);
    const uint64_t before = rig.generation(0);
    const bool redrawn = rig.awaitFrame(0, before);
    check(redrawn, "turning Steam Summer Sale's glow off draws a new frame");
    const auto without = redrawn ? servedMeans(rig, 0, kWidth, kHeight, {kChair, kFar}) : std::nullopt;
    if (on && without) {
        std::printf("MEASURED real glow 3000562427 at %ux%u: deck chair mean %.2f with the glow, %.2f without; dark water bed "
                    "%.2f, %.2f\n",
                    kWidth, kHeight, (*on)[0], (*without)[0], (*on)[1], (*without)[1]);
        check((*on)[0] - (*without)[0] >= 3.0, "Steam Summer Sale's deck chair is served with its glow when no setting is sent");
        check(std::abs((*on)[1] - (*without)[1]) < 1.0, "the glow leaves a dark part far from anything bright as it is");
    }
    rig.stop();
}

// GOAL (P4.651, P4.652, P4.713): the service says of a scene what the user misses of it, on each screen that shows it, that settings are left out, and while what a scene saves cannot be written that it is forgotten, each in the app's words and only while it is so; each change off a request brings one ConfigChanged, and while nothing changes there is none; of a scene
//       that is fully done there is no note.
// WHY-THIS-SHAPE: the spawned daemon, listened to as the app does: each status is read after its notice, so one sent too early shows the old. The scene goes on moving through the quiet at the end, so a notice for each frame is seen. Two screens of one scene change at one moment, which is one notice, not two; one that saves something is each screen's own, so it is looked at on one screen. A file stands where the folder of what
//       is saved would be, taken away while the script waits with its second value.
// CONTROL: control_batch.sh 2026-12-24 (T76b), each restored green, --phase notesTold. backend/daemon/wallpaper_manager_scenes.cpp: that settings are left out not sent (n_left) -> "FAIL: each screen is told what is missing there, and of the settings left out"; the end of an animation not asked about (n_end) ->
//       "FAIL: as an animation switches a layer off, one notice comes and the sentence is taken back"; every note owed at each frame (n_every) -> "FAIL: no notice while nothing changes"; the settings note always sent (n_empty) -> "FAIL: a scene that is fully done has an empty sentence and no note".
//       2026-12-27 (T84), Lavapipe: n_left and n_end again; backend/daemon/we_render/scene_renderer.cpp toTell() answering the first time alone (n_one) -> "FAIL: each screen is told what is missing there, ...".
//       2026-12-27 (T85a), Lavapipe: n_left again. That what is saved cannot be written: snapshot() in backend/daemon/wallpaper_manager.cpp not asking the stores (n_unsaid), and backend/daemon/scene_storage.cpp telling nobody (n_silent) -> "FAIL: while what a script saves cannot be written, one notice comes and it is told"; a store never found written again there (n_stays) -> "FAIL: once it is written, one
//       notice comes ..."; the note for every scene that may save (n_always, backend/daemon/wallpaper_manager_scenes.cpp) -> "FAIL: a scene that saved nothing yet has no note of it".
// COVERAGE-ASSERT: a run too slow to see the scene before its first change is the harness's failure.
void notesTold(NameWatcher& names, const we_item::Library& library) {
    we_item::Files files = {{"shaders/plain.vert", we_item::kVertex},
                            {"shaders/plain.frag", we_item::kPlain},
                            {"materials/white.tex", we_item::texture({255, 255, 255, 255})},
                            {"fonts/block.ttf", wallpaperx::testing::blockFont()}};
    we_item::addLayerKind(files, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
    const std::string item = library.item(kNotesItem).string();
    // Off for good at 5 s.
    if (!library.addItem(kNotesItem, R"({"type": "scene", "file": "scene.json", "title": "Notes", "general": {"properties": {
                             "extra": {"type": "bool", "text": "Extra", "value": false}, "dial": {"type": "dial", "text": "Dial", "value": 1}}}})", files,
                         we_item::sceneJson(R"({"id": 1, "text": "A", "font": "fonts/block.ttf", "pointsize": 2.4, "origin": "50 25 0", "spacing": "wide"},
                             {"id": 2, "image": "models/white.json", "origin": "20 25 0", "size": "10 10", "perspective": true, "angles": "0.5 0 0",
                              "visible": {"animation": {"c0": [{"frame": 0, "value": 1}, {"frame": 50, "value": 0}], "options": {"fps": 10, "length": 50, "mode": "single"}}, "value": true}},
                             {"id": 3, "image": "models/white.json", "origin": "80 25 0", "size": "10 10", "alpha": {"value": 1,
                              "script": "export function update(v) { return 0.5 + 0.5 * (engine.runtime % 1); }"}})")) ||
        // The first value saved at 2 s, the second at 8 s and elsewhere: a file is not written again at once.
        !library.addItem(kSavesItem, R"({"type": "scene", "file": "scene.json", "title": "Saves"})", files,
                         we_item::sceneJson(R"({"id": 1, "image": "models/white.json", "origin": "80 25 0", "size": "10 10", "alpha": {"value": 1,
                              "script": "export function update(v) { if (engine.runtime >= 2) localStorage.set('a', 1, localStorage.LOCATION_GLOBAL); if (engine.runtime >= 8) localStorage.set('b', 1); return 0.5 + 0.5 * (engine.runtime % 1); }"}})"))) {
        return harnessFailure("the scenes with notes could not be written");
    }
    // A file where the folder of what scripts save would be: nothing can be written there, by root either.
    const wallpaperx::testing::ScratchDir home("notes");
    const fs::path inTheWay = home.preservedDir() / "scene-storage";
    std::error_code ec;
    fs::create_directories(inTheWay.parent_path(), ec);
    if (ec || !we_item::writeFile(inTheWay, "in the way")) return harnessFailure("the folder of what scripts save could not be blocked");
    Rig rig(names, {"WALLPAPERX_SCENE_SCRIPTS=" WALLPAPERX_SCENE_SCRIPTS_PATH, home.stateEnv()});
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    std::atomic<int> notices{0};
    const std::unique_ptr<sdbus::IProxy> listener = sdbus::createProxy(sdbus::ServiceName{DbusService::kBusName}, sdbus::ObjectPath{DbusService::kObjectPath});
    listener->uponSignal("ConfigChanged").onInterface(DbusService::kInterface).call([&notices] { ++notices; });
    // Until so many were heard, collecting both screens; false where they were not in time.
    const auto heard = [&](int wanted, std::chrono::milliseconds most) {
        for (const auto until = Clock::now() + most; Clock::now() < until; std::this_thread::sleep_for(10ms)) {
            rig.watch(2);
            if (notices.load() >= wanted) return true;
        }
        return false;
    };
    const auto told = [&](int monitor) {
        const nlohmann::json entry = rig.wallpaper(monitor);
        if (!entry.contains("scene") || !entry["scene"].is_object()) return std::string("(no scene)");
        const nlohmann::json& scene = entry["scene"];
        return scene.value("partly_supported", std::string("(absent)")) + "|" + scene.value("settings_left_out", std::string("-")) + "|" + scene.value("choices_forgotten", std::string("-"));
    };
    const std::string apart = "partly supported, not drawn yet: text spacing", tilted = "tilted layers", left = "|Some of its settings cannot be changed here.",
                      forgotten = "|What you move or choose inside this wallpaper is forgotten when WallpaperX restarts.";
    const auto both = [&](const std::string& want, const std::string& what, bool also = true) {
        const std::string first = told(0), second = told(1);
        const bool ok = also && first == want && second == want;
        check(ok, what.c_str());
        if (!ok) std::fprintf(stderr, "  %d notices; the one screen: \"%s\"\n  the other: \"%s\"\n", notices.load(), first.c_str(), second.c_str());
    };

    screen(rig, 0, "SCN-N0", 200, 100);
    screen(rig, 1, "SCN-N1", 400, 100);
    if (!applyTogether(rig, item, {0, 1})) return;
    for (const int monitor : {0, 1}) {
        if (!rig.awaitFrame(monitor, 0)) return check(false, "both screens draw the scene with notes");
    }
    const auto drawn = Clock::now();
    heard(1 << 20, 400ms);
    const int before = notices.load();
    both(apart + ", " + tilted + left + "|-", "each screen is told what is missing there, and of the settings left out");
    if (Clock::now() - drawn > 3s) return harnessFailure("too slow a run to see the scene before its first change");

    heard(before + 1, 15s);
    both(apart + left + "|-", "as an animation switches a layer off, one notice comes and the sentence is taken back", notices.load() == before + 1);
    uint64_t frames = rig.generation(0);
    heard(1 << 20, 1500ms);
    check(notices.load() == before + 1 && rig.generation(0) > frames, "no notice while nothing changes");

    frames = rig.generation(1);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kSavesItem).string(), 1, {});
    if (!rig.awaitFrame(1, frames)) return check(false, "the scene that saves something is drawn");
    const auto saves = Clock::now();
    heard(1 << 20, 500ms);
    const int asked = notices.load();
    const auto kept = [&](const std::string& want, const char* what, int more) {
        const std::string seen = told(1);
        const bool ok = seen == want && notices.load() == asked + more;
        check(ok, what);
        if (!ok) std::fprintf(stderr, "  %d notices, %d before; the screen: \"%s\"\n", notices.load(), asked, seen.c_str());
    };
    kept("|-|-", "a scene that saved nothing yet has no note of it", 0);
    heard(asked + 1, 15s);
    kept("|-" + forgotten, "while what a script saves cannot be written, one notice comes and it is told", 1);
    if (!fs::remove(inTheWay, ec) || Clock::now() - saves > 7s) return harnessFailure("too slow a run, or no way, to let the second value be written");
    heard(asked + 2, 15s);
    kept("|-|-", "once it is written, one notice comes and it is told no more", 2);

    screen(rig, 2, "SCN-N2", 200, 100);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kTintItem).string(), 2, {});
    if (!rig.awaitFrame(2, 0)) return check(false, "the scene that is fully done is drawn");
    check(told(2) == "|-|-", "a scene that is fully done has an empty sentence and no note");
    rig.stop();
}

// ---- a picture, GIF or video of the user's own ------------------------------------------------------------------

// A picture setting whose layer is a square of 40 units in the middle, yellow while none is chosen; `extra` shows a white square at the left.
constexpr const char* kFrameProject = R"({"type": "scene", "file": "scene.json", "title": "Frame", "general": {"properties": {
    "card": {"type": "scenetexture", "text": "Card", "value": "", "order": 1},
    "extra": {"type": "bool", "text": "Extra", "value": false, "order": 2}}}})";
// Of a picture that moves the one frame, as the stock image shaders have it.
constexpr const char* kFrameVertex = R"(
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
bool writeFrameItem(const we_item::Library& library) {
    we_item::Files files = {{"shaders/plain.vert", we_item::kVertex},
                            {"shaders/plain.frag", we_item::kPlain},
                            {"shaders/card.vert", kFrameVertex},
                            {"shaders/card.frag", we_item::kPlain},
                            {"materials/yellow.tex", we_item::texture({255, 255, 0, 255})},
                            {"materials/white.tex", we_item::texture({255, 255, 255, 255})}};
    we_item::addLayerKind(files, "card", R"("shader": "card", "blending": "translucent", "textures": ["yellow"], "usertextures": ["card"])");
    we_item::addLayerKind(files, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
    return library.addItem(kFrameItem, kFrameProject, files,
                           we_item::sceneJson(R"({"id": 1, "image": "models/card.json", "origin": "50 25 0", "size": "40 40"},
                                                 {"id": 2, "image": "models/white.json", "origin": "10 25 0", "size": "10 10",
                                                  "visible": {"user": "extra", "value": false}})"));
}
const Pixel kBlue{0, 0, 255}, kWhite{255, 255, 255}, kBehind{26, 51, 77};

// The newest picture of monitor 0, of 200 by 100, by its pixels; nothing where it cannot be read.
struct Drawn {
    std::optional<Rig::Served> frame;
    explicit Drawn(Rig& rig) : frame(rig.served(0, "a picture of the user's own")) {}
    bool read() const { return frame && !frame->bgra.empty(); }
    std::optional<Pixel> at(uint32_t x, uint32_t y) const {
        if (!read() || x >= frame->width || y >= frame->height) return std::nullopt;
        const unsigned char* p = frame->bgra.data() + (std::size_t(y) * frame->width + x) * 4;
        return Pixel{p[2], p[1], p[0]};
    }
};
std::string colourText(const std::optional<Pixel>& p) { return p ? std::format("{},{},{}", p->r, p->g, p->b) : "unread"; }
// Until the pixel is one of those colours, a decoder's rounding allowed.
bool comesTo(Rig& rig, uint32_t x, uint32_t y, const std::vector<Pixel>& wanted) {
    std::optional<Pixel> last;
    for (const auto until = Clock::now() + 20s; Clock::now() < until; std::this_thread::sleep_for(10ms)) {
        last = Drawn(rig).at(x, y);
        if (std::ranges::any_of(wanted, [&](Pixel one) { return near(last, one, 24); })) return true;
    }
    std::fprintf(stderr, "  %u,%u stayed %s\n", x, y, colourText(last).c_str());
    return false;
}
void chooseCard(Rig& rig, const std::string& file, bool extra = false) {
    WireProperties values;
    if (!file.empty()) values["scene.card"] = sdbus::Variant(file);
    if (extra) values["scene.extra"] = sdbus::Variant(true);
    wallpaperx::testing::setWallpaperProperties(rig.proxy(), 0, values);
}
// How often the pixel went from one of the colours to another within `span`.
int changesAt(Rig& rig, uint32_t x, uint32_t y, const std::vector<Pixel>& colours, std::chrono::milliseconds span) {
    int changes = 0;
    std::optional<std::size_t> last;
    for (const auto until = Clock::now() + span; Clock::now() < until; std::this_thread::sleep_for(10ms)) {
        const auto pixel = Drawn(rig).at(x, y);
        const auto found = std::ranges::find_if(colours, [&](Pixel one) { return near(pixel, one, 24); });
        if (found == colours.end()) continue;
        const auto now = std::size_t(found - colours.begin());
        if (last && *last != now) ++changes;
        last = now;
    }
    return changes;
}

// GOAL (P4.679): a picture chosen for a scene's picture setting fills the layer's shape with its middle, and taken back leaves the wallpaper's own.
// GOAL (P4.680): a chosen GIF moves and a chosen video plays there.
// GOAL (P4.681): the choice is drawn again after the service starts again.
// GOAL (P4.682): with a chosen file that is missing, broken or neither a picture nor a video, the scene goes on being drawn, and what the service says
//       names the file and gives a reason.
// WHY-THIS-SHAPE: the real service and the pictures it hands out. The picture is twice as wide as the square and has four bands: stretched, or cut at either
//       end, puts another band somewhere in the square than the two middle ones, which a picture of one colour would not show. The scene moves by nothing
//       else, so every change of colour is the GIF's or the video's. "Goes on" is another setting drawn while the bad file is chosen. The reason
//       is what is left of the words without the file; what it says is not compared, but that a missing and a broken file do not get the same.
// CONTROL: control_batch.sh 2026-12-26 (T78b), each red on its own line and restored green, Lavapipe, --phase ownPicture: backend/daemon/album_picture_main.cpp, croppedTo() keeping the
//       left end (crop_left) or cutting nothing (crop_none) -> "FAIL: a chosen picture fills the layer's shape, its middle kept"; every GIF taken for
//       a still (gif_still) -> "... a chosen GIF moves (0 changes ..."; backend/daemon/we_render/scene_video.cpp, nextIn() asking for no more pictures (film_still) ->
//       "... a chosen video plays (0 changes ..."; backend/daemon/we_render/scene_renderer.cpp, the last path kept on once none is chosen (kept_on) -> "... taken back, the wallpaper's own ...",
//       the reason left out (no_reason) -> "... the reason given for a missing file ...", a black picture put where the file cannot be read (bad_blank) -> "... with gone.png
//       chosen the wallpaper goes on being drawn"; backend/daemon/wallpaper_manager_scenes.cpp, picturesNotShown() saying nothing (untold) -> "... the user is told that words.png ...";
//       backend/daemon/wallpaper_properties.cpp, usableProperties() dropping paths as the saved settings are read (path_lost) -> "... shown again after a restart".
// COVERAGE-ASSERT: all three bad files are graded.
void ownPicture(NameWatcher& names, const we_item::Library& library, const fs::path& scratch) {
    wallpaperx::testing::ScratchDir home("scene-own-picture");
    const fs::path video = fs::path(WALLPAPERX_VIDEO_ASSET_DIR) / "scene_count.mp4", files = scratch / "own pictures";
    std::error_code ec;
    if (!home.ok() || !writeFrameItem(library)) return harnessFailure("the scene with a picture setting could not be written");
    if (!fs::exists(video, ec)) return wallpaperx::testing::notVerified("P4.679 to P4.682", "no ffmpeg made the video at build time");
    const std::string bands = (files / "bands.png").string(), gif = (files / "moving.gif").string();
    std::vector<unsigned char> rgba;
    for (int i = 0; i < 64 * 32; ++i) {
        const Pixel band = std::array{kRed, kGreen, kBlue, kWhite}[std::size_t(i % 64 / 16)];
        for (const int v : {band.r, band.g, band.b, 255}) rgba.push_back(static_cast<unsigned char>(v));
    }
    wallpaperx::testing::writeRgbaPng(bands, 64, 32, rgba);
    std::ifstream in(bands, std::ios::binary);
    const std::string whole((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string gone = (files / "gone.png").string(), broken = (files / "broken.png").string(), words = (files / "words.png").string();
    if (whole.empty() || !we_item::writeFile(gif, wallpaperx::testing::gif(32, 32, {{{255, 0, 0}, {0, 0, 255}, {0, 0, 0}, {0, 0, 0}}}, 0, {{32, 0}, {32, 1}})) ||
        !we_item::writeFile(broken, whole.substr(0, whole.size() / 2)) || !we_item::writeFile(words, "Neither a picture nor a video.")) {
        return harnessFailure("the files to choose could not be written");
    }

    const std::vector<std::string> env = {home.env(), home.stateEnv()};
    // The two middle bands and nothing else in the square, from 60,10 to 140,90.
    const auto middleKept = [](Rig& rig) {
        const Drawn drawn(rig);
        bool ok = drawn.read();
        for (const uint32_t y : {14u, 50u, 86u}) {
            for (const uint32_t x : {64u, 80u, 96u}) ok = ok && near(drawn.at(x, y), kGreen, 24);
            for (const uint32_t x : {104u, 120u, 136u}) ok = ok && near(drawn.at(x, y), kBlue, 24);
        }
        ok = ok && near(drawn.at(50, 50), kBehind) && near(drawn.at(150, 50), kBehind);
        if (!ok) std::fprintf(stderr, "  across the middle: %s | %s %s | %s %s | %s\n", colourText(drawn.at(50, 50)).c_str(), colourText(drawn.at(64, 50)).c_str(), colourText(drawn.at(96, 50)).c_str(),
                              colourText(drawn.at(104, 50)).c_str(), colourText(drawn.at(136, 50)).c_str(), colourText(drawn.at(150, 50)).c_str());
        return ok;
    };
    {
        // On a card ffmpeg's decoder raises its one known message; excused by id, for this one service alone. Any other still fails Rig's check.
        // CONTROL: 2026-12-26, backend/daemon/we_render/scene_renderer.cpp, a vkCmdSetLineWidth(cmd, 5) before each draw -> red on the card,
        //       "drawing scenes raised no Vulkan validation message"; green restored.
        const fs::path excused = home.path() / "vk_layer_settings.txt";
        if (!we_item::writeFile(excused, std::string("khronos_validation.message_id_filter = ") + wallpaperx::testing::kExcusedDecoderMessageId + "\n")) {
            return harnessFailure("could not write " + excused.string());
        }
        std::printf("scene_wallpaper_test: ownPicture: %s is excused, being ffmpeg's own\n", wallpaperx::testing::kExcusedDecoderMessageId);
        std::vector<std::string> playing = env;
        playing.push_back("VK_LAYER_SETTINGS_PATH=" + excused.string());
        Rig rig(names, playing);
        if (!rig.up()) return;
        screen(rig, 0, "SCN-O", 200, 100);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kFrameItem).string(), 0, {});
        if (!rig.awaitFrame(0, 0) || !comesTo(rig, 80, 50, {kYellow})) return check(false, "the scene is drawn with its own picture");

        chooseCard(rig, bands);
        check(comesTo(rig, 80, 50, {kGreen, kRed, kBlue, kWhite}) && middleKept(rig), "a chosen picture fills the layer's shape, its middle kept");
        chooseCard(rig, "");
        check(comesTo(rig, 80, 50, {kYellow}), "taken back, the wallpaper's own picture is shown again");

        chooseCard(rig, gif);
        const int moved = comesTo(rig, 80, 50, {kRed, kBlue}) ? changesAt(rig, 80, 50, {kRed, kBlue}, 2s) : 0;
        check(moved >= 3, std::format("a chosen GIF moves ({} changes in 2 s)", moved).c_str());
        chooseCard(rig, video.string());
        // Its top left quarter: red, green, blue and yellow, a second each.
        const int played = comesTo(rig, 80, 30, {kGreen}) ? changesAt(rig, 80, 30, {kRed, kGreen, kBlue, kYellow}, 5s) : 0;
        check(played >= 3, std::format("a chosen video plays ({} changes in 5 s)", played).c_str());

        const auto note = [&] {
            const nlohmann::json entry = rig.wallpaper(0);
            return entry.contains("scene") && entry["scene"].is_object() ? entry["scene"].value("pictures_not_shown", std::string()) : std::string();
        };
        std::vector<std::string> reasons;
        for (const std::string& file : {gone, broken, words}) {
            const std::string name = fs::path(file).filename().string();
            chooseCard(rig, "");
            if (!comesTo(rig, 80, 50, {kYellow})) return check(false, ("the wallpaper's own is shown before " + name).c_str());
            chooseCard(rig, file);
            std::string said;
            for (const auto until = Clock::now() + 20s; Clock::now() < until && said.find(file) == std::string::npos; std::this_thread::sleep_for(20ms)) said = note();
            const bool told = said.find(file) != std::string::npos;
            if (told) said.erase(said.find(file), file.size());
            check(told, ("the user is told that " + name + " is not shown").c_str());
            if (!told) std::fprintf(stderr, "  said: \"%s\"\n", said.c_str());
            reasons.push_back(said);
            chooseCard(rig, file, true);
            const bool goesOn = comesTo(rig, 20, 50, {kWhite});
            check(goesOn && near(Drawn(rig).at(80, 50), kYellow) && !rig.wallpaper(0).contains("last_error"), ("with " + name + " chosen the wallpaper goes on being drawn").c_str());
        }
        check(reasons.size() == 3 && reasons[0] != reasons[1], "the reason given for a missing file is not the one for a broken one");

        chooseCard(rig, bands);
        check(comesTo(rig, 80, 50, {kGreen}), "a picture is chosen before the restart");
        rig.stop();
    }
    Rig rig(names, env);
    if (!rig.up()) return;
    check(rig.awaitFrame(0, 0) && comesTo(rig, 80, 50, {kGreen, kRed, kBlue, kWhite}) && middleKept(rig), "the chosen picture is shown again after a restart");
    rig.stop();
}

}  // namespace

int main(int argc, char** argv) {
    wallpaperx::testing::g_testName = "scene_wallpaper_test";
    if (const std::optional<int> refused = wallpaperx::testing::refuseUnlessPrivateBus()) return *refused;
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (argc > 2 || (argc == 2 && mode != "real-items")) {
        harnessFailure("unknown mode; expected no argument or 'real-items'; no phase was run");
    } else {
        using wallpaperx::testing::guardedPhase;
        using wallpaperx::testing::phaseSelected;
        NameWatcher names;
        if (mode == "real-items") {
            if (phaseSelected("realItems")) guardedPhase("realItems", [&] { realItems(names); });
            if (phaseSelected("realGlow")) guardedPhase("realGlow", [&] { realGlow(names); });
        } else {
            wallpaperx::testing::ScratchDir scratch("scene-wallpaper");
            const std::optional<we_item::Library> library = scratch.ok() ? makeLibrary(scratch.path() / "library") : std::nullopt;
            if (!scratch.ok()) harnessFailure("no scratch directory; no phase was run");
            if (library) {
                if (phaseSelected("settings")) guardedPhase("settings", [&] { settings(names, *library); });
                if (phaseSelected("sharing")) guardedPhase("sharing", [&] { sharing(names, *library); });
                if (phaseSelected("startsOver")) guardedPhase("startsOver", [&] { startsOver(names, *library); });
                if (phaseSelected("carriesOn")) guardedPhase("carriesOn", [&] { carriesOn(names, *library); });
                if (phaseSelected("failedApply")) guardedPhase("failedApply", [&] { failedApply(names, *library); });
                if (phaseSelected("pausing")) guardedPhase("pausing", [&] { pausing(names, *library); });
                if (phaseSelected("frameRates")) guardedPhase("frameRates", [&] { frameRates(names, *library); });
                if (phaseSelected("release")) guardedPhase("release", [&] { release(names, *library); });
                if (phaseSelected("restart")) guardedPhase("restart", [&] { restart(names, *library); });
                if (phaseSelected("errors")) guardedPhase("errors", [&] { errors(names, *library, scratch.path()); });
                if (phaseSelected("refusedRebuild")) guardedPhase("refusedRebuild", [&] { refusedRebuild(names, *library); });
                if (phaseSelected("refusedCopy")) guardedPhase("refusedCopy", [&] { refusedCopy(names, *library); });
                if (phaseSelected("daemonLimit")) guardedPhase("daemonLimit", [&] { daemonLimit(names, *library); });
                if (phaseSelected("ninthScene")) guardedPhase("ninthScene", [&] { ninthScene(names, *library); });
                if (phaseSelected("scenesInUse")) guardedPhase("scenesInUse", [&] { scenesInUse(names, *library); });
                if (phaseSelected("keptScreen")) guardedPhase("keptScreen", [&] { keptScreen(names, *library); });
                if (phaseSelected("keptCanvases")) guardedPhase("keptCanvases", [&] { keptCanvases(names, *library); });
                if (phaseSelected("ownPicture")) guardedPhase("ownPicture", [&] { ownPicture(names, *library, scratch.path()); });
                if (phaseSelected("notesTold")) guardedPhase("notesTold", [&] { notesTold(names, *library); });
            }
        }
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in scene_wallpaper_test's own fixtures or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
