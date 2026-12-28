// SPDX-License-Identifier: GPL-3.0-or-later

// What the wallpapers do while another application plays audio (goals P4.408 to P4.413, P4.703, P4.717, P4.718): the three choices,
// what counts as playing and for how long, what plays before the daemon listens, the connection that tells it, both settings about other
// applications at once, what a paused screen keeps, a listener that cannot be made or hangs, and the saved
// choice.
//
// In process, as other_app_fullscreen_test, beside a PipeWire server each phase starts for itself. The other
// applications are streams this test plays on that server under names of their own, all of silence, since what a
// stream holds is not read, but in particlesHear. Whether one is running, how many clients the server has and what its output does are
// read from the server, never from the code under test. startOverBus drives the real daemon.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "tests/client/daemon_client.h"
#include "tests/client/scratch_dir.h"
#include "tests/other_app_rig.h"
#include "tests/other_programs.h"
#include "tests/private_sound_server.h"
#include "tests/scene_rig.h"
#include "tests/stream_capture.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <nlohmann/json.hpp>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <signal.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
using wallpaperx::DbusService;
using wallpaperx::OtherAudioAction;
using wallpaperx::PauseMode;
using wallpaperx::ScreenFocus;
using wallpaperx::WallpaperManager;

// The daemon's listener, known by its loop's name: made to fail, or held in its connecting, where the test says.
namespace listener {

constexpr const char* kLoopName = "wallpaperx-other";

std::mutex g_mutex;
std::condition_variable g_changed;
std::set<pw_loop*> g_loops;
bool g_refuse = false;
std::vector<std::chrono::steady_clock::time_point> g_refused;
bool g_hold = false;
int g_held = 0;  // how many have been held so far

int held() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_held;
}

void hold(bool yes) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_hold = yes;
    g_changed.notify_all();
}

}  // namespace listener

extern "C" pw_thread_loop* pw_thread_loop_new(const char* name, const spa_dict* props) {
    using Fn = pw_thread_loop* (*)(const char*, const spa_dict*);
    static const Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "pw_thread_loop_new"));
    const bool listens = name != nullptr && std::strcmp(name, listener::kLoopName) == 0;
    std::lock_guard<std::mutex> lock(listener::g_mutex);
    if (listens && listener::g_refuse) {
        listener::g_refused.push_back(std::chrono::steady_clock::now());
        errno = EMFILE;
        return nullptr;
    }
    pw_thread_loop* made = real(name, props);
    if (listens && made != nullptr) listener::g_loops.insert(pw_thread_loop_get_loop(made));
    return made;
}

extern "C" pw_core* pw_context_connect(pw_context* context, pw_properties* props, size_t size) {
    using Fn = pw_core* (*)(pw_context*, pw_properties*, size_t);
    static const Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "pw_context_connect"));
    {
        std::unique_lock<std::mutex> lock(listener::g_mutex);
        if (listener::g_hold && listener::g_loops.contains(pw_context_get_main_loop(context))) {
            ++listener::g_held;
            listener::g_changed.notify_all();
            listener::g_changed.wait(lock, [] { return !listener::g_hold; });
        }
    }
    return real(context, props, size);
}

namespace {

void choose(Desk& d, const char* action) {
    if (d.manager.setOtherAppAudio(action)) d.worker.wake();
}
bool acting(const Desk& d) { return d.manager.snapshot().otherAppAudio.playing; }
bool connected(const Desk& d) { return d.manager.snapshot().otherAppAudio.reported; }
bool awaitActing(const Desk& d, bool want, Millis limit = 10s) {
    return waitFor(limit, [&] { return acting(d) == want; });
}
bool awaitConnected(const Desk& d, bool want) {
    return waitFor(10s, [&] { return connected(d) == want; });
}
// Whether the setting acted at no look over `span`.
bool staysAway(Desk& d, Millis span) { return d.settle() && !waitFor(span, [&] { return acting(d); }) && !acting(d); }

constexpr const char* kOurs = "wallpaperx";  // what PipeWire calls a wallpaper's stream

// GOAL (P4.559): on screen, an emitter that follows the sound gives off particles while another program sounds, and none while it plays
//       silence or has ended.
// WHY-THIS-SHAPE: noise on the sound server and the pictures handed out, so the daemon's own listening, its choice to listen for particles
//       alone and the telling of each frame are all between the two. A stream of silence runs first, as a daemon that takes any
//       running stream for sound would pass without it. A dot lives a fifth of a second, so one seen 1 s after the end is a new one.
// CONTROL: control_batch.sh 2026-12-22 (T71b), NVIDIA, restored green, --phase particlesHear:
//       backend/daemon/we_render/scene_renderer.cpp soundSeen() not counting particles (s_unseen) -> "... gives off particles while a program sounds"; setSound() not
//       taking silence after a sound (s_kept) -> "... rests once the sound has ended"; backend/daemon/we_compat/particle_steps.cpp loud()
//       always full (s_always) -> "... gives off nothing while a program plays silence".
// COVERAGE-ASSERT: the silent stretches are judged by 20 pictures' looks each, and the noise between them is seen.
void particlesHear(const Wallpapers& w) {
    const char* kGoals = "P4.559 (particles follow the sound)";
    const std::string scene = w.library.item("140").string();
    const we_item::Files files = {{"shaders/dot.vert", R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec4 a_TexCoordVec4;
void main() {
    vec3 p = a_Position + vec3((a_TexCoordVec4.x * 2.0 - 1.0) * a_TexCoordVec4.w, (a_TexCoordVec4.y * 2.0 - 1.0) * a_TexCoordVec4.w, 0.0);
    gl_Position = mul(vec4(p, 1.0), g_ModelViewProjectionMatrix);
}
)"},
                                  {"shaders/dot.frag", "uniform sampler2D g_Texture0;\nvoid main() { gl_FragColor = texSample2D(g_Texture0, vec2(0.5, 0.5)); }\n"},
                                  {"materials/white.tex", we_item::texture({255, 255, 255, 255})},
                                  {"materials/dot.json", R"({"passes": [{"shader": "dot", "blending": "translucent", "textures": ["white"]}]})"},
                                  {"particles/hears.json", R"({"material": "materials/dot.json", "maxcount": 100, "emitter": [{"name": "sphererandom", "rate": 200,
            "distancemin": 0, "distancemax": 0, "audioprocessingmode": 3, "audioprocessingbounds": "0.001 0.01", "audioprocessingfrequencystart": 0,
            "audioprocessingfrequencyend": 15}], "initializer": [{"name": "lifetimerandom", "min": 0.2, "max": 0.2}, {"name": "sizerandom", "min": 30, "max": 30}],
            "renderer": [{"name": "sprite"}]})"}};
    if (!w.library.addItem("140", R"({"type": "scene", "file": "scene.json", "title": "Hears"})", files,
                           we_item::sceneJson(R"({"id": 1, "particle": "particles/hears.json", "origin": "50 25 0"})"))) {
        return harnessFailure("the scene that hears could not be written");
    }
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    Desk d(config());
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "scene", scene);
    if (!drawn(d, {0}, kGoals)) return;
    int asked = 0;
    const auto dotShown = [&]() -> std::optional<bool> {
        const std::string client = ":1." + std::to_string(500 + ++asked);
        const Desk::Handed handed = d.hand(0, client.c_str(), true);
        d.manager.forgetHeldBuffers(client);
        if (!handed.centre) return std::nullopt;
        return handed.centre->r > 200;
    };
    if (!dotShown()) return notVerified(kGoals, "the pictures handed out cannot be read here");
    const auto rests = [&] {
        int looks = 0, lit = 0;
        for (const auto until = Clock::now() + 1s; Clock::now() < until || looks < 20; ++looks) {
            lit += dotShown().value_or(true) ? 1 : 0;
            std::this_thread::sleep_for(20ms);
        }
        return lit == 0;
    };
    if (!programs.start("quiet")) return;
    std::this_thread::sleep_for(500ms);
    check(rests(), "an emitter that follows the sound gives off nothing while a program plays silence");
    if (!programs.start("noisy", OtherPrograms::Kind::Noise)) return;
    const bool came = waitFor(10s, [&] { return dotShown().value_or(false); });
    if (!came) {
        std::fprintf(stderr, "  the daemon has %d streams that hear, %d of them running\n", programs.present("wallpaperx-hears"),
                     programs.running("wallpaperx-hears"));
    }
    check(came, "an emitter that follows the sound gives off particles while a program sounds");
    programs.end("noisy");
    if (!waitFor(5s, [&] { return programs.present("noisy") == 0; })) return harnessFailure("the noise ended stayed on the server");
    std::this_thread::sleep_for(1s);
    check(came && rests(), "an emitter that follows the sound rests once the sound has ended");
}

