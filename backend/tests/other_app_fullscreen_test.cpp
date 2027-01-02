// SPDX-License-Identifier: GPL-3.0-or-later

// What every screen does while another application is fullscreen (goals P4.401 to P4.407, P4.414, P4.467): the five
// choices, Stop giving the graphics memory back, what a start waits for, who may end a report, the lock screen
// over a window, the planned restart under one, and the saved choice. P4.406's half about a sound that is being played is in
// audio_playback_test (coveredSound), which has the sound server. And what they do while displays sleep (P4.468 to
// P4.471), by the same stop.
//
// In process, against the manager and its render worker, because the waits (2 s and 30 s) are set shorter in
// the Config and several desktop processes are only names here; overTheBus and startSession drive the real
// daemon with its real waits. What is loaded is read from outside the manager: the daemon's own images are counted
// at vkCreateImage and vkDestroyImage, and an open video by the descriptors on its file. "Moves" is five new
// pictures, however long they take up to a limit; "stands still" is none over a span that starts once the
// render thread has gone round after the change.

#include "daemon/crash_record.h"
#include "daemon/render_worker.h"
#include "daemon/ring_depth.h"
#include "daemon/wallpaper_manager.h"
#include "support/decoder_message_id.h"
#include "support/validation_grade.h"
#include "tests/client/daemon_client.h"
#include "tests/client/scratch_dir.h"
#include "tests/manager_output.h"
#include "tests/other_app_rig.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using wallpaperx::DbusService;
using wallpaperx::NoFrameReason;
using wallpaperx::PauseMode;
using wallpaperx::RenderWorker;
using wallpaperx::ScreenFocus;
using wallpaperx::WallpaperManager;

using namespace wallpaperx::testing::other_app;

namespace {

// ---------------------------------------------------------------------------------------------- //

// GOAL (P4.401): with a fullscreen window on one of two screens, each choice does what it says and no more; a
//       maximized window is not one; and the stronger of the choice and a screen's own pause wins, the
//       screen's own outliving the window.
// WHY-THIS-SHAPE: the window is on the second screen and the sound on the first, so a mute that reaches only
//       the window's screen shows. The choices are changed under the same standing window, so each one is
//       told from the last by what it alone does. Every "stands still" has the same video moving before and
//       after it. Stop's settling is an hour here: only its standstill is graded, not its freeing.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase choices, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: anyFullscreenLocked() counting a maximized window ->
//       "FAIL: a maximized window is not a fullscreen one"; keep running yielding a pause -> "FAIL: keep
//       running: both screens move"; mute only on the window's screen -> "FAIL: mute: the other screen's sound
//       goes too"; mute yielding a pause -> "FAIL: mute: both screens go on moving"; pause per monitor yielding
//       nothing -> "FAIL: pause per monitor: the window's screen stands still"; pause per monitor pausing every
//       screen -> "FAIL: pause per monitor: the other screen moves and is heard"; pause all only on the
//       window's screen -> "FAIL: pause all: every screen stands still"; stop yielding nothing until in force
//       -> "FAIL: stop: every screen stands still before it has settled"; pausedLocked() asking for the
//       screen's own pause only with no window -> "FAIL: keep running does not lift a screen's own pause"; the
//       window's end clearing the screens' pause settings -> "FAIL: a screen's own pause outlives the
//       window's".
void choices() {
    const char* kGoals = "P4.401";
    WallpaperManager::Config c = config();
    c.stopSettle = 1h;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;

    // GOAL (P4.467): with nothing chosen, a fullscreen window pauses the wallpaper of its own screen alone.
    // WHY-THIS-SHAPE: no choice has been sent or saved here; the saved phase reads only what the status names.
    // CONTROL: control_batch.sh 2026-12-16 (T56a), NVIDIA, --phase choices, restored green: shared/other_app_setting.h
    //       with pause all as the default -> "FAIL: with nothing chosen the window's screen alone stands still".
    d.fullscreen("DP-2", true);
    check(d.still(1) && d.moves(0), "with nothing chosen the window's screen alone stands still");
    d.fullscreen("DP-2", false);

    d.choose("pause_all");
    d.focus("DP-1", ScreenFocus::Window, true);
    check(d.moves(0) && d.moves(1), "a maximized window is not a fullscreen one: both screens move under pause all");
    d.focus("DP-1", ScreenFocus::Desktop);
    if (!d.heard(0)) {
        harnessFailure("the first screen is not heard with no window fullscreen, so its silence would show nothing");
        return;
    }

    d.choose("keep_running");
    d.fullscreen("DP-2", true);
    check(d.moves(0) && d.moves(1) && d.heard(0), "keep running: both screens move and the sound goes on");
    d.choose("mute");
    check(!d.heard(0), "mute: the other screen's sound goes too");
    check(d.moves(0) && d.moves(1), "mute: both screens go on moving");
    d.choose("pause_per_monitor");
    check(d.still(1), "pause per monitor: the window's screen stands still, though its own setting is never to pause");
    check(d.moves(0) && d.heard(0), "pause per monitor: the other screen moves and is heard");
    d.choose("pause_all");
    check(d.still(0) && d.still(1), "pause all: every screen stands still");
    d.choose("stop");
    check(d.still(0) && d.still(1) && !d.stopped(), "stop: every screen stands still before it has settled");

    d.choose("keep_running");
    d.manager.setMonitorPause(1, toString(PauseMode::Always));
    d.worker.wake();
    check(d.still(1) && d.moves(0), "keep running does not lift a screen's own pause");
    d.choose("pause_all");
    if (!d.still(0)) return check(false, "pause all stops the screen again");
    d.fullscreen("DP-2", false);
    check(d.moves(0) && d.still(1), "a screen's own pause outlives the window's");
    d.manager.setMonitorPause(1, toString(PauseMode::Play));
    d.worker.wake();
    check(d.moves(1), "the screen whose own pause is lifted moves again");
}

// GOAL (P4.402): Stop gives back the video, the scene and the kept still, leaves each screen one image, hands
//       that one out still, to a consumer that has it and to a new one, and draws again no sooner than its
//       settling time after the window has gone.
// WHY-THIS-SHAPE: graphics memory is counted as the daemon's own live images and the video's open file, not
//       as the driver's free memory, which other programs move. The kept image is told by its number: a
//       picture that only looks the same could be a new image. The time is a lower bound only, true however
//       slow the host. The validation layers watch, since images go while a consumer holds some of them.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase stopGivesBack, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: giveBackEverythingLocked() without its video line ->
//       "FAIL: a stop closes the video"; without its scene line -> "FAIL: a stop gives back the scene's
//       images"; without dropKeptStillsLocked() -> "FAIL: a stop gives back the still kept"; without
//       keepCurrentOnly() -> "FAIL: a stop leaves each screen one image"; exportCurrentFrame() keeping one
//       image back of a ring of one -> "FAIL: a stop goes on handing out each screen's last picture";
//       renderer/vulkan/offscreen.cpp keepCurrentOnly() keeping the image before -> "FAIL: the picture handed
//       out during a stop is the one"; a stop in force yielding nothing, and giving nothing back -> "FAIL:
//       nothing is drawn during a stop"; reopenVideosLocked() returning while the choice is stop -> "FAIL: the
//       video and the scene move again after a stop"; no settling at the end of a stop -> "FAIL: nothing is
//       drawn until the window has been gone"; refill() to one image fewer (run again 2027-01-01, T90a) -> "FAIL: a screen that
//       moves again has all its images"; offscreen.cpp keepCurrentOnly() forgetting the views of what it frees -> "FAIL: a
//       stop and its end raise no validation message"; backend/daemon/wallpaper_manager.h kStopSettle of 1 s ->
//       "FAIL: unless set otherwise a stop settles in 2 s". No settling at the end run again 2026-12-16 (T56a).
// COVERAGE-ASSERT: every one of the things given back is counted present first.
void stopGivesBack(const Wallpapers& w, bool validated) {
    const char* kGoals = "P4.402 (what a stop gives back)";
    constexpr Millis kSettle = 600ms;
    const std::string video = asset("wallpaper_tone.mp4");
    WallpaperManager::Config c = config();
    check(c.stopSettle == 2s && c.stopUnansweredFor == 30s, "unless set otherwise a stop settles in 2 s and outlasts its reporter by 30 s");
    c.stopSettle = kSettle;
    c.enableValidation = validated;
    std::shared_ptr<const std::atomic<int>> messages;
    {
        Desk d(c);
        for (int i = 0; i < 3; ++i) d.screen(i, "DP-" + std::to_string(i + 1), kSizes[i]);
        d.wallpaper(0, "video", video);
        d.wallpaper(1, "scene", w.moving());
        d.wallpaper(2, "static", w.still("red"));
        if (!drawn(d, {0, 1, 2}, kGoals)) return;
        // A second still over the first, so another image of the ring holds a whole picture, the wrong one.
        const std::size_t first = d.pictures(2);
        d.wallpaper(2, "static", w.still("green"));
        if (!waitFor(20s, [&] { return d.pictures(2) > first; })) return check(false, "a second still is drawn over the first");
        if (!d.moves(0) || !d.moves(1)) return check(false, "the video and the scene move before the stop");
        d.choose("stop");
        for (int i = 0; i < 3; ++i) static_cast<void>(d.hand(i, ":1.50"));
        // One consumer a screen until the stop, which hands each screen's picture to a second.
        const int depth = static_cast<int>(wallpaperx::kLeastDepth), forTwo = static_cast<int>(wallpaperx::kTargetDepth);
        const auto screens = [] { return imagesOf(kSizes[0]) + imagesOf(kSizes[1]) + imagesOf(kSizes[2]); };
        const auto scene = [&] { return imagesInAll() - screens() - imagesOf(Wallpapers::kStillSize); };
        const int sceneBefore = scene();
        if (screens() != 3 * depth || imagesOf(Wallpapers::kStillSize) != 1 || sceneBefore <= 0 || descriptorsOn(video) < 1) {
            harnessFailure("before the stop: " + std::to_string(screens()) + " screen images, " +
                           std::to_string(imagesOf(Wallpapers::kStillSize)) + " kept still, " + std::to_string(sceneBefore) +
                           " others, " + std::to_string(descriptorsOn(video)) + " descriptors -- nothing to count going");
            return;
        }

        d.fullscreen("DP-1", true);
        if (!d.awaitStopped(true) || !d.settle()) return check(false, "a fullscreen window puts the stop in force");
        std::printf("other_app_fullscreen_test: in force: %d, %d, %d screen images, %d still, %d others (%d before), %d descriptors\n",
                    imagesOf(kSizes[0]), imagesOf(kSizes[1]), imagesOf(kSizes[2]), imagesOf(Wallpapers::kStillSize), scene(),
                    sceneBefore, descriptorsOn(video));
        check(descriptorsOn(video) == 0, "a stop closes the video");
        check(scene() == 0, "a stop gives back the scene's images");
        check(imagesOf(Wallpapers::kStillSize) == 0, "a stop gives back the still kept for a new layout");
        check(imagesOf(kSizes[0]) == 1 && imagesOf(kSizes[1]) == 1 && imagesOf(kSizes[2]) == 1, "a stop leaves each screen one image");
        bool handed = true;
        for (int i = 0; i < 3; ++i) {
            const uint64_t shown = d.manager.snapshot().monitors.at(i).generation;
            const Desk::Handed first = d.hand(i, ":1.50"), second = d.hand(i, ":1.51");
            handed = handed && first.handed && second.handed && first.image == second.image && first.generation == shown &&
                     second.generation == shown;
        }
        check(handed, "a stop goes on handing out each screen's last picture, to a new consumer too");
        const Desk::Handed green = d.hand(2, ":1.51", true);
        if (!green.centre) {
            notVerified("P4.402 (the kept picture's pixels)", green.unread);
        } else {
            scene_rig::checkPixel(green.centre, {0, 200, 0}, "the picture handed out during a stop is the one that was shown");
        }
        check(d.still(0) && d.still(1), "nothing is drawn during a stop");

        const auto ended = Clock::now();
        d.fullscreen("DP-1", false);
        const bool again = d.moves(0) && d.moves(1);
        check(again, "the video and the scene move again after a stop");
        if (again) {
            check(*d.pictureAfter(0, ended) - ended >= kSettle && *d.pictureAfter(1, ended) - ended >= kSettle,
                  "nothing is drawn until the window has been gone for the settling time");
        }
        check(imagesOf(kSizes[0]) == forTwo && imagesOf(kSizes[1]) == forTwo, "a screen that moves again has all its images");
        messages = d.manager.validationCounter();
        if (validated && !d.manager.validationLayerActive()) {
            notVerified("P4.402 (images given back under their readers)", "the validation layer is not active");
        }
    }
    if (validated && messages) check(messages->load() == 0, "a stop and its end raise no validation message");
}

// GOAL (P4.402): a change that lasts less than the settling time frees nothing while the wallpapers run and
//       loads nothing while they are stopped, however many of them follow one another.
// WHY-THIS-SHAPE: the short changes together last longer than the settling time, so a wait that adds them up
//       instead of beginning anew acts on them; one short change alone would pass that. A change the host
//       stretched to the settling time proves nothing and is reported so.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase briefChanges, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: settled() never resetting differsSince ->
//       "FAIL: windows fullscreen for a moment each free nothing"; settleStopLocked() not asking it while a stop in
//       force is wanted -> "FAIL: short looks at the desktop during a stop load nothing". Both run again for T48b, the second 2026-12-16 (T56a).
void briefChanges(const Wallpapers& w) {
    const char* kGoals = "P4.402 (short changes)";
    constexpr Millis kSettle = 1500ms, kShort = 450ms;
    constexpr int kTimes = 4;
    static_assert(kTimes * kShort > kSettle);
    const std::string video = asset("wallpaper_tone.mp4");
    WallpaperManager::Config c = config();
    c.stopSettle = kSettle;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", video);
    d.wallpaper(1, "scene", w.moving());
    if (!drawn(d, {0, 1}, kGoals) || !d.moves(0) || !d.moves(1)) return;
    d.choose("stop");
    // `yes` for a moment, kTimes over; false when a moment came too near the settling time.
    const auto flicker = [&](bool yes) {
        Clock::duration longest{};
        for (int i = 0; i < kTimes; ++i) {
            const auto from = Clock::now();
            d.fullscreen("DP-1", yes);
            if (!d.settle()) return false;
            std::this_thread::sleep_for(kShort);
            d.fullscreen("DP-1", !yes);
            if (!d.settle()) return false;
            longest = std::max(longest, Clock::now() - from);
            std::this_thread::sleep_for(50ms);
        }
        if (longest < kSettle - 100ms) return true;
        notVerified(kGoals, "this host stretched a short change to the settling time");
        return false;
    };

    const int made = g_made.load(), destroyed = g_destroyed.load(), open = descriptorsOn(video);
    if (!flicker(true)) return;
    std::this_thread::sleep_for(200ms);
    check(g_made.load() == made && g_destroyed.load() == destroyed && descriptorsOn(video) == open && open > 0 && !d.stopped(),
          "windows fullscreen for a moment each free nothing");
    check(d.moves(0) && d.moves(1), "both screens move after windows fullscreen for a moment");

    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true) || !d.settle()) return check(false, "a window that stays puts the stop in force");
    const int madeStopped = g_made.load();
    const std::size_t shown = d.pictures(0) + d.pictures(1);
    if (!flicker(false)) return;
    std::this_thread::sleep_for(200ms);
    check(g_made.load() == madeStopped && descriptorsOn(video) == 0 && d.stopped() && d.pictures(0) + d.pictures(1) == shown,
          "short looks at the desktop during a stop load nothing");
}

