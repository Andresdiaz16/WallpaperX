// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A manager and its render worker, told what other applications do as DbusService tells it, for the tests of what
// the wallpapers do meanwhile (other_app_fullscreen_test, other_app_audio_test, texture_change_test, picture_copies_test) and
// of scene_scripts_test. It defines
// vkCreateImage and vkDestroyImage, to count the daemon's own images and refuse some, and
// vkCreateDescriptorSetLayout and vkDestroyDescriptorSetLayout, to count its scenes, so one source file of a
// binary includes it.

#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "support/test_image.h"
#include "tests/client/daemon_client.h"
#include "tests/manager_output.h"
#include "tests/scene_rig.h"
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
#include <unistd.h>

namespace wallpaperx::testing::other_app {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Millis = std::chrono::milliseconds;

// The images the daemon itself has made and not destroyed. ffmpeg's are not among them: it reaches Vulkan
// through a table of its own, and an open video is seen by its file instead.
inline std::mutex g_imagesMutex;
inline std::map<VkImage, VkExtent3D> g_images;
inline std::map<VkImage, VkFormat> g_formats;  // of the same images
inline std::atomic<int> g_made{0};
inline std::atomic<int> g_destroyed{0};

// The descriptor set layouts of the daemon's scenes, each made as often as it says: a driver may give two alike one handle.
// Under g_imagesMutex.
inline std::map<VkDescriptorSetLayout, int> g_sceneLayouts;
inline std::atomic<int> g_scenesMade{0};

// A scene's is the only one whose uniforms are bound at an offset of each draw's.
inline bool isOfScene(const VkDescriptorSetLayoutCreateInfo& info) {
    for (uint32_t i = 0; i < info.bindingCount; ++i) {
        if (info.pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) return true;
    }
    return false;
}

// Asked of each image the daemon is about to make, on the thread that makes it and with no lock held; false
// answers the daemon that the card has no memory for it.
using ImageGate = std::function<bool(const VkImageCreateInfo&)>;
inline std::shared_ptr<const ImageGate> g_gate;  // under g_imagesMutex

inline void gate(ImageGate asked) {
    auto next = asked ? std::make_shared<const ImageGate>(std::move(asked)) : nullptr;
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    g_gate = std::move(next);
}

}  // namespace wallpaperx::testing::other_app

