// SPDX-License-Identifier: GPL-2.0-or-later

// What every screen does while another application is fullscreen (goals P4.401 to P4.407): the five choices,
// Stop giving the graphics memory back, who may end a report, the lock screen over a window, the planned
// restart under one, and the saved choice. P4.406's half about a sound that is being played is in
// audio_playback_test (coveredSound), which has the sound server.
//
// In process, against the manager and its render worker, because the waits (2 s and 30 s) are set shorter in
// the Config and several desktop processes are only names here; one phase, overTheBus, drives the real daemon
// with its real waits. What is loaded is read from outside the manager: the daemon's own images are counted
// at vkCreateImage and vkDestroyImage, and an open video by the descriptors on its file. "Moves" is five new
// pictures, however long they take up to a limit; "stands still" is none over a span that starts once the
// render thread has gone round after the change.

#include "daemon/crash_record.h"
#include "daemon/render_worker.h"
#include "daemon/ring_depth.h"
#include "daemon/wallpaper_manager.h"
#include "support/decoder_message_id.h"
#include "support/test_image.h"
#include "support/validation_grade.h"
#include "tests/client/daemon_client.h"
#include "tests/client/scratch_dir.h"
#include "tests/manager_output.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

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

#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using wallpaperx::DbusService;
using wallpaperx::FrameExport;
using wallpaperx::NoFrameReason;
using wallpaperx::PauseMode;
using wallpaperx::RenderWorker;
using wallpaperx::ScreenFocus;
using wallpaperx::WallpaperManager;
using Millis = std::chrono::milliseconds;

namespace {

// The images the daemon itself has made and not destroyed. ffmpeg's are not among them: it reaches Vulkan
// through a table of its own, and an open video is seen by its file instead.
std::mutex g_imagesMutex;
std::map<VkImage, VkExtent3D> g_images;
std::atomic<int> g_made{0};
std::atomic<int> g_destroyed{0};

}  // namespace