// GOAL (P4.402): a wallpaper, a setting and a size sent during a stop draw and load nothing then, a screen with
//       no picture says it is stopped, and all three are what is shown once the stop has ended.
// WHY-THIS-SHAPE: read from the pixels handed out, since a request that was dropped leaves a status like one
//       that was drawn.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase meanwhile, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: renderPassLocked() and pass_breaks.cpp takeTurn()
//       without their stop guards -> "FAIL: what is sent during a stop draws and loads nothing";
//       exportCurrentFrame() never answering Stopped -> "FAIL: a screen with no picture during a stop says it
//       is stopped"; settleStopLocked() posting nothing at the end -> "FAIL: the wallpaper sent during a stop
//       is shown after it"; the same -> "FAIL: the setting and size sent during a stop are shown".
void meanwhile(const Wallpapers& w) {
    const char* kGoals = "P4.402 (what is sent during a stop)";
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    Desk d(c);
    for (int i = 0; i < 2; ++i) d.screen(i, "DP-" + std::to_string(i + 1), kSizes[i]);
    d.wallpaper(0, "static", w.still("green"));
    d.wallpaper(1, "scene", w.extra());
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.choose("stop");
    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true) || !d.settle()) return check(false, "a fullscreen window puts the stop in force");

    const int made = g_made.load();
    const std::size_t before = d.pictures(0) + d.pictures(1);
    d.wallpaper(0, "static", w.still("red"));
    if (d.manager.setWallpaperProperties(1, {{"scene.extra", true}})) d.worker.post(1);
    std::vector<int> redraw;
    d.manager.setOutputSize("DP-2", kSizes[2].width, kSizes[2].height, redraw);
    for (const int id : redraw) d.worker.post(id);
    if (!d.settle()) return;
    std::this_thread::sleep_for(400ms);
    check(g_made.load() == made && d.pictures(0) + d.pictures(1) == before, "what is sent during a stop draws and loads nothing");
    const Desk::Handed waiting = d.hand(0, ":1.50");
    check(!waiting.handed && waiting.reason == NoFrameReason::Stopped, "a screen with no picture during a stop says it is stopped");

    d.fullscreen("DP-1", false);
    const auto shows = [&](int monitor, scene_rig::Pixel want, Size size, const char* what) {
        Desk::Handed last;
        const bool shown = waitFor(15s, [&] {
            // A consumer of its own each time: one that gives nothing back is refused its third.
            static int consumer = 100;
            const std::string name = ":1." + std::to_string(++consumer);
            last = d.hand(monitor, name.c_str(), true);
            d.manager.forgetHeldBuffers(name);
            return last.handed && (!last.centre || (scene_rig::near(last.centre, want) && last.size.width == size.width &&
                                                    last.size.height == size.height));
        });
        if (last.handed && !last.centre) return notVerified(kGoals, last.unread);
        check(shown, what);
        if (!shown && last.centre) {
            std::fprintf(stderr, "  %ux%u, centre %d %d %d\n", last.size.width, last.size.height, last.centre->r, last.centre->g,
                         last.centre->b);
        }
    };
    shows(0, {200, 0, 0}, kSizes[0], "the wallpaper sent during a stop is shown after it");
    shows(1, {255, 255, 255}, kSizes[2], "the setting and size sent during a stop are shown after it");
}

