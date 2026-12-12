// SPDX-License-Identifier: GPL-2.0-or-later

// A Wallpaper Engine scene as a wallpaper type, system level: the real daemon, spawned, on the
// private bus ctest gives this entry, given item folders in a synthetic Steam library
// (we_item_fixture.h) and, in the real-items mode, the user's own under WALLPAPERX_TEST_STEAMAPPS,
// read in place.
//
// A CONTROL line that says "none run" marks checks not yet seen failing: the coder's proof that the
// change works, not graded coverage.

#include "daemon/dbus_service.h"
#include "daemon/http_server.h"
#include "tests/client/daemon_client.h"
#include "tests/client/http_probe.h"
#include "tests/client/scratch_dir.h"
#include "tests/name_watcher.h"
#include "tests/served_pixels.h"
#include "tests/spawned_daemon.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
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
    // Nine moving items of their own folders: nine scenes no two screens can share.
    bool moving = trailWritten;
    for (int i = 0; i < kMovingItems; ++i) moving = moving && we_item::addClockItem(library, movingItem(i));
    if (!written || !moving) {
        harnessFailure("could not write the synthetic Steam library under " + root.string());
        return std::nullopt;
    }
    return library;
}

struct Pixel {
    int r = 0, g = 0, b = 0;
};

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

// One spawned daemon and a client that collects its frames as the plugin does.
class Rig {
public:
    // `validated`: the daemon runs the validation layers, which a measurement must not pay for.
    explicit Rig(NameWatcher& names, std::vector<std::string> env = {}, bool validated = true) : m_names(names) {
        env.push_back("WALLPAPERX_VALIDATION=" +
                      std::string(validated && !wallpaperx::testing::validationWaived() ? "1" : "0"));
        m_daemon.emplace(env);
        m_up = m_names.waitFor(true);
        check(m_up, "a fresh daemon takes the bus name");
        if (!m_up) return;
        m_proxy = sdbus::createProxy(sdbus::ServiceName{DbusService::kBusName}, sdbus::ObjectPath{DbusService::kObjectPath});
        m_signals = wallpaperx::testing::subscribeFrameReady(m_frames);
    }
    // No destructor of its own: a phase left early has its failure already, and the members end the
    // daemon (signals and proxy first) without grading a shutdown the phase never reached.

    bool up() const { return m_up; }
    sdbus::IProxy& proxy() { return *m_proxy; }
    SpawnedDaemon& daemon() { return *m_daemon; }

    // How many scenes the daemon has built for `monitor` so far, by its own log line. The line is
    // written before the frame it is built for is drawn, so it is settled once that frame is seen.
    std::size_t built(int monitor) const {
        const std::string output = m_daemon->output();
        const std::string needle = "monitor " + std::to_string(monitor) + " scene built in";
        std::size_t n = 0;
        for (std::size_t at = output.find(needle); at != std::string::npos; at = output.find(needle, at + 1)) ++n;
        return n;
    }

    // The daemon's output when it has stopped cleanly; graded for every phase that reaches its end.
    std::string stop() {
        if (!m_daemon) return {};
        m_signals.reset();
        m_proxy.reset();
        const int exit = m_daemon->shutdown(SIGTERM);
        check(m_daemon->exitedNormally() && exit == 0, "the daemon stops cleanly after drawing scenes");
        check(m_names.waitFor(false), "the bus name is released when the daemon stops");
        std::string output = m_daemon->output();
        check(output.find("[vulkan] ") == std::string::npos, "drawing scenes raised no Vulkan validation message");
        m_daemon.reset();
        return output;
    }

    uint64_t generation(int monitor) {
        const StatusReply status = getStatus(*m_proxy);
        const nlohmann::json* entry = wallpaperx::testing::wallpaperStatus(status, std::to_string(monitor));
        return entry != nullptr && entry->contains("generation") ? (*entry)["generation"].get<uint64_t>() : 0;
    }
    nlohmann::json wallpaper(int monitor) {
        const StatusReply status = getStatus(*m_proxy);
        const nlohmann::json* entry = wallpaperx::testing::wallpaperStatus(status, std::to_string(monitor));
        return entry != nullptr ? *entry : nlohmann::json::object();
    }