extern "C" VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator,
                                  VkImage* image) {
    static const auto real = reinterpret_cast<PFN_vkCreateImage>(::dlsym(RTLD_NEXT, "vkCreateImage"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    std::shared_ptr<const wallpaperx::testing::other_app::ImageGate> gate;
    {
        std::lock_guard<std::mutex> lock(wallpaperx::testing::other_app::g_imagesMutex);
        gate = wallpaperx::testing::other_app::g_gate;
    }
    if (gate && !(*gate)(*info)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const VkResult result = real(device, info, allocator, image);
    if (result == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(wallpaperx::testing::other_app::g_imagesMutex);
        wallpaperx::testing::other_app::g_images[*image] = info->extent;
        wallpaperx::testing::other_app::g_formats[*image] = info->format;
        wallpaperx::testing::other_app::g_made.fetch_add(1);
    }
    return result;
}

extern "C" void vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator) {
    static const auto real = reinterpret_cast<PFN_vkDestroyImage>(::dlsym(RTLD_NEXT, "vkDestroyImage"));
    {
        std::lock_guard<std::mutex> lock(wallpaperx::testing::other_app::g_imagesMutex);
        wallpaperx::testing::other_app::g_formats.erase(image);
        if (wallpaperx::testing::other_app::g_images.erase(image) != 0) wallpaperx::testing::other_app::g_destroyed.fetch_add(1);
    }
    if (real != nullptr) real(device, image, allocator);
}

extern "C" VkResult vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info,
                                                const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* layout) {
    static const auto real = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(::dlsym(RTLD_NEXT, "vkCreateDescriptorSetLayout"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = real(device, info, allocator, layout);
    if (result == VK_SUCCESS && wallpaperx::testing::other_app::isOfScene(*info)) {
        std::lock_guard<std::mutex> lock(wallpaperx::testing::other_app::g_imagesMutex);
        ++wallpaperx::testing::other_app::g_sceneLayouts[*layout];
        wallpaperx::testing::other_app::g_scenesMade.fetch_add(1);
    }
    return result;
}

extern "C" void vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator) {
    static const auto real = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(::dlsym(RTLD_NEXT, "vkDestroyDescriptorSetLayout"));
    {
        std::lock_guard<std::mutex> lock(wallpaperx::testing::other_app::g_imagesMutex);
        auto& held = wallpaperx::testing::other_app::g_sceneLayouts;
        if (const auto it = held.find(layout); it != held.end() && --it->second == 0) held.erase(it);
    }
    if (real != nullptr) real(device, layout, allocator);
}

namespace wallpaperx::testing::other_app {

struct Size {
    uint32_t width, height;
};

inline int imagesOf(Size size) {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    int n = 0;
    for (const auto& [image, extent] : g_images) n += extent.width == size.width && extent.height == size.height ? 1 : 0;
    return n;
}

inline int imagesOf(Size size, VkFormat format) {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    int n = 0;
    for (const auto& [image, extent] : g_images) {
        n += extent.width == size.width && extent.height == size.height && g_formats[image] == format ? 1 : 0;
    }
    return n;
}

inline int imagesInAll() {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    return static_cast<int>(g_images.size());
}

// How many scenes the daemon holds built, of whatever item; one being built counts. Not to be told from a package's
// pictures, which the scenes that show it hold once between them. Each scene makes one layout as it is built and destroys it
// as it goes. Were that ever shared as well, a check that expects more than one scene would go red: a check that expects ONE
// scene for two screens therefore needs one of the other kind in the same test.
inline int scenesHeld() {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    int n = 0;
    for (const auto& [layout, times] : g_sceneLayouts) n += times;
    return n;
}

inline std::string asset(const char* name) { return std::string(WALLPAPERX_VIDEO_ASSET_DIR) + "/" + name; }

// How many descriptors this process has on `file`; -1 when they cannot be listed.
inline int descriptorsOn(const std::string& file) {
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

inline void check(bool ok, const std::string& what) { wallpaperx::testing::check(ok, what.c_str()); }

inline bool waitFor(Millis limit, const std::function<bool()>& holds) {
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

inline WallpaperManager::Config config() {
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
    // Of what other applications play it takes no notice until told to; one with a settings file does as that says.
    explicit Desk(WallpaperManager::Config c)
        : fromFile(!c.configFile.empty()), manager(std::move(c)), worker(fromFile ? manager : soundGoesOn(manager), [this](int monitor, uint64_t) {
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
    // All `who` says of the displays, true for one asleep; empty, that it cannot tell.
    void asleep(const std::map<std::string, bool>& displays, const char* who = kPlasma) {
        if (manager.setOutputsAsleep(displays, who)) worker.wake();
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
        const bool asleepGone = manager.forgetOutputsAsleep(who);
        if (manager.forgetOutputVisibility(who) || focusGone || fullscreenGone || asleepGone) worker.wake();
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

    // For a fullscreen window or for the displays' sleep.
    bool stopped() const { return manager.snapshot().stopped(); }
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
        std::vector<unsigned char> bgra;  // all of it, rows of size.width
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

    // On the render thread alone.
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
        out.bgra = bgra;
    }

private:
    mutable std::mutex m_mutex;
    std::map<int, std::vector<Clock::time_point>> m_pictures;

public:
    const bool fromFile;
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
inline bool drawn(Desk& d, std::initializer_list<int> monitors, const char* goals) {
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

}  // namespace wallpaperx::testing::other_app