// GOAL (P4.402): after a stop, a video that has far to catch up keeps its picture up meanwhile and does not
//       keep another screen from moving.
// WHY-THIS-SHAPE: a 4K file whose only key picture is its first, stopped five seconds in, so the catch-up
//       decodes some 150 pictures. The other screen's pictures are counted up to the first new one of the 4K
//       screen; a catch-up over in under 300 ms leaves no room for them and is reported as not graded.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase catchUp, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: targetsSized() refusing a ring of one, so that the
//       images are made anew -> "FAIL: the other screen moves while a video catches up"; refill() followed by
//       forgetImages() -> "FAIL: the picture stays up while its video catches up".
void catchUp() {
    const char* kGoals = "P4.402 (a catch-up beside another screen)";
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_4k_long_gop.mp4"));
    d.wallpaper(1, "video", asset("wallpaper_tone.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.choose("stop");
    if (!d.moves(0, 150, 20s)) return notVerified(kGoals, "this host did not play five seconds of the 4K video in 20 s");
    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true) || !d.settle()) return check(false, "a fullscreen window puts the stop in force");
    const std::size_t before = d.pictures(0);
    d.fullscreen("DP-1", false);
    if (!d.awaitStopped(false)) return check(false, "the stop ends once the window has gone");
    const auto ended = Clock::now();
    int looks = 0, gone = 0;
    const bool back = waitFor(30s, [&] {
        ++looks;
        gone += d.manager.snapshot().monitors.at(0).hasFrame ? 0 : 1;
        return d.pictures(0) > before;
    });
    check(gone == 0, "the picture stays up while its video catches up after a stop");
    if (!back) return check(false, "the 4K video moves again after a stop");
    const auto caughtUp = *d.pictureAfter(0, ended);
    const auto took = std::chrono::duration_cast<Millis>(caughtUp - ended);
    const std::size_t beside = d.picturesBetween(1, ended, caughtUp);
    std::printf("other_app_fullscreen_test: the catch-up took %lld ms, with %zu pictures on the other screen; %d looks\n",
                static_cast<long long>(took.count()), beside, looks);
    if (took < 300ms || looks < 10) return notVerified(kGoals, "the catch-up was over too soon to grade");
    check(beside >= 5, "the other screen moves while a video catches up after a stop");
}

// GOAL (P4.403): a stop ends a build under way and leaves no record of a wallpaper being applied, so a death
//       from then on is not put down to it; the build owed is made after the stop.
// WHY-THIS-SHAPE: the compiler process is stopped once it has drawn a first scene, so the second scene's
//       programs cannot come; the record is gone while it still stands stopped, so the build was given up, not
//       finished, and within 3 s, before the daemon gives up a compiler that does not answer (5 s). The
//       record on disk is what the next start reads.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase buildGivenUp, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: backend/daemon/pass_breaks.cpp takeTurn() never
//       answering Stopped (then named OtherApp) -> "FAIL: a stop gives up a build under way"; the pass given up marked serviced ->
//       "FAIL: a build given up by a stop is still owed"; settleStopLocked() posting nothing at the end ->
//       "FAIL: the build given up by a stop is made after it". The first run again 2026-12-16 (T56a).
void buildGivenUp(const Wallpapers& w) {
    const char* kGoals = "P4.403 (a build given up)";
    const ScratchDir scratch("fs_build");
    const fs::path starts = scratch.path() / "starts", script = scratch.path() / "compiler.sh";
    {
        std::ofstream(script) << "#!/bin/sh\necho $$ >> '" << starts.string() << "'\nexec '" << WALLPAPERX_SHADER_COMPILER_PATH << "'\n";
        std::error_code ec;
        fs::permissions(script, fs::perms::owner_all, ec);
        if (!scratch.ok() || ec) return harnessFailure("the compiler's script could not be written");
    }
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    c.stateDir = scratch.path() / "state";
    c.shaderCompiler = script;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.choose("stop");
    d.wallpaper(0, "scene", w.moving());
    if (!drawn(d, {0}, kGoals)) return;
    pid_t compiler = 0;
    std::ifstream in(starts);
    for (pid_t pid = 0; in >> pid;) compiler = pid;
    const auto standsStopped = [&] {
        std::string text;
        std::getline(std::ifstream("/proc/" + std::to_string(compiler) + "/stat"), text);
        const std::size_t name = text.rfind(") ");
        return name != std::string::npos && text.size() > name + 2 && text[name + 2] == 'T';
    };
    // After the desk, so a phase left early lets the compiler go on before the worker is stopped.
    struct LetGo {
        pid_t pid;
        ~LetGo() {
            if (pid > 0) ::kill(pid, SIGCONT);
        }
    } letGo{compiler};
    if (compiler <= 0 || ::kill(compiler, SIGSTOP) != 0 || !waitFor(2s, standsStopped)) {
        return harnessFailure("there is no compiler process to stop");
    }
    d.wallpaper(0, "scene", w.extra());
    const fs::path record = wallpaperx::crashRecordPath(c.stateDir, 0);
    const auto status = [&] { return d.manager.snapshot().monitors.at(0); };
    if (!waitFor(2s, [&] { return fs::exists(record) && status().renderOutstanding; })) {
        return notVerified(kGoals, "the second scene's build left no record to take back");
    }
    d.fullscreen("DP-1", true);
    const bool gone = waitFor(3s, [&] { return !fs::exists(record); });
    check(gone && standsStopped(), "a stop gives up a build under way, and its record with it");
    check(status().lastError.empty() && status().renderOutstanding, "a build given up by a stop is still owed, and no error");
    ::kill(compiler, SIGCONT);
    if (!gone) return;
    const std::size_t before = d.pictures(0);
    d.fullscreen("DP-1", false);
    check(waitFor(30s, [&] { return d.pictures(0) > before && !status().renderOutstanding; }) && status().hasFrame && status().lastError.empty(),
          "the build given up by a stop is made after it");
}

// GOAL (P4.403): neither a pause nor a stop for a fullscreen window counts as the video having played, and a
//       stop counts as no death: a count of one stays one through both, and clears once the video has played.
// WHY-THIS-SHAPE: each standstill alone is longer than the play that clears the count, and the plays between
//       them together are shorter, so a count of 0 is a standstill counted and a 2 a stop taken for a crash.
//       Plays the host stretched to that are reported as not graded. That the count does clear in the end
//       keeps the first half from passing on a daemon that never clears one.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase stopCredit, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: noteDrawnChangeLocked() crediting a screen let go
//       with the play that clears the count -> "FAIL: the time a screen stands under pause_all is neither";
//       settleStopLocked() doing so at the end of a stop -> "FAIL: the time a screen stands under stop is
//       neither"; creditCleanPlayLocked() asking for a hundred times the play -> "FAIL: the count clears once
//       the video has played".
void stopCredit() {
    const char* kGoals = "P4.403 (a stop is neither play nor a crash)";
    constexpr Millis kClean = 4000ms, kPlays = 700ms;
    const ScratchDir scratch("fs_credit");
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    c.cleanPlayAfter = kClean;
    c.configFile = scratch.path() / "config.json";
    c.stateDir = scratch.path() / "state";
    const std::string video = asset("wallpaper_tone.mp4");
    std::ofstream(c.configFile) << nlohmann::json{
        {"version", 1}, {"monitors", {{{"monitor_id", 0}, {"type", "video"}, {"path", video}, {"output", "DP-1"}}}}}.dump();
    {
        wallpaperx::PlayingRecord record(c.stateDir);
        record.start({{0, video, 1}});
    }
    const auto deaths = [&] {
        const auto history = wallpaperx::readPlayingRecord(c.stateDir);
        if (!history) return -1;
        for (const wallpaperx::PlayingVideo& v : history->videos) {
            if (v.monitorId == 0) return v.deaths;
        }
        return 0;
    };
    Desk d(c);
    const std::vector<int> restored = d.manager.restoreSaved();
    d.manager.recordStartingVideos();
    if (deaths() != 1) return harnessFailure("the video does not start with one death, so nothing could clear or add to it");
    for (const int id : restored) d.worker.post(id);
    if (!drawn(d, {0}, kGoals)) return;
    auto began = *d.pictureAfter(0, {});
    Clock::duration played{};
    std::this_thread::sleep_for(kPlays);
    for (const char* action : {"pause_all", "stop"}) {
        d.choose(action);
        d.fullscreen("DP-1", true);
        played += Clock::now() - began;
        if (std::strcmp(action, "stop") == 0 && !d.awaitStopped(true)) return check(false, "a fullscreen window puts the stop in force");
        std::this_thread::sleep_for(kClean + 500ms);
        d.fullscreen("DP-1", false);
        began = Clock::now();
        if (!d.moves(0, 2)) return check(false, std::string("the video plays again after ") + action);
        std::this_thread::sleep_for(kPlays);
        const int count = deaths();
        if (played + (Clock::now() - began) >= kClean - 200ms) return notVerified(kGoals, "this host stretched the plays to the time that clears the count");
        check(count == 1, std::string("the time a screen stands under ") + action + " is neither play nor a crash");
        if (count != 1) std::fprintf(stderr, "  the count is %d\n", count);
    }
    check(waitFor(15s, [&] { return deaths() == 0; }), "the count clears once the video has played after a stop");
}