    // What `monitor` came to within `patience`: nothing for a frame newer than `after`, its
    // last_error, or "(no answer)". The error first, so a screen showing both reads as failed.
    std::string awaitOutcome(int monitor, uint64_t after, std::chrono::milliseconds patience = 30s) {
        const auto deadline = Clock::now() + patience;
        while (Clock::now() < deadline) {
            const nlohmann::json entry = wallpaper(monitor);
            if (entry.contains("last_error")) {
                const std::string error = entry["last_error"].is_string() ? entry["last_error"].get<std::string>() : "";
                return error.empty() ? "(a last_error with no text)" : error;
            }
            if (entry.value("has_frame", false) && entry.value("generation", uint64_t{0}) > after) return {};
            std::this_thread::sleep_for(20ms);
        }
        return "(no answer)";
    }
    bool awaitFrame(int monitor, uint64_t after, std::chrono::milliseconds patience = 30s) {
        const std::string outcome = awaitOutcome(monitor, after, patience);
        if (!outcome.empty()) std::fprintf(stderr, "  no new frame on monitor %d: %s\n", monitor, outcome.c_str());
        return outcome.empty();
    }

    // The newest frame's centre pixel, the frame given back at once; nothing when it cannot be read.
    // The size is the reply's, so it is reported even where the pixels cannot be mapped.
    std::optional<Pixel> centre(int monitor, uint32_t* width = nullptr, uint32_t* height = nullptr) {
        const std::optional<Served> frame = served(monitor, "a scene frame's pixels");
        if (!frame) return std::nullopt;
        if (width != nullptr) *width = frame->width;
        if (height != nullptr) *height = frame->height;
        if (frame->bgra.empty()) return std::nullopt;
        const unsigned char* p = frame->bgra.data() + (std::size_t(frame->height / 2) * frame->width + frame->width / 2) * 4;
        return Pixel{p[2], p[1], p[0]};
    }

    // The newest frame's size and pixels, read as the plugin reads them, the frame given back at once.
    // Nothing when GetFrame fails (a FAIL); no pixels when they cannot be mapped (NOT VERIFIED, as `what`).
    struct Served {
        uint32_t width = 0, height = 0;
        std::vector<unsigned char> bgra;
    };
    std::optional<Served> served(int monitor, const char* what) {
        Frame frame;
        try {
            frame = wallpaperx::testing::getFrame(*m_proxy, monitor);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
            check(false, "GetFrame answers for a screen that has a frame");
            return std::nullopt;
        }
        std::string why;
        Served out{frame.width, frame.height, wallpaperx::testing::readServedBgra(wallpaperx::testing::layoutOf(frame), why)};
        wallpaperx::testing::releaseFrame(*m_proxy, monitor, frame);
        if (out.bgra.empty()) wallpaperx::testing::notVerified(what, why);
        return out;
    }

    // Collects `monitor`'s frames until one newer than those drawn so far arrives; false after
    // `patience` or when the frame announced cannot be fetched, never true for a stall.
    bool collectUntilNew(int monitor, std::chrono::milliseconds patience = 30s) {
        const uint64_t before = generation(monitor);
        const auto deadline = Clock::now() + patience;
        while (Clock::now() < deadline) {
            if (!m_frames.waitPast(monitor, before, 20ms)) continue;
            try {
                const Frame frame = wallpaperx::testing::getFrame(*m_proxy, monitor);
                wallpaperx::testing::releaseFrame(*m_proxy, monitor, frame);
                return frame.generation > before;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
                return false;
            }
        }
        return false;
    }

    // Takes `monitor`'s first frame as it is announced and gives it back; false on its error or
    // after `patience`.
    bool collectFirst(int monitor, std::chrono::milliseconds patience) {
        const auto deadline = Clock::now() + patience;
        while (Clock::now() < deadline) {
            if (!m_frames.waitPast(monitor, 0, 20ms)) {
                if (wallpaper(monitor).contains("last_error")) return false;
                continue;
            }
            try {
                const Frame frame = wallpaperx::testing::getFrame(*m_proxy, monitor);
                wallpaperx::testing::releaseFrame(*m_proxy, monitor, frame);
                return true;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
                return false;
            }
        }
        return false;
    }

