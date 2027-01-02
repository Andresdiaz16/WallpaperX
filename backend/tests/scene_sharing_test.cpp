// SPDX-License-Identifier: GPL-3.0-or-later

// What the scenes of one daemon hold together (goals P4.762, P4.763 and P4.765): the memory of their canvases where the card has
// no room to bring them together, the pictures of a package two screens show, and what goes first when memory is short. What two
// scenes look like while they share is we_render_test's (sharedCanvases).
//
// In process, against the manager, whose rounds and renders this thread calls itself: the steady clock is moved instead of waited
// for. The card is short at vkCreateImage (other_app_rig.h) or at vkAllocateMemory.

#include "daemon/wallpaper_manager.h"
#include "support/test_image.h"
#include "tests/block_font.h"
#include "tests/client/scratch_dir.h"
#include "tests/other_app_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <ctime>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using wallpaperx::ClockRound;
using wallpaperx::WallpaperManager;
using wallpaperx::WallpaperProperties;

using namespace wallpaperx::testing::other_app;

// Seconds the steady clock is ahead.
std::atomic<int> g_clockAhead{0};
extern "C" int clock_gettime(clockid_t clock, struct timespec* at) noexcept {
    using Fn = int (*)(clockid_t, struct timespec*);
    static const Fn real = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "clock_gettime"));
    const int status = real(clock, at);
    if (status == 0 && clock == CLOCK_MONOTONIC) at->tv_sec += g_clockAhead.load(std::memory_order_relaxed);
    return status;
}