// GOAL (P4.403): a daemon started with Stop saved, told within the settling time of a fullscreen window, loads
//       nothing, and shows its wallpapers once the window has gone.
// WHY-THIS-SHAPE: the saved wallpapers are posted before the report, as the daemon's own start does; a start
//       that did not wait for reports would have loaded them by then. Images and files are counted
//       over two settling times.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase startStopped, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: the constructor not beginning with the wait ->
//       "FAIL: a start with Stop saved under a fullscreen window"; exportCurrentFrame() never answering Stopped ->
//       "FAIL: a screen not loaded yet says it is stopped"; settleStopLocked() posting nothing at the end ->
//       "FAIL: the saved wallpapers move once the window has gone". All three run again for T48b. 2026-12-16 (T56a),
//       P4.467: backend/daemon/config_store.cpp load() not handing the choice over, and Pause for a display asleep, whose
//       Stop would wait too -> "FAIL: a start with Stop saved under a fullscreen window".
void startStopped(const Wallpapers& w) {
    const char* kGoals = "P4.403 (a start under a fullscreen window)";
    const ScratchDir scratch("fs_start");
    const std::string video = asset("wallpaper_tone.mp4");
    WallpaperManager::Config c = config();
    c.stopSettle = 1s;
    c.awaitReports = true;
    c.configFile = scratch.path() / "config.json";
    std::ofstream(c.configFile) << nlohmann::json{
        {"version", 1},
        {"other_app_fullscreen", "stop"},
        {"monitors",
         {{{"monitor_id", 0}, {"type", "video"}, {"path", video}, {"output", "DP-1"}},
          {{"monitor_id", 1}, {"type", "scene"}, {"path", w.moving()}, {"output", "DP-2"}}}}}.dump();
    const int made = g_made.load();
    const auto started = Clock::now();
    Desk d(c);
    const std::vector<int> restored = d.manager.restoreSaved();
    for (const int id : restored) d.worker.post(id);
    d.fullscreen("DP-1", true);
    if (restored.size() != 2) return harnessFailure("the config file did not restore two wallpapers");
    if (Clock::now() - started > 900ms) return notVerified(kGoals, "this host took the settling time to start");
    int opened = 0;
    const bool loaded = waitFor(2200ms, [&] {
        opened = std::max(opened, descriptorsOn(video));
        return g_made.load() != made || opened != 0;
    });
    check(!loaded && d.stopped() && d.pictures(0) + d.pictures(1) == 0, "a start with Stop saved under a fullscreen window loads nothing");
    check(d.hand(0, ":1.50").reason == NoFrameReason::Stopped, "a screen not loaded yet says it is stopped");
    d.fullscreen("DP-1", false);
    check(d.moves(0) && d.moves(1), "the saved wallpapers move once the window has gone");
}

// GOAL (P4.414): a start told to wait for reports loads nothing until each screen with a wallpaper has been
//       heard, and then soon; a yes right after the last no still keeps everything back; a screen never heard
//       of is waited for no longer than the time set; with nobody to wait for a start loads at once. Meanwhile
//       GetFrame answers Stopped and the status does not say the wallpapers are stopped.
// WHY-THIS-SHAPE: Stop is saved, the one choice that waits, and Pause for a display asleep, whose Stop waits for
//       word of the displays too, which nobody here gives. The time set is 6 s where a screen's word
//       must end the wait, so the two ends cannot be mistaken for each other, and 1.5 s, as a lower bound, where
//       it must end by itself. The screens go on repeating their no, as the plugin may, and a third one has no
//       wallpaper and says nothing. Pictures alone would miss a file opened too early, so images and files count.
// CONTROL: control_batch.sh 2026-12-13 (T48b), NVIDIA, --phase startHeard, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp: the first screen's word ending the wait -> "FAIL: a start with one
//       of two screens heard loads nothing"; exportCurrentFrame() answering Stopped only once a window is
//       reported -> "FAIL: a starting daemon answers GetFrame with Stopped"; snapshot() taking the wait for a
//       stop -> "FAIL: a starting daemon's status does not say"; setOutputFullscreen() waiting for the screen
//       without a wallpaper too, and a repeated no beginning the last quarter second anew -> "FAIL: a start loads
//       once both screens with a wallpaper are heard"; no quarter second after the last no -> "FAIL: a window
//       reported right after the last screen's no"; a wait of an hour -> "FAIL: a screen never heard of is waited
//       for"; the constructor not looking at awaitReports -> "FAIL: a start with nobody to wait for". All but GetFrame's
//       run again 2026-12-16 (T56a) on startHeardLocked() and hearLocked(), where the wait now ends; the one about a
//       screen without a wallpaper without the repeated no.
void startHeard(const Wallpapers& w) {
    const char* kGoals = "P4.414 (what a start waits for)";
    constexpr Millis kLong = 6s, kShort = 1500ms;
    const ScratchDir scratch("fs_heard");
    const std::string video = asset("wallpaper_tone.mp4");
    const auto startConfig = [&](Clock::duration settle, bool waits) {
        WallpaperManager::Config c = config();
        c.stopSettle = settle;
        c.awaitReports = waits;
        c.configFile = scratch.path() / "config.json";
        std::ofstream(c.configFile, std::ios::trunc) << nlohmann::json{
            {"version", 1},
            {"other_app_fullscreen", "stop"},
            {"display_asleep", "pause"},
            {"monitors",
             {{{"monitor_id", 0}, {"type", "video"}, {"path", video}, {"output", "DP-1"}},
              {{"monitor_id", 1}, {"type", "static"}, {"path", w.still("green")}, {"output", "DP-2"}}}}}.dump();
        return c;
    };
    struct Start {
        int made = g_made.load();
        Clock::time_point began = Clock::now();
        Desk d;
        const std::string& video;
        bool restored = false;
        Start(WallpaperManager::Config c, const std::string& file) : d(std::move(c)), video(file) {
            const std::vector<int> ids = d.manager.restoreSaved();
            for (const int id : ids) d.worker.post(id);
            d.screen(2, "DP-3", kSizes[2]);
            restored = ids.size() == 2;
            if (!restored) harnessFailure("the config file did not restore two wallpapers");
        }
        bool loaded() const { return g_made.load() != made || descriptorsOn(video) > 0; }
        bool answerStopped() { return d.hand(0, ":1.50").reason == NoFrameReason::Stopped && d.hand(1, ":1.50").reason == NoFrameReason::Stopped; }
    };
    {
        Start s(startConfig(kLong, true), video);
        if (!s.restored) return;
        const bool before = s.answerStopped();
        s.d.fullscreen("DP-1", false);
        const bool early = waitFor(1s, [&] { return s.loaded(); });
        const bool after = s.answerStopped();
        const bool saysStopped = s.d.stopped();
        if (Clock::now() - s.began > kLong - 2s) return notVerified(kGoals, "this host was too slow to tell a screen's word from the end of the wait");
        check(!early, "a start with one of two screens heard loads nothing");
        check(before && after, "a starting daemon answers GetFrame with Stopped, before and after a first report");
        check(!saysStopped, "a starting daemon's status does not say the wallpapers are stopped");
        const bool soon = waitFor(std::chrono::duration_cast<Millis>(s.began + kLong - 500ms - Clock::now()), [&] {
            s.d.fullscreen("DP-1", false);
            s.d.fullscreen("DP-2", false);
            return s.loaded();
        });
        check(soon && waitFor(20s, [&] { return s.d.pictures(0) > 0 && s.d.pictures(1) > 0; }),
              "a start loads once both screens with a wallpaper are heard, long before the wait is over");
    }
    {
        Start s(startConfig(kLong, true), video);
        if (!s.restored) return;
        s.d.fullscreen("DP-1", false);
        const auto no = Clock::now();
        s.d.fullscreen("DP-2", false);
        std::this_thread::sleep_for(100ms);
        s.d.fullscreen("DP-2", true);
        if (Clock::now() - no >= 200ms) return notVerified(kGoals, "this host stretched the moment between a no and a yes");
        const bool loaded = waitFor(1500ms, [&] { return s.loaded(); });
        check(!loaded && s.d.stopped(), "a window reported right after the last screen's no keeps everything back");
    }
    {
        Start s(startConfig(kShort, true), video);
        if (!s.restored) return;
        s.d.fullscreen("DP-1", false);
        const bool loaded = waitFor(15s, [&] { return s.loaded(); });
        check(loaded && Clock::now() - s.began >= kShort, "a screen never heard of is waited for as long as set and no longer");
    }
    Start s(startConfig(1h, false), video);
    if (!s.restored) return;
    check(waitFor(20s, [&] { return s.d.pictures(0) > 0 && s.d.pictures(1) > 0; }), "a start with nobody to wait for loads at once");
}