// GOAL (P4.408): while another program's playback stream runs, keep running changes nothing, mute silences every
//       screen while all go on moving, pause stops every screen; and all move and sound again once it has ended.
// WHY-THIS-SHAPE: a video with sound on one screen and a scene on the other, so neither kind is missed. That the
//       wallpaper sounds is read from the server, which runs its stream or does not, beside the status that
//       answers for the other screen once the focus, which one screen has at a time, is there. The choices are changed under the same standing stream, so each is told
//       from the last by what it alone does.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase choices, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: a setting of keep running listened for and yielding a
//       pause -> "FAIL: keep running: both screens move"; mute yielding nothing -> "FAIL: mute: no screen is
//       heard"; mute yielding a pause -> "FAIL: mute: both screens go on moving"; pause yielding a mute -> "FAIL:
//       pause: every screen stands still"; settleOtherAudioLocked() never ending it -> "FAIL: once the other sound
//       has ended"; the last again 2026-12-27 (T86), software driver, the same.
void choices(const Wallpapers& w) {
    const char* kGoals = "P4.408 (the three choices)";
    constexpr Millis kSettle = 300ms;
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    WallpaperManager::Config c = config();
    c.otherAudioSettle = kSettle;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    d.wallpaper(1, "scene", w.moving());
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.focus("DP-2", ScreenFocus::Desktop);
    const bool secondHeard = d.heard(1);
    d.focus("DP-1", ScreenFocus::Desktop);
    if (!waitFor(10s, [&] { return programs.running(kOurs) == 1; }) || !d.heard(0) || !secondHeard) {
        return notVerified(kGoals, "the wallpaper's sound did not reach the private server, so its silence would show nothing");
    }
    if (!programs.start("player")) return;
    std::this_thread::sleep_for(4 * kSettle);
    check(d.moves(0) && d.moves(1) && d.heard(0) && programs.running(kOurs) == 1,
          "keep running: both screens move and the sound goes on");
    choose(d, "mute");
    if (!awaitActing(d, true)) return check(false, "another program's stream puts the setting in force");
    const bool silent = !d.heard(0) && waitFor(5s, [&] { return programs.running(kOurs) == 0; });
    d.focus("DP-2", ScreenFocus::Desktop);
    check(silent && !d.heard(1), "mute: no screen is heard");
    d.focus("DP-1", ScreenFocus::Desktop);
    check(d.moves(0) && d.moves(1), "mute: both screens go on moving");
    choose(d, "pause");
    check(d.still(0) && d.still(1), "pause: every screen stands still");
    programs.end("player");
    check(awaitActing(d, false) && d.moves(0) && d.moves(1) && waitFor(5s, [&] { return programs.running(kOurs) == 1; }),
          "once the other sound has ended every screen moves and sounds again");
}