// What vkAllocateMemory answers an ask of more than kLarge, VK_SUCCESS for the driver's own answer; and those given and not freed. Nothing
// but scenes' canvases asks as much here but the allocator's own blocks, of 32 MiB at most.
constexpr VkDeviceSize kLarge = 16ull << 20, kAllocatorsOwn = 32ull << 20;
VkResult g_answerLarge = VK_SUCCESS;
int g_largeRefused = 0;
std::map<VkDeviceMemory, VkDeviceSize> g_large;
extern "C" VkResult vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory) {
    static const auto real = reinterpret_cast<PFN_vkAllocateMemory>(::dlsym(RTLD_NEXT, "vkAllocateMemory"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    if (info->allocationSize > kLarge && g_answerLarge != VK_SUCCESS) {
        ++g_largeRefused;
        return g_answerLarge;
    }
    const VkResult result = real(device, info, allocator, memory);
    if (result == VK_SUCCESS && info->allocationSize > kAllocatorsOwn) g_large[*memory] = info->allocationSize;
    return result;
}
extern "C" void vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* allocator) {
    static const auto real = reinterpret_cast<PFN_vkFreeMemory>(::dlsym(RTLD_NEXT, "vkFreeMemory"));
    g_large.erase(memory);
    if (real != nullptr) real(device, memory, allocator);
}

// What vkCreateDescriptorPool answers while not VK_SUCCESS: a fault, which vkAllocateMemory's caller would take for a shortage.
VkResult g_answerPools = VK_SUCCESS;
int g_poolsFailed = 0;
extern "C" VkResult vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorPool* pool) {
    static const auto real = reinterpret_cast<PFN_vkCreateDescriptorPool>(::dlsym(RTLD_NEXT, "vkCreateDescriptorPool"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_answerPools == VK_SUCCESS) return real(device, info, allocator, pool);
    ++g_poolsFailed;
    return g_answerPools;
}

// While set, no batch reads as done until it has been waited for.
bool g_gpuBehind = false;
std::vector<VkFence> g_waited;
extern "C" VkResult vkGetFenceStatus(VkDevice device, VkFence fence) {
    static const auto real = reinterpret_cast<PFN_vkGetFenceStatus>(::dlsym(RTLD_NEXT, "vkGetFenceStatus"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_gpuBehind && !std::ranges::contains(g_waited, fence)) return VK_NOT_READY;
    return real(device, fence);
}
extern "C" VkResult vkWaitForFences(VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout) {
    static const auto real = reinterpret_cast<PFN_vkWaitForFences>(::dlsym(RTLD_NEXT, "vkWaitForFences"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = real(device, count, fences, all, timeout);
    if (result == VK_SUCCESS && g_gpuBehind) g_waited.insert(g_waited.end(), fences, fences + count);
    return result;
}
extern "C" VkResult vkResetFences(VkDevice device, uint32_t count, const VkFence* fences) {
    static const auto real = reinterpret_cast<PFN_vkResetFences>(::dlsym(RTLD_NEXT, "vkResetFences"));
    if (real == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    std::erase_if(g_waited, [&](VkFence waited) { return std::find(fences, fences + count, waited) != fences + count; });
    return real(device, count, fences);
}

namespace {

struct Colour {
    int r, g, b;
    bool operator==(const Colour&) const = default;
};
constexpr Colour kBehind{26, 51, 77}, kWhite{255, 255, 255}, kBlue{0, 0, 255}, kRed{255, 0, 0}, kGreen{0, 255, 0}, kPink{255, 0, 200};

// Sizes nothing else has, by which an image is known.
constexpr Size kArt{37, 37}, kKept{61, 41}, kOther{63, 43}, kRing{98, 56};
constexpr Size kWide{1280, 640}, kSmall{100, 50};

struct Items {
    explicit Items(const fs::path& root) : library(root / "library"), root(root) {
        ok = library.addAsset("shaders/genericimage2.vert", we_item::kVertex) && library.addAsset("shaders/genericimage2.frag", we_item::kPlain);
        we_item::Files files = {{"shaders/clock.vert", we_item::kVertex},
                                {"shaders/clock.frag", we_item::kClock},
                                {"shaders/effects/pass.vert", we_item::kVertex},
                                {"shaders/effects/pass.frag", we_item::kPlain},
                                {"fonts/block.ttf", blockFont()},
                                {"materials/effects/pass.json", R"({"passes": [{"shader": "effects/pass"}]})"},
                                {"effects/pass/effect.json", R"({"passes": [{"material": "materials/effects/pass.json"}]})"}};
        we_item::addLayerKind(files, "clock", R"("shader": "clock", "blending": "normal")");
        // A moving layer under an effect, wider than the screen: its canvases are as large as it is on a screen of kWide.
        for (const auto& [id, size] : {std::pair{"200", "4800 2400"}, {"201", "3200 1600"}}) {
            ok = ok && library.addItem(id, R"({"type": "scene", "file": "scene.json", "title": "Wide"})", files,
                                       we_item::sceneJson(std::format(R"({{"id": 1, "image": "models/clock.json", "origin": "50 25 0", "size": "{}",
                                           "scale": "0.078125 0.078125 1", "effects": [{{"file": "effects/pass/effect.json"}}]}})", size)));
        }
        // Words of a setting under an effect, ten units a character from 30 on.
        ok = ok && library.addItem("202", R"({"type": "scene", "file": "scene.json", "title": "Words", "general": {"properties": {
                                       "words": {"type": "textinput", "text": "Words", "value": "A", "order": 1}}}})", files,
                                   we_item::sceneJson(R"({"id": 1, "text": {"user": "words", "value": "A"}, "font": "fonts/block.ttf", "origin": "30 25 0",
                                       "horizontalalign": "left", "pointsize": 2.4, "effects": [{"file": "effects/pass/effect.json"}]})"));
        ok = ok && we_item::addClockItem(library, "204") && writeArt(kBlue);
        for (const auto& [name, size, colour] : {std::tuple{"kept", kKept, kGreen}, {"red", Size{16, 16}, kRed}, {"green", Size{16, 16}, kGreen}}) {
            writeSolidPng(picture(name), size.width, size.height, {static_cast<unsigned char>(colour.r), static_cast<unsigned char>(colour.g), static_cast<unsigned char>(colour.b), 255});
        }
    }
    std::string item(const char* id) const { return library.item(id).string(); }
    std::string picture(const std::string& name) const { return (root / (name + ".png")).string(); }
    // The package's own picture of `colour` at the left, one the user may choose at the right, and a white square a setting shows between
    // them. A package already there is replaced by another file.
    bool writeArt(Colour colour) const {
        we_item::Files files = {{"shaders/plain.vert", we_item::kVertex},
                                {"shaders/plain.frag", we_item::kPlain},
                                {"materials/art.tex", we_item::texture({std::uint8_t(colour.r), std::uint8_t(colour.g), std::uint8_t(colour.b), 255}, kArt.width)},
                                {"materials/white.tex", we_item::texture({255, 255, 255, 255})}};
        we_item::addLayerKind(files, "art", R"("shader": "plain", "blending": "normal", "textures": ["art"])");
        we_item::addLayerKind(files, "white", R"("shader": "plain", "blending": "normal", "textures": ["white"])");
        we_item::addLayerKind(files, "card", R"("shader": "plain", "blending": "normal", "textures": ["white"], "usertextures": ["card"])");
        const we_item::Library beside(root / "beside");
        std::error_code ec;
        fs::create_directories(library.item("203"), ec);
        const bool written = beside.addItem("203", R"({"type": "scene", "file": "scene.json", "title": "Art", "general": {"properties": {
                                                "card": {"type": "scenetexture", "text": "Card", "value": "", "order": 1},
                                                "extra": {"type": "bool", "text": "Extra", "value": false, "order": 2}}}})", files,
                                            we_item::sceneJson(R"({"id": 1, "image": "models/art.json", "origin": "25 25 0", "size": "30 30"},
                                                {"id": 2, "image": "models/card.json", "origin": "75 25 0", "size": "30 30"},
                                                {"id": 3, "image": "models/white.json", "origin": "50 25 0", "size": "10 10", "visible": {"user": "extra", "value": false}})"));
        for (const char* file : {"scene.pkg", "project.json"}) fs::rename(beside.item("203") / file, library.item("203") / file, ec);
        return written && !ec;
    }

    we_item::Library library;
    fs::path root;
    bool ok = false;
};