// GOAL (P4.414): the daemon itself waits for reports where the session is Plasma, also named among others, and
//       on no other desktop; its wait is two seconds.
// WHY-THIS-SHAPE: GetFrame is asked again and again from the moment the name is taken. Under Plasma it must say
//       Stopped and the picture come no sooner than two seconds after the start, elsewhere it must never say so
//       until the picture is there; neither half needs the host to be quick.
// CONTROL: control_batch.sh 2026-12-13 (T48b), NVIDIA, --phase startSession, each alone, each restored green; in
//       sessionIsPlasma() (backend/daemon/main.cpp): every desktop taken for Plasma -> "FAIL: outside Plasma a
//       start waits for nobody"; KDE known only where it is the whole name -> "FAIL: under Plasma a start waits
//       two seconds for its screens (XDG_CURRENT_DESKTOP=ubuntu:KDE)"
void startSession(NameWatcher& names, const Wallpapers& w) {
    const char* kGoals = "P4.414 (the session)";
    struct Session {
        const char* desktop;
        bool waits;
    };
    for (const Session& session : {Session{"KDE", true}, Session{"ubuntu:KDE", true}, Session{"Hyprland", false}}) {
        const ScratchDir scratch("fs_session");
        std::error_code ec;
        fs::create_directories(scratch.path() / "wallpaperx", ec);
        std::ofstream(scratch.path() / "wallpaperx" / "config.json") << nlohmann::json{
            {"version", 1},
            {"other_app_fullscreen", "stop"},
            {"monitors", {{{"monitor_id", 0}, {"type", "static"}, {"path", w.still("green")}, {"output", "DP-1"}}}}}.dump();
        const auto began = Clock::now();
        scene_rig::Rig rig(names, {"XDG_CONFIG_HOME=" + scratch.path().string(), std::string("XDG_CURRENT_DESKTOP=") + session.desktop}, false);
        if (!rig.up()) return;
        const bool inTime = Clock::now() - began < 1500ms;
        bool saidStopped = false;
        std::string answer;
        const bool picture = waitFor(20s, [&] {
            answer = errorNameFrom([&] { static_cast<void>(getFrame(rig.proxy(), 0)); });
            saidStopped = saidStopped || answer == wallpaperx::kErrorStopped;
            return answer.empty();
        });
        const auto took = Clock::now() - began;
        const std::string where = std::string(" (XDG_CURRENT_DESKTOP=") + session.desktop + ")";
        if (!picture) std::fprintf(stderr, "  the last answer was %s\n", answer.c_str());
        if (!session.waits) {
            check(picture && !saidStopped, "outside Plasma a start waits for nobody" + where);
        } else if (!inTime) {
            notVerified(kGoals, "this host took most of the two seconds to start the daemon" + where);
        } else {
            check(picture && saidStopped && took >= 2s, "under Plasma a start waits two seconds for its screens" + where);
        }
        rig.stop();
    }
}

// GOAL (P4.404): a report ends with its process. A pause ends at once; a stop in force stands, also against a
//       new process saying there is no such window, until one is reported and ends as usual, or for the time
//       set, and then the settling time.
// WHY-THIS-SHAPE: the time set is an hour where the stop must stand or end by a report, so neither can be the
//       limit's doing, and short where the limit itself is graded: a lower bound, which a slow host cannot
//       break, and a wait for the end that fails if it never comes.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase reporterLeaves, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: forgetOutputFullscreen() dropping nothing -> "FAIL:
//       a pause ends when the process that reported"; it leaving no grace -> "FAIL: a stop stands after the
//       process that reported"; setOutputFullscreen() ending the grace on a no -> "FAIL: a new process that has
//       not listed its windows yet"; a yes not stored while a stop is in force -> "FAIL: a new process that
//       reports the window keeps the stop"; a yes not ending the grace -> "FAIL: a stop taken over by a new
//       process ends"; the grace never expiring -> "FAIL: a stop ends in time with nobody"; the same -> "FAIL:
//       a stop ends in time with only a no"; half the grace -> "FAIL: for the time set and the settling time
//       with nobody"; the same -> "FAIL: for the time set and the settling time with only a no". The yes not stored run
//       again 2026-12-16 (T56a).
void reporterLeaves() {
    const char* kGoals = "P4.404";
    constexpr Millis kSettle = 300ms;
    const auto start = [&](Desk& d) {
        d.screen(0, "DP-1", kSizes[0]);
        d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
        return drawn(d, {0}, kGoals);
    };
    {
        WallpaperManager::Config c = config();
        c.stopSettle = kSettle;
        c.stopUnansweredFor = 1h;
        Desk d(c);
        if (!start(d)) return;
        d.choose("pause_all");
        d.fullscreen("DP-1", true);
        if (!d.still(0)) return check(false, "pause all stops the screen");
        d.leaves(kPlasma);
        check(d.moves(0), "a pause ends when the process that reported the window leaves");
        d.choose("stop");
        d.fullscreen("DP-1", true);
        if (!d.awaitStopped(true)) return check(false, "a fullscreen window puts the stop in force");
        d.leaves(kPlasma);
        check(d.staysStopped(true, 4 * kSettle), "a stop stands after the process that reported the window has left");
        d.fullscreen("DP-1", false, kPlasma2);
        check(d.staysStopped(true, 4 * kSettle), "a new process that has not listed its windows yet does not end a stop");
        d.fullscreen("DP-1", true, kPlasma2);
        check(d.staysStopped(true, 4 * kSettle), "a new process that reports the window keeps the stop");
        d.fullscreen("DP-1", false, kPlasma2);
        check(d.awaitStopped(false) && d.moves(0), "a stop taken over by a new process ends with its report");
    }
    constexpr Millis kUnanswered = 1500ms;
    WallpaperManager::Config c = config();
    c.stopSettle = kSettle;
    c.stopUnansweredFor = kUnanswered;
    Desk d(c);
    if (!start(d)) return;
    d.choose("stop");
    for (const bool answered : {false, true}) {
        d.fullscreen("DP-1", true);
        if (!d.awaitStopped(true)) return check(false, "a fullscreen window puts the stop in force");
        const auto left = Clock::now();
        d.leaves(kPlasma);
        if (answered) d.fullscreen("DP-1", false, kPlasma2);
        const bool ended = d.awaitStopped(false);
        const auto after = Clock::now() - left;
        const std::string who = answered ? "with only a no from the next process" : "with nobody to speak for the screen";
        check(ended && d.moves(0), "a stop ends in time " + who);
        check(!ended || after >= kUnanswered + kSettle, "a stop stands for the time set and the settling time " + who);
        d.leaves(kPlasma2);
    }
}

// GOAL (P4.404, P4.402, P4.401 over the bus): the daemon itself ends the reports of a connection that has gone,
//       takes two seconds before it stops, keeps the stop when the connection goes, and answers GetFrame
//       for a screen with no picture then with the error the plugin knows; a wrong choice or screen is refused.
// WHY-THIS-SHAPE: the real daemon with its real waits, the reporter a connection of its own that is dropped.
//       The stop is watched for over the settling time after that, since an ending stop shows only then.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase overTheBus, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: backend/daemon/dbus_service.cpp answering
//       RenderFailed for it -> "FAIL: a choice the daemon does not know is refused"; dbus_service.cpp answering
//       InvalidArgs for it -> "FAIL: a screen no monitor answers to is refused"; SetOutputFullscreen passing on
//       no yes -> "FAIL: a window reported over the bus pauses the screen"; forgetClient() not calling
//       forgetOutputFullscreen() -> "FAIL: the screen moves once the connection that reported";
//       wallpaper_manager.h kStopSettle of 1 s -> "FAIL: the daemon stops two seconds after a window";
//       completeFrame() sending RenderFailed for Stopped -> "FAIL: GetFrame says the wallpapers are stopped";
//       forgetOutputFullscreen() leaving no grace -> "FAIL: the stop stands after the connection that
//       reported"; settleStopLocked() posting nothing at the end -> "FAIL: the wallpaper sent during the stop
//       is shown after it".
void overTheBus(NameWatcher& names, const Wallpapers& w) {
    scene_rig::Rig rig(names, {}, false);
    if (!rig.up()) return;
    const std::string video = asset("wallpaper_tone.mp4");
    scene_rig::screen(rig, 0, "DP-1", 96, 54);
    scene_rig::screen(rig, 1, "DP-2", 96, 54);
    setWallpaper(rig.proxy(), "video", video, 0);
    if (!rig.awaitFrame(0, 0) || rig.collectFor(0, 1s) < 3) {
        notVerified("P4.404 (over the bus)", "the daemon did not play the video on this host");
        return;
    }
    const auto choose = [&](const std::string& action) {
        rig.proxy().callMethod("SetOtherAppFullscreen").onInterface(DbusService::kInterface).withArguments(action);
    };
    struct Reporter {
        std::unique_ptr<sdbus::IConnection> bus = sdbus::createSessionBusConnection();
        std::unique_ptr<sdbus::IProxy> proxy = sdbus::createProxy(*bus, sdbus::ServiceName{DbusService::kBusName},
                                                                 sdbus::ObjectPath{DbusService::kObjectPath});
        void says(const std::string& output, bool yes) {
            proxy->callMethod("SetOutputFullscreen").onInterface(DbusService::kInterface).withArguments(output, yes);
        }
    };
    const auto stopped = [&] { return getStatus(rig.proxy()).json().at("other_app_fullscreen").at("stopped").get<bool>(); };
    check(errorNameFrom([&] { choose("halt"); }) == "org.freedesktop.DBus.Error.InvalidArgs", "a choice the daemon does not know is refused");

    auto reporter = std::make_unique<Reporter>();
    check(errorNameFrom([&] { reporter->says("DP-9", true); }) == wallpaperx::kErrorUnknownOutput, "a screen no monitor answers to is refused");
    choose("pause_all");
    reporter->says("DP-1", true);
    static_cast<void>(rig.collectFor(0, 300ms));
    check(rig.collectFor(0, 700ms) == 0, "a window reported over the bus pauses the screen");
    reporter.reset();
    check(rig.collectUntilNew(0, 10s) && rig.collectFor(0, 1s) >= 3, "the screen moves once the connection that reported the window has gone");

    reporter = std::make_unique<Reporter>();
    choose("stop");
    const auto asked = Clock::now();
    reporter->says("DP-1", true);
    const bool inForce = waitFor(10s, stopped);
    check(inForce && Clock::now() - asked >= 2s, "the daemon stops two seconds after a window is reported");
    if (!inForce) return;
    setWallpaper(rig.proxy(), "static", w.still("green"), 1);
    check(errorNameFrom([&] { static_cast<void>(getFrame(rig.proxy(), 1)); }) == wallpaperx::kErrorStopped,
          "GetFrame says the wallpapers are stopped where there is no picture");
    reporter.reset();
    check(!waitFor(3500ms, [&] { return !stopped(); }), "the stop stands after the connection that reported the window has gone");
    Reporter next;
    next.says("DP-1", true);
    next.says("DP-1", false);
    check(waitFor(10s, [&] { return !stopped(); }) && rig.awaitFrame(1, 0), "the wallpaper sent during the stop is shown after it");
    rig.stop();
}