// GOAL (P4.408, P4.717): a sound that begins while the setting is on puts it in force 2 s later, and it ends 2 s after
//       the sound did, so sounds of less, though several follow one another, change nothing.
// WHY-THIS-SHAPE: the daemon's own waits, timed from before the stream is asked for or ended: lower bounds, which
//       no slow host can break. The short sounds together last longer than 2 s, so a wait that adds them up acts
//       on them; one the host stretched to 2 s proves nothing and is reported so. No wallpaper: the status says
//       when the setting acts, and the phase choices that the wallpapers follow it.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase settling, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: settled() never resetting differsSince -> "FAIL: sounds
//       of under two seconds one after another"; three quarters of the wait at the begin -> "FAIL: the setting acts
//       once another program has played"; half of it at the end -> "FAIL: the setting ends once no other program".
//       2026-12-27 (T86), software driver: the last two again, the same; and settleOtherAudioLocked() following a sound that
//       begins at once, as one that plays already -> "FAIL: sounds of under two seconds one after another".
void settling() {
    const char* kGoals = "P4.408 (two seconds)";
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    Desk d(config());
    choose(d, "pause");
    if (!awaitConnected(d, true)) return check(false, "with pause chosen the daemon connects to the sound server");
    bool acted = false;
    for (int i = 0; i < 3; ++i) {
        const auto from = Clock::now();
        if (!programs.start("chime")) return;
        acted = waitFor(1200ms, [&] { return acting(d); }) || acted;
        programs.end("chime");
        if (!waitFor(5s, [&] { return programs.present("chime") == 0; })) return harnessFailure("a stream ended stayed on the server");
        if (Clock::now() - from > 1800ms) return notVerified(kGoals, "this host stretched a short sound to two seconds");
        acted = waitFor(200ms, [&] { return acting(d); }) || acted;
    }
    check(!acted && staysAway(d, 1s), "sounds of under two seconds one after another change nothing");

    const auto began = Clock::now();
    if (!programs.start("player")) return;
    check(awaitActing(d, true) && Clock::now() - began >= 2s, "the setting acts once another program has played for two seconds");
    const auto ended = Clock::now();
    programs.end("player");
    check(awaitActing(d, false) && Clock::now() - ended >= 2s, "the setting ends once no other program has played for two seconds");
}

// GOAL (P4.717): what a program already plays when the setting is turned from keep running to mute or pause is followed
//       at once; a program muted then changes nothing.
// WHY-THIS-SHAPE: sounds are given an hour to settle, so that the setting is in force at all shows it did not wait, with no
//       tight time. A muted program taken for a heard one, if only for a moment, would stay followed for that hour, so a
//       short look finds it. By the status and by the wallpaper's own stream or pictures. One daemon throughout, so each
//       turn follows one in which the setting was in force. A sound that begins later is the phase settling's.
// CONTROL: control_batch.sh 2026-12-27 (T86), software driver, --phase turnedOn, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: settleOtherAudioLocked() having what is first read settle ->
//       "FAIL: a program that already plays is followed at once when mute is chosen"; for pause alone -> "... when pause is
//       chosen"; renderer/audio/other_sound.cpp onNodeInfo() not waiting for the volume asked for -> "FAIL: a program that
//       plays muted changes nothing when mute is chosen"; what was in force kept through keep running -> "... when pause is
//       chosen" (and mute's).
void turnedOn() {
    const char* kGoals = "P4.717";
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    WallpaperManager::Config c = config();
    c.otherAudioSettle = 1h;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals)) return;
    d.focus("DP-1", ScreenFocus::Desktop);
    const auto goesOn = [&] { return waitFor(10s, [&] { return programs.running(kOurs) == 1; }) && d.heard(0) && d.moves(0); };
    if (!goesOn()) return notVerified(kGoals, "the wallpaper's sound did not reach the private server, so its silence would show nothing");
    if (!programs.start("player")) return;
    for (const std::string action : {"mute", "pause"}) {
        choose(d, action.c_str());
        const bool inForce = awaitActing(d, true);
        const bool follows = action == "pause" ? d.still(0) : !d.heard(0) && waitFor(5s, [&] { return programs.running(kOurs) == 0; });
        check(inForce && follows, "a program that already plays is followed at once when " + action + " is chosen");
        choose(d, "keep_running");
        if (!d.settle() || !goesOn()) return check(false, "with keep running chosen again the wallpaper goes on");
    }
    if (!programs.volume("player", {.mute = true})) return;
    for (const std::string action : {"mute", "pause"}) {
        choose(d, action.c_str());
        if (!awaitConnected(d, true)) return check(false, "with " + action + " chosen the daemon connects to the sound server");
        check(staysAway(d, 1s) && goesOn(), "a program that plays muted changes nothing when " + action + " is chosen");
        choose(d, "keep_running");
        if (!d.settle()) return;
    }
    if (programs.running("player") != 1) harnessFailure("the muted program no longer plays");
}

// GOAL (P4.718): a daemon started on mute or pause without an answer from the sound server lets the wallpaper go on, and
//       follows at once what plays when the server first answers.
// WHY-THIS-SHAPE: no server runs at the start; once let go, one is started, and the daemon is held in its connecting until
//       the program plays, or that would be a sound that begins. Sounds are given 4 s to settle, and the answer is
//       followed in less: a daemon that waits cannot be so quick, and one that does not needs milliseconds.
// CONTROL: control_batch.sh 2026-12-27 (T86), software driver, --phase lateServer, each alone, each restored green; all in
//       backend/daemon/wallpaper_manager.cpp settleOtherAudioLocked(): a hold that ends unanswered taken for nobody playing ->
//       "FAIL: a daemon started on mute follows at once"; for pause alone -> "FAIL: a daemon started on pause follows at once";
//       a hold never ending without an answer -> "FAIL: a daemon started on mute lets the wallpaper go on".
void lateServer() {
    const char* kGoals = "P4.718";
    constexpr Millis kSettle = 4s;
    if (!soundClientAllowed(kGoals)) return;
    OtherPrograms programs;
    for (const std::string action : {"mute", "pause"}) {
        const ScratchDir scratch("audio_late_server");
        WallpaperManager::Config c = config();
        c.otherAudioSettle = kSettle;
        c.configFile = scratch.path() / "config.json";
        // The battery's own hold at the start would pause the wallpaper too.
        std::ofstream(c.configFile) << nlohmann::json{
            {"version", 1}, {"monitors", nlohmann::json::array()}, {"other_app_audio", action}, {"on_battery", "keep_running"}}.dump();
        Desk d(c);
        // After the desk, so a phase left early lets the listener go before the desk waits for it.
        struct LetGo {
            ~LetGo() { listener::hold(false); }
        } letGo;
        d.screen(0, "DP-1", kSizes[0]);
        d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
        d.focus("DP-1", ScreenFocus::Desktop);
        if (!awaitActing(d, false, 20s) || connected(d) || !d.moves(0)) {
            return check(false, "a daemon started on " + action + " lets the wallpaper go on when no sound server answers");
        }
        const int before = listener::held();
        listener::hold(true);
        SoundServer server(kGoals);
        if (!server.ready || !programs.connect() || !programs.start("player")) return;
        if (!waitFor(10s, [&] { return listener::held() > before; })) return check(false, "a sound server that appears is connected to");
        if (!waitFor(10s, [&] { return programs.running(kOurs) == 1; }) || !d.heard(0) || acting(d)) {
            return notVerified(kGoals, "the wallpaper's sound did not reach the private server, so its silence would show nothing");
        }
        const auto answers = Clock::now();
        listener::hold(false);
        const bool atOnce = awaitActing(d, true) && Clock::now() - answers < kSettle;
        const bool follows = action == "pause" ? d.still(0) : !d.heard(0) && waitFor(5s, [&] { return programs.running(kOurs) == 0; });
        check(atOnce && follows, "a daemon started on " + action + " follows at once what plays when a late sound server first answers");
        programs.disconnect();
    }
}