// A manager nobody else calls.
class Stage {
public:
    Stage() : manager(settings()) {
        soundGoesOn(manager);
        g_answerLarge = VK_SUCCESS;
        g_gpuBehind = false;
        g_waited.clear();
    }
    ~Stage() {
        g_answerLarge = g_answerPools = VK_SUCCESS;
        g_gpuBehind = false;
        gate(nullptr);
    }
    static WallpaperManager::Config settings() {
        WallpaperManager::Config c = config();
        c.unwatchedAfter = c.idleSessionRelease = c.pausedSessionRelease = c.stillKeptFor = 24h;
        return c;
    }
    bool show(int monitor, Size size, const char* type, const std::string& path, const WallpaperProperties& properties = {}) {
        const std::string name = "DP-" + std::to_string(monitor + 1);
        std::vector<int> redraw = nameScreen(manager, monitor, name);
        manager.setOutputSize(name, size.width, size.height, redraw);
        manager.requestWallpaper(type, path, monitor);
        if (!properties.empty()) manager.setWallpaperProperties(monitor, properties);
        return draw(monitor);
    }
    bool change(int monitor, const WallpaperProperties& properties) { return manager.setWallpaperProperties(monitor, properties) && draw(monitor); }
    bool draw(int monitor) {
        const bool drawn = manager.renderPending(monitor).rendered;
        if (!drawn) std::fprintf(stderr, "  monitor %d was not drawn: %s\n", monitor, manager.snapshot().monitors[monitor].lastError.c_str());
        return drawn;
    }
    // One of the clock's, `later` after the last.
    ClockRound round(int later = 0) {
        g_clockAhead += later;
        ClockRound round = manager.advanceVideo(Clock::now());
        for (const ClockRound::Shown& picture : round.shown) ++shown[picture.monitorId];
        for (const int monitor : round.retry) manager.renderPending(monitor);
        return round;
    }
    std::optional<Colour> at(int monitor, uint32_t x, uint32_t y) {
        const wallpaperx::FrameExport exported = exportDelivered(manager, monitor);
        if (!exported.handle) return std::nullopt;
        Desk::Handed handed;
        Desk::read(*exported.handle, handed);
        if (exported.handle->frame.fd >= 0) ::close(exported.handle->frame.fd);
        if (exported.handle->acquireFd >= 0) ::close(exported.handle->acquireFd);
        const std::size_t place = (std::size_t(y) * exported.handle->frame.width + x) * 4;
        if (handed.bgra.size() <= place + 3) {
            unread = handed.unread;
            return std::nullopt;
        }
        return Colour{handed.bgra[place + 2], handed.bgra[place + 1], handed.bgra[place]};
    }
    bool shows(int monitor, uint32_t x, uint32_t y, Colour want) {
        const auto got = at(monitor, x, y);
        const auto close = [](int a, int b) { return std::abs(a - b) <= 4; };
        const bool same = got && close(got->r, want.r) && close(got->g, want.g) && close(got->b, want.b);
        if (!same) {
            std::fprintf(stderr, "  monitor %d at %u,%u: %s, not %d,%d,%d\n", monitor, x, y,
                         got ? std::format("{},{},{}", got->r, got->g, got->b).c_str() : ("unread " + unread).c_str(), want.r, want.g, want.b);
        }
        return same;
    }
    bool well(int monitor) {
        const auto status = manager.snapshot().monitors[monitor];
        return status.hasFrame && status.lastError.empty();
    }