// GOAL (P4.405): a window under the lock screen neither pauses nor stops the lock screen's wallpaper, its
//       display lit or dark, while the sound stays as the window has it; unlocking puts the window back in
//       force.
// WHY-THIS-SHAPE: the two processes report as the plugin does: the desktop says it is hidden and goes on
//       reporting its window, the lock screen says it is drawn, and no longer so when the display goes dark.
//       Stop is watched over several settling times, as it would come back only after one.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase lockScreen, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: behindLockScreen never true -> "FAIL: the lock
//       screen over a fullscreen window moves"; soundAllowedLocked() asking for covering windows only -> "FAIL:
//       locking over a fullscreen window starts no sound"; behindLockScreen without its test of being drawn,
//       and forgetOutputVisibility() dropping nothing -> "FAIL: unlocking pauses the screen under the window
//       again"; behindLockScreen not true while a stop is in force -> "FAIL: a stop ends under the lock
//       screen"; a lock screen counting only while drawn -> "FAIL: a lock screen whose display goes dark stops
//       nothing"; the same -> "FAIL: a lock screen whose display is lit again moves"; soundAllowedLocked()
//       asking for covering windows only -> "FAIL: no sound plays under the lock screen during any"; as for
//       unlocking above, only while the choice is stop -> "FAIL: unlocking over the window stops the wallpapers
//       again"; keep running yielding mute -> "FAIL: with keep running the window leaves the sound on".
void lockScreen() {
    const char* kGoals = "P4.405 (a window under the lock screen)";
    constexpr Millis kSettle = 300ms;
    WallpaperManager::Config c = config();
    c.stopSettle = kSettle;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.visible("DP-1", true, kPlasma);
    d.focus("DP-1", ScreenFocus::Desktop);
    if (!d.heard(0)) return harnessFailure("the screen is not heard before any window, so its silence would show nothing");
    const auto lock = [&] {
        d.visible("DP-1", true, kLock);
        d.visible("DP-1", false, kPlasma);
    };
    const auto unlock = [&] {
        d.visible("DP-1", true, kPlasma);
        d.leaves(kLock);
    };

    d.choose("pause_per_monitor");
    d.fullscreen("DP-1", true);
    if (!d.still(0)) return check(false, "a fullscreen window pauses its screen");
    lock();
    d.fullscreen("DP-1", false, kLock);
    check(d.moves(0), "the lock screen over a fullscreen window moves");
    check(!d.heard(0), "locking over a fullscreen window starts no sound");
    unlock();
    check(d.still(0), "unlocking pauses the screen under the window again");

    d.choose("stop");
    if (!d.awaitStopped(true)) return check(false, "a fullscreen window puts the stop in force");
    lock();
    check(d.awaitStopped(false) && d.moves(0), "a stop ends under the lock screen");
    d.visible("DP-1", false, kLock);
    check(d.staysStopped(false, 4 * kSettle) && d.moves(1), "a lock screen whose display goes dark stops nothing");
    d.visible("DP-1", true, kLock);
    check(d.staysStopped(false, 4 * kSettle) && d.moves(0), "a lock screen whose display is lit again moves");
    check(!d.heard(0), "no sound plays under the lock screen during any of it");
    unlock();
    check(d.awaitStopped(true), "unlocking over the window stops the wallpapers again");
    d.choose("keep_running");
    if (!d.awaitStopped(false)) return check(false, "a stop ends with the choice of keep running");
    check(d.heard(0), "with keep running the window leaves the sound on");
}

// GOAL (P4.405): two desktop processes under one fullscreen window, both hidden by it and both reporting it, do
//       not take each other for a lock screen, and the window stays in force when either leaves.
// WHY-THIS-SHAPE: both orders of leaving, since the one that stays is graded on its own reports.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase twoDesktops, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: behindLockScreen without its look at the other's
//       window -> "FAIL: two desktop processes under one window leave every screen paused"; the same, only
//       while a stop is in force -> "FAIL: two desktop processes under one window do not end a stop"; a
//       reporter's leaving dropping every report for the screen -> "FAIL: a stop stands when the first of two";
//       the same -> "FAIL: a stop stands when the second of two"; a no stored as a yes while a stop is in force
//       -> "FAIL: the stop ends when the last process"; this one run again 2026-12-16 (T56a).
void twoDesktops() {
    const char* kGoals = "P4.405 (two desktop processes)";
    constexpr Millis kSettle = 300ms;
    WallpaperManager::Config c = config();
    c.stopSettle = kSettle;
    // So that a stop that stands does so by the report left, not by the grace for a reporter that went.
    c.stopUnansweredFor = 100ms;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;
    const auto reports = [&](const char* who) {
        d.fullscreen("DP-1", true, who);
        d.visible("DP-1", false, who);
    };
    d.choose("pause_all");
    reports(kPlasma);
    reports(kPlasma2);
    check(d.still(1), "two desktop processes under one window leave every screen paused");
    d.choose("stop");
    if (!d.awaitStopped(true)) return check(false, "two desktop processes under one window let a stop come into force");
    check(d.staysStopped(true, 4 * kSettle), "two desktop processes under one window do not end a stop");
    d.leaves(kPlasma);
    check(d.staysStopped(true, 4 * kSettle), "a stop stands when the first of two desktop processes leaves");
    reports(kPlasma);
    d.leaves(kPlasma2);
    check(d.staysStopped(true, 4 * kSettle), "a stop stands when the second of two desktop processes leaves");
    d.fullscreen("DP-1", false);
    check(d.awaitStopped(false) && d.moves(1), "the stop ends when the last process says the window has gone");
}

// GOAL (P4.406): the planned restart happens while every screen is under a fullscreen window, whatever the
//       choice and though a wallpaper has sound no server is there to play, and not while one screen is free.
// WHY-THIS-SHAPE: a consumer holds a picture of both screens throughout, which alone puts the restart off, so
//       the window is the only thing that can let it happen. Each choice has a daemon of its own: a restart
//       asked for is not asked for again. The "not yet" span is three times the quiet time past the moment it is due.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase restart, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: anyScreenSeenLocked() asking whether the wallpaper
//       is paused -> "FAIL: the restart happens while every screen is covered under keep_running"; without its
//       window term -> "FAIL: the restart happens while every screen is covered under stop"; a window on any
//       screen covering all -> "FAIL: no restart while one of two screens is free under";
//       restartNoticedLocked() without served() -> "FAIL: the restart happens while every screen is covered
//       under keep_running". The window term run again 2026-12-16 (T56a).
void restart() {
    const char* kGoals = "P4.406";
    constexpr Millis kQuiet = 300ms, kAfter = 4000ms;
    for (const char* action : {"keep_running", "mute", "pause_per_monitor", "pause_all", "stop"}) {
        const ScratchDir scratch("fs_restart");
        std::atomic<int> restarts{0};
        WallpaperManager::Config c = config();
        c.stopSettle = 200ms;
        c.stateDir = scratch.path() / "state";
        c.restartAfter = kAfter;
        c.restartQuiet = kQuiet;
        c.onPlannedRestart = [&restarts] {
            ++restarts;
            return false;
        };
        const auto began = Clock::now();
        Desk d(c);
        d.screen(0, "DP-1", kSizes[0]);
        d.screen(1, "DP-2", kSizes[1]);
        d.focus("DP-1", ScreenFocus::Desktop);
        d.choose(action);
        d.wallpaper(0, "video", asset("wallpaper_tone.mp4"));
        d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
        if (!drawn(d, {0, 1}, kGoals)) return;
        if (!d.hand(0, ":1.50").handed || !d.hand(1, ":1.50").handed) return harnessFailure("no picture could be held");
        d.fullscreen("DP-1", true);
        if (Clock::now() - began >= kAfter) return notVerified(kGoals, "this host took the time until the restart to show two videos");
        const std::string under = std::string(" under ") + action;
        std::this_thread::sleep_until(began + kAfter + 3 * kQuiet);
        check(restarts.load() == 0, "no restart while one of two screens is free" + under);
        d.fullscreen("DP-2", true);
        check(waitFor(8s, [&] { return restarts.load() == 1; }), "the restart happens while every screen is covered" + under);
    }
}