// GOAL (P4.408): a stream of WallpaperX's, this process's or another's, one that records, one that only passes sound
//       on and one that is paused do not count.
// WHY-THIS-SHAPE: each is seen running at the server before it is seen not to act, since a stream the server never ran
//       would pass anything. The paused one is first seen to act, and stays on the server when it no longer does.
//       The wallpaper's own sound plays throughout until then, as it would pause itself for ever.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase counts, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: renderer/audio/other_sound.cpp onGlobal() without its
//       test of the node's name -> "FAIL: a wallpaper's sound, from this process or another"; other_sound.cpp
//       onGlobal() taking every Stream/ class -> "FAIL: a program that records does not count"; other_sound.cpp
//       onNodeInfo() not looking for a link group -> "FAIL: a stream that only passes sound on"; other_sound.cpp
//       onNodeInfo() taking an idle stream for a running one -> "FAIL: a paused stream does not count". Both of
//       renderer/audio/other_sound.cpp onNodeInfo() again 2026-12-26 (T83), with the volume asked for there: the same lines; and
//       2026-12-27 (T86), software driver: the same.
void counts() {
    const char* kGoals = "P4.408 (what does not count)";
    constexpr Millis kSettle = 300ms;
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    WallpaperManager::Config c = config();
    c.otherAudioSettle = kSettle;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals)) return;
    d.focus("DP-1", ScreenFocus::Desktop);
    if (!waitFor(10s, [&] { return programs.running(kOurs) == 1; })) {
        return notVerified(kGoals, "the wallpaper's sound did not reach the private server");
    }
    if (!programs.start(kOurs)) return;
    choose(d, "pause");
    if (!awaitConnected(d, true)) return check(false, "with pause chosen the daemon connects to the sound server");
    check(staysAway(d, 4 * kSettle) && programs.running(kOurs) == 2, "a wallpaper's sound, from this process or another, does not count");
    programs.end(kOurs);
    if (!programs.start("recorder", OtherPrograms::Kind::Records)) return;
    check(staysAway(d, 4 * kSettle) && programs.running("recorder") == 1, "a program that records does not count");
    programs.end("recorder");
    if (!programs.start("equalizer", OtherPrograms::Kind::PassesOn)) return;
    check(staysAway(d, 4 * kSettle) && programs.running("equalizer") == 1, "a stream that only passes sound on does not count");
    programs.end("equalizer");
    if (!programs.start("player")) return;
    if (!awaitActing(d, true)) return check(false, "another program's stream puts the setting in force");
    programs.pause("player");
    check(awaitActing(d, false) && programs.present("player") == 1, "a paused stream does not count");
}

// GOAL (P4.703): an application muted, or turned down to zero as a whole or on every channel, on the sound server does
//       not silence the wallpaper, also when it was so before it began to play or before the daemon started; heard
//       again, with one channel up, or beside others that are silenced, it does.
// WHY-THIS-SHAPE: each step turns the answer over, so none waits a fixed time for nothing to happen. That those begun
//       silenced do not count is seen when the one that is heard goes: counted, they would keep the wallpaper silent.
//       The volumes are set by another client of the server, as pactl does, and the server confirms each: set over the
//       connection the stream is on, the server tells nobody of them. That the
//       desktop's volume list sets the same, the stream's mute and channelVolumes, is INFERRED from the library it
//       shares with pactl, not seen. How long the settling takes is the phase settling's.
// CONTROL: control_batch.sh 2026-12-26 (T83), NVIDIA, --phase turnedDown, each alone, each restored green; all in
//       renderer/audio/other_sound.cpp. onNodeParam(): the mute not looked at -> "FAIL: one that is muted does not"; the whole
//       volume -> "FAIL: one whose whole volume is zero does not"; the channels -> "FAIL: one with every channel at
//       zero does not"; any channel at zero taken for all -> "FAIL: one with one channel of two at zero does"; a silenced
//       stream never counted again -> "FAIL: one that is unmuted does again". onNodeInfo(): the volume never asked for ->
//       "FAIL: one that is muted does not"; a stream that begins to run taken to be heard -> "FAIL: neither do three
//       that play"; the volume not asked of a stream found running -> "FAIL: a daemon started beside silenced
//       applications lets go". settle() counting none beside a silenced one -> "FAIL: one that is heard beside two
//       silenced ones does". 2026-12-27 (T86), software driver: the three of onNodeInfo() and the last, now in sounds(), again: the same.
void turnedDown() {
    const char* kGoals = "P4.703";
    using Volume = OtherPrograms::Volume;
    const ScratchDir scratch("audio_turned_down");
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    WallpaperManager::Config c = config();
    c.otherAudioSettle = 300ms;
    {
        Desk d(c);
        d.screen(0, "DP-1", kSizes[0]);
        d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
        if (!drawn(d, {0}, kGoals)) return;
        d.focus("DP-1", ScreenFocus::Desktop);
        choose(d, "mute");
        if (!waitFor(10s, [&] { return programs.running(kOurs) == 1; }) || !d.heard(0)) {
            return notVerified(kGoals, "the wallpaper's sound did not reach the private server, so its silence would show nothing");
        }
        // By what the daemon says and by its stream at the server. The first that fails ends the phase.
        const auto wallpaper = [&](bool heard, const std::string& what) {
            const bool so = awaitActing(d, !heard) && d.heard(0) == heard &&
                            waitFor(5s, [&] { return programs.running(kOurs) == (heard ? 1 : 0); });
            check(so, what);
            return so;
        };
        if (!programs.start("game") || !wallpaper(false, "an application that plays silences the wallpaper")) return;
        if (!programs.volume("game", {.mute = true}) || !wallpaper(true, "one that is muted does not")) return;
        if (!programs.volume("game", {.mute = false}) || !wallpaper(false, "one that is unmuted does again")) return;
        if (!programs.volume("game", {.whole = 0.0f}) || !wallpaper(true, "one whose whole volume is zero does not")) return;
        if (!programs.volume("game", {.whole = 1.0f}) || !wallpaper(false, "one whose whole volume is up again does")) return;
        if (!programs.volume("game", {.channels = {0, 0}}) || !wallpaper(true, "one with every channel at zero does not")) return;
        if (!programs.volume("game", {.channels = {0, 1}}) || !wallpaper(false, "one with one channel of two at zero does")) return;

        if (!programs.start("chat", OtherPrograms::Kind::Plays, Volume{.mute = true}) ||
            !programs.start("browser", OtherPrograms::Kind::Plays, Volume{.channels = {0, 0}}) || !programs.volume("game", {.mute = true}) ||
            !wallpaper(true, "neither do three that play, one muted since and two silenced before they began")) {
            return;
        }
        if (!programs.volume("chat", {.mute = false}) || !wallpaper(false, "one that is heard beside two silenced ones does")) return;
        programs.end("chat");
        if (!waitFor(5s, [&] { return programs.present("chat") == 0; })) return harnessFailure("a stream ended stayed on the server");
    }
    if (programs.running("game") != 1 || programs.running("browser") != 1) return harnessFailure("the silenced streams no longer run");
    // With a settings file, and so with the default in force from the start, as the daemon.
    c.configFile = scratch.path() / "config.json";
    Desk d(c);
    d.worker.wake();  // as the daemon's start does
    check(awaitConnected(d, true) && awaitActing(d, false), "a daemon started beside silenced applications lets go");
}

