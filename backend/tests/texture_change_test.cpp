// SPDX-License-Identifier: GPL-3.0-or-later

// A change of the texture resolution while scenes are on screen, a screen leaving a scene it shares, and the
// post-processing and the presets (goals P4.424 to P4.433).
//
// In process, as other_app_fullscreen_test: the manager and its worker, told as DbusService tells them. What the
// daemon holds is read from the images it makes, each scene's picture being of a size nothing else has. "The card
// has no memory" is the creation of one image refused where the test says (other_app::gate()), never a full card.

#include "daemon/dbus_service.h"
#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "tests/client/scratch_dir.h"
#include "tests/glow_assets.h"
#include "tests/name_watcher.h"
#include "tests/other_app_rig.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include "scene_quality_setting.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
using wallpaperx::MonitorStatus;
using wallpaperx::RenderWorker;
using wallpaperx::TextureResolution;
using wallpaperx::WallpaperManager;
using wallpaperx::WallpaperProperties;

// Reads of a wallpaper's package counted, and held while the test says.
namespace reads {

std::mutex g_mutex;
std::condition_variable g_changed;
std::string g_hold;  // an item's folder; empty holds none
int g_held = 0;      // now
std::atomic<int> g_packages{0};

void hold(const std::string& item) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_hold = item;
    g_changed.notify_all();
}
int held() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_held;
}
// Lets go of what it holds however the phase ends, or the render thread would never join.
struct Holding {
    explicit Holding(const std::string& item) { hold(item); }
    ~Holding() { hold({}); }
};

}  // namespace reads

extern "C" ssize_t pread(int fd, void* buffer, size_t count, off_t offset) {
    static const auto real = reinterpret_cast<ssize_t (*)(int, void*, size_t, off_t)>(::dlsym(RTLD_NEXT, "pread"));
    char link[64], target[4096] = {};
    std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const std::string file = ::readlink(link, target, sizeof target - 1) > 0 ? target : "";
    if (file.ends_with("/scene.pkg")) {
        reads::g_packages.fetch_add(1);
        std::unique_lock<std::mutex> lock(reads::g_mutex);
        const auto wanted = [&] { return !reads::g_hold.empty() && file.starts_with(reads::g_hold + "/"); };
        if (wanted()) {
            ++reads::g_held;
            reads::g_changed.wait(lock, [&] { return !wanted(); });
            --reads::g_held;
        }
    }
    return real(fd, buffer, count, offset);
}

// The config files put in place, one for each save that reached the disk.
std::atomic<int> g_saves{0};

extern "C" int rename(const char* from, const char* to) {
    static const auto real = reinterpret_cast<int (*)(const char*, const char*)>(::dlsym(RTLD_NEXT, "rename"));
    const int result = real(from, to);
    if (result == 0 && std::string(to).ends_with("/config.json")) g_saves.fetch_add(1);
    return result;
}

// The allocation of this thread that fails, counted from the next one; -1 for none. Not under a sanitizer, whose
// runtime owns these operators.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr bool kAllocationsFail = false;
thread_local int g_failAllocation = -1;
#else
constexpr bool kAllocationsFail = true;
thread_local int g_failAllocation = -1;

void* operator new(std::size_t size) {
    if (g_failAllocation >= 0 && g_failAllocation-- == 0) throw std::bad_alloc();
    if (void* const got = std::malloc(size == 0 ? 1 : size)) return got;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

// The memory the daemon is told its card has; 0 for what it has.
std::atomic<unsigned long long> g_cardMib{0};

extern "C" void vkGetPhysicalDeviceProperties(VkPhysicalDevice physical, VkPhysicalDeviceProperties* out) {
    static const auto real = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(::dlsym(RTLD_NEXT, "vkGetPhysicalDeviceProperties"));
    real(physical, out);
    if (g_cardMib != 0) out->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
}

extern "C" void vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties* out) {
    static const auto real =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(::dlsym(RTLD_NEXT, "vkGetPhysicalDeviceMemoryProperties"));
    real(physical, out);
    if (g_cardMib == 0) return;
    VkMemoryHeap* largest = nullptr;
    for (uint32_t i = 0; i < out->memoryHeapCount; ++i) {
        VkMemoryHeap& heap = out->memoryHeaps[i];
        if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && (largest == nullptr || heap.size > largest->size)) largest = &heap;
    }
    if (largest != nullptr) largest->size = g_cardMib << 20;
}

namespace {

constexpr const char* kQuality = "high_quality";
constexpr const char* kPerformance = "high_performance";
constexpr const char* kAutomatic = "automatic";

// The sides of the scenes' pictures, whole: A's, B's and the large scene's; and the compressed one's, which takes
// less as it is than halved and decoded.
constexpr uint32_t kA = 300, kB = 310, kLarge = 2000, kCompressed = 64;

constexpr Size square(uint32_t side) { return {side, side}; }

// `side` x `side` of one level, white: R, G, B, A bytes or 4 x 4 blocks of 8 bytes (spec_tex.md, formats 0 and 7).
std::string picture(uint32_t side, bool blocks = false) {
    const auto tag = [](std::string& out, const char* text) {
        out += text;
        out += '\0';
    };
    const uint32_t bytes = blocks ? (side / 4) * (side / 4) * 8 : side * side * 4;
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (const uint32_t v : {blocks ? 7u : 0u, 3u, side, side, side, side, 0xffffffffu}) we_item::u32(out, v);
    tag(out, "TEXB0003");
    we_item::u32(out, 1);
    we_item::u32(out, uint32_t(-1));
    we_item::u32(out, 1);
    for (const uint32_t v : {side, side, 0u, bytes, bytes}) we_item::u32(out, v);
    return out + std::string(bytes, '\xff');
}

constexpr const char* kProject = R"({"type": "scene", "file": "scene.json", "title": "Pictures", "general": {"properties": {
    "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1},
    "other": {"type": "bool", "text": "Other", "value": false, "order": 2}}}})";

// The scenes: each moves with the clock and shows one picture of its own size; A and B also draw the frame so far
// once more, so each screen's view of them holds a copy of the frame, of that screen's size.
struct Scenes {
    explicit Scenes(const fs::path& root) : library(root / "library"), stills(root / "stills") {
        ok = library.addAsset("shaders/genericimage2.vert", we_item::kVertex) &&
             library.addAsset("shaders/genericimage2.frag", we_item::kPlain) && write("301", picture(kA), kMoving, true) &&
             write("302", picture(kB), kMoving, true) && write("303", picture(kCompressed, true), kMoving, false) &&
             // Its two canvases take next to nothing on the tests' screens, and 16 bytes a pixel to cover a square one.
             write("304", picture(kLarge),
                   R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "16000 8000",
                       "scale": "0.00625 0.00625 1", "effects": [{"file": "effects/pass/effect.json"}]})",
                   false) &&
             writeGlow("305");
        for (const auto& [name, bytes] : glowAssets()) ok = ok && library.addAsset(name, bytes);
        writeSolidPng(still(), 74, 46, {0, 200, 0, 255});
    }
    std::string a() const { return library.item("301").string(); }
    std::string b() const { return library.item("302").string(); }
    std::string plain() const { return library.item("303").string(); }
    std::string large() const { return library.item("304").string(); }
    std::string glow() const { return library.item("305").string(); }
    std::string still() const { return (stills / "green.png").string(); }

    // A's item anew, with nothing in it that moves.
    bool standsStill() const { return write("301", picture(kA), kStanding, true); }

    we_item::Library library;
    fs::path stills;
    bool ok = false;