    std::map<int, int> shown;
    std::string unread;
    WallpaperManager manager;
};

// Three scenes whose canvases lie in one block made for the widest, which then goes. Of the two left the wide one's are larger than what the
// allocator takes at a time, so bringing them into a block of their size asks the card.
constexpr int kWides = 0, kWords = 1, kWidest = 2;
bool leftInLargeBlock(Stage& s, const Items& items, const char* goals) {
    if (!s.show(kWidest, kWide, "scene", items.item("200")) || !s.show(kWides, kWide, "scene", items.item("201")) ||
        !s.show(kWords, kSmall, "scene", items.item("202"), {{"scene.words", std::string("A")}})) {
        notVerified(goals, "the scenes were not drawn");
        return false;
    }
    // Past the wait for word of a battery, and past any move there is.
    for (int i = 0; i < 10; ++i) s.round(1);
    const std::size_t before = g_large.size();
    if (before != 1) {
        harnessFailure("the three scenes' canvases lie in " + std::to_string(before) + " large blocks, not in one");
        return false;
    }
    return true;
}
VkDeviceSize large() {
    VkDeviceSize bytes = 0;
    for (const auto& [memory, size] : g_large) bytes += size;
    return bytes;
}

// GOAL (P4.762): where the card has no room for a block of the canvases' size, two scenes go on in the one they have and the tries grow
//       rarer, also while the words of one change every second; once there is room they come together.
// WHY-THIS-SHAPE: 200 s of a moved clock, a round a second. A try is a round of the clock in which the card refused; the words' own asks, made
//       as they are drawn, are not counted. With waits that double from ten seconds each scene tries five times at most, with even waits twenty.
// CONTROL: control_batch.sh 2027-01-01 (T90b), software driver, --phase noRoom, each alone, restored green. backend/daemon/wallpaper_manager_scenes.cpp:
//       advanceScenesLocked() moving whether due or not -> "FAIL: the tries to bring canvases together grow rarer ...".
//       backend/daemon/we_render/scene_sharing.cpp: take() not keeping the wait -> the same; putOffMove() waiting an hour and more -> "FAIL: the canvases
//       come together ..."; take() refusing where a block there is serves -> "FAIL: words that change every second ...". None was
//       looked for that stops the wide scene alone.
// COVERAGE-ASSERT: a try was refused and the large block was still there after the 200 s.
void noRoom(const Items& items) {
    const char* kGoals = "P4.762";
    Stage s;
    if (!leftInLargeBlock(s, items, kGoals)) return;
    const VkDeviceSize block = large();
    g_answerLarge = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!s.show(kWidest, kSmall, "static", items.picture("green"))) return check(false, "a still is drawn while the card is short");

    constexpr int kSeconds = 200;
    int tries = 0, wordsShown = 0;
    s.shown.clear();
    for (int second = 0; second < kSeconds; ++second) {
        const bool many = second % 2 == 0;
        const bool drawn = s.change(kWords, {{"scene.words", std::string(many ? "AAA" : "A")}});
        // What the words ask for themselves is not counted: a try to move is the clock's.
        g_largeRefused = 0;
        s.round();
        s.round(1);
        tries += g_largeRefused > 0;
        wordsShown += drawn && s.shows(kWords, 50, 25, many ? kWhite : kBehind);
    }
    std::printf("scene_sharing_test: noRoom: %d rounds with a try in %d s; the words right %d times, the wide scene drawn %d times\n", tries, kSeconds,
                wordsShown, s.shown[kWides]);
    if (tries == 0 || large() != block) return harnessFailure("nothing tried to bring the canvases together, so no refusal was met");
    check(s.shown[kWides] >= kSeconds && s.well(kWides), "a scene whose canvases find no room elsewhere goes on moving");
    check(wordsShown == kSeconds && s.well(kWords), "words that change every second are shown each time while there is no room");
    check(tries <= 10, "the tries to bring canvases together grow rarer, also while words change every second");

    g_answerLarge = VK_SUCCESS;
    int seconds = 0;
    for (; seconds < 660 && large() >= block; seconds += 5) s.round(5);
    for (int i = 0; i < 3; ++i) s.round(1);
    std::printf("scene_sharing_test: noRoom: %zu block(s) of %.1f MiB %d s after there was room, %.1f before\n", g_large.size(), double(large()) / (1 << 20), seconds,
                double(block) / (1 << 20));
    check(g_large.size() == 1 && large() < block, "the canvases come together in a block of their size once there is room");
    const int before = s.shown[kWides];
    s.round(1);
    check(s.shown[kWides] > before && s.well(kWides) && s.change(kWords, {{"scene.words", std::string("AAA")}}) && s.shows(kWords, 50, 25, kWhite),
          "both scenes go on once their canvases came together");
}