// GOAL (P4.409): without a sound server nobody plays; with keep running there is no connection for this, otherwise
//       one, which makes no stream and leaves an idle output suspended; when the server goes nobody plays, and it
//       is connected to again when it is back.
// WHY-THIS-SHAPE: the connections are the server's own clients beyond this test's two (the streams' and the linker's),
//       with no wallpaper, so none is there for sound. The stand-in links any stream made, so one that only
//       listened to the output would wake it here as it would on a desktop.
// CONTROL: control_batch.sh 2026-12-27 (T86), software driver, --phase connection, each alone, each restored green; in
//       renderer/audio/other_sound.cpp unless named: State::playing and State::connectedNow both starting true -> "FAIL: without
//       a sound server nobody plays" (playing alone no longer does: a server not connected is not believed);
//       backend/daemon/wallpaper_manager.cpp settleOtherAudioLocked() not ending the listener with keep running -> "FAIL: with
//       keep running there is no connection"; State::connected() connecting a second time -> "FAIL: with another choice there is
//       one connection"; it making a stream that records -> "FAIL: the connection makes no stream" and "FAIL: the connection
//       leaves an idle output suspended"; State::wentAway() not settling -> "FAIL: when the sound server goes nobody plays".
//       Not run since 2026-12-13, NVIDIA: the socket's watch given up, now renderer/audio/sound_connection.cpp askAgainLater() ->
//       "FAIL: a sound server that is back is connected to again".
void connection() {
    const char* kGoals = "P4.409";
    constexpr Millis kSettle = 300ms;
    if (!soundClientAllowed(kGoals)) return;
    OtherPrograms programs;
    WallpaperManager::Config c = config();
    c.otherAudioSettle = kSettle;
    Desk d(c);
    choose(d, "pause");
    check(staysAway(d, 4 * kSettle) && !connected(d), "without a sound server nobody plays");

    auto server = std::make_unique<SoundServer>(kGoals);
    if (!server->ready || !programs.connect()) return;
    if (!awaitConnected(d, true)) return check(false, "a sound server that appears is connected to");
    constexpr int kTests = 2;
    choose(d, "keep_running");
    check(waitFor(10s, [&] { return programs.clients() == kTests; }), "with keep running there is no connection");
    const int nodes = programs.nodes();
    if (programs.output() != PW_NODE_STATE_SUSPENDED) return harnessFailure("the server's output is not suspended before anything plays");
    choose(d, "mute");
    if (!awaitConnected(d, true)) return check(false, "with mute chosen the daemon connects");
    std::this_thread::sleep_for(1s);
    check(programs.clients() == kTests + 1, "with another choice there is one connection");
    check(programs.nodes() == nodes, "the connection makes no stream");
    check(programs.output() == PW_NODE_STATE_SUSPENDED, "the connection leaves an idle output suspended");

    if (!programs.start("player")) return;
    if (!awaitActing(d, true)) return check(false, "another program's stream puts the setting in force");
    server->linker.stop();
    server->server.stop();
    check(awaitActing(d, false) && !connected(d), "when the sound server goes nobody plays");
    programs.disconnect();
    server.reset();
    server = std::make_unique<SoundServer>(kGoals);
    if (!server->ready || !programs.connect() || !programs.start("player")) return;
    check(awaitConnected(d, true) && awaitActing(d, true), "a sound server that is back is connected to again");
}