private:
    static constexpr const char* kMoving = R"({"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "100 50"})";
    static constexpr const char* kStanding = R"({"id": 1, "image": "models/white.json", "origin": "50 25 0", "size": "100 50"})";

    bool write(const std::string& id, const std::string& texture, const std::string& first, bool readsFrame) const {
        we_item::Files files = {{"shaders/clock.vert", we_item::kVertex},
                                {"shaders/clock.frag", we_item::kClock},
                                {"shaders/plain.vert", we_item::kVertex},
                                {"shaders/plain.frag", we_item::kPlain},
                                {"shaders/effects/pass.vert", we_item::kVertex},
                                {"shaders/effects/pass.frag", we_item::kPlain},
                                {"materials/picture.tex", texture},
                                {"materials/white.tex", we_item::texture({255, 255, 255, 255})},
                                {"materials/effects/pass.json", R"({"passes": [{"shader": "effects/pass", "blending": "normal"}]})"},
                                {"effects/pass/effect.json", R"({"passes": [{"material": "materials/effects/pass.json"}]})"}};
        we_item::addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
        we_item::addLayerKind(files, "picture", R"("shader": "plain", "blending": "normal", "textures": ["picture"])");
        we_item::addLayerKind(files, "white", R"("shader": "plain", "blending": "normal", "textures": ["white"])");
        we_item::addLayerKind(files, "frame", R"("shader": "plain", "blending": "normal", "textures": ["_rt_FullFrameBuffer"])");
        std::string objects = first + R"(, {"id": 2, "image": "models/picture.json", "origin": "20 25 0", "size": "10 10"},
            {"id": 3, "image": "models/white.json", "origin": "50 25 0", "size": "10 10", "visible": {"user": "extra", "value": false}},
            {"id": 4, "image": "models/white.json", "origin": "80 25 0", "size": "10 10", "visible": {"user": "other", "value": false}})";
        if (readsFrame) objects += R"(, {"id": 5, "image": "models/frame.json", "origin": "50 5 0", "size": "10 10"})";
        return library.addItem(id, kProject, files, we_item::sceneJson(objects));
    }

    // A still HDR scene all over grey (128), of which an effect of its own takes the blue away. The glow of
    // glow_assets.h adds to the rest what is over 0.3, the normal threshold, or over 0.4, the HDR one.
    bool writeGlow(const std::string& id) const {
        we_item::Files files = {{"shaders/plain.vert", we_item::kVertex},
                                {"shaders/plain.frag", we_item::kPlain},
                                {"shaders/effects/tint.vert", we_item::kVertex},
                                {"shaders/effects/tint.frag", we_item::kTinted},
                                {"materials/grey.tex", we_item::texture({128, 128, 128, 255})},
                                {"materials/effects/tint.json", R"({"passes": [{"shader": "effects/tint", "blending": "normal",
                                                                    "constantshadervalues": {"tint": "1 1 0"}}]})"},
                                {"effects/tint/effect.json", R"({"passes": [{"material": "materials/effects/tint.json"}]})"}};
        we_item::addLayerKind(files, "grey", R"("shader": "plain", "blending": "normal", "textures": ["grey"])");
        return library.addItem(id, kProject, files,
                               R"({"camera": {"center": "0 0 -1", "eye": "0 0 0", "up": "0 1 0"},
                                   "general": {"clearcolor": "0.1 0.2 0.3", "orthogonalprojection": {"width": 100, "height": 50},
                                               "bloom": true, "hdr": true, "bloomthreshold": 0.3, "bloomstrength": 1,
                                               "bloomhdrthreshold": 0.4, "bloomhdrfeather": 0},
                                   "objects": [{"id": 1, "image": "models/grey.json", "origin": "50 25 0", "size": "100 50",
                                                "effects": [{"file": "effects/tint/effect.json"}]}]})");
    }
};