// GOAL (P4.765): a move of canvases that fails for another reason than memory stops no screen.
// WHY-THIS-SHAPE: the card's recorded health is read because a failure there keeps released videos and scenes from starting again, on every screen.
// CONTROL: control_batch.sh 2027-01-01 (T90b), software driver, --phase failedMove, each alone, restored green; backend/daemon/wallpaper_manager_scenes.cpp:
//       moveSceneCanvasesLocked() recording the fault -> "FAIL: canvases that could not be moved are no fault ..."; advanceScenesLocked()
//       calling moveCanvases() with nothing to catch it -> "FAIL: failedMove: unexpected exception ...".
void failedMove(const Items& items) {
    const char* kGoals = "P4.765 (a failed move of canvases)";
    Stage s;
    if (!leftInLargeBlock(s, items, kGoals)) return;
    if (!s.show(kWidest, kSmall, "static", items.picture("green"))) return harnessFailure("the still was not drawn");
    g_poolsFailed = 0;
    g_answerPools = VK_ERROR_UNKNOWN;
    s.shown.clear();
    for (int i = 0; i < 5; ++i) s.round(1);
    if (g_poolsFailed == 0) return harnessFailure("nothing tried to move the canvases, so no move failed");
    check(s.shown[kWides] >= 5 && s.well(kWides), "a scene whose canvases could not be moved goes on moving");
    check(s.manager.snapshot().health.gpu.status != wallpaperx::HealthStatus::Fail,
          "canvases that could not be moved are no fault of the card, which would keep other screens from starting again");
}