    // Takes and gives back the newest frame of screens 0 to n-1, as their consumers do.
    void watch(int n) {
        for (int i = 0; i < n; ++i) {
            try {
                const Frame frame = wallpaperx::testing::getFrame(*m_proxy, i);
                wallpaperx::testing::releaseFrame(*m_proxy, i, frame);
            } catch (const std::exception&) {
                // No frame yet, or the screen has failed: read from its status by the caller.
            }
        }
    }

    // Collects every frame of `monitor` as it is announced, for `span`; how many new ones were drawn.
    uint64_t collectFor(int monitor, std::chrono::milliseconds span) {
        const uint64_t before = generation(monitor);
        uint64_t seen = before;
        const auto until = Clock::now() + span;
        while (Clock::now() < until) {
            if (!m_frames.waitPast(monitor, seen, 20ms)) continue;
            try {
                const Frame frame = wallpaperx::testing::getFrame(*m_proxy, monitor);
                seen = std::max(seen, frame.generation);
                wallpaperx::testing::releaseFrame(*m_proxy, monitor, frame);
            } catch (const std::exception& e) {
                // Only a fetched frame moves `seen`, so going on would call GetFrame back to back.
                std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
                check(false, "a frame announced by the daemon can be fetched");
                std::this_thread::sleep_until(until);
                break;
            }
        }
        return generation(monitor) - before;
    }

private:
    NameWatcher& m_names;
    std::optional<SpawnedDaemon> m_daemon;
    bool m_up = false;
    std::unique_ptr<sdbus::IProxy> m_proxy;
    FrameReadyLog m_frames;
    std::unique_ptr<sdbus::IProxy> m_signals;
};

bool near(const std::optional<Pixel>& got, Pixel want, int tolerance = 4) {
    return got && std::abs(got->r - want.r) <= tolerance && std::abs(got->g - want.g) <= tolerance &&
           std::abs(got->b - want.b) <= tolerance;
}

void checkPixel(const std::optional<Pixel>& got, Pixel want, const std::string& what) {
    if (!got) return;  // reported where the read failed
    const bool ok = near(got, want);
    check(ok, what.c_str());
    if (!ok) std::fprintf(stderr, "  got %d %d %d, wanted %d %d %d\n", got->r, got->g, got->b, want.r, want.g, want.b);
}