// The copy of the frame a screen of `size` needs of a scene that reads it: the size of that screen's own images,
// which are drawn into where the copy is not.
bool isFrameCopy(const VkImageCreateInfo& info, Size size) {
    return info.extent.width == size.width && info.extent.height == size.height &&
           (info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0;
}
bool isSquare(const VkImageCreateInfo& info, uint32_t side) { return info.extent.width == side && info.extent.height == side; }

struct Gate {
    explicit Gate(ImageGate asked) { gate(std::move(asked)); }
    ~Gate() { gate({}); }
};

const char* kScreens[] = {"TEX-0", "TEX-1", "TEX-2"};

std::unique_ptr<Desk> desk(WallpaperManager::Config c = config()) {
    auto d = std::make_unique<Desk>(std::move(c));
    for (int i = 0; i < 3; ++i) d->screen(i, kScreens[i], kSizes[i]);
    return d;
}

MonitorStatus statusOf(const Desk& d, int monitor) {
    const auto monitors = d.manager.snapshot().monitors;
    const auto it = monitors.find(monitor);
    return it == monitors.end() ? MonitorStatus{} : it->second;
}
std::string noteOf(const Desk& d, int monitor) {
    const MonitorStatus status = statusOf(d, monitor);
    return status.scene ? status.scene->settingsNotApplied : std::string();
}
std::string resolution(const Desk& d) {
    const std::optional<TextureResolution> chosen = d.manager.snapshot().sceneQuality.textureResolution;
    return chosen ? wallpaperx::kTextureResolutions[static_cast<std::size_t>(*chosen)].name : "(not known)";
}

void set(Desk& d, int monitor, const std::string& scene, const WallpaperProperties& properties = {}) {
    d.manager.requestWallpaper("scene", scene, monitor, properties);
    d.worker.post(monitor);
}
void give(Desk& d, int monitor, const WallpaperProperties& properties) {
    if (d.manager.setWallpaperProperties(monitor, properties)) d.worker.post(monitor);
    d.worker.wake();
}

// Whether `monitor` has its picture, no error, and goes on being drawn.
bool goesOn(const Desk& d, Desk& moving, int monitor, std::size_t several = 5) {
    const bool moved = moving.moves(monitor, several);
    const MonitorStatus status = statusOf(d, monitor);
    const bool on = moved && status.hasFrame && status.lastError.empty();
    if (!on) std::fprintf(stderr, "  monitor %d: %s\n", monitor, status.lastError.empty() ? "no error" : status.lastError.c_str());
    return on;
}
bool goesOn(Desk& d, int monitor, std::size_t several = 5) { return goesOn(d, d, monitor, several); }

// SetTextureResolution, run as DbusService::setTextureResolution() runs it. `after` runs once it is answered and
// before any screen is drawn for it.
struct Answer {
    bool ran = false;
    std::string refused;
};
std::future<Answer> asked(Desk& d, const char* action, std::function<void()> after = {}) {
    const auto done = std::make_shared<std::promise<Answer>>();
    std::future<Answer> answer = done->get_future();
    d.worker.postTask(
        [&d, done, action, after](RenderWorker::TaskState state) {
            Answer out{state == RenderWorker::TaskState::Run, {}};
            std::vector<int> redraw;
            try {
                if (out.ran) d.manager.setTextureResolution(action, redraw, d.worker.otherWork());
            } catch (const std::exception& e) {
                out.refused = e.what();
                if (out.refused.empty()) out.refused = "(no reason)";
            }
            if (after) after();
            for (const int id : redraw) d.worker.post(id);
            done->set_value(std::move(out));
        },
        RenderWorker::kEveryScreen);
    return answer;
}
Answer answerOf(std::future<Answer> answer, const char* action) {
    if (answer.wait_for(60s) != std::future_status::ready) {
        check(false, std::string("a change to ") + action + " is answered");
        return {};
    }
    Answer out = answer.get();
    if (!out.ran) harnessFailure("the render thread did not run the change");
    std::printf("  %s: %s\n", action, out.refused.empty() ? "done" : out.refused.c_str());
    return out;
}
Answer change(Desk& d, const char* action, std::function<void()> after = {}) {
    return answerOf(asked(d, action, std::move(after)), action);
}
bool done(const Answer& answer) { return answer.ran && answer.refused.empty(); }

// GOAL (P4.428): a screen leaves the scene it shares, for one of its own or for one it joins, only once its first
//       frame there can be had. Where that fails it keeps the shared picture with the reason in its status, or its
//       own scene where it was alone, with no error, and is not tried again round after round.
// WHY-THIS-SHAPE: what is refused is the copy of the frame the first view of that screen's size needs in the scene
//       it moves to, the last thing made and after every texture: refusing a texture would be caught by a daemon
//       that leaves too early too. A scene it shares already has its copy, so every refusal counted is a try; the
//       count must stand over 20 more pictures of both screens, each a round that looks for screens to try again.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase leaving, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: findOrBuildSceneSessionLocked() preparing no first frame before the
//       screen leaves, for a scene of its own (own-early) -> "FAIL: a screen whose own scene cannot show its first
//       frame keeps the shared picture"; for one it joins (join-early) -> "FAIL: a screen with no first frame in the
//       scene it would join keeps ..."; sceneSessionLocked() recording a count already past (every-round) -> "FAIL: a
//       scene of its own that could not show its first frame is not tried again by itself" and "FAIL: a scene it
//       could not join is not tried again by itself"; a screen alone failing as one that shares does (alone-kept)
//       -> "FAIL: a screen alone in its scene is not made to join again by itself", or its failure passed on
//       (alone-lost) -> "FAIL: a screen alone in its scene that cannot join another goes on ..."; new values not
//       tried once some had failed (never-again) -> "FAIL: with memory back the screen gets the scene ...".
//       2027-01-01 (T90d), software driver, the scenes counted and not their pictures, which they share: findOrBuildSceneSessionLocked()
//       finding none to share -> "FAIL: two screens share one scene ... (3 held)"; taking one with other values -> "... (1 held)".
void leaving(const Scenes& w) {
    const auto d = desk();
    const WallpaperProperties extra = {{"scene.extra", true}};
    const WallpaperProperties both = {{"scene.extra", true}, {"scene.other", true}};
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    set(*d, 2, w.a(), extra);
    if (!drawn(*d, {0, 1, 2}, "P4.428")) return;
    check(scenesHeld() == 2, "two screens share one scene and the third has its own, before any leaves (" + std::to_string(scenesHeld()) + " held)");

    std::atomic<int> tries{0};
    // From here on `screen` gets no view of its size in a scene that has none yet.
    const auto shortFor = [&](int screen) {
        return [&tries, size = kSizes[screen]](const VkImageCreateInfo& info) {
            if (!isFrameCopy(info, size)) return true;
            tries.fetch_add(1);
            return false;
        };
    };
    const auto notAgain = [&](const std::string& what) {
        const int before = tries;
        const bool on = d->moves(0, 20) && d->moves(1, 20);
        check(on && tries == before, what + " is not tried again by itself");
        if (tries != before) std::fprintf(stderr, "  %d tries, %d more since\n", before, tries - before);
    };
    {
        const Gate gate(shortFor(1));
        give(*d, 1, both);
        check(waitFor(20s, [&] { return tries > 0 && !noteOf(*d, 1).empty(); }),
              "a screen whose own scene cannot show its first frame says why its values are not applied");
        check(goesOn(*d, 1) && goesOn(*d, 0), "a screen whose own scene cannot show its first frame keeps the shared picture");
        notAgain("a scene of its own that could not show its first frame");

        const int before = tries;
        give(*d, 1, extra);
        check(waitFor(20s, [&] { return tries > before; }), "the scene holding the screen's new values was tried");
        check(goesOn(*d, 1) && goesOn(*d, 2) && !noteOf(*d, 1).empty(),
              "a screen with no first frame in the scene it would join keeps the shared picture and says why");
        notAgain("a scene it could not join");
    }
    {
        const int before = tries;
        const Gate gate(shortFor(2));
        give(*d, 2, {});
        check(waitFor(20s, [&] { return tries > before; }), "the scene of the two other screens was tried");
        check(goesOn(*d, 2) && noteOf(*d, 2).empty(), "a screen alone in its scene that cannot join another goes on in its own, with no note");
        const int tried = tries;
        check(d->moves(2, 20) && tries == tried, "a screen alone in its scene is not made to join again by itself");
    }
    give(*d, 1, both);
    check(waitFor(20s, [&] { return noteOf(*d, 1).empty() && statusOf(*d, 1).scene.has_value(); }) && goesOn(*d, 1),
          "with memory back the screen gets the scene with its values");
}

// GOAL (P4.426): a change to smaller pictures works where the card has no room for the old and the new together. If
//       it fails later, the old scenes are built again and every screen of each goes on, also where the first
//       screen of a shared one got another wallpaper meanwhile; the setting stays and the answer says why.
// WHY-THIS-SHAPE: "no room for both" refuses a halved picture while any whole one is held. For the failure the new
//       wallpaper is set from inside the creation of the second scene's old picture, which is after the first scene
//       is built again and before either takes over: the one moment at which the screen left in it is told by
//       nobody but the change itself. Both screens are hidden then: one that plays is asked for again by any round
//       of the clock in the middle of the change, which hides a change that forgets it.
// CONTROL: control_batch.sh, T50a, NVIDIA, the first and third again 2026-12-26 (T82c), Lavapipe, each restored green, --phase smaller, all in
//       backend/daemon/wallpaper_manager_scenes.cpp changeTexturesLocked(): the old scenes kept while the new are built
//       (not-given-back) -> "FAIL: smaller pictures are had on a card with no room for them beside the old ones"; a
//       redraw owed only where the scene's first screen is still in it, and none for a picture shown again that nobody
//       took, advanceScenesLocked()'s `uncollectedSince` (t_front2, 2026-12-26, T82c, Lavapipe; the first alone is NOT
//       red, as the second brings the redraw) -> "FAIL: the screen left in a scene whose first screen has another
//       wallpaper by now goes on once shown"; nothing built again after the
//       failure (not-built-again) -> "FAIL: the scenes given back are built again"; the setting committed though
//       refused (setting-kept-smaller) -> "FAIL: a change that fails late leaves the setting and names the screen".
//       2027-01-01 (T90d), software driver: no scene ever shared -> "FAIL: two scenes hold their pictures whole before the change".
void smaller(const Scenes& w) {
    const auto d = desk();
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    if (!drawn(*d, {0, 1}, "P4.426")) return;
    set(*d, 2, w.b());
    if (!drawn(*d, {2}, "P4.426")) return;
    const auto whole = [] { return imagesOf(square(kA)) + imagesOf(square(kB)); };
    const auto halved = [] { return imagesOf(square(kA / 2)) + imagesOf(square(kB / 2)); };
    check(scenesHeld() == 2 && whole() == 2 && halved() == 0, "two scenes hold their pictures whole before the change");
    {
        const Gate gate([&](const VkImageCreateInfo& info) {
            return !(isSquare(info, kA / 2) || isSquare(info, kB / 2)) || whole() == 0;
        });
        check(done(change(*d, kPerformance)), "smaller pictures are had on a card with no room for them beside the old ones");
        check(whole() == 0 && halved() == 2, "smaller pictures take the place of the old ones");
    }
    check(goesOn(*d, 0) && goesOn(*d, 1) && goesOn(*d, 2), "every screen goes on with the smaller pictures");
    if (!done(change(*d, kAutomatic)) || whole() != 2) return check(false, "the pictures are whole again before the failing change");
    if (!d->moves(0) || !d->moves(1) || !d->moves(2)) return check(false, "every screen goes on before the failing change");

    for (const int i : {0, 1}) d->visible(kScreens[i], false, kPlasma);
    if (!d->still(0, 100ms) || !d->still(1, 100ms)) return harnessFailure("the hidden screens went on being drawn");
    std::atomic<bool> refused{false}, replaced{false};
    const Gate gate([&](const VkImageCreateInfo& info) {
        if (isSquare(info, kB / 2)) {
            refused = true;
            return false;
        }
        if (refused && isSquare(info, kB) && !replaced.exchange(true)) d->wallpaper(0, "static", w.still());
        return true;
    });
    const Answer answer = change(*d, kPerformance);
    check(refused && replaced, "the change failed at the second scene, and the first screen got a still while the old ones were built again");
    check(answer.refused.find("monitor 2") != std::string::npos && resolution(*d) == kAutomatic,
          "a change that fails late leaves the setting and names the screen");
    check(whole() == 2 && halved() == 0, "the scenes given back are built again");
    d->visible(kScreens[1], true, kPlasma);
    check(goesOn(*d, 1), "the screen left in a scene whose first screen has another wallpaper by now goes on once shown");
    check(goesOn(*d, 2), "the screen whose scene could not be had smaller goes on");
    check(waitFor(10s, [&] { return statusOf(*d, 0).type == "static" && statusOf(*d, 0).hasFrame; }), "the first screen shows its new wallpaper");
}

// GOAL (P4.429): what a change prepared for a screen is kept until that screen is drawn.
// WHY-THIS-SHAPE: two sizes on one scene, and from the moment of the answer on no copy of the frame can be had for
//       either, before the first of the two is drawn. Only a daemon that kept both draws both; refused tries alone
//       would not tell, as a lost view shows in the screen's error.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase prepared:
//       backend/daemon/wallpaper_manager_scenes.cpp keepSceneViewsLocked() keeping only the views of screens drawn already
//       (undrawn-dropped) -> "FAIL: with no memory left after the answer, screen 1 is drawn from what was prepared"
//       and "FAIL: nothing the first frames need is left to be made after the answer". 2027-01-01 (T90d), software driver:
//       no scene ever shared -> "FAIL: two screens share one scene before its pictures are made smaller (2 held)".
void prepared(const Scenes& w) {
    const auto d = desk();
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    if (!drawn(*d, {0, 1}, "P4.429")) return;
    check(scenesHeld() == 1, "two screens share one scene before its pictures are made smaller (" + std::to_string(scenesHeld()) + " held)");
    std::atomic<int> tries{0};
    std::size_t before[2] = {};
    const Gate released([](const VkImageCreateInfo&) { return true; });
    const Answer answer = change(*d, kPerformance, [&] {
        for (const int i : {0, 1}) before[i] = d->pictures(i);
        gate([&tries](const VkImageCreateInfo& info) {
            if (!isFrameCopy(info, kSizes[0]) && !isFrameCopy(info, kSizes[1])) return true;
            tries.fetch_add(1);
            return false;
        });
    });
    check(done(answer), "the pictures of a scene on two screens are made smaller");
    for (const int i : {0, 1}) {
        const bool first = waitFor(20s, [&] { return d->pictures(i) > before[i]; });
        check(first && goesOn(*d, i), "with no memory left after the answer, screen " + std::to_string(i) + " is drawn from what was prepared");
    }
    check(tries == 0, "nothing the first frames need is left to be made after the answer");
    check(imagesOf(square(kA / 2)) == 1 && imagesOf(square(kA)) == 0, "both screens are drawn with the smaller pictures");
}

// GOAL (P4.425): bigger pictures are built beside the old ones, which stay until the last new one is ready with all
//       the first frame of every screen needs, and take over together. If one cannot be had, the setting and every
//       picture stay and the answer says why.
// WHY-THIS-SHAPE: refused is the view of the second screen of the first scene, the last thing a daemon could put
//       off to after its answer; nothing else of the change is. That the old ones stay is read while the last new
//       picture is being made, when the first new scene is complete already.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase bigger, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: rebuildSceneLocked() preparing no screen (not-prepared) -> "FAIL: bigger
//       pictures are refused, with the reason, ..." and "FAIL: every screen goes on after a refused change"; each
//       old scene released as its new one is ready (old-freed-early) -> "FAIL: the old scenes are all held until the
//       last new one is made"; the setting committed though refused (setting-kept-bigger) -> "FAIL: a refused change
//       leaves the setting and every picture". 2027-01-01 (T90d), software driver: no scene ever shared -> "FAIL: two scenes
//       hold their pictures at half size before the change".
void bigger(const Scenes& w) {
    const auto d = desk();
    if (!done(change(*d, kPerformance))) return check(false, "the resolution is set before any scene is on screen");
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    if (!drawn(*d, {0, 1}, "P4.425")) return;
    set(*d, 2, w.b());
    if (!drawn(*d, {2}, "P4.425")) return;
    const auto olds = [] { return imagesOf(square(kA / 2)) == 1 && imagesOf(square(kB / 2)) == 1; };
    const auto news = [] { return imagesOf(square(kA)) + imagesOf(square(kB)); };
    check(scenesHeld() == 2 && olds() && news() == 0, "two scenes hold their pictures at half size before the change");
    {
        std::atomic<int> tries{0};
        const Gate gate([&](const VkImageCreateInfo& info) {
            if (!isFrameCopy(info, kSizes[1])) return true;
            tries.fetch_add(1);
            return false;
        });
        const Answer answer = change(*d, kAutomatic);
        check(tries > 0 && answer.refused.find("the scene on monitor ") != std::string::npos,
              "bigger pictures are refused, with the reason, where a screen's first frame with them cannot be had");
        check(resolution(*d) == kPerformance && olds() && news() == 0, "a refused change leaves the setting and every picture");
        check(goesOn(*d, 0) && goesOn(*d, 1) && goesOn(*d, 2), "every screen goes on after a refused change");
    }
    std::atomic<int> looked{0};
    std::atomic<bool> stayed{true};
    const Gate gate([&](const VkImageCreateInfo& info) {
        if (isSquare(info, kA) || isSquare(info, kB)) {
            looked.fetch_add(1);
            if (!olds()) stayed = false;
        }
        return true;
    });
    check(done(change(*d, kAutomatic)) && resolution(*d) == kAutomatic, "bigger pictures are had where there is room");
    check(looked == 2 && stayed, "the old scenes are all held until the last new one is made");
    check(imagesOf(square(kA)) == 1 && imagesOf(square(kB)) == 1 && !olds(), "the bigger pictures take the place of the old ones");
    check(goesOn(*d, 0) && goesOn(*d, 1) && goesOn(*d, 2), "every screen goes on with the bigger pictures");
}

// For a square screen of this side the large scene's canvases take 482 MiB of its limit, a sixteenth of the card's
// memory: so on a card of the one size its pictures have 10 MiB, on one of the other 2. Its picture is 15.3 MiB
// whole and 3.8 halved.
constexpr uint32_t kLargeScreen = 5600;
constexpr unsigned long long kCardHalved = 7872, kCardNone = 7744;

// GOAL (P4.424): high quality holds every picture whole, also past the scene's limit; high performance holds every
//       one at half size, once, but for those that would take more so; automatic holds all whole within the limit and
//       the largest halved past it. Every scene on screen is held at the setting's. (P4.433) With nothing chosen that
//       is high quality.
// WHY-THIS-SHAPE: the limit is the daemon's own for a card whose size it is told, and the large scene's canvases for a
//       large screen that shows nothing take most of it: so its picture is past the limit whole, with no large image
//       made. The sizes of the images held tell whole from halved, and from halved twice.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase resolutions:
//       backend/daemon/we_render/scene_renderer.cpp budget() giving high quality the room automatic has
//       (quality-limited) -> "FAIL: high quality holds every picture whole ..."; high performance that room
//       (performance-whole) -> "FAIL: high performance halves every picture once ..."; automatic none
//       (automatic-halves) -> "FAIL: automatic holds a scene within its limit whole ..."; planBudget() in
//       backend/daemon/we_compat/texture_plan.cpp halving to no gain too (always-halved) -> "FAIL: high performance
//       halves every picture once, but for one that would take more memory so". T50c, shared/scene_quality_setting.h:
//       kDefaultTextureResolution put back to Automatic (default-automatic) -> "FAIL: with nothing chosen every picture
//       is whole, also past the limit", with the pictures held: none of 2000, one of 1000.
void resolutions(const Scenes& w) {
    g_cardMib = kCardHalved;
    const auto d = desk();
    d->screen(5, "TEX-LARGE", {kLargeScreen, kLargeScreen});
    set(*d, 0, w.a());
    set(*d, 1, w.large());
    set(*d, 2, w.plain());
    if (!drawn(*d, {0, 1, 2}, "P4.424")) return;
    const auto hold = [](uint32_t a, uint32_t large) {
        const bool held = imagesOf(square(a)) == 1 && imagesOf(square(large)) == 1 && imagesOf(square(kCompressed)) == 1;
        int others = 0;
        for (const uint32_t side : {kA, kA / 2, kA / 4}) others += side == a ? 0 : imagesOf(square(side));
        for (const uint32_t side : {kLarge, kLarge / 2, kLarge / 4}) others += side == large ? 0 : imagesOf(square(side));
        if (!held || others != 0) {
            for (const uint32_t side : {kA, kA / 2, kA / 4, kLarge, kLarge / 2, kLarge / 4, kCompressed, kCompressed / 2}) {
                std::fprintf(stderr, "  %d pictures of %u\n", imagesOf(square(side)), side);
            }
        }
        return held && others == 0;
    };
    const MonitorStatus large = statusOf(*d, 1);
    if (!large.scene || !large.scene->partlySupported.empty()) return harnessFailure("the large scene is not drawn with its effect");
    check(hold(kA, kLarge), "with nothing chosen every picture is whole, also past the limit");
    check(done(change(*d, kAutomatic)) && hold(kA, kLarge / 2), "automatic holds a scene within its limit whole and halves the picture of one past it");
    check(done(change(*d, kQuality)) && hold(kA, kLarge), "high quality holds every picture whole, also past the limit");
    check(done(change(*d, kPerformance)) && hold(kA / 2, kLarge / 2),
          "high performance halves every picture once, but for one that would take more memory so");
    check(done(change(*d, kAutomatic)) && hold(kA, kLarge / 2), "automatic again holds the pictures as it did before");
    check(goesOn(*d, 0) && goesOn(*d, 1) && goesOn(*d, 2), "every screen goes on after the changes");
}

// GOAL (P4.426, P4.427): a resolution a scene on screen is known not to fit is refused before anything is given back,
//       and while the wallpapers are stopped too.
// WHY-THIS-SHAPE: no picture made during the call, as a scene given back and built again would end with the same
//       images held as one never touched. High quality is chosen after automatic, as it is in force with nothing chosen.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase misfit, all in
//       backend/daemon/wallpaper_manager_scenes.cpp scenesToChangeLocked(): no misfit refused (misfit-tried, again 2027-01-01, T90d, software driver) -> "FAIL: nothing was
//       given back for the refused resolution"; none refused while the wallpapers are stopped (misfit-stopped) ->
//       "FAIL: a resolution a scene is known not to fit is refused while the wallpapers are stopped, ...". T50c:
//       changeTexturesLocked() leaving high quality not set (quality-unset) -> "FAIL: the resolution is set before any scene
//       is on screen".
void misfit(const Scenes& w) {
    g_cardMib = kCardNone;
    const auto d = desk();
    d->screen(5, "TEX-LARGE", {kLargeScreen, kLargeScreen});
    d->choose("stop");
    if (!done(change(*d, kAutomatic)) || !done(change(*d, kQuality)) || resolution(*d) != kQuality) {
        return check(false, "the resolution is set before any scene is on screen");
    }
    set(*d, 0, w.b());
    set(*d, 1, w.large());
    if (!drawn(*d, {0, 1}, "P4.426 (known not to fit)")) return;
    std::atomic<int> made{0};
    const Gate gate([&](const VkImageCreateInfo& info) {
        if (info.extent.width == info.extent.height) made.fetch_add(1);
        return true;
    });
    const auto refusedFor = [&](const char* when) {
        const std::string told = std::string("a resolution a scene is known not to fit is refused ") + when;
        const int destroyed = g_destroyed;
        const Answer answer = change(*d, kAutomatic);
        check(answer.refused.find("monitor 1 would need more graphics memory than the limit") != std::string::npos &&
                  resolution(*d) == kQuality,
              told + ", with the reason");
        return std::pair{g_destroyed - destroyed, int(made)};
    };
    const auto [freed, built] = refusedFor("while it is on screen");
    check(built == 0 && imagesOf(square(kLarge)) == 1 && imagesOf(square(kB)) == 1, "nothing was given back for the refused resolution");
    check(goesOn(*d, 0) && goesOn(*d, 1), "both screens go on after the refusal");
    d->fullscreen(kScreens[0], true);
    if (!d->awaitStopped(true) || !waitFor(10s, [] { return imagesOf(square(kLarge)) == 0; })) {
        return harnessFailure("the wallpapers were not stopped");
    }
    refusedFor("while the wallpapers are stopped");
    d->fullscreen(kScreens[0], false);
    check(d->awaitStopped(false) && goesOn(*d, 0) && goesOn(*d, 1), "both screens go on once the application has left");
    std::printf("  %d images freed during the first refusal\n", freed);
}

// GOAL (P4.427): a change builds no scene again whose pictures stay the same, and while the wallpapers are stopped
//       it is taken at once, nothing read or built; the scenes are drawn with it when the stop ends.
// WHY-THIS-SHAPE: "at once" is no package read and no picture made by the time of the answer, not a time. The
//       compressed picture is the same at every resolution, and its scene is on screen beside one that changes, so
//       the change is known to have run. Scenes made are counted, as one built beside the old takes over its picture
//       and makes none.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase unchanged, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: scenesToChangeLocked() listing every scene (all-rebuilt, again 2027-01-01, T90d, software
//       driver) -> "FAIL: the scene whose picture stays the same is not built again (2 scenes made)"; changeTexturesLocked() refusing while stopped
//       (stopped-refused, again 2026-12-26, T82c, Lavapipe) -> "FAIL: a change while the wallpapers are stopped is taken"; building then, with the
//       item opened in place (stopped-reads) -> "FAIL: a change while the wallpapers are stopped reads and builds
//       nothing". Building then alone is not red: the first break gives the build up before it reads.
void unchanged(const Scenes& w) {
    const auto d = desk();
    d->choose("stop");
    set(*d, 0, w.a());
    set(*d, 1, w.plain());
    if (!drawn(*d, {0, 1}, "P4.427")) return;
    std::atomic<int> made{0};
    const Gate gate([&](const VkImageCreateInfo& info) {
        if (isSquare(info, kA) || isSquare(info, kA / 2)) made.fetch_add(1);
        return true;
    });
    const int scenes = g_scenesMade;
    check(done(change(*d, kPerformance)) && made == 1, "the scene with other pictures is built again");
    check(goesOn(*d, 0) && goesOn(*d, 1), "both screens go on after the change");
    check(g_scenesMade - scenes == 1 && imagesOf(square(kCompressed)) == 1,
          "the scene whose picture stays the same is not built again (" + std::to_string(g_scenesMade - scenes) + " scenes made)");

    d->fullscreen(kScreens[0], true);
    if (!d->awaitStopped(true) || !waitFor(10s, [] { return imagesOf(square(kA / 2)) == 0; })) {
        return harnessFailure("the wallpapers were not stopped");
    }
    made = 0;
    const int read = reads::g_packages;
    check(read > 0, "the reads of a scene's package are seen");
    int readThen = -1, madeThen = -1;
    const Answer answer = change(*d, kAutomatic, [&] {
        readThen = reads::g_packages - read;
        madeThen = made;
    });
    check(done(answer) && resolution(*d) == kAutomatic, "a change while the wallpapers are stopped is taken");
    check(readThen == 0 && madeThen == 0, "a change while the wallpapers are stopped reads and builds nothing");
    d->fullscreen(kScreens[0], false);
    check(d->awaitStopped(false) && goesOn(*d, 0) && goesOn(*d, 1) && imagesOf(square(kA)) == 1,
          "once the application has left the scenes are drawn with the resolution chosen meanwhile");
}

// GOAL (P4.430): during a change the other wallpapers go on, as does the scene being changed; a slow disk, reading
//       the item or saving the setting, holds up no drawing.
// WHY-THIS-SHAPE: the read is held until the pictures are counted, so they were drawn while it stood. The save is
//       held by a pipe in the place of the file the daemon writes first, which nobody reads: opening it waits. The
//       change saved is one no scene on screen is built for, so all the render thread could wait on is the save;
//       a daemon that waits does for its full two seconds. That the save was held is read from the pipe itself.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase meanwhile:
//       backend/daemon/wallpaper_manager_scenes.cpp openSceneLocked() opening the item in place (read-in-place) -> "FAIL: another
//       wallpaper goes on while the disk holds up a change"; backend/daemon/wallpaper_manager.cpp
//       setTextureResolution() waiting for the save (save-awaited) -> "FAIL: a save the disk holds up holds up
//       neither the answer nor the drawing".
void meanwhile(const Scenes& w, const fs::path& scratch) {
    WallpaperManager::Config c = config();
    c.configFile = scratch / "config" / "config.json";
    const auto d = desk(std::move(c));
    set(*d, 0, w.a());
    set(*d, 2, w.plain());
    if (!drawn(*d, {0, 2}, "P4.430")) return;
    {
        const reads::Holding slow(w.a());
        std::future<Answer> answer = asked(*d, kPerformance);
        check(waitFor(20s, [] { return reads::held() > 0; }), "the change reads the item again");
        const bool others = d->moves(2, 10, 5s), own = d->moves(0, 10, 5s);
        const bool stillHeld = reads::held() > 0 && answer.wait_for(0s) != std::future_status::ready;
        reads::hold({});
        check(others && stillHeld, "another wallpaper goes on while the disk holds up a change");
        check(own && stillHeld, "the scene being changed goes on while the disk holds up the change");
        check(done(answerOf(std::move(answer), kPerformance)), "the change is done once the disk answers");
    }
    if (!done(change(*d, kAutomatic))) return check(false, "the pictures are whole again before the slow save");
    d->manager.flushConfig();
    const fs::path pipe = scratch / "config" / "config.json.tmp";
    if (::mkfifo(pipe.c_str(), 0600) != 0) return harnessFailure("no pipe could be made in the place of the config file's");
    const std::size_t before = d->pictures(2);
    const auto from = Clock::now();
    std::future<Answer> answer = asked(*d, kQuality);
    const bool soon = waitFor(1500ms, [&] { return answer.wait_for(0s) == std::future_status::ready && d->pictures(2) >= before + 5; });
    std::printf("  answered and 5 more pictures after %lld ms, the save held\n",
                static_cast<long long>(std::chrono::duration_cast<Millis>(Clock::now() - from).count()));
    // Lets the save through, and shows there was one.
    const int reader = ::open(pipe.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    pollfd ready{reader, POLLIN, 0};
    char some[4096];
    const bool held = reader >= 0 && ::poll(&ready, 1, 5000) == 1 && ::read(reader, some, sizeof some) > 0;
    d->manager.flushConfig();
    if (reader >= 0) ::close(reader);
    check(held, "the daemon's save of the setting was held up");
    check(soon, "a save the disk holds up holds up neither the answer nor the drawing");
    check(done(answerOf(std::move(answer), kQuality)), "the change whose save was held up is done");
}

// GOAL (P4.424, P4.425): a screen whose picture stays up though its scene's memory was given back, being hidden, gets
//       the picture of the resolution chosen; where it cannot, the change is refused and its old picture stays.
// WHY-THIS-SHAPE: the screen stays hidden throughout, so its one new picture can only be the change's. No image of the
//       scene is held before either change, so the pictures made during it are the change's own too.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase hidden, all in
//       backend/daemon/wallpaper_manager_scenes.cpp: scenesToChangeLocked() passing over pictures whose scene was given back
//       (hidden-left) -> "FAIL: a change is refused where a hidden screen's picture cannot be had with it";
//       changeTexturesLocked() owing those no redraw (hidden-not-drawn, again 2026-12-26, T82c, Lavapipe) -> "FAIL: the hidden screen gets a picture of
//       the resolution chosen". T50c: the setting committed before any scene is looked at (setting-first) -> "FAIL: a change is
//       refused where a hidden screen's picture cannot be had with it".
void hidden(const Scenes& w) {
    WallpaperManager::Config c = config();
    c.idleSessionRelease = 200ms;
    const auto d = desk(std::move(c));
    set(*d, 0, w.a());
    set(*d, 2, w.plain());
    if (!drawn(*d, {0, 2}, "P4.425 (hidden)")) return;
    d->visible(kScreens[0], false, kPlasma);
    const auto givenBack = [] { return imagesOf(square(kA)) + imagesOf(square(kA / 2)) == 0; };
    if (!waitFor(20s, givenBack)) return harnessFailure("the hidden screen's scene was not given back");
    std::atomic<int> tries{0};
    std::size_t before = d->pictures(0);
    {
        const Gate gate([&](const VkImageCreateInfo& info) {
            if (!isSquare(info, kA / 2)) return true;
            tries.fetch_add(1);
            return false;
        });
        const Answer answer = change(*d, kPerformance);
        check(tries > 0 && answer.refused.find("monitor 0") != std::string::npos && resolution(*d) == kQuality,
              "a change is refused where a hidden screen's picture cannot be had with it");
    }
    d->settle();
    const MonitorStatus status = statusOf(*d, 0);
    check(status.hasFrame && status.lastError.empty() && d->pictures(0) == before, "the hidden screen keeps its old picture after the refusal");
    before = d->pictures(0);
    check(done(change(*d, kPerformance)), "the change is done with memory back");
    check(waitFor(10s, [&] { return d->pictures(0) > before; }) && statusOf(*d, 0).lastError.empty(),
          "the hidden screen gets a picture of the resolution chosen");
}

// GOAL (P4.430): a scene built for a change that then fails, and thrown away, changes no screen's status.
// WHY-THIS-SHAPE: A's item is changed on disk into one that stands still, so its new scene, whole and ready, has
//       another status than the one on screen; then B's is refused. An unchanged item's two scenes say the same.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase thrownAway:
//       backend/daemon/wallpaper_manager_scenes.cpp buildSceneLocked() telling the screens as soon as the scene is built
//       (status-early) -> "FAIL: a scene thrown away changes no screen's status".
void thrownAway(const Scenes& w) {
    const auto d = desk();
    if (!done(change(*d, kPerformance))) return check(false, "the resolution is set before any scene is on screen");
    set(*d, 0, w.a());
    if (!drawn(*d, {0}, "P4.430 (thrown away)")) return;
    set(*d, 2, w.b());
    if (!drawn(*d, {2}, "P4.430 (thrown away)")) return;
    const auto moving = [&] {
        const MonitorStatus status = statusOf(*d, 0);
        return status.scene && status.scene->moving();
    };
    check(moving(), "the scene's status says it moves");
    if (!w.standsStill()) return harnessFailure("the item could not be written anew");
    std::atomic<int> made{0};
    const Gate gate([&](const VkImageCreateInfo& info) {
        if (isSquare(info, kA)) made.fetch_add(1);
        return !isSquare(info, kB);
    });
    bool then = false;
    const Answer answer = change(*d, kAutomatic, [&] { then = moving(); });
    check(made == 1 && answer.refused.find("monitor 2") != std::string::npos, "a new scene was made for the first screen, and the second's refused");
    check(then, "a scene thrown away changes no screen's status");
    check(goesOn(*d, 0) && moving() && goesOn(*d, 2), "both screens go on with the scenes they had");
}

// GOAL (P4.425, P4.426): SetTextureResolution answers a caller on the bus once the change is done or has failed, a
//       failure as RenderFailed with the reason, and tells other clients of a change that happened and of no other.
// WHY-THIS-SHAPE: the real daemon, as the answer leaves it from the render thread and only there meets the bus; the
//       limit is refused by the card it is told it has. A notice that should not come is counted with
//       one that must, which was sent after it: alone, its absence would read the same with no notice heard at all. High
//       quality is asked for after automatic: it is in force with nothing chosen, so alone its answer would say nothing.
// CONTROL: control_batch.sh, T50a, NVIDIA, each restored green, --phase overBus: backend/daemon/dbus_service.cpp
//       setTextureResolution() answering a failure as done (bus-says-done) -> "FAIL: a change that fails is answered
//       over the bus with its reason"; announcing one too (bus-tells-all) -> "FAIL: a refused change is told to no
//       client"; logging it twice (bus-logs-twice) -> "FAIL: a refusal is logged once";
//       backend/daemon/wallpaper_manager_scenes.cpp committing the setting before any scene is looked at (setting-first) -> "FAIL: a
//       change refused over the bus leaves the setting in force". T50c: setTextureResolution() answering high quality as done and
//       setting nothing (bus-quality-unset) -> "FAIL: a change over the bus is answered once it is in force".
void overBus(const Scenes& w) {
    NameWatcher names;
    const char* inherited = std::getenv("LD_PRELOAD");
    const std::string preload = (inherited != nullptr && *inherited != '\0' ? std::string(inherited) + ":" : std::string()) + WALLPAPERX_CARD_MEMORY_SHIM;
    scene_rig::Rig rig(names, {"LD_PRELOAD=" + preload, "WALLPAPERX_TEST_CARD_MIB=" + std::to_string(kCardNone)});
    if (!rig.up()) return;
    std::atomic<int> notices{0};
    const std::unique_ptr<sdbus::IProxy> listener =
        sdbus::createProxy(sdbus::ServiceName{wallpaperx::DbusService::kBusName}, sdbus::ObjectPath{wallpaperx::DbusService::kObjectPath});
    listener->uponSignal("ConfigChanged").onInterface(wallpaperx::DbusService::kInterface).call([&notices] { ++notices; });
    const auto ask = [&](const char* action) -> std::pair<std::string, std::string> {
        try {
            rig.proxy().callMethod("SetTextureResolution").onInterface(wallpaperx::DbusService::kInterface).withTimeout(60s).withArguments(std::string(action));
            return {};
        } catch (const sdbus::Error& e) {
            return {e.getName(), e.getMessage()};
        }
    };
    const auto inForce = [&] { return getStatus(rig.proxy()).json().at("texture_resolution").value("action", "") == kQuality; };
    const bool from = ask(kAutomatic).first.empty() && !inForce();
    check(from && ask(kQuality).first.empty() && inForce(), "a change over the bus is answered once it is in force");
    scene_rig::screen(rig, 1, "TEX-LARGE", kLargeScreen, kLargeScreen);
    scene_rig::screen(rig, 0, "TEX-0", 64, 32);
    setWallpaperWithProperties(rig.proxy(), "scene", w.large(), 0, {});
    if (!rig.awaitFrame(0, 0)) return notVerified("P4.425 over the bus", "the large scene drew no picture");
    // The notices of the screens and the scene have come, as those of a connection come in order.
    std::this_thread::sleep_for(500ms);
    const int before = notices;
    const auto [name, why] = ask(kAutomatic);
    std::printf("  %s: %s\n", name.c_str(), why.c_str());
    check(name == wallpaperx::kErrorRenderFailed && why.find("more graphics memory than the limit for one scene") != std::string::npos,
          "a change that fails is answered over the bus with its reason");
    check(inForce(), "a change refused over the bus leaves the setting in force");
    check(scene_rig::count(rig.daemon().output(), "SetTextureResolution failed: ") == 1, "a refusal is logged once");
    // Any setting will do: only its notice is wanted. What was sent before it has then been sent, and is given
    // time to be counted.
    rig.proxy().callMethod("SetPostProcessing").onInterface(wallpaperx::DbusService::kInterface).withArguments(std::string("disabled"));
    const bool told = waitFor(10s, [&] { return notices > before; });
    std::this_thread::sleep_for(300ms);
    check(told && notices == before + 1, "a refused change is told to no client");
    if (notices != before + 1) std::fprintf(stderr, "  %d notices, for one change\n", notices - before);
    rig.stop();
}

// ---- the post-processing and the presets ----------------------------------------------------------------------

// The level of red and green in the middle of the glow scene, with each choice.
constexpr int kNoGlow = 128, kNormalGlow = 179, kHdrGlow = 154;

void choose(Desk& d, const char* postProcessing) {
    std::vector<int> redraw;
    d.manager.setPostProcessing(postProcessing, redraw);
    for (const int id : redraw) d.worker.post(id);
    d.worker.wake();
}

// Whether `monitor` comes to show the glow scene with that level, the effect on its layer drawn too.
bool glows(Desk& d, int monitor, int level) {
    std::optional<scene_rig::Pixel> seen;
    const bool shown = waitFor(10s, [&] {
        // A client of its own each time, which gives back what it got: one that does not holds every picture in the end.
        static int client = 100;
        const std::string name = ":1." + std::to_string(++client);
        seen = d.hand(monitor, name.c_str(), true).centre;
        d.manager.forgetHeldBuffers(name);
        return seen && std::abs(seen->r - level) <= 2 && std::abs(seen->g - level) <= 2 && seen->b <= 2;
    });
    if (!shown && seen) std::fprintf(stderr, "  %d %d %d, not %d %d 0\n", seen->r, seen->g, seen->b, level, level);
    if (!shown && !seen) std::fprintf(stderr, "  no picture was read\n");
    return shown;
}

// The pictures of the glow held for a screen as wide as monitor 0: a quarter and an eighth of it, and no other image's.
int glowPictures() {
    std::lock_guard<std::mutex> lock(g_imagesMutex);
    return static_cast<int>(std::ranges::count_if(
        g_images, [](const auto& image) { return image.second.width == kSizes[0].width / 4 || image.second.width == kSizes[0].width / 8; }));
}

nlohmann::json readConfig(const fs::path& file) {
    std::ifstream in(file);
    return nlohmann::json::parse(in, nullptr, false);
}

// GOAL (P4.431): disabled draws no scene-wide glow and holds no pictures for it, enabled the normal one of an HDR scene
//       too, ultra the HDR one, as a scene is drawn with nothing chosen; the layer's own effect is drawn with each; no
//       scene is built again. A choice made while a failed scene is tried again is what that try ends up shown with.
// WHY-THIS-SHAPE: one scene whose four answers are four levels in one pixel, read as a client gets it; blue 0 is the
//       effect's, so a glow switched off with every effect is seen. Nothing in it moves: with a moving one the clock's
//       next picture would hide a choice lost. The try is held reading its item, so the choice falls inside it.
// CONTROL: control_batch.sh, T50b, NVIDIA, each restored green, --phase postProcessing. backend/daemon/wallpaper_manager.cpp: the
//       default made Enabled (pp-default) -> "FAIL: with nothing chosen an HDR scene has its HDR glow"; requestGlowLocked()
//       asking for no pass from Enabled to Ultra (pp-ultra-not-asked) -> "FAIL: ultra draws an HDR scene as ..."; taking the
//       wallpaper for a new one (pp-built-again) -> "FAIL: a choice of post-processing builds no scene again"; passing over a
//       failed scene whose pass is still owed (pp-lost) -> "FAIL: a choice made while a failed scene is tried again is not
//       lost". backend/daemon/we_render/scene_renderer.cpp: Disabled taken as Enabled (pp-disabled-glows), and effects hidden
//       with it (pp-effect-too) -> "FAIL: disabled draws the scene without its glow, its own effect as before"; viewFor() with
//       the glow's pictures whatever is chosen (pp-holds) -> "FAIL: disabled holds no pictures ..."; the HDR threshold used
//       with Enabled too (pp-enabled-hdr) -> "FAIL: enabled draws an HDR scene with the normal glow".
void postProcessing(const Scenes& w) {
    {
        const auto d = desk();
        set(*d, 0, w.glow());
        if (!drawn(*d, {0}, "P4.431")) return;
        check(glows(*d, 0, kHdrGlow), "with nothing chosen an HDR scene has its HDR glow");
        const int read = reads::g_packages;
        check(read > 0 && glowPictures() == 3, "the scene's package is seen read, and the glow's three pictures held");
        choose(*d, "disabled");
        check(glows(*d, 0, kNoGlow), "disabled draws the scene without its glow, its own effect as before");
        check(waitFor(10s, [] { return glowPictures() == 0; }), "disabled holds no pictures for the glow");
        choose(*d, "enabled");
        check(glows(*d, 0, kNormalGlow), "enabled draws an HDR scene with the normal glow");
        choose(*d, "ultra");
        check(glows(*d, 0, kHdrGlow), "ultra draws an HDR scene as with nothing chosen");
        check(reads::g_packages == read, "a choice of post-processing builds no scene again");
    }
    const auto d = desk();
    {
        const Gate gate([](const VkImageCreateInfo& info) { return !isSquare(info, 1); });
        set(*d, 0, w.glow());
        if (!waitFor(20s, [&] { return !statusOf(*d, 0).lastError.empty() && !statusOf(*d, 0).renderOutstanding; })) {
            return harnessFailure("the scene refused its texture did not fail");
        }
    }
    const reads::Holding slow(w.glow());
    if (!done(change(*d, kPerformance)) || !waitFor(20s, [] { return reads::held() > 0; }) || statusOf(*d, 0).lastError.empty()) {
        return harnessFailure("the failed scene is not being tried again");
    }
    choose(*d, "disabled");
    reads::hold({});
    check(glows(*d, 0, kNoGlow), "a choice made while a failed scene is tried again is not lost");
}

// GOAL (P4.432): a preset sets the frame rate of every screen and the post-processing in one save, or neither where it
//       fails; a screen's own rate stays.
// WHY-THIS-SHAPE: the values of each preset are written out. One save is counted as the config files put in place, as
//       reading the file after would show both with two saves too. The failure is each allocation of the call in turn:
//       the pair in force must be the old or the new whole after every one, wherever it falls.
// CONTROL: control_batch.sh, T50b, each restored green, --phase preset, backend/daemon/wallpaper_manager.cpp setPreset(): the
//       frame rate committed on its own first (preset-two-saves) -> "FAIL: the preset low is one save"; the rate
//       assigned instead of swapped, so undoing leaves it (preset-half-undone) -> "FAIL: a preset that fails sets neither of
//       its two settings, or both"; every screen's own rate cleared (preset-own-rate) -> "FAIL: a screen's own frame rate
//       stays ..."; always Ultra (preset-values) -> "FAIL: the preset low saves its frame rate and ..."; an unknown name taken
//       for the first (preset-any-name) -> "FAIL: a preset of another name is refused and sets nothing".
// COVERAGE-ASSERT: the sweep ends on a call that succeeds, after at least five that did not.
void preset(const fs::path& scratch) {
    WallpaperManager::Config c = config();
    c.configFile = scratch / "preset" / "config.json";
    const fs::path file = c.configFile;
    const auto d = desk(std::move(c));
    d->manager.setMonitorFrameRate(1, 60);
    std::vector<int> redraw;
    struct Row {
        const char* name;
        int rate;
        const char* postProcessing;
    };
    for (const Row& row : {Row{"low", 15, "disabled"}, Row{"medium", 15, "enabled"}, Row{"high", 25, "enabled"}, Row{"ultra", 30, "ultra"}}) {
        d->manager.flushConfig();
        const int saves = g_saves;
        d->manager.setPreset(row.name, redraw);
        d->manager.flushConfig();
        const nlohmann::json saved = readConfig(file);
        check(saved.is_object() && saved.value("frame_rate", 0) == row.rate && saved.value("post_processing", "") == row.postProcessing,
              std::string("the preset ") + row.name + " saves its frame rate and its post-processing");
        check(g_saves == saves + 1, std::string("the preset ") + row.name + " is one save");
        if (g_saves != saves + 1) std::fprintf(stderr, "  %d saves\n", g_saves - saves);
    }
    const auto inForce = [&] {
        const WallpaperManager::Snapshot now = d->manager.snapshot();
        return std::pair{now.frameRate.value_or(0), now.sceneQuality.postProcessing.value_or(wallpaperx::PostProcessing::Enabled)};
    };
    const std::pair ultra{30, wallpaperx::PostProcessing::Ultra}, low{15, wallpaperx::PostProcessing::Disabled};
    const auto rates = d->manager.snapshot().monitorFrameRate;
    check(rates.contains(1) && rates.at(1).rate == 60 && !rates.at(1).followsGlobal, "a screen's own frame rate stays with every preset");
    bool refused = false;
    try {
        d->manager.setPreset("Low", redraw);
    } catch (const wallpaperx::InvalidRequest&) {
        refused = true;
    }
    check(refused && inForce() == ultra, "a preset of another name is refused and sets nothing");
    if (!kAllocationsFail) return notVerified("P4.432 (or neither)", "a sanitizer owns operator new in this build");
    int failed = 0, undone = 0, mixed = 0;
    bool succeeded = false;
    while (!succeeded && failed < 500) {
        g_failAllocation = failed;
        try {
            d->manager.setPreset("low", redraw);
            succeeded = true;
        } catch (const std::exception&) {
            ++failed;
        }
        g_failAllocation = -1;
        if (succeeded) break;
        const auto now = inForce();
        undone += now == ultra ? 1 : 0;
        mixed += now != ultra && now != low ? 1 : 0;
        if (now != ultra) d->manager.setPreset("ultra", redraw);
    }
    std::printf("  %d failures, %d of them undone\n", failed, undone);
    check(succeeded && undone >= 5, "the failures of a preset were staged");
    check(mixed == 0, "a preset that fails sets neither of its two settings, or both");
}

// GOAL (P4.432, P4.444, P4.452): over the bus a preset is announced once, whatever it changes, and one refused not at all;
//       every setting of every screen that goes through the shared setter refuses an unknown choice as InvalidArgs
//       and announces a change once.
// WHY-THIS-SHAPE: the notices are counted up to that of another setting sent after, so a second one cannot be missed
//       by looking too soon. Each setting is sent a value other than the one in force, so each is a change.
// CONTROL: control_batch.sh 2026-12-14 (T51b), NVIDIA, each alone, held red and restored green, --phase presetOverBus,
//       backend/daemon/dbus_service.cpp setEveryScreen(): announcing twice -> both "FAIL: a preset is announced once,
//       ..." and "FAIL: a change of every setting of every screen is announced once" (run twice, once per expected
//       line); InvalidRequest answered as RenderFailed -> both "FAIL: a preset of another name is refused over the
//       bus" and "FAIL: an unknown choice of every setting of every screen is refused as InvalidArgs: SetOtherAppFullscreen
//       gave [...RenderFailed] ..." (likewise); getStatus() telling the default post-processing (preset-status) ->
//       "FAIL: GetStatus tells both settings of the preset". 2026-12-15 (T52c), likewise: setPictureCompression() telling nobody
//       (dbus_service.cpp, b_announce) -> "... is announced once"; an unknown one taken as on (backend/daemon/wallpaper_manager.cpp,
//       b_anyword) -> "... is refused as InvalidArgs: SetPictureCompression gave [] ...". 2026-12-16 (T56a), likewise:
//       setDisplayAsleep() telling nobody (dbus_service.cpp) -> "... is announced once".
void presetOverBus() {
    NameWatcher names;
    scene_rig::Rig rig(names);
    if (!rig.up()) return;
    std::atomic<int> notices{0};
    const std::unique_ptr<sdbus::IProxy> listener =
        sdbus::createProxy(sdbus::ServiceName{wallpaperx::DbusService::kBusName}, sdbus::ObjectPath{wallpaperx::DbusService::kObjectPath});
    listener->uponSignal("ConfigChanged").onInterface(wallpaperx::DbusService::kInterface).call([&notices] { ++notices; });
    const auto ask = [&](const char* method, const auto& value) -> std::string {
        try {
            rig.proxy().callMethod(method).onInterface(wallpaperx::DbusService::kInterface).withArguments(value);
            return {};
        } catch (const sdbus::Error& e) {
            return e.getName();
        }
    };
    const auto countTo = [&](int want) {
        const bool came = waitFor(10s, [&] { return notices >= want; });
        std::this_thread::sleep_for(300ms);
        return came && notices == want;
    };
    if (!ask("SetSound", false).empty() || !countTo(1)) return harnessFailure("the notice of a setting was not heard");
    check(ask("SetPreset", std::string("Low")) == "org.freedesktop.DBus.Error.InvalidArgs", "a preset of another name is refused over the bus");
    check(ask("SetPreset", std::string("low")).empty() && ask("SetSound", true).empty(), "a preset is taken over the bus");
    const bool once = countTo(3);
    check(once, "a preset is announced once, and one refused not at all");
    if (!once) std::fprintf(stderr, "  %d notices, for a preset and two sound settings\n", notices.load());
    const nlohmann::json status = getStatus(rig.proxy()).json();
    check(status.at("frame_rate").value("rate", 0) == 15 && status.at("post_processing").value("action", "") == "disabled",
          "GetStatus tells both settings of the preset");
    // COVERAGE-ASSERT: six settings beside the preset, each refused once and changed once.
    const std::pair<const char*, const char*> others[] = {
        {"SetOtherAppFullscreen", "mute"}, {"SetOtherAppAudio", "mute"}, {"SetOnBattery", "keep_running"}, {"SetDisplayAsleep", "pause"},
        {"SetPostProcessing", "enabled"},
        {"SetPictureCompression", "off"}};
    std::string misnamed;
    int changed = 0;
    for (const auto& [method, value] : others) {
        if (const std::string name = ask(method, std::string("nonsense")); name != "org.freedesktop.DBus.Error.InvalidArgs") {
            misnamed += std::string(" ") + method + " gave [" + name + "]";
        }
        changed += ask(method, std::string(value)).empty() ? 1 : 0;
    }
    check(misnamed.empty(), ("an unknown choice of every setting of every screen is refused as InvalidArgs:" + misnamed).c_str());
    if (changed != int(std::size(others)) || !ask("SetSound", false).empty()) return harnessFailure("a setting of every screen was not taken");
    const bool each = countTo(3 + changed + 1);
    check(each, "a change of every setting of every screen is announced once");
    if (!each) std::fprintf(stderr, "  %d notices, for %d changes\n", notices.load(), 3 + changed + 1);
    rig.stop();
}

// GOAL (P4.433): post-processing and texture resolution are in the config file only once chosen, and after a restart
//       they are in force and drawn with; with neither chosen a scene has its HDR glow and its pictures whole; a value
//       this version does not know is kept as it was read, and what is drawn is as with nothing chosen. The picture here
//       is within the limit: `resolutions` has one past it.
// WHY-THIS-SHAPE: one config file through four managers, so what the next one has can only come from the file. Both
//       unknown values are kept through a save of another setting, one of them no text at all.
// CONTROL: control_batch.sh, T50b, NVIDIA, each restored green, --phase saved, backend/daemon/wallpaper_manager.cpp, the FAIL
//       line its check's own text. High performance as the default (saved-default) -> "with nothing chosen ..."; the default
//       written though not chosen (saved-unasked) -> "neither setting is in the config file ..."; the post-processing left out
//       of what is written (saved-not-written) -> "both settings are in the config file once chosen"; the constructor not
//       taking it, or the resolution, from the file (saved-glow-unread, saved-textures-unread) -> "... chosen is drawn with
//       after a restart"; unknown values dropped there (saved-unknown-dropped) -> "... are kept as read ...", told as the
//       default (saved-unknown-told) -> "... are told as not known", taken for Disabled (saved-unknown-drawn) -> "with values
//       this version does not know a scene is drawn as with none". T50c, shared/scene_quality_setting.h:
//       kDefaultTextureResolution put back to Automatic (saved-default-automatic) -> "with nothing chosen ...". Not written
//       and the two not taken from the file run again 2026-12-16 (T56a).
void saved(const Scenes& w, const fs::path& scratch) {
    const fs::path file = scratch / "saved" / "config.json";
    const auto start = [&] {
        WallpaperManager::Config c = config();
        c.configFile = file;
        auto d = std::make_unique<Desk>(std::move(c));
        const std::vector<int> restored = d->manager.restoreSaved();
        for (int i = 0; i < 2; ++i) d->screen(i, kScreens[i], kSizes[i]);
        for (const int id : restored) d->worker.post(id);
        return d;
    };
    const auto asDefault = [&](Desk& d) { return glows(d, 0, kHdrGlow) && imagesOf(square(kA)) == 1 && imagesOf(square(kA / 2)) == 0; };
    {
        const auto d = start();
        set(*d, 0, w.glow());
        set(*d, 1, w.a());
        if (!drawn(*d, {0, 1}, "P4.433")) return;
        check(asDefault(*d) && resolution(*d) == kQuality, "with nothing chosen a scene has its HDR glow and its pictures whole, at high quality");
        d->manager.flushConfig();
        const nlohmann::json config = readConfig(file);
        check(config.is_object() && config.contains("monitors") && !config.contains("post_processing") && !config.contains("texture_resolution"),
              "neither setting is in the config file before it is chosen");
        choose(*d, "disabled");
        check(done(change(*d, kPerformance)), "a texture resolution is chosen");
        d->manager.flushConfig();
        const nlohmann::json chosen = readConfig(file);
        check(chosen.is_object() && chosen.value("post_processing", "") == "disabled" && chosen.value("texture_resolution", "") == kPerformance,
              "both settings are in the config file once chosen");
    }
    {
        const auto d = start();
        if (!drawn(*d, {0, 1}, "P4.433 (restart)")) return;
        check(glows(*d, 0, kNoGlow), "the post-processing chosen is drawn with after a restart");
        check(resolution(*d) == kPerformance && imagesOf(square(kA / 2)) == 1 && imagesOf(square(kA)) == 0,
              "the texture resolution chosen is drawn with after a restart");
    }
    nlohmann::json newer = readConfig(file);
    if (!newer.is_object()) return harnessFailure("the config file could not be read back");
    newer["post_processing"] = "cinematic";
    newer["texture_resolution"] = {{"width", 3}};
    std::ofstream(file, std::ios::trunc) << newer.dump();
    const auto d = start();
    if (!drawn(*d, {0, 1}, "P4.433 (unknown values)")) return;
    const WallpaperManager::Snapshot now = d->manager.snapshot();
    check(!now.sceneQuality.postProcessing && !now.sceneQuality.textureResolution, "values this version does not know are told as not known");
    check(asDefault(*d), "with values this version does not know a scene is drawn as with none");
    d->manager.setSound(false);
    d->manager.flushConfig();
    const nlohmann::json kept = readConfig(file);
    check(kept.is_object() && kept.contains("sound") && kept.value("post_processing", nlohmann::json()) == newer["post_processing"] &&
              kept.value("texture_resolution", nlohmann::json()) == newer["texture_resolution"],
          "values this version does not know are kept as read through another setting's save");
}

}  // namespace

int main() {
    g_testName = "texture_change_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("texture-change");
    const ScratchStateHome stateHome;
    const Scenes w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else {
        if (phaseSelected("leaving")) guardedPhase("leaving", [&] { leaving(w); });
        if (phaseSelected("smaller")) guardedPhase("smaller", [&] { smaller(w); });
        if (phaseSelected("prepared")) guardedPhase("prepared", [&] { prepared(w); });
        if (phaseSelected("bigger")) guardedPhase("bigger", [&] { bigger(w); });
        if (phaseSelected("unchanged")) guardedPhase("unchanged", [&] { unchanged(w); });
        if (phaseSelected("meanwhile")) guardedPhase("meanwhile", [&] { meanwhile(w, scratch.path()); });
        if (phaseSelected("resolutions")) guardedPhase("resolutions", [&] { resolutions(w); });
        if (phaseSelected("misfit")) guardedPhase("misfit", [&] { misfit(w); });
        if (phaseSelected("hidden")) guardedPhase("hidden", [&] { hidden(w); });
        if (phaseSelected("overBus")) guardedPhase("overBus", [&] { overBus(w); });
        if (phaseSelected("postProcessing")) guardedPhase("postProcessing", [&] { postProcessing(w); });
        if (phaseSelected("preset")) guardedPhase("preset", [&] { preset(scratch.path()); });
        if (phaseSelected("presetOverBus")) guardedPhase("presetOverBus", presetOverBus);
        if (phaseSelected("saved")) guardedPhase("saved", [&] { saved(w, scratch.path()); });
        // Last: it leaves another item on disk.
        if (phaseSelected("thrownAway")) guardedPhase("thrownAway", [&] { thrownAway(w); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in texture_change_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