// GOAL (P4.407): the choice is absent until made, and until then pause per monitor is in force; a choice, the default
//       included, is in the file and in force after a restart; a value this build does not know is kept as it
//       was read, through another setting's save, with the default in force.
// WHY-THIS-SHAPE: the file itself is read, since the status answers from memory; the unknown value is an
//       object, so a value kept as text in quotes would show.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase saved, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: the constructor filling in the
//       default -> "FAIL: a choice not made is not in the file"; configToWriteLocked() without the setting ->
//       "FAIL: a choice is in the file once it has been taken"; backend/daemon/config_store.cpp load() not
//       handing it over -> "FAIL: a choice survives a restart"; the default stored as absent -> "FAIL: a choice
//       of the default is in the file too"; the snapshot naming the default instead -> "FAIL: a choice this
//       build does not know is reported as unknown"; configToWriteLocked() dropping an unknown value -> "FAIL:
//       a choice this build does not know is kept as it was read". All run again for T48b, when the default was Stop.
//       2026-12-16 (T56a), likewise: shared/other_app_setting.h with pause all as the default -> "FAIL: with no choice made
//       pause per monitor is in force"; and again, as the code is now, the setting not written and load() not handing it over.
void saved() {
    const ScratchDir scratch("fs_saved");
    const fs::path file = scratch.path() / "config.json";
    const char* kKey = "other_app_fullscreen";
    const auto onDisk = [&]() -> nlohmann::json {
        std::ifstream in(file);
        return nlohmann::json::parse(in, nullptr, false);
    };
    WallpaperManager::Config c = config();
    c.configFile = file;
    const auto action = [](const WallpaperManager& m) { return m.snapshot().otherAppFullscreen.action; };
    using Action = wallpaperx::OtherAppAction;
    {
        WallpaperManager m(c);
        check(action(m) == Action::PausePerMonitor, "with no choice made pause per monitor is in force");
        m.setSound(false);
        check(onDisk().is_object() && onDisk().contains("sound") && !onDisk().contains(kKey), "a choice not made is not in the file");
        m.setOtherAppFullscreen("mute");
        check(onDisk().value(kKey, "") == "mute", "a choice is in the file once it has been taken");
    }
    {
        WallpaperManager m(c);
        check(action(m) == Action::Mute, "a choice survives a restart");
        m.setOtherAppFullscreen("pause_per_monitor");
        check(onDisk().value(kKey, "") == "pause_per_monitor", "a choice of the default is in the file too");
    }
    const nlohmann::json newer = {{"dim", 0.5}};
    nlohmann::json edited = onDisk();
    edited[kKey] = newer;
    std::ofstream(file, std::ios::trunc) << edited.dump();
    WallpaperManager m(c);
    check(!action(m), "a choice this build does not know is reported as unknown");
    nameScreen(m, 0, "DP-1");
    nameScreen(m, 1, "DP-2");
    m.setSound(true);
    const nlohmann::json after = onDisk();
    check(after.contains(kKey) && after[kKey] == newer, "a choice this build does not know is kept as it was read");
    if (!after.contains(kKey) || after[kKey] != newer) std::fprintf(stderr, "  the file has %s\n", after.dump().c_str());
}

// GOAL (P4.407): under a choice this build does not know, the default is what the screens do; and a screen's
//       name moved to another monitor takes the reports made under it away, so the monitor that had it shows a
//       picture again though its last was never collected, the one that takes it is not paused, and a stop
//       that only waits for that screen's next report ends.
// WHY-THIS-SHAPE: nothing collects the pictures, and 300 ms without that stops a video here, so the released
//       monitor can show one only on the credit a resume gives. The second desk plays uncollected for an
//       hour, so that only a pause could hold the taking monitor.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase nameMoves, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: setMonitorOutput() without changeStandstillLocked()
//       -> "FAIL: the monitor a name is taken from shows a picture again"; bindOutputLocked() leaving the
//       name's fullscreen reports -> "FAIL: a name's reports do not go with it"; bindOutputLocked() leaving the
//       name's grace -> "FAIL: a stop waiting for a screen's next report ends". All run again for T48b, when the
//       default was Stop. 2026-12-16 (T56a), likewise: shared/other_app_setting.h with pause all as the default -> "FAIL:
//       an unknown choice pauses the window's screen alone, as the default does".
void nameMoves() {
    const char* kGoals = "P4.407 (a screen's name moved)";
    const ScratchDir scratch("fs_name");
    const std::string video = asset("wallpaper_tone.mp4");
    {
        WallpaperManager::Config c = config();
        c.unwatchedAfter = 300ms;
        c.configFile = scratch.path() / "config.json";
        std::ofstream(c.configFile) << R"({"version": 1, "monitors": [], "other_app_fullscreen": "pause_per_monitor"})";
        Desk d(c);
        // The size a screen with no name has: a redraw at another one would show a picture by itself.
        d.screen(0, "DP-1", {c.width, c.height});
        d.wallpaper(0, "video", video);
        if (!drawn(d, {0}, kGoals)) return;
        d.fullscreen("DP-1", true);
        std::this_thread::sleep_for(500ms);
        if (!d.still(0)) return check(false, "the window's screen stands still");
        const std::size_t before = d.pictures(0);
        if (d.rename(1, "DP-1") != 0) return harnessFailure("the move left a redraw owed, which would show a picture by itself");
        check(waitFor(5s, [&] { return d.pictures(0) > before; }), "the monitor a name is taken from shows a picture again");
    }
    WallpaperManager::Config c = config();
    c.stopSettle = 200ms;
    c.stopUnansweredFor = 1h;
    c.configFile = scratch.path() / "config.json";
    std::ofstream(c.configFile) << R"({"version": 1, "monitors": [], "other_app_fullscreen": "dim"})";
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", video);
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.fullscreen("DP-1", true);
    check(d.still(0) && d.moves(1) && !d.stopped(), "an unknown choice pauses the window's screen alone, as the default does");
    d.rename(1, "DP-1");
    check(d.moves(0) && d.moves(1), "a name's reports do not go with it to another monitor");
    d.choose("stop");
    d.fullscreen("DP-1", true);
    if (!d.awaitStopped(true)) return check(false, "a fullscreen window puts the stop in force");
    d.leaves(kPlasma);
    if (!d.staysStopped(true, 600ms)) return check(false, "a stop stands after the process that reported the window has left");
    d.rename(0, "DP-1");
    check(d.awaitStopped(false) && d.moves(0), "a stop waiting for a screen's next report ends when the screen's name moves");
}

const std::map<std::string, bool> kAsleep{{"DP-1", true}, {"DP-2", true}}, kAwake{{"DP-1", false}, {"DP-2", false}};

// GOAL (P4.468, P4.471): with one display of two asleep its wallpaper stands still and the other plays on, nothing
//       stopped; with both asleep everything but each screen's last picture is given back, and a display that is on
//       again plays by itself. Pause, chosen and saved, only pauses them after a restart.
// WHY-THIS-SHAPE: nothing is chosen at first, so the default is graded. What is given back is counted as in
//       stopGivesBack. The second half starts from the file the first one left, so a choice not saved, not read or
//       not followed all show as a stop.
// CONTROL: control_batch.sh 2026-12-16 (T56a), NVIDIA, each alone, each restored green, --phase displaysAsleep, in
//       backend/daemon/wallpaper_manager.cpp: everyDisplayAsleepLocked() passing over a display that is on -> "FAIL: with
//       one display of two asleep the other plays on"; stopWantedLocked() never answering Asleep -> "FAIL: with every
//       display asleep only each screen's last picture is kept"; it answering so for as long as that stop is in force ->
//       "FAIL: a display that wakes plays again by itself"; displayAsleepLocked() holding DP-2 asleep after a stop ->
//       "FAIL: with both displays awake both play again"; configToWriteLocked() without the setting, and the
//       constructor not taking it from the file -> "FAIL: Pause for a display asleep is followed after a restart" each.
void displaysAsleep(const Wallpapers& w) {
    const char* kGoals = "P4.468, P4.471";
    constexpr Millis kSettle = 500ms;
    const ScratchDir scratch("fs_asleep");
    const std::string video = asset("wallpaper_tone.mp4");
    WallpaperManager::Config c = config();
    c.stopSettle = kSettle;
    c.configFile = scratch.path() / "config.json";
    {
        Desk d(c);
        d.screen(0, "DP-1", kSizes[0]);
        d.screen(1, "DP-2", kSizes[1]);
        d.wallpaper(0, "video", video);
        d.wallpaper(1, "scene", w.moving());
        if (!drawn(d, {0, 1}, kGoals)) return;
        d.asleep({{"DP-1", true}, {"DP-2", false}});
        check(d.still(0) && d.moves(1) && d.staysStopped(false, 3 * kSettle), "with one display of two asleep the other plays on");
        if (descriptorsOn(video) < 1 || imagesInAll() <= 2) return harnessFailure("nothing is held before the stop, so nothing could be seen going");
        d.asleep(kAsleep);
        const bool stopped = d.awaitStopped(true) && d.settle();
        std::printf("other_app_fullscreen_test: both asleep: %d descriptors, %d images\n", descriptorsOn(video), imagesInAll());
        check(stopped && descriptorsOn(video) == 0 && imagesOf(kSizes[0]) == 1 && imagesOf(kSizes[1]) == 1 && imagesInAll() == 2,
              "with every display asleep only each screen's last picture is kept");
        d.asleep({{"DP-1", false}, {"DP-2", true}});
        check(d.moves(0) && d.still(1), "a display that wakes plays again by itself, the other not yet");
        d.asleep(kAwake);
        check(d.moves(0) && d.moves(1), "with both displays awake both play again");
        d.manager.setDisplayAsleep("pause");
    }
    Desk d(c);
    const std::vector<int> restored = d.manager.restoreSaved();
    for (const int id : restored) d.worker.post(id);
    if (restored.size() != 2) return harnessFailure("the config file did not restore two wallpapers");
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.asleep(kAsleep);
    check(d.still(0) && d.still(1) && d.staysStopped(false, 3 * kSettle) && descriptorsOn(video) > 0,
          "Pause for a display asleep is followed after a restart: both stand still and nothing is given back");
}