// GOAL (P4.763): two screens with one scene show each its own settings and chosen picture, the package's picture being held once and right for the
//       one left; a package replaced on disk shows its new picture beside a screen that still has the old.
// WHY-THIS-SHAPE: the package's picture has a size nothing else has, so its images are counted. The new package has the same names and sizes: only
//       which file it is tells the two apart.
// CONTROL: control_batch.sh 2027-01-01 (T90b), software driver, --phase twoScreens, each alone, restored green. backend/daemon/we_render/scene_renderer.cpp:
//       sharedName() without the package's identity -> "FAIL: a replaced package shows its new picture ...".
//       backend/daemon/we_render/scene_sharing.cpp: hold() not counting the holder -> "FAIL: a package's picture is kept for the screen left";
//       hold() finding none -> "FAIL: a package's picture is held once ...". backend/daemon/wallpaper_manager_scenes.cpp: buildSceneLocked()'s
//       caller taking scenes with other settings and pictures for the same -> "FAIL: the second of two screens ...".
void twoScreens(const Items& items) {
    const auto with = [&](const char* card, bool extra) {
        return WallpaperProperties{{"scene.card", items.picture(card)}, {"scene.extra", extra}};
    };
    Stage s;
    const std::string item = items.item("203");
    if (!s.show(0, kSmall, "scene", item, with("red", false)) || !s.show(1, kSmall, "scene", item, with("green", true))) {
        return check(false, "one scene is drawn on two screens with different settings");
    }
    for (int i = 0; i < 4; ++i) s.round(1);
    check(s.shows(0, 25, 25, kBlue) && s.shows(0, 75, 25, kRed) && s.shows(0, 50, 25, kBehind), "the first of two screens with one scene shows its own settings and picture");
    check(s.shows(1, 25, 25, kBlue) && s.shows(1, 75, 25, kGreen) && s.shows(1, 50, 25, kWhite), "the second of two screens with one scene shows its own settings and picture");
    check(imagesOf(kArt) == 1, "a package's picture is held once for two screens (" + std::to_string(imagesOf(kArt)) + ")");

    if (!s.show(0, kSmall, "static", items.picture("red"))) return check(false, "the first screen shows a still instead");
    for (int i = 0; i < 2; ++i) s.round(1);
    check(imagesOf(kArt) == 1, "a package's picture is kept for the screen left (" + std::to_string(imagesOf(kArt)) + ")");
    check(s.change(1, with("green", false)) && s.shows(1, 25, 25, kBlue) && s.shows(1, 75, 25, kGreen) && s.shows(1, 50, 25, kBehind),
          "the screen left goes on showing its pictures");

    if (!items.writeArt(kPink)) return harnessFailure("the package could not be replaced");
    if (!s.show(0, kSmall, "scene", item, with("red", true))) return check(false, "a scene whose package was replaced is drawn");
    for (int i = 0; i < 4; ++i) s.round(1);
    check(s.shows(0, 25, 25, kPink) && s.shows(0, 75, 25, kRed) && s.shows(0, 50, 25, kWhite), "a replaced package shows its new picture, not the one held of the old");
    check(s.shows(1, 25, 25, kBlue), "the screen with the old package goes on showing its picture");
    if (!items.writeArt(kBlue)) harnessFailure("the package could not be put back");
}

