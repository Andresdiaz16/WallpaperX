// SPDX-License-Identifier: GPL-3.0-or-later

// What happens around a wallpaper while it loads: the other screens keep moving, a load nobody wants any
// more ends, and a death is put down to the right wallpaper (goals P4.364 on). The spawned daemon throughout,
// but for the order of the worker's turns, which no client can see.
//
// No load here is long by luck. One is held by the test, at a place it chooses: a shader compiler that waits
// to be let go (a script in front of the real one), a compiler process stopped with SIGSTOP, or a read that
// does not return (load_stage_shim.cpp). So "while it loads" is a state, not a span of time, and a wait that
// runs out is a failure, never an answer.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "support/test_image.h"
#include "tests/client/daemon_client.h"
#include "tests/client/scratch_dir.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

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
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::scene_rig;

namespace {

// Enough new pictures that none of them can be one already under way when the hold began.
constexpr uint64_t kSeveral = 10;

const Pixel kWhite{255, 255, 255};

// The scenes and stills every phase uses. Each scene has a shader of its own, so its first load compiles.
struct Wallpapers {
    explicit Wallpapers(const fs::path& root) : library(root / "library"), stills(root / "stills") {
        ok = library.addAsset("shaders/unused.frag", we_item::kPlain) && scene("100", 0, true) && scene("200", 0, false);
        // Blue tells them apart; red follows the scene's clock where it moves.
        for (int i = 1; i <= 6; ++i) ok = ok && scene(std::to_string(200 + i), 40 * i, false);
        for (int i = 1; i <= 2; ++i) ok = ok && scene(std::to_string(100 + i), 40 * i, true);
        writeSolidPng(still(1), 640, 360, {0, 200, 0, 255});
        writeSolidPng(still(2), 640, 360, {0, 0, 200, 255});
        writeSolidPng(still(3), 640, 360, {200, 0, 0, 255});
    }

    // A moving scene; moving(0) is the one another screen shows.
    std::string moving(int i) const { return library.item(std::to_string(100 + i)).string(); }
    // One that does not move, of colour (0, 100, 40 * i).
    std::string plain(int i) const { return library.item(std::to_string(200 + i)).string(); }
    static Pixel colour(int i) { return {0, 100, 40 * i}; }
    std::string still(int i) const { return (stills / ("still" + std::to_string(i) + ".png")).string(); }