// GOAL (P4.469, P4.470): the wallpapers stay let go of when the process that reported the sleep leaves, and while
//       the next one says the displays still sleep; a client that asks for pictures and says nothing of the displays
//       ends that, after the time set.
// WHY-THIS-SHAPE: watched for longer than the time set before anybody asks, so a limit running without a client
//       shows as a stop that ends; images and files are counted too, as a stop that only reads so would not. The time
//       is a lower bound, which a slow host cannot break.
// CONTROL: control_batch.sh 2026-12-16 (T56a), NVIDIA, each alone, each restored green, --phase sleepReporterLeaves, in
//       backend/daemon/wallpaper_manager.cpp: forgetOutputsAsleep() keeping nothing -> "FAIL: nothing is loaded again
//       after the process that reported the sleep has left"; setOutputsAsleep() not storing what the next reporter says
//       -> "FAIL: nor while the next process says"; exportCurrentFrame() not noting who asks -> "FAIL: a client that
//       asks for pictures"; the limit made no time at all -> "FAIL: it has the time set to say something".
void sleepReporterLeaves() {
    const char* kGoals = "P4.469, P4.470 (the reporter leaves)";
    constexpr Millis kSettle = 300ms, kUnanswered = 1500ms;
    const std::string video = asset("wallpaper_tone.mp4");
    WallpaperManager::Config c = config();
    c.stopSettle = kSettle;
    c.stopUnansweredFor = kUnanswered;
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.screen(1, "DP-2", kSizes[1]);
    d.wallpaper(0, "video", video);
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.asleep(kAsleep);
    if (!d.awaitStopped(true) || !d.settle()) return check(false, "two sleeping displays put the stop in force");
    const int made = g_made.load();
    d.leaves(kPlasma);
    check(d.staysStopped(true, kUnanswered + 4 * kSettle) && g_made.load() == made && descriptorsOn(video) == 0,
          "nothing is loaded again after the process that reported the sleep has left");
    d.asleep(kAsleep, kPlasma2);
    check(d.staysStopped(true, 4 * kSettle), "nor while the next process says the displays still sleep");
    d.leaves(kPlasma2);
    if (!d.staysStopped(true, 2 * kSettle)) return check(false, "nor after that one has left too");
    const auto asked = Clock::now();
    static_cast<void>(d.hand(0, ":1.50"));
    const bool ended = d.awaitStopped(false);
    const auto took = Clock::now() - asked;
    check(ended && d.moves(0), "a client that asks for pictures and says nothing of the displays ends the stop");
    check(!ended || took >= kUnanswered, "it has the time set to say something of them first");
}

// GOAL (P4.469, P4.470): a daemon that starts while the displays sleep loads nothing, and shows its wallpapers once
//       they wake; one told that nobody can know their state goes on at once.
// WHY-THIS-SHAPE: as startStopped, with nothing chosen. For the second half the wait is 6 s and seen to hold first,
//       so the picture can only be the word's doing.
// CONTROL: control_batch.sh 2026-12-16 (T56a), NVIDIA, each alone, each restored green, --phase startAsleep, in
//       backend/daemon/wallpaper_manager.cpp: the constructor waiting only for the fullscreen setting's Stop -> "FAIL: a
//       start while the displays sleep loads nothing"; stopWantedLocked() answering Asleep for as long as that stop is
//       in force -> "FAIL: the saved wallpapers move once the displays wake"; startHeardLocked() not taking an empty
//       report for a word -> "FAIL: a start told that nobody knows the displays' state".
void startAsleep(const Wallpapers& w) {
    const char* kGoals = "P4.469, P4.470 (a start)";
    const std::string video = asset("wallpaper_tone.mp4");
    const ScratchDir scratch("fs_start_asleep");
    WallpaperManager::Config c = config();
    c.awaitReports = true;
    c.configFile = scratch.path() / "config.json";
    std::ofstream(c.configFile) << nlohmann::json{
        {"version", 1},
        {"monitors",
         {{{"monitor_id", 0}, {"type", "video"}, {"path", video}, {"output", "DP-1"}},
          {{"monitor_id", 1}, {"type", "scene"}, {"path", w.moving()}, {"output", "DP-2"}}}}}.dump();
    for (const bool known : {true, false}) {
        constexpr Millis kLong = 6s;
        c.stopSettle = known ? Millis(1s) : kLong;
        const int made = g_made.load();
        const auto started = Clock::now();
        Desk d(c);
        const std::vector<int> restored = d.manager.restoreSaved();
        for (const int id : restored) d.worker.post(id);
        if (restored.size() != 2) return harnessFailure("the config file did not restore two wallpapers");
        const auto loadedWithin = [&](Millis limit) {
            return waitFor(limit, [&] { return g_made.load() != made || descriptorsOn(video) > 0; });
        };
        if (known) {
            d.asleep(kAsleep);
            if (Clock::now() - started > 900ms) return notVerified(kGoals, "this host took the settling time to start");
            check(!loadedWithin(2200ms) && d.stopped(), "a start while the displays sleep loads nothing");
            d.asleep(kAwake);
            check(d.moves(0) && d.moves(1), "the saved wallpapers move once the displays wake");
            continue;
        }
        const bool early = loadedWithin(700ms);
        d.asleep({});
        const bool soon = loadedWithin(2s);
        if (Clock::now() - started > kLong - 1s) return notVerified(kGoals, "this host was too slow to tell the word from the end of the wait");
        check(!early && soon, "a start told that nobody knows the displays' state goes on at once");
    }
}

}  // namespace

int main() {
    g_testName = "other_app_fullscreen_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("other-app-fullscreen");
    const ScratchStateHome stateHome;
    const Wallpapers w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else if (!fs::exists(asset("wallpaper_tone.mp4")) || !fs::exists(asset("wallpaper_4k_long_gop.mp4"))) {
        notVerified("P4.401 to P4.407, P4.414, P4.467 to P4.471", "the video fixtures were not generated");
    } else {
        // ffmpeg's one known message, excused by id as video_wallpaper_test does; nothing else is.
        const fs::path settings = scratch.path() / "vk_layer_settings.txt";
        std::ofstream(settings) << "khronos_validation.message_id_filter = " << kExcusedDecoderMessageId << "\n";
        ::setenv("VK_LAYER_SETTINGS_PATH", settings.c_str(), 1);
        std::printf("other_app_fullscreen_test: %s is excused, being ffmpeg's own\n", kExcusedDecoderMessageId);
        if (phaseSelected("choices")) guardedPhase("choices", [&] { choices(); });
        if (phaseSelected("stopGivesBack")) guardedPhase("stopGivesBack", [&] { stopGivesBack(w, !validationWaived()); });
        if (phaseSelected("briefChanges")) guardedPhase("briefChanges", [&] { briefChanges(w); });
        if (phaseSelected("meanwhile")) guardedPhase("meanwhile", [&] { meanwhile(w); });
        if (phaseSelected("catchUp")) guardedPhase("catchUp", [&] { catchUp(); });
        if (phaseSelected("buildGivenUp")) guardedPhase("buildGivenUp", [&] { buildGivenUp(w); });
        if (phaseSelected("stopCredit")) guardedPhase("stopCredit", [&] { stopCredit(); });
        if (phaseSelected("startStopped")) guardedPhase("startStopped", [&] { startStopped(w); });
        if (phaseSelected("startHeard")) guardedPhase("startHeard", [&] { startHeard(w); });
        if (phaseSelected("startSession")) {
            guardedPhase("startSession", [&] {
                NameWatcher names;
                startSession(names, w);
            });
        }
        if (phaseSelected("reporterLeaves")) guardedPhase("reporterLeaves", [&] { reporterLeaves(); });
        if (phaseSelected("overTheBus")) {
            guardedPhase("overTheBus", [&] {
                NameWatcher names;
                overTheBus(names, w);
            });
        }
        if (phaseSelected("lockScreen")) guardedPhase("lockScreen", [&] { lockScreen(); });
        if (phaseSelected("twoDesktops")) guardedPhase("twoDesktops", [&] { twoDesktops(); });
        if (phaseSelected("restart")) guardedPhase("restart", [&] { restart(); });
        if (phaseSelected("saved")) guardedPhase("saved", [&] { saved(); });
        if (phaseSelected("nameMoves")) guardedPhase("nameMoves", [&] { nameMoves(); });
        if (phaseSelected("displaysAsleep")) guardedPhase("displaysAsleep", [&] { displaysAsleep(w); });
        if (phaseSelected("sleepReporterLeaves")) guardedPhase("sleepReporterLeaves", [&] { sleepReporterLeaves(); });
        if (phaseSelected("startAsleep")) guardedPhase("startAsleep", [&] { startAsleep(w); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in other_app_fullscreen_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