extern "C" VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator,
                                  VkImage* image) {
    static const auto real = reinterpret_cast<PFN_vkCreateImage>(::dlsym(RTLD_NEXT, "vkCreateImage"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = real(device, info, allocator, image);
    if (result == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(g_imagesMutex);
        g_images[*image] = info->extent;
        g_made.fetch_add(1);
    }
    return result;
}

extern "C" void vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator) {
    static const auto real = reinterpret_cast<PFN_vkDestroyImage>(::dlsym(RTLD_NEXT, "vkDestroyImage"));
    {
        std::lock_guard<std::mutex> lock(g_imagesMutex);
        if (g_images.erase(image) != 0) g_destroyed.fetch_add(1);
    }
    if (real != nullptr) real(device, image, allocator);
}

namespace {

struct Size {
    uint32_t width, height;
};

int imagesOf(Size size) {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    int n = 0;
    for (const auto& [image, extent] : g_images) n += extent.width == size.width && extent.height == size.height ? 1 : 0;
    return n;
}

int imagesInAll() {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    return static_cast<int>(g_images.size());
}

std::string asset(const char* name) { return std::string(WALLPAPERX_VIDEO_ASSET_DIR) + "/" + name; }

// How many descriptors this process has on `file`; -1 when they cannot be listed.
int descriptorsOn(const std::string& file) {
    std::error_code ec;
    const std::string want = fs::canonical(file, ec).string();
    DIR* dir = ::opendir("/proc/self/fd");
    if (ec || dir == nullptr) {
        if (dir != nullptr) ::closedir(dir);
        return -1;
    }
    int n = 0;
    while (const dirent* e = ::readdir(dir)) {
        std::error_code linkEc;
        if (fs::read_symlink(std::string("/proc/self/fd/") + e->d_name, linkEc).string() == want) ++n;
    }
    ::closedir(dir);
    return n;
}

void check(bool ok, const std::string& what) { wallpaperx::testing::check(ok, what.c_str()); }

bool waitFor(Millis limit, const std::function<bool()>& holds) {
    const auto deadline = Clock::now() + limit;
    while (!holds()) {
        if (Clock::now() >= deadline) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

// The names of the processes that report. The manager knows a process by its bus name alone.
constexpr const char* kPlasma = ":1.10";
constexpr const char* kPlasma2 = ":1.11";
constexpr const char* kLock = ":1.20";

constexpr Size kSizes[] = {{96, 54}, {98, 56}, {100, 58}};

WallpaperManager::Config config() {
    WallpaperManager::Config c;
    c.width = 64;
    c.height = 36;
    // Nothing collects the pictures here, so "nobody is watching" must not be what stops them.
    c.unwatchedAfter = 1h;
    c.shaderCompiler = WALLPAPERX_SHADER_COMPILER_PATH;
    return c;
}

// A manager and its worker, told things the way DbusService tells it, and woken only where it wakes.
class Desk {
public:
    explicit Desk(WallpaperManager::Config c)
        : manager(std::move(c)), worker(manager, [this](int monitor, uint64_t) {
              std::lock_guard<std::mutex> lock(m_mutex);
              m_pictures[monitor].push_back(Clock::now());
          }) {}
    ~Desk() { worker.stop(); }

    void screen(int monitor, const std::string& name, Size size) {
        std::vector<int> redraw = nameScreen(manager, monitor, name);
        manager.setOutputSize(name, size.width, size.height, redraw);
        for (const int id : redraw) worker.post(id);
    }
    // Moves the name to `monitor`; how many redraws that left owed, for a size that changed with it.
    std::size_t rename(int monitor, const char* name) {
        const std::vector<int> redraw = nameScreen(manager, monitor, name);
        for (const int id : redraw) worker.post(id);
        worker.wake();
        return redraw.size();
    }
    void wallpaper(int monitor, const char* type, const std::string& path) {
        manager.requestWallpaper(type, path, monitor);
        worker.post(monitor);
    }
    void choose(const char* action) {
        if (manager.setOtherAppFullscreen(action)) worker.wake();
    }
    void fullscreen(const char* output, bool yes, const char* who = kPlasma) {
        if (manager.setOutputFullscreen(output, yes, who)) worker.wake();
    }
    void visible(const char* output, bool yes, const char* who) {
        manager.setOutputVisible(output, yes, who);
        worker.wake();
    }
    void focus(const char* output, ScreenFocus focus, bool maximized = false) {
        manager.setOutputFocus(kPlasma, output, focus, maximized);
        worker.wake();
    }
    // As DbusService::forgetClient orders it.
    void leaves(const char* who) {
        const bool focusGone = manager.forgetOutputFocus(who);
        const bool fullscreenGone = manager.forgetOutputFullscreen(who);
        if (manager.forgetOutputVisibility(who) || focusGone || fullscreenGone) worker.wake();
    }

    // Runs `work` on the render thread and waits for it; false, as a harness fault, when it never ran.
    bool onWorker(const std::function<void()>& work) {
        const auto done = std::make_shared<std::promise<bool>>();
        std::future<bool> ran = done->get_future();
        worker.postTask([done, work](RenderWorker::TaskState state) {
            // What the manager throws is an answer too, and one this wait must not hang on.
            try {
                if (state == RenderWorker::TaskState::Run) work();
            } catch (const std::exception& e) {
                std::fprintf(stderr, "  on the render thread: %s\n", e.what());
            }
            done->set_value(state == RenderWorker::TaskState::Run);
        }, RenderWorker::kNoScreen);
        if (ran.wait_for(20s) == std::future_status::ready && ran.get()) return true;
        harnessFailure("a task given to the render thread did not run within 20 s");
        return false;
    }
    // A whole clock round begun after everything told so far: each task is followed by one.
    bool settle() { return onWorker([] {}) && onWorker([] {}); }

    std::size_t pictures(int monitor) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_pictures.find(monitor);
        return it == m_pictures.end() ? 0 : it->second.size();
    }
    // The first picture of `monitor` after `from`.
    std::optional<Clock::time_point> pictureAfter(int monitor, Clock::time_point from) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_pictures.find(monitor);
        if (it == m_pictures.end()) return std::nullopt;
        for (const Clock::time_point at : it->second) {
            if (at > from) return at;
        }
        return std::nullopt;
    }
    std::size_t picturesBetween(int monitor, Clock::time_point from, Clock::time_point to) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_pictures.find(monitor);
        std::size_t n = 0;
        if (it != m_pictures.end()) {
            for (const Clock::time_point at : it->second) n += at > from && at < to ? 1 : 0;
        }
        return n;
    }
    bool moves(int monitor, std::size_t several = 5, Millis limit = 15s) {
        const std::size_t before = pictures(monitor);
        const bool moved = waitFor(limit, [&] { return pictures(monitor) >= before + several; });
        if (!moved) std::fprintf(stderr, "  monitor %d drew %zu new pictures\n", monitor, pictures(monitor) - before);
        return moved;
    }
    bool still(int monitor, Millis span = 600ms) {
        if (!settle()) return false;
        const std::size_t before = pictures(monitor);
        std::this_thread::sleep_for(span);
        const std::size_t after = pictures(monitor);
        if (after != before) std::fprintf(stderr, "  monitor %d drew %zu pictures\n", monitor, after - before);
        return after == before;
    }

    bool stopped() const { return manager.snapshot().otherAppFullscreen.stopped; }
    bool awaitStopped(bool want, Millis limit = 10s) {
        return waitFor(limit, [&] { return stopped() == want; });
    }
    // Whether Stop stood, or was away, at every look over `span`. From a round of the clock on, which another
    // screen's picture would bring: a report that changes no answer wakes nothing by itself.
    bool staysStopped(bool want, Millis span) {
        if (!settle()) return false;
        const bool changed = waitFor(span, [&] { return stopped() != want; });
        return !changed && stopped() == want;
    }
    bool heard(int monitor) const {
        const auto sound = manager.snapshot().monitorSound;
        const auto it = sound.find(monitor);
        return it != sound.end() && it->second.heard;
    }

    // `monitor`'s picture handed to `client`, the descriptors closed unless `pixels` is asked for first.
    struct Handed {
        bool handed = false;
        NoFrameReason reason = NoFrameReason::NeverRequested;
        uint64_t image = 0;
        uint64_t generation = 0;
        Size size{};
        std::optional<scene_rig::Pixel> centre;
        std::string unread;
    };
    Handed hand(int monitor, const char* client, bool pixels = false) {
        Handed out;
        onWorker([&] {
            const FrameExport exported = exportDelivered(manager, monitor, client);
            out.reason = exported.reason;
            if (!exported.handle) return;
            const wallpaperx::ExportedFrame& frame = exported.handle->frame;
            out.handed = true;
            out.image = frame.bufferId;
            out.generation = exported.handle->generation;
            out.size = {frame.width, frame.height};
            if (pixels) read(*exported.handle, out);
            if (frame.fd >= 0) ::close(frame.fd);
            if (exported.handle->acquireFd >= 0) ::close(exported.handle->acquireFd);
        });
        return out;
    }

private:
    static void read(const wallpaperx::FrameHandle& handle, Handed& out) {
        const wallpaperx::ExportedFrame& frame = handle.frame;
        FrameLayout layout{frame.fd, frame.width, frame.height, frame.memorySize,
                           frame.type == wallpaperx::ExportedFrame::HandleType::DmaBuf ? 1 : 0, frame.modifier};
        for (const wallpaperx::ExportedFramePlane& plane : frame.planes) {
            layout.planeOffsets.push_back(plane.offset);
            layout.rowPitches.push_back(plane.rowPitch);
        }
        layout.drmFormat = frame.drmFormat;
        layout.deviceUuid.assign(frame.deviceUuid.begin(), frame.deviceUuid.end());
        if (handle.acquireFd >= 0) layout.syncFds.push_back(handle.acquireFd);
        const std::vector<unsigned char> bgra = readServedBgra(layout, out.unread);
        if (bgra.empty()) return;
        const unsigned char* p = bgra.data() + (std::size_t(frame.height / 2) * frame.width + frame.width / 2) * 4;
        out.centre = scene_rig::Pixel{p[2], p[1], p[0]};
    }

    mutable std::mutex m_mutex;
    std::map<int, std::vector<Clock::time_point>> m_pictures;

public:
    WallpaperManager manager;
    RenderWorker worker;
};

// The moving scene and the stills, and one scene whose setting `extra` shows a white square in its middle.
struct Wallpapers {
    explicit Wallpapers(const fs::path& root) : library(root / "library"), stills(root / "stills") {
        ok = library.addAsset("shaders/unused.frag", we_item::kPlain) && we_item::addClockItem(library, "100");
        we_item::Files files = {{"shaders/clock.vert", we_item::kVertex},
                                {"shaders/clock.frag", we_item::kClock},
                                {"shaders/plain.vert", we_item::kVertex},
                                {"shaders/plain.frag", we_item::kPlain},
                                {"materials/white.tex", we_item::texture({255, 255, 255, 255})}};
        we_item::addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
        we_item::addLayerKind(files, "white", R"("shader": "plain", "blending": "translucent", "textures": ["white"])");
        ok = ok && library.addItem("101", R"({"type": "scene", "file": "scene.json", "title": "Extra", "general": {"properties": {
                                                 "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1}}}})",
                                   files,
                                   we_item::sceneJson(R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50"},
                                                         {"id": 2, "image": "models/white.json", "origin": "50 25 0", "size": "40 20",
                                                          "visible": {"user": "extra", "value": false}})"));
        writeSolidPng(still("green"), kStillSize.width, kStillSize.height, {0, 200, 0, 255});
        writeSolidPng(still("red"), kStillSize.width, kStillSize.height, {200, 0, 0, 255});
    }
    std::string moving() const { return library.item("100").string(); }
    std::string extra() const { return library.item("101").string(); }
    std::string still(const char* colour) const { return (stills / (std::string(colour) + ".png")).string(); }

    // Nothing else is this size, so an image of it is a kept still.
    static constexpr Size kStillSize{74, 46};
    we_item::Library library;
    fs::path stills;
    bool ok = false;
};

// Whether every one of `monitors` drew its first picture; says why the phase cannot go on when not.
bool drawn(Desk& d, std::initializer_list<int> monitors, const char* goals) {
    for (const int id : monitors) {
        if (waitFor(30s, [&] { return d.pictures(id) > 0; })) continue;
        const auto status = d.manager.snapshot().monitors;
        const auto it = status.find(id);
        notVerified(goals, "monitor " + std::to_string(id) + " drew no picture: " +
                               (it == status.end() || it->second.lastError.empty() ? "no reason given" : it->second.lastError));
        return false;
    }
    return true;
}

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
//       drawn until the window has been gone"; refill() to one image fewer -> "FAIL: a screen that moves again
//       has all its images"; offscreen.cpp keepCurrentOnly() forgetting the views of what it frees -> "FAIL: a
//       stop and its end raise no validation message"; backend/daemon/wallpaper_manager.h kStopSettle of 1 s ->
//       "FAIL: unless set otherwise a stop settles in 2 s".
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
        const int depth = static_cast<int>(wallpaperx::kTargetDepth);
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
        check(imagesOf(kSizes[0]) == depth && imagesOf(kSizes[1]) == depth, "a screen that moves again has all its images");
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
//       backend/daemon/wallpaper_manager.cpp unless named: settleStopLocked() never resetting differsSince ->
//       "FAIL: windows fullscreen for a moment each free nothing"; resetting it only while no stop is in force
//       -> "FAIL: short looks at the desktop during a stop load nothing".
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
//       answering OtherApp -> "FAIL: a stop gives up a build under way"; the pass given up marked serviced ->
//       "FAIL: a build given up by a stop is still owed"; settleStopLocked() posting nothing at the end ->
//       "FAIL: the build given up by a stop is made after it".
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
//       that waits for a report before it stops would have loaded them by then. Images and files are counted
//       over two settling times.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase startStopped, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: the constructor not starting in force -> "FAIL: a
//       start with Stop saved under a fullscreen window"; exportCurrentFrame() never answering Stopped ->
//       "FAIL: a screen not loaded yet says it is stopped"; settleStopLocked() posting nothing at the end ->
//       "FAIL: the saved wallpapers move once the window has gone".
void startStopped(const Wallpapers& w) {
    const char* kGoals = "P4.403 (a start under a fullscreen window)";
    const ScratchDir scratch("fs_start");
    const std::string video = asset("wallpaper_tone.mp4");
    WallpaperManager::Config c = config();
    c.stopSettle = 1s;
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
//       with nobody"; the same -> "FAIL: for the time set and the settling time with only a no".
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
//       -> "FAIL: the stop ends when the last process".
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
//       under keep_running".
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

// GOAL (P4.407): the choice is absent until made, and then pause per monitor is in force; a choice, the default
//       included, is in the file and in force after a restart; a value this build does not know is kept as it
//       was read, through another setting's save, with the default in force.
// WHY-THIS-SHAPE: the file itself is read, since the status answers from memory; the unknown value is an
//       object, so a value kept as text in quotes would show.
// CONTROL: control_batch.sh 2026-12-13, NVIDIA, --phase saved, each alone, each restored green; in
//       backend/daemon/wallpaper_manager.cpp unless named: shared/other_app_setting.h with pause all as the
//       default -> "FAIL: with no choice made pause per monitor is in force"; the constructor filling in the
//       default -> "FAIL: a choice not made is not in the file"; configToWriteLocked() without the setting ->
//       "FAIL: a choice is in the file once it has been taken"; backend/daemon/config_store.cpp load() not
//       handing it over -> "FAIL: a choice survives a restart"; the default stored as absent -> "FAIL: a choice
//       of the default is in the file too"; the snapshot naming the default instead -> "FAIL: a choice this
//       build does not know is reported as unknown"; configToWriteLocked() dropping an unknown value -> "FAIL:
//       a choice this build does not know is kept as it was read".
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
//       -> "FAIL: the monitor a name is taken from shows a picture again"; an unknown value applied as pause
//       all -> "FAIL: an unknown choice pauses the window's screen and no other"; bindOutputLocked() leaving
//       the name's fullscreen reports -> "FAIL: a name's reports do not go with it"; bindOutputLocked() leaving
//       the name's grace -> "FAIL: a stop waiting for a screen's next report ends".
void nameMoves() {
    const char* kGoals = "P4.407 (a screen's name moved)";
    const ScratchDir scratch("fs_name");
    const std::string video = asset("wallpaper_tone.mp4");
    {
        WallpaperManager::Config c = config();
        c.unwatchedAfter = 300ms;
        c.configFile = scratch.path() / "config.json";
        std::ofstream(c.configFile) << R"({"version": 1, "monitors": [], "other_app_fullscreen": "dim"})";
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
    Desk d(c);
    d.screen(0, "DP-1", kSizes[0]);
    d.wallpaper(0, "video", video);
    d.wallpaper(1, "video", asset("wallpaper_bands.mp4"));
    if (!drawn(d, {0, 1}, kGoals)) return;
    d.fullscreen("DP-1", true);
    check(d.still(0) && d.moves(1), "an unknown choice pauses the window's screen and no other, as the default does");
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

}  // namespace

int main() {
    g_testName = "other_app_fullscreen_test";
    if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    ScratchDir scratch("other-app-fullscreen");
    const ScratchStateHome stateHome;
    const Wallpapers w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else if (!fs::exists(asset("wallpaper_tone.mp4")) || !fs::exists(asset("wallpaper_4k_long_gop.mp4"))) {
        notVerified("P4.401 to P4.407", "the video fixtures were not generated");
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
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in other_app_fullscreen_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