    we_item::Library library;
    fs::path stills;
    bool ok = false;

private:
    // `extra`, a setting, shows a white square in the middle.
    bool scene(const std::string& id, int blue, bool moves) {
        const std::string shader = std::format(
            "{}void main() {{\n    gl_FragColor = vec4({}, 100.0 / 255.0, {}.0 / 255.0, 1.0);\n}}\n",
            moves ? "uniform float g_Time;\n" : "", moves ? "g_Time * 0.1" : "0.0", blue);
        we_item::Files files = {{"shaders/fill.vert", we_item::kVertex},
                                {"shaders/fill.frag", shader},
                                {"shaders/plain.vert", we_item::kVertex},
                                {"shaders/plain.frag", we_item::kPlain},
                                {"materials/white.tex", we_item::texture({255, 255, 255, 255})}};
        we_item::addLayerKind(files, "fill", R"("shader": "fill", "blending": "normal")");
        we_item::addLayerKind(files, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
        return library.addItem(id, R"({"type": "scene", "file": "scene.json", "title": "Fill", "general": {"properties": {
                                          "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1}}}})",
                               files,
                               we_item::sceneJson(R"({"id": 1, "image": "models/fill.json", "origin": "50 25 0", "size": "100 50"},
                                                     {"id": 2, "image": "models/white.json", "origin": "50 25 0", "size": "10 10",
                                                      "visible": {"user": "extra", "value": false}})"));
    }
};

// One phase's own HOME, the orders given to load_stage_shim.cpp, and the compiler the daemon starts: the
// real one behind a script that notes its process and waits while `compiler-hold` is there.
// The daemon starts two: the loads', and one for the background preparation of scenes, which compiles the same
// programs into the same cache. The script tells them apart by the scheduling policy the preparation runs under
// and passes on (SCHED_IDLE, 5; field 41 of /proc/PID/stat), and notes and holds each under its own name.
class Stage {
public:
    explicit Stage(const char* tag) : m_dir(tag) {
        std::error_code ec;
        fs::create_directories(orders(), ec);
        fs::create_directories(m_dir.path() / "cache", ec);
        const fs::path script = m_dir.path() / "compiler.sh";
        std::ofstream out(script);
        out << "#!/bin/sh\ncd '" << m_dir.path().string() << "'\nread -r stat < /proc/$$/stat\nset -- $stat\n"
            << "if [ \"${41}\" = 5 ]; then who=preparer; else who=compiler; fi\n"
            << "echo $$ >> $who-starts\nwhile [ -e $who-hold ]; do sleep 0.01; done\nexec '"
            << WALLPAPERX_SHADER_COMPILER_PATH << "'\n";
        out.close();
        m_ok = m_dir.ok() && !ec && out;
        fs::permissions(script, fs::perms::owner_all, ec);
        m_ok = m_ok && !ec;
        if (!m_ok) harnessFailure("the phase's scratch directory could not be prepared");
    }

    bool ok() const { return m_ok; }
    fs::path compiler() const { return m_dir.path() / "compiler.sh"; }
    fs::path path() const { return m_dir.path(); }
    // For a daemon on this HOME; the next one given the same starts where it left off.
    std::vector<std::string> env() const {
        const char* inherited = std::getenv("LD_PRELOAD");
        std::string preload = WALLPAPERX_LOAD_STAGE_SHIM;
        if (inherited != nullptr && *inherited != '\0') preload = std::string(inherited) + ":" + preload;
        return {m_dir.env(), m_dir.stateEnv(), "XDG_CACHE_HOME=" + (m_dir.path() / "cache").string(),
                "WALLPAPERX_SHADER_COMPILER=" + compiler().string(), "WALLPAPERX_TEST_STAGE=" + orders().string(), "LD_PRELOAD=" + preload};
    }

    // Written aside and renamed, so the shim never reads half an order.
    void order(const char* name, const std::string& text) {
        std::error_code ec;
        std::ofstream(orders() / "new") << text;
        fs::rename(orders() / "new", orders() / name, ec);
        if (ec) harnessFailure(std::string("the order '") + name + "' could not be given: " + ec.message());
    }
    void hold(const std::string& wallpaper) { order("hold", wallpaper); }
    bool waitHeld(std::chrono::milliseconds patience = 5s) {
        const bool held = waitFor([&] { return fs::exists(orders() / "held"); }, patience);
        if (!held) harnessFailure("the load never reached the read it was to be held at");
        return held;
    }
    bool held() const { return fs::exists(orders() / "held"); }
    void letGo() {
        std::error_code ec;
        fs::remove(orders() / "held", ec);
        fs::remove(orders() / "hold", ec);
        fs::remove(orders() / "hold-decode", ec);
    }
    std::size_t failedImages() const {
        std::error_code ec;
        const auto size = fs::file_size(orders() / "failed-images", ec);
        return ec ? 0 : std::size_t(size);
    }

    void holdCompiler() { std::ofstream(compilerHold()) << "held"; }
    // The preparation's own, so that no program is in the cache before the load that is to be held asks for it.
    void holdPreparer() { std::ofstream(preparerHold()) << "held"; }
    void releaseCompiler() {
        std::error_code ec;
        fs::remove(compilerHold(), ec);
        fs::remove(preparerHold(), ec);
    }
    // The loads' compilers.
    std::vector<pid_t> compilers() const { return pidsIn("compiler-starts"); }
    std::vector<pid_t> preparerCompilers() const { return pidsIn("preparer-starts"); }
    // Stops the running compiler process, so that a program asked of it is not answered.
    bool stopCompiler() {
        const std::vector<pid_t> pids = compilers();
        if (pids.empty() || ::kill(pids.back(), SIGSTOP) != 0) {
            harnessFailure("there is no compiler process to stop");
            return false;
        }
        m_stopped.push_back(pids.back());
        return true;
    }
    // The same for the preparation's, once it is there.
    bool stopPreparerCompiler() {
        if (!waitFor([&] { return !preparerCompilers().empty(); }, 5s) || ::kill(preparerCompilers().back(), SIGSTOP) != 0) {
            harnessFailure("the background preparation has no compiler process to stop");
            return false;
        }
        m_stopped.push_back(preparerCompilers().back());
        return true;
    }
    void resumeCompiler() {
        for (const pid_t pid : m_stopped) ::kill(pid, SIGCONT);
        m_stopped.clear();
    }

    static bool waitFor(const std::function<bool()>& holds, std::chrono::milliseconds patience) {
        const auto deadline = Clock::now() + patience;
        while (!holds()) {
            if (Clock::now() > deadline) return false;
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

private:
    fs::path orders() const { return m_dir.path() / "orders"; }
    fs::path compilerHold() const { return m_dir.path() / "compiler-hold"; }
    fs::path preparerHold() const { return m_dir.path() / "preparer-hold"; }
    std::vector<pid_t> pidsIn(const char* name) const {
        std::ifstream in(m_dir.path() / name);
        std::vector<pid_t> pids;
        for (long pid = 0; in >> pid;) pids.push_back(pid_t(pid));
        return pids;
    }

    ScratchDir m_dir;
    bool m_ok = false;
    std::vector<pid_t> m_stopped;
};

// Made after the daemon, so that a phase left early lets its load go before the daemon is asked to stop.
struct LetGo {
    Stage& stage;
    ~LetGo() {
        stage.letGo();
        stage.resumeCompiler();
        stage.releaseCompiler();
    }
};

// Whether `monitor` came to `several` pictures it did not have, each fetched as the plugin does. By the
// daemon's own picture numbers: it announces a picture again whenever an image comes back to it.
bool getsNewPictures(Rig& rig, int monitor, uint64_t several = kSeveral, std::chrono::milliseconds patience = 3s) {
    // What it was last told of first, as the plugin has by now: the daemon stops drawing for a screen whose picture
    // is left uncollected for long, and one drawn before this call is no new one to wait for.
    try {
        releaseFrame(rig.proxy(), monitor, getFrame(rig.proxy(), monitor));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "  GetFrame(%d) failed: %s\n", monitor, e.what());
    }
    const uint64_t before = rig.generation(monitor);
    const auto deadline = Clock::now() + patience;
    while (Clock::now() < deadline) {
        rig.collectFor(monitor, 50ms);
        if (rig.generation(monitor) >= before + several) return true;
    }
    std::fprintf(stderr, "  monitor %d went from picture %llu to %llu\n", monitor, static_cast<unsigned long long>(before),
                 static_cast<unsigned long long>(rig.generation(monitor)));
    return false;
}

// Whether `monitor` comes to show `want` in its middle, its frames collected meanwhile.
bool comesToShow(Rig& rig, int monitor, Pixel want, std::chrono::milliseconds patience = 10s) {
    std::optional<Pixel> last;
    const auto deadline = Clock::now() + patience;
    while (Clock::now() < deadline) {
        const nlohmann::json entry = rig.wallpaper(monitor);
        if (entry.contains("last_error")) {
            std::fprintf(stderr, "  monitor %d: %s\n", monitor, entry["last_error"].dump().c_str());
            return false;
        }
        if (entry.value("has_frame", false)) last = rig.centre(monitor);
        if (near(last, want)) return true;
        std::this_thread::sleep_for(10ms);
    }
    std::fprintf(stderr, "  monitor %d shows %d %d %d, wanted %d %d %d\n", monitor, last ? last->r : -1, last ? last->g : -1,
                 last ? last->b : -1, want.r, want.g, want.b);
    return false;
}

void give(Rig& rig, int monitor, const char* type, const std::string& path, const WireProperties& properties = {}) {
    setWallpaperWithProperties(rig.proxy(), type, path, monitor, properties);
}

std::size_t givenUp(Rig& rig) { return count(rig.daemon().output(), "given up while it was built: another wallpaper was set"); }

// A second screen showing the moving scene every phase watches.
bool otherScreenMoves(Rig& rig, const Wallpapers& w, int monitor = 1) {
    screen(rig, monitor, "LGW-" + std::to_string(monitor), 64, 32);
    give(rig, monitor, "scene", w.moving(0));
    const bool moves = rig.awaitFrame(monitor, 0) && getsNewPictures(rig, monitor, 3);
    check(moves, "the other screen's scene moves before anything else is loaded");
    return moves;
}

// GOAL (P4.364, P4.366, P4.373): while a scene waits for the shader compiler to start, a video on another
//       screen gets new pictures and they are handed over; replaced there, the load ends with the compiler
//       still starting; and the next wallpaper is compiled by that same process.
// WHY-THIS-SHAPE: the script holds the compiler's first start, the one time a daemon waits for it, so the
//       other screen can only show a video. One process is counted from the script's own notes: two would mean
//       that the start was thrown away with the load that asked for it. The background preparation's compiler is
//       let run and not counted: it is there in every user's daemon, and is asked for at the end.
// CONTROL: control_batch.sh, --phase startHeld, each restored green. backend/daemon/wallpaper_manager_scenes.cpp:
//       the compiler started in place instead of under breaks.await() (start_in_place) -> "FAIL: a video on
//       another screen gets new pictures while a scene waits for the compiler to start"; a new ShaderCompiler
//       made while none has started (start_again) -> "FAIL: the start given up is the one the next wallpaper
//       uses". backend/daemon/pass_breaks.cpp await() not asking the work to stop (no_stop_start) -> "FAIL: a
//       load replaced while the compiler starts ends, the compiler still starting". T52d, the last two again, and
//       the script taking both compilers for the loads' (h_told) -> "FAIL: the start given up is the one ...".
void startHeld(NameWatcher& names, const Wallpapers& w) {
    Stage stage("lgw_start");
    if (!stage.ok()) return;
    const fs::path video = fs::path(WALLPAPERX_VIDEO_ASSET_DIR) / "wallpaper_bands.mp4";
    if (!fs::exists(video)) {
        notVerified("P4.364 (a video beside a held load)", "the video fixture was not generated");
        return;
    }
    stage.holdCompiler();
    // Not validated: the layers have messages about ffmpeg's decoding, graded where the video phases are.
    Rig rig(names, stage.env(), false);
    const LetGo letGo{stage};
    if (!rig.up()) return;
    screen(rig, 1, "LGW-1", 320, 240);
    give(rig, 1, "video", video.string());
    if (!rig.awaitFrame(1, 0)) {
        notVerified("P4.364 (a video beside a held load)", "this device showed no picture of the video");
        rig.stop();
        return;
    }
    screen(rig, 0, "LGW-0", 64, 32);
    give(rig, 0, "scene", w.plain(1));
    if (!Stage::waitFor([&] { return stage.compilers().size() == 1; }, 5s)) {
        harnessFailure("the compiler was never started");
        return;
    }
    check(getsNewPictures(rig, 1), "a video on another screen gets new pictures while a scene waits for the compiler to start");
    give(rig, 0, "scene", w.plain(2));
    const bool ended = Stage::waitFor([&] { return givenUp(rig) == 1; }, 2s) && stage.compilers().size() == 1;
    check(ended, "a load replaced while the compiler starts ends, the compiler still starting");
    stage.releaseCompiler();
    check(comesToShow(rig, 0, Wallpapers::colour(2)), "the wallpaper set last is shown once the compiler has started");
    check(stage.compilers().size() == 1, "the start given up is the one the next wallpaper uses");
    if (!Stage::waitFor([&] { return !stage.preparerCompilers().empty(); }, 5s)) {
        harnessFailure("the background preparation never started a compiler of its own, so the two were not told apart");
    }
    rig.stop();
}

// GOAL (P4.364-P4.367, P4.372): while a program of one screen's scene is compiled, another screen's scene gets
//       new pictures and they are handed over; a hand-over asked for after SetWallpaper waits for that
//       wallpaper; a new size and setting for it do not end its load, and are what it is then shown with;
//       another wallpaper does end it, without waiting for the compiler; and of several set in a row the last
//       is shown.
// WHY-THIS-SHAPE: the compiler process is stopped, so no scene whose programs are not cached can finish: that
//       the replacement, which is cached, is shown while it stays stopped is the proof that the load before it
//       was not waited for -- no time is measured. The early hand-over is asked for on a connection of its
//       own, with a picture already there to be wrongly answered with. The same process count says that the
//       daemon did not get there by giving the stopped compiler up, as it does after five seconds.
// CONTROL: control_batch.sh, --phase compileHeld, each restored green. backend/daemon/pass_breaks.cpp await()
//       running the work in place (await_in_place) -> "FAIL: another screen's scene gets new pictures while a
//       program is compiled"; takeTurn() never answering Replaced (never_replaced) and await() not asking the
//       work to stop (no_stop_compile) -> "FAIL: a replaced load ends without waiting for the compiler".
//       backend/daemon/render_worker.cpp firstToGoAheadLocked() not marking the screen being rendered
//       (order_rendering) -> "FAIL: a hand-over asked for after SetWallpaper waits for that wallpaper".
//       backend/daemon/pass_breaks.cpp takeTurn() taking a newer request for a newer wallpaper (size_ends) ->
//       "FAIL: a new size and setting for the same wallpaper do not end its load". backend/daemon/wallpaper_manager.cpp
//       requestWallpaper() dropping one while another is still to be drawn (later_dropped) -> "FAIL: of several wallpapers
//       set in a row the last is the one shown".
//       T52d, with the background preparation's compiler held from the start, again: await_in_place, no_stop_compile and
//       order_rendering, each to its own line.
void compileHeld(NameWatcher& names, const Wallpapers& w) {
    Stage stage("lgw_compile");
    if (!stage.ok()) return;
    stage.holdPreparer();
    Rig rig(names, stage.env());
    const LetGo letGo{stage};
    if (!rig.up()) return;
    setPictureCompression(rig, "off");
    if (!otherScreenMoves(rig, w)) return;
    screen(rig, 0, "LGW-0", 64, 32);
    give(rig, 0, "scene", w.plain(1));
    const bool first = comesToShow(rig, 0, Wallpapers::colour(1));
    check(first, "the first scene is shown before its replacement is held");
    if (!first || !stage.stopCompiler()) return;
    const uint64_t shown = rig.generation(0);

    give(rig, 0, "scene", w.plain(2));
    std::future<uint64_t> early = std::async(std::launch::async, [] {
        const auto proxy = sdbus::createProxy(sdbus::ServiceName{wallpaperx::DbusService::kBusName},
                                              sdbus::ObjectPath{wallpaperx::DbusService::kObjectPath});
        const Frame frame = getFrame(*proxy, 0);
        releaseFrame(*proxy, 0, frame);
        return frame.generation;
    });
    check(getsNewPictures(rig, 1), "another screen's scene gets new pictures while a program is compiled");
    check(early.wait_for(0s) == std::future_status::timeout, "a hand-over asked for after SetWallpaper waits for that wallpaper");
    stage.resumeCompiler();
    bool answered = false;
    try {
        answered = early.wait_for(10s) == std::future_status::ready && early.get() > shown;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "  the early GetFrame: %s\n", e.what());
    }
    check(answered && comesToShow(rig, 0, Wallpapers::colour(2)), "and is answered with it");

    // Each load from here on is held by stopping the compiler, and is seen to be held by the other screen's
    // pictures going on while this one's number stands.
    const auto loadHeld = [&](int i) {
        if (!stage.stopCompiler()) return false;
        const uint64_t at = rig.generation(0);
        give(rig, 0, "scene", w.plain(i));
        const bool held = getsNewPictures(rig, 1, 5) && rig.generation(0) == at;
        if (!held) harnessFailure("a load was not held at the compiler");
        return held;
    };
    if (!loadHeld(3)) return;
    setOutputSize(rig.proxy(), "LGW-0", 120, 60);
    setWallpaperProperties(rig.proxy(), 0, {{"scene.extra", sdbus::Variant(true)}});
    getsNewPictures(rig, 1, 5);
    const std::size_t builds = rig.built(0);
    stage.resumeCompiler();
    const bool applied = comesToShow(rig, 0, kWhite);
    uint32_t width = 0, height = 0;
    (void)rig.centre(0, &width, &height);
    check(applied && width == 120 && height == 60, "a wallpaper whose size and setting changed while it loaded is shown with both");
    check(givenUp(rig) == 0 && rig.built(0) == builds + 1, "a new size and setting for the same wallpaper do not end its load");

    if (!loadHeld(4)) return;
    give(rig, 0, "scene", w.plain(1));
    const bool replaced = comesToShow(rig, 0, Wallpapers::colour(1), 4s);
    check(replaced && givenUp(rig) == 1 && stage.compilers().size() == 1,
          "a replaced load ends without waiting for the compiler");
    stage.resumeCompiler();

    for (const int i : {4, 5, 2, 6}) give(rig, 0, "scene", w.plain(i));
    const bool last = comesToShow(rig, 0, Wallpapers::colour(6));
    const uint64_t settled = rig.generation(0);
    getsNewPictures(rig, 1, 5);
    check(last && rig.generation(0) == settled && near(rig.centre(0), Wallpapers::colour(6)), "of several wallpapers set in a row the last is the one shown");
    rig.stop();
}

// GOAL (P4.364-P4.366): the same while a wallpaper's file is read, for a scene's package and for a still: the
//       other screen moves on, and the wallpaper set meanwhile is the one shown.
// WHY-THIS-SHAPE: the read itself is held, where nothing can interrupt it, so this is the helper thread's
//       share and not the compiler's. A still's opening and its decoding are two pieces of work, each held.
// CONTROL: control_batch.sh, --phase readHeld, each restored green. backend/daemon/wallpaper_manager_scenes.cpp
//       the item opened in place (open_in_place, again T50a) -> "FAIL: the other screen gets new pictures while a scene's
//       package is read". renderer/renderers/static_renderer.cpp load() opening the image in place
//       (still_in_place) -> "FAIL: the other screen gets new pictures while a still is read"; decoding it in
//       place (decode_in_place) -> "FAIL: the other screen gets new pictures while a still is decoded".
//       backend/daemon/pass_breaks.cpp takeTurn() never answering Replaced (never_replaced_still) -> "FAIL: a
//       still set while another was read is the one shown", for want of the load given up.
//       backend/tests/load_stage_shim.cpp taking the background preparation's reads and not the load's (T52d, h_shim) ->
//       "FAIL (harness): the load never reached the read it was to be held at".
void readHeld(NameWatcher& names, const Wallpapers& w) {
    Stage stage("lgw_read");
    if (!stage.ok()) return;
    Rig rig(names, stage.env());
    const LetGo letGo{stage};
    if (!rig.up() || !otherScreenMoves(rig, w)) return;
    screen(rig, 0, "LGW-0", 64, 32);

    stage.hold(w.plain(1));
    give(rig, 0, "scene", w.plain(1));
    if (!stage.waitHeld()) return;
    check(getsNewPictures(rig, 1), "the other screen gets new pictures while a scene's package is read");
    stage.letGo();
    check(comesToShow(rig, 0, Wallpapers::colour(1)), "the scene is shown once its package is read");

    stage.hold(w.still(1));
    give(rig, 0, "static", w.still(1));
    if (!stage.waitHeld()) return;
    check(getsNewPictures(rig, 1), "the other screen gets new pictures while a still is read");
    give(rig, 0, "static", w.still(2));
    getsNewPictures(rig, 1, 3);
    stage.letGo();
    check(comesToShow(rig, 0, {0, 0, 200}) && givenUp(rig) == 1, "a still set while another was read is the one shown");

    stage.order("hold-decode", w.still(3));
    give(rig, 0, "static", w.still(3));
    if (!stage.waitHeld()) return;
    check(getsNewPictures(rig, 1), "the other screen gets new pictures while a still is decoded");
    stage.letGo();
    check(comesToShow(rig, 0, {200, 0, 0}), "the still is shown once it is decoded");
    rig.stop();
}

// What a daemon started again on `stage` makes of monitor 0: nothing when it shows its wallpaper, or the
// reason it gives.
std::string nextStart(NameWatcher& names, Stage& stage) {
    stage.letGo();
    stage.releaseCompiler();
    Rig rig(names, stage.env());
    const LetGo letGo{stage};
    if (!rig.up()) return "(the next start did not come up)";
    const std::string outcome = rig.awaitOutcome(0, 0, 10s);
    rig.stop();
    return outcome;
}

constexpr const char* kKilledApplying = "the daemon was killed while applying this wallpaper";
constexpr const char* kLimitLines[] = {"teardown deadline passed, exiting now", "shutdown blocked, exiting now"};

bool endedAtTheLimit(const std::string& output) {
    return count(output, kLimitLines[0]) + count(output, kLimitLines[1]) > 0;
}

// GOAL (P4.366, P4.368, P4.369): which ends of the daemon during a load refuse the wallpaper at the next start.
//       Refused: a step still running when the 3 s stop limit ends the daemon, and a daemon killed outright
//       while it works on the wallpaper. Not refused: a stop the load ends in time for, two stop signals with
//       no time between, a stop while a program is compiled, and a lost GPU.
// WHY-THIS-SHAPE: every case from the same held read, differing only in how the daemon ends, and graded on what
//       the next daemon on the same HOME does with the wallpaper, not on the record's file. Where the next
//       start must show it, the daemon is first seen to have ended the way the case says: one that ended in
//       time for another reason would show it too.
// CONTROL: control_batch.sh, --phase <each>, each restored green. backend/daemon/main.cpp: forceExitOnSecondSignal()
//       without stopBlamingWallpapers() (second_signal) -> "FAIL: a load cut off by a second stop signal is
//       not refused: scene". backend/daemon/pass_breaks.cpp await() withdrawing the record before it waits for
//       the work (blame_lost) -> "FAIL: a load still running at the stop limit is refused: scene"; the helper
//       without its BlameScope and the wait for it under an empty one (killed_blameless; the first alone is not
//       red, as the waiting thread carries the blame too) -> "FAIL: a wallpaper being read when the daemon is
//       killed is refused: scene"; abandon() taking four seconds (limit_gone) -> "FAIL: a stop ends in time once the
//       load's step has ended: scene"; abandon() without withdraw(), and backend/daemon/crash_record.cpp
//       leaving the file there and readable at the record's end (record_left) -> "FAIL: a load that ended in time
//       for the stop is not refused: scene"; withdraw() alone left out is not red, as the unwinding is quick.
//       backend/daemon/pass_breaks.cpp await() not asking the work to stop (no_stop_stop,
//       no_stop_lost, no_stop_refused) -> "FAIL: a stop while a program is compiled ends in time", the lost
//       GPU's line, and "FAIL: a wallpaper whose compile a stop ended is not refused". The same
//       break as record_left with backend/daemon/main.cpp onDeviceLost not clearing the blame (lost_refused) ->
//       "FAIL: a wallpaper loading when the GPU was lost is not refused".
void endedWhileLoading(NameWatcher& names, const Wallpapers& w, const std::string& how) {
    for (const bool scene : {true, false}) {
        const std::string kind = scene ? ": scene" : ": still";
        Stage stage("lgw_stop");
        if (!stage.ok()) return;
        const std::string path = scene ? w.plain(1) : w.still(1);
        {
            Rig rig(names, stage.env());
            const LetGo letGo{stage};
            if (!rig.up()) return;
            screen(rig, 0, "LGW-0", 64, 32);
            stage.hold(path);
            give(rig, 0, scene ? "scene" : "static", path);
            if (!stage.waitHeld()) return;
            SpawnedDaemon& daemon = rig.daemon();
            const pid_t pid = daemon.pid();
            ::kill(pid, how == "killed" ? SIGKILL : SIGTERM);
            if (how == "inTime" || how == "twice") {
                std::this_thread::sleep_for(500ms);
                if (daemon.exited() || !stage.held()) {
                    harnessFailure("the daemon did not wait for the held read" + kind);
                    return;
                }
                if (how == "inTime") stage.letGo();
                if (how == "twice") ::kill(pid, SIGTERM);
            }
            const int exit = daemon.waitForExit();
            const std::string output = daemon.output();
            if (how == "inTime") check(daemon.exitedNormally() && exit == 0, ("a stop ends in time once the load's step has ended" + kind).c_str());
            if (how == "twice" && count(output, "asked again, exiting now") != 1) harnessFailure("the second signal is not what ended the daemon" + kind);
            if (how == "atLimit") check(endedAtTheLimit(output), ("a stop that a load's step outlasts is cut off at the limit" + kind).c_str());
        }
        if (!names.waitFor(false)) {
            harnessFailure("the bus name was not released" + kind);
            return;
        }
        const std::string next = nextStart(names, stage);
        if (how == "inTime") check(next.empty(), ("a load that ended in time for the stop is not refused" + kind).c_str());
        if (how == "twice") check(next.empty(), ("a load cut off by a second stop signal is not refused" + kind).c_str());
        if (how == "atLimit") check(next.find(kKilledApplying) != std::string::npos, ("a load still running at the stop limit is refused" + kind).c_str());
        if (how == "killed") check(next.find(kKilledApplying) != std::string::npos, ("a wallpaper being read when the daemon is killed is refused" + kind).c_str());
        if (!next.empty()) std::printf("  %s%s: the next start says: %s\n", how.c_str(), kind.c_str(), next.c_str());
    }
}

// The two ends that need no step to end: the compiler is stopped, and what waits for it can be given up. So is the
// background preparation's, which may be waiting for an answer of its own: the daemon's end is to wait for neither.
// CONTROL: control_batch.sh, T52d, --phase stopCompiling, restored green: backend/daemon/scene_preparer.cpp Pause::await()
//       not passing the stop on to the compile (g_prepstop) -> "FAIL: a stop while a program is compiled ends in time";
//       no_stop_stop again -> the same line.
void endedWhileCompiling(NameWatcher& names, const Wallpapers& w) {
    for (const bool lost : {false, true}) {
        Stage stage("lgw_compile_stop");
        if (!stage.ok()) return;
        {
            Rig rig(names, stage.env());
            const LetGo letGo{stage};
            if (!rig.up() || !otherScreenMoves(rig, w)) return;
            screen(rig, 0, "LGW-0", 64, 32);
            if (!stage.stopCompiler() || !stage.stopPreparerCompiler()) return;
            give(rig, 0, "scene", w.plain(1));
            if (!getsNewPictures(rig, 1, 5) || rig.generation(0) != 0) {
                harnessFailure("the load was not held at the compiler");
                return;
            }
            if (lost) stage.order("lose-device", "x");
            const int exit = lost ? rig.daemon().waitForExit() : rig.daemon().shutdown(SIGTERM);
            const bool ended = rig.daemon().exitedNormally() && exit == (lost ? 75 : 0) && !endedAtTheLimit(rig.daemon().output());
            check(ended, lost ? "a GPU lost while a program is compiled ends the daemon in time, to be started again"
                              : "a stop while a program is compiled ends in time");
            if (!ended) std::fprintf(stderr, "  exit %d\n", exit);
        }
        if (!names.waitFor(false)) {
            harnessFailure("the bus name was not released");
            return;
        }
        std::error_code ec;
        fs::remove(stage.path() / "orders/lose-device", ec);
        const std::string next = nextStart(names, stage);
        check(next.empty(), lost ? "a wallpaper loading when the GPU was lost is not refused" : "a wallpaper whose compile a stop ended is not refused");
        if (!next.empty()) std::fprintf(stderr, "  the next start says: %s\n", next.c_str());
    }
}

// GOAL (P4.370, P4.371): a crash while a wallpaper's own file is read refuses it at the next start, with the
//       signal, though another screen moves meanwhile; a crash in the other screen's drawing while that file is
//       read does not.
// WHY-THIS-SHAPE: the real daemon aborted at the read, and at the other screen's next submission, which can
//       only be its drawing: the load is held before it has anything to submit. The two differ in the thread
//       that dies, so a record that names the load whatever dies fails the second and one that never does the
//       first.
// CONTROL: control_batch.sh, --phase crashes, each restored green. backend/daemon/pass_breaks.cpp: the helper
//       without its BlameScope (helper_blameless) -> "FAIL: a crash while a wallpaper's file is read refuses it:
//       scene"; takeTurn() without its BlameScope (turn_blamed) -> "FAIL: a crash in the other screen's drawing
//       does not refuse the wallpaper being loaded".
//       T52d, with the background preparation's reads left alone by the shim, again: helper_blameless.
void crashes(NameWatcher& names, const Wallpapers& w) {
    for (const int which : {0, 1, 2}) {
        const bool drawing = which == 2;
        const bool scene = which != 1;
        Stage stage("lgw_crash");
        if (!stage.ok()) return;
        const std::string path = scene ? w.plain(1) : w.still(1);
        {
            Rig rig(names, stage.env());
            const LetGo letGo{stage};
            if (!rig.up() || !otherScreenMoves(rig, w)) return;
            screen(rig, 0, "LGW-0", 64, 32);
            stage.order(drawing ? "hold" : "crash-read", path);
            give(rig, 0, scene ? "scene" : "static", path);
            if (drawing) {
                if (!stage.waitHeld()) return;
                stage.order("crash-draw", "x");
            }
            rig.daemon().waitForExit();
            if (rig.daemon().exitedNormally() || rig.daemon().termSignal() != SIGABRT) {
                harnessFailure("the daemon did not die of the abort it was given");
                return;
            }
        }
        if (!names.waitFor(false)) {
            harnessFailure("the bus name was not released");
            return;
        }
        const std::string next = nextStart(names, stage);
        if (drawing) {
            check(next.empty(), "a crash in the other screen's drawing does not refuse the wallpaper being loaded");
        } else {
            const bool refused = next.find("SIGABRT") != std::string::npos && next.find("while applying this wallpaper") != std::string::npos;
            check(refused, (std::string("a crash while a wallpaper's file is read refuses it") + (scene ? ": scene" : ": still")).c_str());
        }
        std::printf("  the next start says: %s\n", next.empty() ? "(shown)" : next.c_str());
    }
}

// GOAL (P4.374): graphics memory running short in the middle of a load frees a scene nothing is due for and the
//       load then succeeds, the freed scene's screen keeping its picture and the moving one moving; memory that
//       stays short fails the load once for each time there was something to free, and no more.
// WHY-THIS-SHAPE: the shim fails the first image made after the held read, the scene's own texture. The relief
//       tries what scenes replaced and kept stills first, of which there are none, so one failure asks for the
//       idle scene. "No more" is read from the failures counted while the other screen draws on: a load tried
//       at every round of the clock would count on with it.
// CONTROL: control_batch.sh, --phase shortage, each restored green. backend/daemon/wallpaper_manager.cpp
//       retryOnShortageLocked() freeing no idle scene (no_idle_relief) -> "FAIL: a load that runs short of
//       memory frees an idle scene and succeeds". backend/daemon/wallpaper_manager_scenes.cpp
//       advanceScenesLocked() asking for a scene without a session at every round (tried_for_ever) -> "FAIL: a
//       load that failed for want of memory is not tried for ever".
//       T52d, pictures left uncompressed, again: no_idle_relief.
void shortage(NameWatcher& names, const Wallpapers& w) {
    Stage stage("lgw_short");
    if (!stage.ok()) return;
    Rig rig(names, stage.env());
    const LetGo letGo{stage};
    if (!rig.up()) return;
    // A scene built again for its compressed pictures would take the failures meant for the load.
    setPictureCompression(rig, "off");
    screen(rig, 2, "LGW-2", 64, 32);
    give(rig, 2, "scene", w.plain(1));
    if (!comesToShow(rig, 2, Wallpapers::colour(1)) || !otherScreenMoves(rig, w)) return;
    screen(rig, 0, "LGW-0", 64, 32);

    const auto shortLoad = [&](int i, std::size_t failures) {
        stage.hold(w.plain(i));
        give(rig, 0, "scene", w.plain(i));
        if (!stage.waitHeld()) return false;
        getsNewPictures(rig, 1, 3);
        stage.order("fail-images", std::string(failures, 'x'));
        stage.letGo();
        return true;
    };
    const uint64_t idleAt = rig.generation(2);
    if (!shortLoad(2, 1)) return;
    const bool loaded = comesToShow(rig, 0, Wallpapers::colour(2));
    check(loaded && count(rig.daemon().output(), "monitor 2 scene given back: memory shortage") == 1 && stage.failedImages() == 1,
          "a load that runs short of memory frees an idle scene and succeeds");
    const nlohmann::json idle = rig.wallpaper(2);
    check(idle.value("has_frame", false) && !idle.contains("last_error") && rig.generation(2) == idleAt,
          "the screen whose idle scene was freed keeps its picture");
    check(getsNewPictures(rig, 1), "the moving screen goes on after the shortage");

    // The scene this screen showed is its own to give up, and nothing else is idle now.
    if (!shortLoad(3, 1000)) return;
    const std::string failed = rig.awaitOutcome(0, rig.generation(0), 10s);
    check(failed.find("(no answer)") == std::string::npos && !failed.empty(), "a load whose memory stays short fails with its reason");
    const std::size_t tried = stage.failedImages();
    check(getsNewPictures(rig, 1, 30), "the moving screen goes on after a load that failed");
    check(tried >= 2 && stage.failedImages() == tried, "a load that failed for want of memory is not tried for ever");
    std::printf("  %zu image creations failed in all; last_error: %s\n", stage.failedImages(), failed.c_str());
    stage.order("fail-images", "");
    rig.stop();
}

// GOAL (P4.375): two screens share a scene and one is given values of its own; while it builds its own copy, the
//       other screen's drawing fails, or the other screen is given another wallpaper. Either way the first comes
//       to show its own values, its clock going on, and the other what it should.
// WHY-THIS-SHAPE: the copy is held at the item's read, after the pass has looked at the shared scene. A failed
//       draw closes that scene and a replaced wallpaper takes its screen out of it, both in the clock's round
//       inside the hold -- so what the pass knew of it is gone when it goes on. Red follows the scene's time:
//       a copy started afresh would read near nothing.
// CONTROL: control_batch.sh, --phase sharedEnds, each restored green. backend/daemon/wallpaper_manager_scenes.cpp:
//       `built.elapsed = *resumeAt` made `= 0` (copy_afresh) -> "FAIL: a screen's own copy of a scene that
//       failed meanwhile carries on from its time"; the shared scene's time made 0 (copy_afresh_left) -> the line
//       for one that was left.
//       T52d, pictures left uncompressed, again: copy_afresh.
// COVERAGE-ASSERT: the clock comparison needs a reading of at least 40 before the copy is asked for.
void sharedEnds(NameWatcher& names, const Wallpapers& w) {
    for (const bool fails : {true, false}) {
        const std::string how = fails ? "failed" : "was left";
        Stage stage("lgw_shared");
        if (!stage.ok()) return;
        Rig rig(names, stage.env());
        const LetGo letGo{stage};
        if (!rig.up()) return;
        setPictureCompression(rig, "off");
        const std::string item = w.moving(1);
        screen(rig, 0, "LGW-0", 64, 32);
        screen(rig, 1, "LGW-1", 64, 32);
        give(rig, 0, "scene", item);
        give(rig, 1, "scene", item);
        if (!rig.awaitFrame(0, 0) || !rig.awaitFrame(1, 0)) return;
        if (!fails && !otherScreenMoves(rig, w, 2)) return;
        const auto red = [&] {
            const auto deadline = Clock::now() + 1800ms;
            while (Clock::now() < deadline) {
                rig.watch(2);
                std::this_thread::sleep_for(10ms);
            }
            return rig.served(0, "the shared scene's picture");
        };
        const auto cornerRed = [](const std::optional<Rig::Served>& frame) { return frame && !frame->bgra.empty() ? int(frame->bgra[2]) : -1; };
        const int before = cornerRed(red());
        if (rig.built(0) + rig.built(1) != 1 || before < 40) {
            harnessFailure("the two screens do not share one scene that has played for a while; red " + std::to_string(before));
            return;
        }
        stage.hold(item);
        setWallpaperProperties(rig.proxy(), 0, {{"scene.extra", sdbus::Variant(true)}});
        if (!stage.waitHeld()) return;
        // Only screen 1 and 2 are collected from here on: a hand-over of screen 0's waits for its load.
        bool ended = false;
        if (fails) {
            stage.order("fail-draws", "x");
            ended = Stage::waitFor([&] { rig.collectFor(1, 20ms); return count(rig.daemon().output(), "scene given back: failed") == 1; }, 3s);
        } else {
            give(rig, 1, "scene", w.plain(1));
            // Every round of the clock looks at every scene, so a third screen's pictures are those rounds.
            ended = getsNewPictures(rig, 2, 5);
        }
        if (!ended) {
            harnessFailure("the shared scene never " + how + " while the copy was held");
            return;
        }
        stage.letGo();
        const bool own = comesToShow(rig, 0, kWhite);
        check(own, ("a screen's own copy of a scene that " + how + " meanwhile is shown with its values").c_str());
        const int after = cornerRed(rig.served(0, "the copy's picture"));
        check(after >= before, ("a screen's own copy of a scene that " + how + " meanwhile carries on from its time").c_str());
        std::printf("  red %d before the copy was asked for, %d on it\n", before, after);
        if (fails) {
            check(getsNewPictures(rig, 1, 3), "the other screen's scene is drawn again after its failure");
        } else {
            check(comesToShow(rig, 1, Wallpapers::colour(1)), "the other screen shows what it was given meanwhile");
        }
        rig.stop();
    }
}

// GOAL (P4.376): a planned restart that falls due while a wallpaper loads waits for the load.
// WHY-THIS-SHAPE: the daemon is asked to restart after two seconds with no screen seen, and no frame is
//       collected; the load is held from before that until well after. That the restart was due is shown by the
//       daemon then leaving by itself, with the planned restart's status, once the load is let go.
// CONTROL: control_batch.sh, --phase plannedRestart, restored green: backend/daemon/render_worker.cpp run()'s last
//       Restart::NotNow made MayPlan (restart_in_break) -> "FAIL: no planned restart while a wallpaper loads".
void plannedRestart(NameWatcher& names, const Wallpapers& w) {
    Stage stage("lgw_restart");
    if (!stage.ok()) return;
    Rig rig(names, stage.env(), true, {"--restart-after", "2", "--restart-quiet", "1"});
    const LetGo letGo{stage};
    if (!rig.up()) return;
    screen(rig, 0, "LGW-0", 64, 32);
    stage.hold(w.plain(1));
    give(rig, 0, "scene", w.plain(1));
    if (!stage.waitHeld()) return;
    std::this_thread::sleep_for(4s);
    check(!rig.daemon().exited() && count(rig.daemon().output(), "the service manager to start the daemon again") == 0,
          "no planned restart while a wallpaper loads");
    stage.letGo();
    const bool left = Stage::waitFor([&] { return rig.daemon().exited(); }, 8s);
    const int exit = left ? rig.daemon().waitForExit() : -1;
    check(left && rig.daemon().exitedNormally() && exit == 79, "the planned restart that fell due during the load follows it");
}

// GOAL (P4.372, P4.377): while a load is held, a due picture waits for at most one queued job; what is asked
//       about the screen being loaded, or after a render queued for its own screen, waits its turn, and runs
//       after that render; what is asked about another screen, or before such a render, does not wait.
// WHY-THIS-SHAPE: the worker itself, in this process, since a client cannot tell a job from the round after it.
//       Every job takes 40 ms, more than two pictures' time, so a picture is due at each one's end whatever the
//       machine's speed: each job must find a newer picture than the job before it did. "Waits" is read once a
//       job queued behind them all has run.
// CONTROL: control_batch.sh, --phase turns, each restored green. backend/daemon/render_worker.cpp: run()'s loop
//       running its jobs with no round after each (batch_then_round) -> "FAIL: a due picture waits for at most
//       one queued job"; firstToGoAheadLocked() not marking a queued render's screen (order_queued) -> "FAIL: a
//       job behind a queued render of its own screen waits for it"; nor the screen being rendered (order_turns)
//       -> "FAIL: a job about the screen being loaded waits for it".
// COVERAGE-ASSERT: the pairs of jobs compared are counted, and all eleven must have been.
void turns(NameWatcher&, const Wallpapers& w) {
    using wallpaperx::RenderWorker;
    using wallpaperx::WallpaperManager;
    Stage stage("lgw_turns");
    if (!stage.ok()) return;
    WallpaperManager::Config config;
    config.width = 64;
    config.height = 32;
    config.configFile = stage.path() / "config.json";
    config.stateDir = stage.path() / "state";
    config.shaderCompiler = stage.compiler();
    config.shaderCacheDir = stage.path() / "cache";
    config.unwatchedAfter = std::chrono::hours(1);
    WallpaperManager manager(config);
    const auto picture = [&manager](int monitor) -> uint64_t {
        const WallpaperManager::Snapshot now = manager.snapshot();
        const auto it = now.monitors.find(monitor);
        return it == now.monitors.end() ? 0 : it->second.generation;
    };
    RenderWorker worker(manager, [](int, uint64_t) {});
    manager.requestWallpaper("scene", w.moving(0), 1);
    worker.post(1);
    if (!Stage::waitFor([&] { return picture(1) >= 3; }, 20s)) {
        check(false, "the other screen's scene moves before anything else is loaded");
        return;
    }
    if (!stage.stopCompiler()) return;
    manager.requestWallpaper("scene", w.plain(1), 0);
    worker.post(0);
    const uint64_t loading = picture(1);
    if (!Stage::waitFor([&] { return picture(1) >= loading + 3; }, 3s)) {
        check(false, "the other screen's scene moves while the load is held");
        return;
    }

    constexpr int kJobs = 12;
    struct Seen {
        std::atomic<int> ran{0};
        std::array<std::atomic<uint64_t>, kJobs> at{};
        std::atomic<bool> loadingScreen{false}, beforeRender{false}, behindRender{false}, behindInTurn{false};
        std::atomic<uint64_t> loadedAt{0};
    };
    const auto seen = std::make_shared<Seen>();
    // Whether what was queued so far, and need not wait, has run.
    const auto queueRuns = [&worker] {
        const auto done = std::make_shared<std::promise<void>>();
        std::future<void> ran = done->get_future();
        worker.postTask([done](RenderWorker::TaskState) { done->set_value(); }, RenderWorker::kNoScreen);
        return ran.wait_for(3s) == std::future_status::ready;
    };
    for (int i = 0; i < kJobs; ++i) {
        worker.postTask([seen, i, picture](RenderWorker::TaskState state) {
            if (state != RenderWorker::TaskState::Run) return;
            seen->at[std::size_t(i)] = picture(1);
            ++seen->ran;
            std::this_thread::sleep_for(40ms);
        }, RenderWorker::kNoScreen);
    }
    bool done = queueRuns();

    worker.postTask([seen, picture](RenderWorker::TaskState state) {
        if (state != RenderWorker::TaskState::Run) return;
        seen->loadedAt = picture(0);
        seen->loadingScreen = true;
    }, 0);
    worker.postTask([seen](RenderWorker::TaskState state) { seen->beforeRender = state == RenderWorker::TaskState::Run; }, 1);
    manager.requestWallpaper("scene", w.moving(0), 1);
    worker.post(1);
    worker.postTask([seen, &manager](RenderWorker::TaskState state) {
        if (state != RenderWorker::TaskState::Run) return;
        const WallpaperManager::Snapshot now = manager.snapshot();
        seen->behindInTurn = !now.monitors.at(1).renderOutstanding;
        seen->behindRender = true;
    }, 1);
    done = done && queueRuns();
    const bool held = picture(0) == 0 && stage.compilers().size() == 1;
    check(done, "the jobs about no screen run while a load is held");
    if (!held) harnessFailure("the load was not held while the jobs ran");
    if (!done || !held) return;
    check(seen->beforeRender && !seen->loadingScreen, "a job about the screen being loaded waits for it, one about another screen does not");
    check(!seen->behindRender, "a job behind a queued render of its own screen waits for it");
    stage.resumeCompiler();
    const bool ran = Stage::waitFor([&] { return seen->loadingScreen && seen->behindRender; }, 10s);
    check(ran && seen->loadedAt > 0 && seen->behindInTurn, "the jobs that waited run after the renders they waited for");
    worker.stop();
    int pairs = 0, moved = 0;
    for (std::size_t i = 1; i < std::size_t(seen->ran); ++i) {
        ++pairs;
        if (seen->at[i] > seen->at[i - 1]) ++moved;
    }
    check(pairs == kJobs - 1 && moved == pairs, "a due picture waits for at most one queued job");
    if (moved != pairs) std::fprintf(stderr, "  %d of %d jobs found a newer picture than the one before\n", moved, pairs);
}

}  // namespace

int main() {
    g_testName = "load_gives_way_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    // Connects to the bus, which a run that only lists the phases has not been given.
    std::optional<NameWatcher> watcher;
    if (!listingPhasesOnly()) watcher.emplace();
    NameWatcher& names = *watcher;
    ScratchDir scratch("load-gives-way");
    const Wallpapers w(scratch.path());
    if (!scratch.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else {
        if (phaseSelected("startHeld")) guardedPhase("startHeld", [&] { startHeld(names, w); });
        if (phaseSelected("compileHeld")) guardedPhase("compileHeld", [&] { compileHeld(names, w); });
        if (phaseSelected("readHeld")) guardedPhase("readHeld", [&] { readHeld(names, w); });
        if (phaseSelected("stopInTime")) guardedPhase("stopInTime", [&] { endedWhileLoading(names, w, "inTime"); });
        if (phaseSelected("stopAtLimit")) guardedPhase("stopAtLimit", [&] { endedWhileLoading(names, w, "atLimit"); });
        if (phaseSelected("stopTwice")) guardedPhase("stopTwice", [&] { endedWhileLoading(names, w, "twice"); });
        if (phaseSelected("killed")) guardedPhase("killed", [&] { endedWhileLoading(names, w, "killed"); });
        if (phaseSelected("stopCompiling")) guardedPhase("stopCompiling", [&] { endedWhileCompiling(names, w); });
        if (phaseSelected("crashes")) guardedPhase("crashes", [&] { crashes(names, w); });
        if (phaseSelected("shortage")) guardedPhase("shortage", [&] { shortage(names, w); });
        if (phaseSelected("sharedEnds")) guardedPhase("sharedEnds", [&] { sharedEnds(names, w); });
        if (phaseSelected("plannedRestart")) guardedPhase("plannedRestart", [&] { plannedRestart(names, w); });
        if (phaseSelected("turns")) guardedPhase("turns", [&] { turns(names, w); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in load_gives_way_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