// GOAL (P4.410): with a fullscreen window and another program's sound at once the stronger choice wins, whichever it
//       is; the end of either leaves the other in force; and a screen's own pause outlives both.
// WHY-THIS-SHAPE: mute is the weaker in both directions, so each pause is the other setting's alone.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase both, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: yieldLocked() taking the sound's only where the window
//       has none -> "FAIL: a pause for the sound wins over a mute"; the window's only where the sound has none ->
//       "FAIL: a pause for the window wins over a mute"; setOutputFullscreen() ending the sound's with a no ->
//       "FAIL: the end of the window leaves the pause"; settleOtherAudioLocked() dropping the fullscreen reports at
//       the sound's end -> "FAIL: the end of the sound leaves the pause"; it dropping the screens' pause settings
//       there -> "FAIL: a screen's own pause outlives both".
void both() {
    const char* kGoals = "P4.410";
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    WallpaperManager::Config c = config();
    c.otherAudioSettle = 300ms;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals) || !d.moves(0) || !d.moves(1)) return;
    d.choose("mute");
    choose(d, "pause");
    d.fullscreen("DP-2", true);
    if (!programs.start("player")) return;
    if (!awaitActing(d, true)) return check(false, "another program's stream puts the setting in force");
    check(d.still(0) && d.still(1), "a pause for the sound wins over a mute for the window");
    d.fullscreen("DP-2", false);
    check(d.still(0) && d.still(1), "the end of the window leaves the pause for the sound");

    choose(d, "mute");
    d.choose("pause_all");
    d.fullscreen("DP-2", true);
    check(d.still(0) && d.still(1) && acting(d), "a pause for the window wins over a mute for the sound");
    programs.end("player");
    if (!awaitActing(d, false)) return check(false, "the setting ends with the other sound");
    check(d.still(0) && d.still(1), "the end of the sound leaves the pause for the window");

    choose(d, "pause");
    if (!programs.start("player") || !awaitActing(d, true)) return check(false, "another sound puts the setting in force again");
    d.manager.setMonitorPause(1, toString(PauseMode::Always));
    d.worker.wake();
    d.fullscreen("DP-2", false);
    programs.end("player");
    check(awaitActing(d, false) && d.moves(0) && d.still(1), "a screen's own pause outlives both");
}

// GOAL (P4.411): paused for another program's sound, a screen in sight keeps its decoder or scene for the 30 s of a
//       paused screen; one covered by a fullscreen window, dark, or stopped for one gives it back after the 5 s of
//       any other.
// WHY-THIS-SHAPE: the two waits are set far apart, the short one 300 ms and the long one an hour, so a decoder given
//       back was given the short one and no host is too slow. The scene has the long one at 3 s and is timed, a lower
//       bound, so that it is given back at all shows too. The window's choice is keep running at first: only the
//       window being there tells that screen from the one in sight. The dark screen goes dark once paused, since a
//       dark one gives back its decoder whatever the sound does.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase release, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: backend/daemon/wallpaper_manager.h kPausedSessionRelease
//       of 20 s -> "FAIL: unless set otherwise the two waits"; pausedInSightLocked() without its test of a window
//       on the screen -> "FAIL: a screen covered by a window gives its decoder back"; without its test of being
//       drawn -> "FAIL: a screen gone dark gives its decoder back"; never true for the sound -> "FAIL: a screen in
//       sight keeps its decoder"; without its test of the fullscreen setting -> "FAIL: a screen stopped for
//       another's window gives"; backend/daemon/wallpaper_manager_scenes.cpp advanceScenesLocked() asking for the
//       screen's own pause only -> "FAIL: a scene in sight is given back after the long wait".
void release(const Wallpapers& w) {
    const char* kGoals = "P4.411";
    constexpr Millis kIdle = 300ms;
    SoundServer server(kGoals);
    OtherPrograms programs;
    if (!server.ready || !programs.connect()) return;
    WallpaperManager::Config c = config();
    check(c.pausedSessionRelease == 30s && c.idleSessionRelease == 5s, "unless set otherwise the two waits are 30 s and 5 s");
    c.otherAudioSettle = 200ms;
    c.idleSessionRelease = kIdle;
    c.pausedSessionRelease = 1h;
    {
        const std::string files[] = {asset("wallpaper_tone.mp4"), asset("wallpaper_bands.mp4"), asset("wallpaper_beeps.mp4")};
        Desk d(c);
        for (int i = 0; i < 3; ++i) {
            d.screen(i, "DP-" + std::to_string(i + 1), kSizes[i]);
            d.wallpaper(i, "video", files[i]);
        }
        if (!drawn(d, {0, 1, 2}, kGoals)) return;
        d.choose("keep_running");
        d.fullscreen("DP-2", true);
        choose(d, "pause");
        if (!d.moves(0) || !d.moves(1) || !d.moves(2)) return check(false, "every screen moves before the other sound");
        if (!programs.start("player") || !awaitActing(d, true)) return check(false, "another program's stream puts the setting in force");
        check(waitFor(10s, [&] { return descriptorsOn(files[1]) == 0; }), "a screen covered by a window gives its decoder back after the short wait");
        d.visible("DP-3", false, kPlasma);
        check(waitFor(10s, [&] { return descriptorsOn(files[2]) == 0; }), "a screen gone dark gives its decoder back after the short wait");
        std::this_thread::sleep_for(4 * kIdle);
        check(d.settle() && descriptorsOn(files[0]) > 0, "a screen in sight keeps its decoder past the short wait");
        d.choose("pause_all");
        check(waitFor(10s, [&] { return descriptorsOn(files[0]) == 0; }),
              "a screen stopped for another's window gives its decoder back after the short wait");
        programs.end("player");
    }
    constexpr Millis kPaused = 3s;
    c.pausedSessionRelease = kPaused;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "scene", w.moving());
    if (!drawn(d, {0}, kGoals) || !d.moves(0)) return;
    const auto scene = [] { return imagesInAll() - imagesOf(kSizes[0]); };
    if (scene() <= 0) return harnessFailure("the scene has no image of its own to count going");
    choose(d, "pause");
    if (!programs.start("player")) return;
    const auto from = Clock::now();
    if (!awaitActing(d, true)) return check(false, "another program's stream puts the setting in force");
    check(waitFor(20s, [&] { return scene() == 0; }) && Clock::now() - from >= kPaused,
          "a scene in sight is given back after the long wait and no sooner");
}