std::size_t count(const std::string& text, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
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

void screen(Rig& rig, int monitor, const std::string& name, uint32_t width, uint32_t height) {
    wallpaperx::testing::setMonitorOutput(rig.proxy(), monitor, name);
    wallpaperx::testing::setOutputSize(rig.proxy(), name, width, height);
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
//       is not drawn again"; toJson(SceneStatus) without "keyframed" -> "GetStatus carries ...";
//       shared/we_project.cpp settingValue()'s Bool case returning nothing (re-run 2026-12-09, T33b,
//       NVIDIA) -> "a checkbox setting ..."; backend/daemon/wallpaper_properties.cpp: the 64 and 2048 comparisons moved one
//       up and one down -> the four limit lines, `key.ends_with(kSpeed)` -> "an item setting named
//       like a daemon key is accepted"; text allowed under any key there AND in
//       backend/daemon/dbus_service.cpp's reading of the call (either alone refuses it, and that
//       break alone was not red) -> "text under a key ...". The size, /config, wrong-kind, slider
//       and text checks and upper-case hex have blocks of their own below.
void settings(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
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
              scene.value("partly_supported", "x").empty() && scene.value("keyframed", -1) == 0 &&
              scene.value("sprite_sheets", -1) == 0 && scene.value("time_shaders", -1) == 0,
          "GetStatus carries a still, fully drawn scene's status, all five fields");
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
// CONTROL: each seen red through control_batch.sh, phase sharing, and green restored, all in
//       backend/daemon/wallpaper_manager_scenes.cpp findOrBuildSceneSessionLocked(): without the
//       `sharing(item->opened, wanted, 0)` join -> "two screens with the same item and values share
//       one build"; `members.size() == 1` made `>= 1` -> "other values cost the screen given them
//       exactly one more build"; without the `sharing(session.opened, wanted, in.id)` join -> "a
//       screen given the shared values again joined ...". backend/daemon/wallpaper_manager.cpp
//       targetSizeLocked() ignoring the reported size -> "each screen is drawn at its own size".
//       Not controlled: the placement rounds. The three findOrBuildSceneSessionLocked() breaks re-run
//       T36a (the joins now go through `showing`): each held.
void sharing(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    const std::string item = library.item(kTintItem).string();
    screen(rig, 0, "SCN-A", 200, 100);
    screen(rig, 1, "SCN-B", 100, 100);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 1, {});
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
    // CONTROL: seen red through control_batch.sh, phase sharing, and green restored:
    //       backend/daemon/wallpaper_manager_scenes.cpp leaveSceneSessionLocked() not calling
    //       logSceneGivenBack() -> this line.
    const std::vector<GivenBack> left = givenBack(output, "last screen left");
    const bool leftOk = left.size() == 2 && givenBack(output).size() == 2 && left[0].monitors == "1" && left[1].monitors == "1" &&
                        left[0].after && left[1].after;
    check(leftOk, "each return to the shared scene gives back the screen's own, logged as 'last screen left'");
    if (!leftOk) printGivenBack(output);
}

// GOAL (P4.263): a scene whose effects keep canvases is built once per screen showing it, never
//       shared; a second screen given it starts at the first screen's scene time, not at nothing;
//       and a screen whose session was given back while hidden carries on from its own time when
//       shown, not from the other screen's, which has run on.
// WHY-THIS-SHAPE: the item's layer paints its clock (red = seconds * 25.5) through a kept target, so
//       a frame says what its session's clock read. The first screen plays 2 s (red about 51) before
//       the second is given the item: a clock from nothing reads a few at its first frame. The hidden
//       screen stays hidden 6.5 s while the first is collected, so the first's clock is about 165
//       ahead of it when it is shown again; the bound of 45 on the shown screen's gain separates them.
// CONTROL: control_batch.sh, phase keptCanvases (T36a, each restored green), in
//       backend/daemon/wallpaper_manager_scenes.cpp findOrBuildSceneSessionLocked(): `showing` joining
//       kept-canvas sessions too -> "FAIL: a kept-canvas scene on two screens is built once for each";
//       the peer start removed -> "FAIL: a second screen ... starts at the first screen's scene time"
//       (51, then 0); resumeAt yielding to a peer -> "FAIL: a screen built again for a kept-canvas scene
//       carries on from its own time ..." (68 when hidden, 239 shown).
// COVERAGE-ASSERT: each clock comparison requires the earlier reading to be at least 30, so two
//       clocks both at nothing cannot pass as two in step.
void keptCanvases(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    const std::string item = library.item(kTrailItem).string();
    screen(rig, 0, "SCN-K0", 64, 32);
    screen(rig, 1, "SCN-K1", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    check(rig.awaitFrame(0, 0), "the kept-canvas scene is drawn on the first screen");
    rig.collectFor(0, 2000ms);
    const std::optional<Pixel> first = rig.centre(0);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", item, 1, {});
    check(rig.awaitFrame(1, 0), "the kept-canvas scene is drawn on the second screen");
    const std::optional<Pixel> second = rig.centre(1);
    check(rig.built(0) == 1 && rig.built(1) == 1, "a kept-canvas scene on two screens is built once for each");
    const bool inStep = first && second && first->r >= 30 && second->r >= first->r - 3 && second->r - first->r <= 64;
    check(inStep, "a second screen given a kept-canvas scene starts at the first screen's scene time");
    if (first && second) std::printf("  red %d on the first screen, %d at the second's first frame\n", first->r, second->r);

    rig.collectFor(1, 500ms);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K1", false);
    std::this_thread::sleep_for(200ms);
    const std::optional<Pixel> hidden = rig.centre(1);
    rig.collectFor(0, 6500ms);
    wallpaperx::testing::setOutputVisible(rig.proxy(), "SCN-K1", true);
    check(rig.collectUntilNew(1), "the hidden screen is drawn again once shown");
    const std::optional<Pixel> shown = rig.centre(1);
    const std::optional<Pixel> other = rig.centre(0);
    check(rig.built(1) == 2, "the hidden screen's session was given back and is built again when shown");
    const bool own = hidden && shown && hidden->r >= 30 && shown->r >= hidden->r && shown->r - hidden->r <= 45;
    check(own, "a screen built again for a kept-canvas scene carries on from its own time, not the other screen's");
    if (hidden && shown && other) {
        std::printf("  red %d when hidden, %d when shown again; the other screen %d\n", hidden->r, shown->r, other->r);
    }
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
//       backend/daemon/scene_sessions.h SceneSession::stop() keeping runningSince -> "the scene's
//       clock stood still while the wallpaper is paused"; backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() with a quarter of the interval -> "... drawn at the frame-rate cap,
//       not faster"; backend/daemon/wallpaper_manager.cpp motionLocked() without pausedLocked() ->
//       "no frame is drawn while the wallpaper is paused" (dropping only the clock round's own
//       `motion != Motion::Playing` test was not red: playingSeqLocked() stops the draw as well);
//       backend/daemon/wallpaper_manager.cpp setOutputVisible() recording every report as shown ->
//       "no frame is drawn while the screen is hidden" (the pause break never reaches that path).
//       Not controlled: the lower bound of 30 frames, the unwatched stop.
// COVERAGE-ASSERT: each clock comparison requires a reading of at least 20 before the stop, so a
//       clock set back to nothing cannot pass as one that stood.
void pausing(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
    screen(rig, 0, "SCN-P", 64, 32);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(kClockItem).string(), 0, {});
    check(rig.awaitFrame(0, 0), "a moving scene produces a frame");
    const nlohmann::json entry = rig.wallpaper(0);
    check(entry.contains("scene") && entry["scene"].value("moving", false) && entry["scene"].value("time_shaders", 0) == 1,
          "GetStatus says the scene moves and why");

    const uint64_t playing = rig.collectFor(0, 1000ms);
    std::printf("MEASURED scene pacing: %llu frames in 1 s at the default 60 a second cap\n",
                static_cast<unsigned long long>(playing));
    check(playing >= 30 && playing <= 66, "a scene whose shader moves with the time is drawn at the frame-rate cap, not faster");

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
// CONTROL: each seen red through control_batch.sh, phase release, and green restored, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: `built.elapsed = *resumeAt` made `= 0` (re-run
//       T36a: red 84 when hidden, 0 after) -> "a scene built again carries on from the time it stopped at";
//       advanceScenesLocked() using idleReleaseAt() for a watched still scene too -> "a still scene
//       on a watched screen is kept past the five seconds ..."; its releaseSceneSessionLocked() call
//       replaced by a later wake -> "a still scene is built again by the first change after its
//       thirty seconds".
// COVERAGE-ASSERT: the carried-clock check requires a reading of at least 60 before the hide and a
//       second build for that screen, so it cannot pass with nothing rebuilt or nothing to compare.
void release(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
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
    //       backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked(): a watched still scene
    //       kept `std::chrono::seconds(20)` in place of `m_config.stillKeptFor` -> "... thirty
    //       seconds after its last draw, not sooner"; idleReleaseAt()'s answer less 3 s -> "... five
    //       seconds after its last draw, not sooner"; SceneGivenBack::Idle passed for both -> both
    //       lines; releaseSceneSessionLocked() logging a second, "failed", line after its own ->
    //       "nothing else is given back in this phase".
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
//       not-tried test made `false &&` -> "passes that leave the kept screen's values alone
//       attempt no build ..."; the same test without `kept->wanted == wanted` -> "a changed value
//       attempts the build again"; the "keeps its scene" line written at every failure -> "failing
//       attempts in one stay log one line ..."; `kept.reset()` removed -> "the shared values given
//       back remove the note ..."; advanceScenesLocked()'s closing loop never owing a kept screen
//       a pass -> "a slot freed by another screen builds the kept screen's scene ...";
//       joinedSceneSessionLocked() not clearing `served` -> "one hand-over line per consumer ..."
//       (1 line for each screen); the single-member branch of findOrBuildSceneSessionLocked() made
//       `false &&` -> "a kept screen left alone in its scene has its values applied in place ...";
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
// COVERAGE-ASSERT: the hand-over count requires at least 50 frames drawn for the first screen.
void keptScreen(NameWatcher& names, const we_item::Library& library) {
    Rig rig(names);
    if (!rig.up()) return;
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
    for (int i = 0; i < 9; ++i) {
        screen(rig, i, "SCN-K" + std::to_string(i), 64, 32);
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", i < 2 ? shared : library.item(movingItem(i - 2)).string(), i, {});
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

    // Screen 8 takes screen 7's item: its own scene goes, and nothing names screen 1.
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
    // item (one already drawn, so no slot is needed): its values are applied where it is.
    give({});
    outcome = await(1, 9, [&](const nlohmann::json&) { return givenBack(rig.daemon().output(), "last screen left").size() == 3; });
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", library.item(movingItem(6)).string(), 8, {});
    const std::string eighth = await(8, 9, [&](const nlohmann::json&) { return rig.built(8) == 3; });
    const bool fullAgain = outcome.empty() && eighth.empty() && allDrawn(9) && builds() == 12;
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
    const bool inPlace = outcome.empty() && builds() == 12 && shows(1, true);
    check(inPlace, "a kept screen left alone in its scene has its values applied in place, with nothing built");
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
    // WHY-THIS-SHAPE: screen 0 joins screen 1's scene with the same values (no slot needed), screen 1
    //       is then given the item's own values, which would be a ninth scene, so it is kept; its new
    //       wallpaper is an item another screen already draws, so it needs no slot either and the
    //       note can only go because the wallpaper was replaced.
    // CONTROL: seen red through control_batch.sh, phase keptScreen, and green restored:
    //       backend/daemon/wallpaper_manager_scenes.cpp dropStaleSceneSessionLocked() keeping a
    //       screen in its old scene whenever the new wallpaper is a scene -> this line.
    const uint64_t beforeJoin = rig.generation(0);
    wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", shared, 0, own);
    outcome = await(0, 9, [&](const nlohmann::json& entry) {
        return entry.value("path_literal", "") == shared && entry.value("generation", uint64_t{0}) > beforeJoin;
    });
    give({});
    const std::string keptLast = outcome.empty() && builds() == 12 ? await(1, 9, noted) : "screen 0 did not join: " + outcome;
    check(keptLast.empty(), "a screen given values that would be a ninth scene is kept, before its wallpaper is replaced");
    if (!keptLast.empty()) {
        std::fprintf(stderr, "  monitor 1 before its wallpaper was replaced: %s; %zu builds\n", keptLast.c_str(), builds());
    } else {
        const std::string replacement = library.item(movingItem(1)).string();
        wallpaperx::testing::setWallpaperWithProperties(rig.proxy(), "scene", replacement, 1, {});
        outcome = await(1, 9, [&](const nlohmann::json& entry) { return entry.value("path_literal", "") == replacement && notNoted(entry); });
        const bool gone = outcome.empty() && configNoteOf(1).empty() && builds() == 12;
        check(gone, "a kept screen given another wallpaper loses its note, with nothing built");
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
//       assetsFolderFor() answering a folder for any place -> "an item outside a Steam library says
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
        //       backend/daemon/scene_wallpaper.cpp assetsFolderFor(): the folder compared exactly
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

// GOAL: the user's own items apply through the daemon: a still one is drawn once, a keyframed one
//       and a sprite-sheet one keep being drawn at the rate their motion asks. Reports how long the
//       first frame takes with the shader cache empty and filled, the frames drawn and the daemon's
//       processor share over 10 s, and its memory.
// WHY-THIS-SHAPE: validation off and a consumer collecting every frame, the first included (a still
//       scene has no other, and uncollected it is given back after 5 s, not 30), so the figures are
//       those of a desktop showing the wallpaper; each item starts from a shader cache folder of
//       its own, so "empty" is true of all three. Processor time and the memory after the textures
//       went back are printed, not graded: neither has a bound a correct daemon cannot cross.
//       The still item, 1400256011, is one with no effect at all: in this library every scene
//       with an effect drawn reads g_Time, has keyframes or a sprite sheet (renderer motion()
//       per item, T36c). It is the closest to the earlier still item: a 7532-wide canvas, and
//       only particles not drawn. Re-choose it if particles start to be drawn.
// CONTROL: the three still-scene checks below; the moving items' checks have none run.
void realItems(NameWatcher& names) {
    const char* root = std::getenv("WALLPAPERX_TEST_STEAMAPPS");
    const fs::path workshop = root ? fs::path(root) / "workshop/content/431960" : fs::path();
    std::error_code ec;
    if (!root || !*root || !fs::is_directory(workshop, ec)) {
        wallpaperx::testing::notVerified("the real-item phase", "WALLPAPERX_TEST_STEAMAPPS names no steamapps folder with Wallpaper Engine items");
        return;
    }
    struct Item {
        const char* id;
        const char* kind;
        bool moves;
    };
    const Item items[] = {{"1400256011", "still", false}, {"3002120692", "keyframed", true}, {"2896906752", "sprite sheets", true}};
    const long tick = ::sysconf(_SC_CLK_TCK);
    for (const Item& item : items) {
        const fs::path folder = workshop / item.id;
        if (!fs::is_directory(folder, ec)) {
            wallpaperx::testing::notVerified("a real item", std::string(item.id) + " is not among the user's items");
            continue;
        }
        // A shader cache of the item's own, empty at its first start: what the install's shared
        // shaders cost is then counted for every item, not only the first.
        const char* cacheHome = std::getenv("XDG_CACHE_HOME");
        const fs::path cache = fs::path(cacheHome ? cacheHome : "") / (std::string("real-item-") + item.id);
        if (!cacheHome || !*cacheHome || fs::exists(cache, ec)) {
            harnessFailure("no empty shader cache folder for the real item " + std::string(item.id));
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
            if (run == 0) continue;  // the second start finds the shaders compiled

            const nlohmann::json entry = rig.wallpaper(0);
            const pid_t pid = rig.daemon().pid();
            const Usage start = usageOf(rig.daemon().pid());
            const double fromEpoch = epoch();
            const auto from = Clock::now();
            const uint64_t frames = rig.collectFor(0, 10s);
            const double seconds = std::chrono::duration<double>(Clock::now() - from).count();
            const Usage end = usageOf(rig.daemon().pid());
            const double share = 100.0 * static_cast<double>(end.ticks - start.ticks) / static_cast<double>(tick) / seconds;
            std::printf("MEASURED real scene %s: daemon pid %d collected from %.1f to %.1f (seconds since the epoch)\n", item.id,
                        static_cast<int>(pid), fromEpoch, epoch());
            std::printf("MEASURED real scene %s (%s) at 2560x1440: first frame %.0f ms with an empty shader cache, %.0f ms with "
                        "it filled; %llu frames in %.1f s (%.1f a second); daemon processor %.2f%% of one core; resident "
                        "memory %ld MiB before, %ld MiB after, peak %ld MiB; %s\n",
                        item.id, item.kind, firstFrameMs[0], firstFrameMs[1], static_cast<unsigned long long>(frames), seconds,
                        static_cast<double>(frames) / seconds, share, idle.rssKb / 1024, end.rssKb / 1024, end.peakKb / 1024,
                        entry.contains("scene") ? entry["scene"].dump().c_str() : "no scene status");
            // CONTROL (control_batch.sh, phase realItems, T36c; backend/daemon/wallpaper_manager_scenes.cpp):
            //       toJson() writing "moving": true -> "FAIL: the real still scene's status says whether
            //       it moves", 1400256011 still built "still".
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
                // Thirty seconds after its one frame its textures go back; the picture stays.
                std::this_thread::sleep_for(22s);
                const Usage freed = usageOf(rig.daemon().pid());
                std::printf("MEASURED real still scene %s: resident memory %ld MiB once its textures were given back, "
                            "%ld clock ticks of processor time in the 22 s before; given back by %.1f\n",
                            item.id, freed.rssKb / 1024, freed.ticks - end.ticks, epoch());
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
                        item.id, static_cast<long long>(lines), static_cast<unsigned long long>(frames) + 1, served);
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
                if (phaseSelected("pausing")) guardedPhase("pausing", [&] { pausing(names, *library); });
                if (phaseSelected("release")) guardedPhase("release", [&] { release(names, *library); });
                if (phaseSelected("restart")) guardedPhase("restart", [&] { restart(names, *library); });
                if (phaseSelected("errors")) guardedPhase("errors", [&] { errors(names, *library, scratch.path()); });
                if (phaseSelected("ninthScene")) guardedPhase("ninthScene", [&] { ninthScene(names, *library); });
                if (phaseSelected("scenesInUse")) guardedPhase("scenesInUse", [&] { scenesInUse(names, *library); });
                if (phaseSelected("keptScreen")) guardedPhase("keptScreen", [&] { keptScreen(names, *library); });
                if (phaseSelected("keptCanvases")) guardedPhase("keptCanvases", [&] { keptCanvases(names, *library); });
            }
        }
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in scene_wallpaper_test's own fixtures or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