// The card refuses `refusals` images while a screen takes another size, with two images a ring put aside, a kept still and a hidden scene held.
struct Left {
    bool drawn = false;
    int ring = 0, kept = 0, scene = 0;
};
std::optional<Left> afterShortage(const Items& items, int refusals) {
    const char* kGoals = "P4.765";
    Stage s;
    if (!s.show(0, kRing, "static", items.picture("kept")) || !s.show(1, kSmall, "scene", items.item("203")) ||
        !s.show(2, kSmall, "static", items.picture("green")) || !s.show(3, kSmall, "scene", items.item("204"))) {
        notVerified(kGoals, "the wallpapers were not drawn");
        return std::nullopt;
    }
    s.manager.setOutputVisible("DP-2", false, "test");
    for (int i = 0; i < 4; ++i) s.round(1);
    for (const char* reader : {":1.50", ":1.51"}) {
        const wallpaperx::FrameExport exported = exportDelivered(s.manager, 0, reader);
        if (!exported.handle) continue;
        if (exported.handle->frame.fd >= 0) ::close(exported.handle->frame.fd);
        if (exported.handle->acquireFd >= 0) ::close(exported.handle->acquireFd);
    }
    const int five = imagesOf(kRing);
    // The moving scene's frames are not seen to be finished; the second reader goes, and is long gone.
    g_gpuBehind = true;
    s.manager.forgetHeldBuffers(":1.51");
    s.round(1);
    s.round(11);
    const Left before{true, imagesOf(kRing), imagesOf(kKept), imagesOf(kArt)};
    if (five != 5 || s.manager.snapshot().monitors[0].hasFrame == false || before.ring != 5 || before.kept != 1 || before.scene != 1) {
        harnessFailure(std::format("the shortage finds {} images of the ring, {} kept still, {} of the hidden scene, not 5, 1 and 1", before.ring, before.kept, before.scene));
        return std::nullopt;
    }
    std::atomic<int> left{refusals};
    gate([&](const VkImageCreateInfo&) { return left <= 0 || --left < 0; });
    Left after;
    std::vector<int> redraw;
    s.manager.setOutputSize("DP-3", kOther.width, kOther.height, redraw);
    after.drawn = s.draw(2) && imagesOf(kOther) == 3;
    gate(nullptr);
    after.ring = imagesOf(kRing), after.kept = imagesOf(kKept), after.scene = imagesOf(kArt);
    std::printf("scene_sharing_test: relief: after %d refusal(s) %s, with %d images of the ring, %d kept still, %d picture of the hidden scene\n", refusals,
                after.drawn ? "drawn" : "not drawn", after.ring, after.kept, after.scene);
    if (left > 0) {
        harnessFailure("not every refusal was met");
        return std::nullopt;
    }
    return after;
}

// GOAL (P4.765): where the card is short, the images a ring put aside go first, then a kept still, then a hidden scene, and nothing after the
//       step that was enough.
// WHY-THIS-SHAPE: one, two and three refusals in a row, so what is left says which step met each. The frames of a moving scene read as not
//       finished, or the clock would have freed the images put aside before there was a shortage. What scenes replaced is
//       video_wallpaper_test's sceneRetiredRelief.
// CONTROL: control_batch.sh 2027-01-01 (T90b), software driver, --phase relief, each alone, restored green. backend/daemon/wallpaper_manager.cpp
//       retryOnShortageLocked(): starting after the images put aside -> "FAIL: a first refusal is met ..."; not saying that they freed something
//       -> "FAIL: a kept still and a hidden scene stay ..."; not saying so of the stills -> "FAIL: a second refusal ..."; giving no scene back ->
//       "FAIL: a third refusal ...". renderer/vulkan/offscreen.cpp dropRetired() not waiting -> "FAIL: a first refusal is met ...".
// COVERAGE-ASSERT: what there is to give back is counted before the shortage, and every refusal is met.
void relief(const Items& items) {
    if (const auto one = afterShortage(items, 1)) {
        check(one->drawn && one->ring == 3, "a first refusal is met by the images a ring put aside");
        check(one->kept == 1 && one->scene == 1, "a kept still and a hidden scene stay where the images a ring put aside were enough");
    }
    if (const auto two = afterShortage(items, 2)) {
        check(two->drawn && two->ring == 3 && two->kept == 0 && two->scene == 1, "a second refusal costs the kept still, and the hidden scene stays");
    }
    if (const auto three = afterShortage(items, 3)) check(three->drawn && three->scene == 0, "a third refusal costs the hidden scene, and the screen is drawn");
}

}  // namespace

int main() {
    g_testName = "scene_sharing_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("scene-sharing");
    const ScratchStateHome stateHome;
    const Items items(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !items.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else {
        if (phaseSelected("noRoom")) guardedPhase("noRoom", [&] { noRoom(items); });
        if (phaseSelected("failedMove")) guardedPhase("failedMove", [&] { failedMove(items); });
        if (phaseSelected("twoScreens")) guardedPhase("twoScreens", [&] { twoScreens(items); });
        if (phaseSelected("relief")) guardedPhase("relief", [&] { relief(items); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in scene_sharing_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