// GOAL (P4.412): a listener that cannot be made is tried, and said so, once per 30 s, however often the wallpapers
//       draw, and is tried again though nothing is drawn.
// WHY-THIS-SHAPE: the failure is a loop libpipewire will not make, counted where it is asked for. A video plays for the
//       first seconds, each picture a round that could try again; then it is paused and nothing else brings a
//       round, its decoder's release being an hour away, so the second try is the wait's own. Its time is a
//       lower bound, and a second try that never comes fails.
// COVERAGE-ASSERT: the video drew fifty pictures before the count is read.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase notMade, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: settleOtherAudioLocked() trying again from the same
//       moment on -> "FAIL: a listener that cannot be made is tried and logged once"; it asking for no round at the
//       next try -> "FAIL: it is tried again 30 s later".
void notMade() {
    const char* kGoals = "P4.412 (a listener that cannot be made)";
    WallpaperManager::Config c = config();
    c.idleSessionRelease = 1h;
    c.pausedSessionRelease = 1h;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals)) return;
    {
        std::lock_guard<std::mutex> lock(listener::g_mutex);
        listener::g_refuse = true;
    }
    const auto tries = [] {
        std::lock_guard<std::mutex> lock(listener::g_mutex);
        return listener::g_refused;
    };
    StreamCapture log(STDERR_FILENO);
    const auto asked = Clock::now();
    const auto lines = [&] { return log.linesWith({"cannot listen for other applications' audio"}); };
    choose(d, "pause");
    // With the setting begun and nobody to say who plays, nothing pauses the video.
    const bool played = d.moves(0, 50, 20s);
    const std::size_t triedFirst = tries().size();
    const int saidFirst = lines();
    d.manager.setMonitorPause(0, toString(PauseMode::Always));
    d.worker.wake();
    const bool again = played && waitFor(45s, [&] { return tries().size() >= 2 && lines() >= 2; });
    const auto all = tries();
    log.restore();
    if (!played) return notVerified(kGoals, "the video did not draw fifty pictures in 20 s");
    check(triedFirst == 1 && saidFirst == 1, "a listener that cannot be made is tried and logged once, however much is drawn");
    if (triedFirst != 1 || saidFirst != 1) std::fprintf(stderr, "  %zu tries, %d lines\n", triedFirst, saidFirst);
    check(again && all[1] - asked >= 30s, "it is tried again 30 s later though nothing is drawn");
}

// GOAL (P4.412): the setting switched on, off, on and off while the sound server hangs holds up no drawing.
// WHY-THIS-SHAPE: the listener is held inside its connecting, where an end must wait for it, until the test lets it
//       go; a server merely stopped answers nothing but holds no call up, and would pass an end that waits. Two
//       listeners are held at once, so the second end finds the first still waiting.
// COVERAGE-ASSERT: both listeners were held when the last pictures are counted.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase hangs, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: settleOtherAudioLocked()'s ending thread not taking the
//       earlier one with it, so that assigning over it waits -> "FAIL: switching the setting while the sound server
//       hangs".
void hangs() {
    const char* kGoals = "P4.412 (switching while the sound server hangs)";
    SoundServer server(kGoals);
    if (!server.ready) return;
    Desk d(config());
    // After the desk, so a phase left early lets the listeners go before the desk waits for them.
    struct LetGo {
        ~LetGo() { listener::hold(false); }
    } letGo;
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0}, kGoals) || !d.moves(0)) return;
    listener::hold(true);
    for (int i = 1; i <= 2; ++i) {
        choose(d, "mute");
        if (!waitFor(5s, [&] { return listener::held() == i; })) {
            return check(false, "the setting switched on again makes a new listener at once");
        }
        choose(d, "keep_running");
        // Before the next turn, so the render thread has seen this one.
        if (!d.moves(0, 10, 10s)) break;
    }
    check(d.moves(0, 25, 10s) && listener::held() == 2, "switching the setting while the sound server hangs holds up no drawing");
}

// GOAL (P4.412): the daemon ends while the sound server hangs.
// WHY-THIS-SHAPE: a server stopped by signal, with the listener connected to it and an earlier one ending: the desk is
//       taken down on a thread of its own, so an end that never comes is a failed check and not a hung entry.
//       Ending the server then lets such an end go.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase endsHung, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: renderer/audio/other_sound.cpp ~State() waiting for the
//       connection to end before it stops its thread -> "FAIL: the daemon ends while the sound server hangs".
void endsHung() {
    const char* kGoals = "P4.412 (the daemon ends while the sound server hangs)";
    SoundServer server(kGoals);
    if (!server.ready) return;
    auto d = std::make_unique<Desk>(config());
    choose(*d, "mute");
    if (!awaitConnected(*d, true)) return check(false, "with mute chosen the daemon connects to the sound server");
    if (::kill(server.server.pid(), SIGSTOP) != 0) return harnessFailure("the private sound server could not be stopped");
    choose(*d, "keep_running");
    choose(*d, "mute");
    if (!d->settle()) return;
    std::promise<void> gone;
    std::future<void> ended = gone.get_future();
    std::jthread end([&] {
        d.reset();
        gone.set_value();
    });
    const bool inTime = ended.wait_for(10s) == std::future_status::ready;
    ::kill(server.server.pid(), SIGCONT);
    if (!inTime) {
        server.linker.stop();
        server.server.stop();
    }
    check(inTime, "the daemon ends while the sound server hangs");
}

// GOAL (P4.413): the choice is absent until made, and until then mute is in force; a choice, the default
//       included, is in the file and in force after a restart; a value this build does not know is kept as it was
//       read, through another setting's save, with the default in force.
// WHY-THIS-SHAPE: as P4.407's: the file itself is read, since the status answers from memory, and the unknown value is
//       an object, so one rewritten as a name shows. A manager begins with mute or pause in force and not with keep running,
//       and pause pauses a wallpaper: that mute applies is read from the setting being in force with the wallpaper not
//       paused. The battery's own hold at the start would pause it too, so that is switched off.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase saved, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: the constructor putting the default where the file has
//       none -> "FAIL: with no choice made the file holds none"; it dropping the saved choice -> "FAIL: a
//       choice survives a restart"; setOtherAppAudio() saving the default as none -> "FAIL: a choice of the default
//       is in the file too"; an unknown value applied as pause -> "FAIL: a choice this build does not know is named
//       as none"; the constructor dropping an unknown value -> "FAIL: a choice this build does not know is kept".
//       With mute the default, 2026-12-26 (T82a): the first, third and fourth again; and otherAppAudioLocked() taking keep running
//       for the default -> "FAIL: with no choice made mute is in force" and the unknown value's line.
void saved() {
    constexpr const char* kKey = "other_app_audio";
    const ScratchDir scratch("audio_saved");
    WallpaperManager::Config c = config();
    c.configFile = scratch.path() / "config.json";
    const auto onDisk = [&] {
        std::ifstream in(c.configFile);
        return nlohmann::json::parse(in, nullptr, false);
    };
    const auto action = [](const WallpaperManager& m) { return m.snapshot().otherAppAudio.action; };
    const auto muteInForce = [](WallpaperManager& m) {
        m.setOnBattery("keep_running");
        m.requestWallpaper("video", asset("wallpaper_tone.mp4"), 0);
        const WallpaperManager::Snapshot now = m.snapshot();
        const auto screen = now.pause.find(0);
        return now.otherAppAudio.playing && screen != now.pause.end() && !screen->second.paused;
    };
    {
        WallpaperManager m(c);
        m.setSound(false);
        check(action(m) == OtherAudioAction::Mute && muteInForce(m), "with no choice made mute is in force");
        check(onDisk().is_object() && onDisk().contains("sound") && !onDisk().contains(kKey), "with no choice made the file holds none");
        m.setOtherAppAudio("pause");
    }
    {
        WallpaperManager m(c);
        check(action(m) == OtherAudioAction::Pause, "a choice survives a restart");
        m.setOtherAppAudio("mute");
        check(onDisk().value(kKey, "") == "mute", "a choice of the default is in the file too");
    }
    const nlohmann::json newer = {{"duck", 0.5}};
    nlohmann::json edited = onDisk();
    if (!edited.is_object()) return harnessFailure("the config file could not be read back");
    edited[kKey] = newer;
    std::ofstream(c.configFile) << edited.dump();
    WallpaperManager m(c);
    check(!action(m) && muteInForce(m), "a choice this build does not know is named as none and applies as mute");
    m.setSound(true);
    check(!onDisk().contains("sound") && onDisk().value(kKey, nlohmann::json()) == newer,
          "a choice this build does not know is kept as it was read");
}

// GOAL (P4.413): a daemon started with mute or pause saved begins with it in force and lets go after 2 s without other
//       sound, also with nothing to restore.
// WHY-THIS-SHAPE: the real daemon, since the clock round that lets go is one its own start asks for, with no wallpaper
//       and no sound server, so nothing else brings one. The first look counts only within the 2 s; the time of
//       letting go is a lower bound from before the daemon was started, and one that never comes fails.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase startOverBus, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: the constructor not starting in force -> "FAIL: a daemon
//       started with pause saved begins with it"; backend/daemon/dbus_service.cpp renderRestored() not waking the
//       worker -> "FAIL: a daemon started with pause saved and nothing to restore".
//       The first again 2026-12-27 (T86), software driver: the same.
void startOverBus(NameWatcher& names) {
    for (const char* action : {"mute", "pause"}) {
        const std::string with = std::string(" with ") + action + " saved";
        const ScratchDir scratch("audio_start");
        std::error_code ec;
        fs::create_directories(scratch.path() / "config" / "wallpaperx", ec);
        std::ofstream(scratch.path() / "config" / "wallpaperx" / "config.json")
            << nlohmann::json{{"version", 1}, {"monitors", nlohmann::json::array()}, {"other_app_audio", action}}.dump();
        const auto began = Clock::now();
        scene_rig::Rig rig(names, {"XDG_CONFIG_HOME=" + (scratch.path() / "config").string()}, false);
        if (!rig.up()) return;
        const auto status = [&] { return getStatus(rig.proxy()).json().at("other_app_audio"); };
        const nlohmann::json first = status();
        const auto looked = Clock::now();
        if (first.value("action", "") != action) return harnessFailure("the daemon did not read the config file written for it: " + first.dump());
        if (looked - began >= 2s) {
            notVerified("P4.413 (a start)", "this host took two seconds to start the daemon");
        } else {
            check(first.value("playing", false), "a daemon started" + with + " begins with it in force");
        }
        check(waitFor(10s, [&] { return !status().value("playing", true); }) && Clock::now() - began >= 2s,
              "a daemon started" + with + " and nothing to restore lets go after two seconds");
        rig.stop();
    }
}

}  // namespace

int main() {
    g_testName = "other_app_audio_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("other-app-audio");
    const ScratchStateHome stateHome;
    const Wallpapers w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else if (!fs::exists(asset("wallpaper_tone.mp4"))) {
        notVerified("P4.408 to P4.413, P4.703, P4.717, P4.718", "the video fixtures were not generated");
    } else {
        if (phaseSelected("choices")) guardedPhase("choices", [&] { choices(w); });
        if (phaseSelected("particlesHear")) guardedPhase("particlesHear", [&] { particlesHear(w); });
        if (phaseSelected("settling")) guardedPhase("settling", [&] { settling(); });
        if (phaseSelected("turnedOn")) guardedPhase("turnedOn", [&] { turnedOn(); });
        if (phaseSelected("lateServer")) guardedPhase("lateServer", [&] { lateServer(); });
        if (phaseSelected("counts")) guardedPhase("counts", [&] { counts(); });
        if (phaseSelected("turnedDown")) guardedPhase("turnedDown", [&] { turnedDown(); });
        if (phaseSelected("connection")) guardedPhase("connection", [&] { connection(); });
        if (phaseSelected("both")) guardedPhase("both", [&] { both(); });
        if (phaseSelected("release")) guardedPhase("release", [&] { release(w); });
        if (phaseSelected("notMade")) guardedPhase("notMade", [&] { notMade(); });
        if (phaseSelected("hangs")) guardedPhase("hangs", [&] { hangs(); });
        if (phaseSelected("endsHung")) guardedPhase("endsHung", [&] { endsHung(); });
        if (phaseSelected("saved")) guardedPhase("saved", [&] { saved(); });
        if (phaseSelected("startOverBus")) {
            guardedPhase("startOverBus", [&] {
                NameWatcher names;
                startOverBus(names);
            });
        }
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in other_app_audio_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
