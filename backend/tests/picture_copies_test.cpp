// SPDX-License-Identifier: GPL-3.0-or-later

// Scenes drawn from the compressed copies of their pictures (goals P4.449 to P4.453): the copies themselves, a scene on
// screen taking and leaving them, and one that cannot have them.
//
// In process, as texture_change_test: the manager, its worker and its preparer. What a scene is drawn from is the format
// of the one image of its picture's size. Reads of files are answered here: they are held where the test says, and "the
// computer is short of descriptors", or "the file cannot be read", is the answer to one read, never a real shortage.

#include "daemon/http_server.h"
#include "daemon/render_worker.h"
#include "daemon/wallpaper_manager.h"
#include "daemon/we_compat/picture_copy.h"
#include "daemon/we_compat/texture.h"
#include "daemon/we_compat/texture_plan.h"
#include "support/gpu_readback.h"
#include "tests/client/http_probe.h"
#include "tests/client/scratch_dir.h"
#include "tests/name_watcher.h"
#include "tests/other_app_rig.h"
#include "tests/scene_rig.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"
#include "tests/we_item_fixture.h"

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace wallpaperx::testing;
using namespace wallpaperx::testing::other_app;
namespace we = wallpaperx::we;
using wallpaperx::AllocatedBuffer;
using wallpaperx::AllocatedImage;
using wallpaperx::Device;
using wallpaperx::HostAccess;
using wallpaperx::MonitorStatus;
using wallpaperx::WallpaperManager;

// While set, the threads this thread starts are refused, as by a system that has no more to give.
thread_local bool t_noThreads = false;
thread_local int t_threadsRefused = 0;

extern "C" int pthread_create(pthread_t* thread, const pthread_attr_t* attributes, void* (*start)(void*), void* argument) noexcept {
    static const auto real = reinterpret_cast<decltype(&pthread_create)>(::dlsym(RTLD_NEXT, "pthread_create"));
    if (t_noThreads) return ++t_threadsRefused, EAGAIN;
    return real(thread, attributes, start, argument);
}

// What the test answers a read of a file.
namespace reads {

constexpr int kPass = 0, kHold = -1;  // else the error it fails with
using Rule = std::function<int(const std::string& file, off_t offset)>;

std::mutex g_mutex;
std::condition_variable g_changed;
Rule g_rule;              // under g_mutex
int g_held = 0;           // now, under g_mutex
std::atomic<int> g_failed{0};

void rule(Rule next) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_rule = std::move(next);
    g_changed.notify_all();
}
bool held() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_held > 0;
}
// Ends its rule however the phase ends, or a held render thread would never join.
struct Ruled {
    explicit Ruled(Rule next) { rule(std::move(next)); }
    ~Ruled() { rule({}); }
};
bool isCopy(const std::string& file) { return file.ends_with(".bc7"); }
Rule copiesFail(int error) {
    return [error](const std::string& file, off_t) { return isCopy(file) ? error : kPass; };
}

}  // namespace reads

extern "C" ssize_t pread(int fd, void* buffer, size_t count, off_t offset) {
    static const auto real = reinterpret_cast<ssize_t (*)(int, void*, size_t, off_t)>(::dlsym(RTLD_NEXT, "pread"));
    char link[64], target[4096] = {};
    std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const std::string file = ::readlink(link, target, sizeof target - 1) > 0 ? target : "";
    {
        std::unique_lock<std::mutex> lock(reads::g_mutex);
        const auto answer = [&] { return reads::g_rule ? reads::g_rule(file, offset) : reads::kPass; };
        if (answer() == reads::kHold) {
            ++reads::g_held;
            reads::g_changed.wait(lock, [&] { return answer() != reads::kHold; });
            --reads::g_held;
        }
        if (const int error = answer(); error != reads::kPass) {
            reads::g_failed.fetch_add(1);
            errno = error;
            return -1;
        }
    }
    return real(fd, buffer, count, offset);
}

namespace {

constexpr Size kPicture{300, 300};
constexpr int kGreen = 150, kBlue = 60;

struct Level {
    uint32_t width, height;
    std::string rgba;
};
// A .tex of raw R, G, B, A levels, or of BC1 blocks (spec_tex.md).
std::string tex(const std::vector<std::vector<Level>>& images, bool bc1 = false) {
    const auto tag = [](std::string& out, const char* text) {
        out += text;
        out += '\0';
    };
    const Level& top = images.front().front();
    std::string out;
    tag(out, "TEXV0005");
    tag(out, "TEXI0001");
    for (const uint32_t v : {bc1 ? 7u : 0u, 3u, top.width, top.height, top.width, top.height, 0xffffffffu}) we_item::u32(out, v);
    tag(out, "TEXB0003");
    we_item::u32(out, uint32_t(images.size()));
    we_item::u32(out, uint32_t(-1));
    for (const auto& levels : images) {
        we_item::u32(out, uint32_t(levels.size()));
        for (const Level& level : levels) {
            for (const uint32_t v : {level.width, level.height, 0u, uint32_t(level.rgba.size()), uint32_t(level.rgba.size())}) we_item::u32(out, v);
            out += level.rgba;
        }
    }
    return out;
}
// Red from the clock, the rest from the picture: one pixel tells both.
constexpr const char* kClockOverPicture = R"(
uniform sampler2D g_Texture0;
uniform float g_Time;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(g_Time * 0.1, texSample2D(g_Texture0, v_TexCoord).gb, 1.0);
}
)";
constexpr const char* kProject = R"({"type": "scene", "file": "scene.json", "title": "Pictures", "general": {"properties": {
    "extra": {"type": "bool", "text": "Extra", "value": false, "order": 1}}}})";

// Moving scenes of one picture: A's four bytes a pixel, the two others' compressed by their author.
struct Scenes {
    explicit Scenes(const fs::path& root) : library(root / "library") {
        std::string pixels;
        for (uint32_t i = 0; i < kPicture.width * kPicture.height; ++i) pixels += {char(9), char(kGreen), char(kBlue), char(255)};
        const std::string compressed = tex({{{64, 64, std::string(16 * 16 * 8, '\xff')}}}, true);
        picture = tex({{{kPicture.width, kPicture.height, pixels}}});
        ok = library.addAsset("shaders/unused.frag", we_item::kPlain) && write("401", picture) && write("402", compressed) && write("403", compressed);
    }
    bool write(const std::string& id, const std::string& texture) const {
        we_item::Files files = {{"shaders/over.vert", we_item::kVertex}, {"shaders/over.frag", kClockOverPicture}, {"materials/picture.tex", texture}};
        we_item::addLayerKind(files, "over", R"("shader": "over", "blending": "normal", "textures": ["picture"])");
        return library.addItem(id, kProject, files, we_item::sceneJson(R"({"id": 1, "image": "models/over.json", "origin": "50 25 0", "size": "100 50"})"));
    }
    std::string a() const { return library.item("401").string(); }
    std::string other(bool second) const { return library.item(second ? "403" : "402").string(); }

    we_item::Library library;
    std::string picture;
    bool ok = false;
};

const char* kScreens[] = {"COP-0", "COP-1", "COP-2"};

std::unique_ptr<Desk> desk(const fs::path& dir) {
    WallpaperManager::Config c = config();
    c.pictureCacheDir = dir / "pictures";
    c.shaderCacheDir = dir / "shaders";
    auto d = std::make_unique<Desk>(std::move(c));
    for (int i = 0; i < 3; ++i) d->screen(i, kScreens[i], kSizes[i]);
    return d;
}
int plain() { return imagesOf(kPicture, VK_FORMAT_R8G8B8A8_UNORM); }
int compressed() { return imagesOf(kPicture, VK_FORMAT_BC7_UNORM_BLOCK); }
bool becomes(int plainPictures, int copies) {
    const bool so = waitFor(20s, [&] { return plain() == plainPictures && compressed() == copies; });
    if (!so) std::fprintf(stderr, "  %d plain and %d compressed pictures held, not %d and %d\n", plain(), compressed(), plainPictures, copies);
    return so;
}
std::set<std::string> namesIn(const fs::path& folder) {
    std::set<std::string> out;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(folder, ec)) out.insert(entry.path().filename());
    return out;
}
// The finished folder in `pictures` that has a copy in it, or empty; one of an item with nothing to compress has none.
fs::path finishedIn(const fs::path& pictures) {
    for (const std::string& name : namesIn(pictures)) {
        if (name.find('.') == std::string::npos && std::ranges::any_of(namesIn(pictures / name), reads::isCopy)) return pictures / name;
    }
    return {};
}

void set(Desk& d, int monitor, const std::string& scene, const wallpaperx::WallpaperProperties& properties = {}) {
    d.manager.requestWallpaper("scene", scene, monitor, properties);
    d.worker.post(monitor);
}
void compress(Desk& d, const char* action) {
    d.manager.setPictureCompression(action);
    d.worker.wake();
}
MonitorStatus statusOf(const Desk& d, int monitor) {
    const auto monitors = d.manager.snapshot().monitors;
    const auto it = monitors.find(monitor);
    return it == monitors.end() ? MonitorStatus{} : it->second;
}
std::string noteOf(const Desk& d, int monitor) {
    const MonitorStatus status = statusOf(d, monitor);
    return status.scene ? status.scene->picturesNotCompressed : std::string("(no scene)");
}
bool noted(const Desk& d, std::initializer_list<int> monitors, bool yes) {
    const bool so = waitFor(20s, [&] { return std::ranges::all_of(monitors, [&](int m) { return noteOf(d, m).empty() != yes && noteOf(d, m) != "(no scene)"; }); });
    if (!so) for (const int m : monitors) std::fprintf(stderr, "  monitor %d's note: %s\n", m, noteOf(d, m).c_str());
    return so;
}
// Whether each has its picture, no error, and goes on being drawn.
bool goOn(Desk& d, std::initializer_list<int> monitors, std::size_t several = 5) {
    bool all = true;
    for (const int m : monitors) {
        const bool moved = d.moves(m, several);
        const MonitorStatus status = statusOf(d, m);
        if (moved && status.hasFrame && status.lastError.empty()) continue;
        std::fprintf(stderr, "  monitor %d: %s\n", m, status.lastError.empty() ? "no error" : status.lastError.c_str());
        all = false;
    }
    return all;
}
// A scene of no picture to compress takes another's place on screen 2: that one's memory is given back.
bool giveBack(Desk& d, const Scenes& w) {
    static bool second = false;
    second = !second;
    const std::size_t before = d.pictures(2);
    set(d, 2, w.other(second));
    if (waitFor(20s, [&] { return d.pictures(2) > before + 3; }) && d.settle()) return true;
    harnessFailure("screen 2 drew nothing after its wallpaper was changed");
    return false;
}
std::optional<scene_rig::Pixel> centre(Desk& d, int monitor) {
    static int client = 200;
    const std::string name = ":1." + std::to_string(++client);
    const auto seen = d.hand(monitor, name.c_str(), true).centre;
    d.manager.forgetHeldBuffers(name);
    return seen;
}

// ---- the copies -----------------------------------------------------------------------------------------------

// Smooth, and different in every image and level.
std::vector<Level> chain(uint32_t width, uint32_t height, int image, std::size_t levels) {
    std::vector<Level> out;
    for (int l = 0; out.size() < levels; ++l) {
        Level level{width, height, {}};
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const uint32_t across = x * 48 / width, down = y * 40 / height;
                level.rgba += {char(40 + 20 * l + across), char(200 - 30 * l - down), char(60 * image + across / 2 + down / 2), char(255 - 20 * l - down / 2)};
            }
        }
        out.push_back(std::move(level));
        width = std::max(width / 2, 1u);
        height = std::max(height / 2, 1u);
    }
    return out;
}
uint64_t blockBytes(uint32_t width, uint32_t height) { return uint64_t((width + 3) / 4) * ((height + 3) / 4) * 16; }

// BC7 blocks as the card samples them, in R, G, B, A.
std::vector<unsigned char> onCard(Device& device, const std::vector<uint8_t>& blocks, uint32_t width, uint32_t height) {
    const auto image = [&](VkFormat format) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {width, height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        return device.memory().createImage(info, "test-decoded");
    };
    struct Held {
        Device& device;
        AllocatedBuffer staging;
        AllocatedImage from, to;
        ~Held() {
            device.memory().destroyBuffer(staging);
            device.memory().destroyImage(from);
            device.memory().destroyImage(to);
        }
    } held{device, device.memory().createBuffer(blocks.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, HostAccess::Write, "test-blocks"),
           image(VK_FORMAT_BC7_UNORM_BLOCK), image(VK_FORMAT_R8G8B8A8_UNORM)};
    std::memcpy(held.staging.mapped, blocks.data(), blocks.size());
    device.memory().flushForHostWrite(held.staging);
    device.immediateSubmit([&](VkCommandBuffer cmd) {
        const auto barrier = [&](VkImage of, VkImageLayout from, VkImageLayout to, VkAccessFlags before, VkAccessFlags after) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = before;
            b.dstAccessMask = after;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = of;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        constexpr auto kTo = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kFrom = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier(held.from.image, VK_IMAGE_LAYOUT_UNDEFINED, kTo, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        barrier(held.to.image, VK_IMAGE_LAYOUT_UNDEFINED, kTo, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {width, height, 1};
        vkCmdCopyBufferToImage(cmd, held.staging.buffer, held.from.image, kTo, 1, &copy);
        barrier(held.from.image, kTo, kFrom, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = copy.imageSubresource;
        blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(width), int32_t(height), 1};
        vkCmdBlitImage(cmd, held.from.image, kFrom, held.to.image, kTo, 1, &blit, VK_FILTER_NEAREST);
        barrier(held.to.image, kTo, kFrom, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    });
    return readbackImage(device, held.to.image, width, height);
}

// GOAL (P4.449): a copy has its picture's levels, each at its size with partial blocks counted whole, and the card samples
//       it close to the picture; only flat pictures of four bytes a pixel get one; a file that does not fit is not used.
// WHY-THIS-SHAPE: decoded by the card, not by a decoder of ours, as the card is what draws it. Two images of six levels,
//       all different and of odd sizes: one square level would hide a level, a row or a partial block taken for another.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase codec, backend/daemon/we_compat/picture_copy.cpp:
//       rows read a pixel short (c_stride), level 0 compressed for every level (c_level) -> "FAIL: every level of a copy is
//       close ..."; a block too many a level (c_size) -> "... has every level at its size ..."; volumes (c_volume) or every
//       format (c_format) taken -> "FAIL: only flat pictures ..."; the length (c_length) or the header (c_header) not
//       looked at -> "FAIL: a copy of another length ...", "FAIL: a copy whose header ...".
// COVERAGE-ASSERT: the levels compared are counted; fewer than twelve is a harness fault.
void codec(const fs::path& dir) {
    // Two images, sizes that are no multiple of a block's, down to one pixel.
    constexpr std::size_t kLevels = 6;
    const auto file = we::TextureFile::parse(tex({chain(301, 187, 0, kLevels), chain(301, 187, 1, kLevels)}));
    if (!file) return harnessFailure("the picture is not read: " + file.error());
    const we::Texture& original = file->texture();
    const auto encoded = we::encodePictureCopy(*file, 2, [] {});
    if (!encoded) return check(false, "a picture is compressed: " + encoded.error());
    const fs::path path = dir / "copy.bc7";
    if (!we_item::writeFile(path, *encoded)) return harnessFailure("the copy could not be written");
    const auto copy = we::PictureCopy::open(path, original);
    if (!copy) return check(false, "a copy fits the picture it was made of");

    Device device{true};
    if (!device.textureCompressionBC()) return notVerified("P4.449", "this device samples no BC7");
    bool sized = true;
    int compared = 0, worst = 0;
    double meanWorst = 0;
    for (std::size_t i = 0; i < original.images.size(); ++i) {
        for (std::size_t l = 0; l < original.images[i].levels.size(); ++l) {
            const auto [width, height] = std::pair(original.images[i].levels[l].width, original.images[i].levels[l].height);
            const auto blocks = copy->level(original, i, l);
            const auto pixels = file->decode(i, l);
            if (!blocks || !pixels) return check(false, "every level of a copy can be read");
            if (blocks->size() != blockBytes(width, height)) {
                sized = false;
                continue;
            }
            const std::vector<unsigned char> shown = onCard(device, *blocks, width, height);
            long sum = 0;
            for (std::size_t at = 0; at < shown.size(); ++at) {
                const int off = std::abs(int(shown[at]) - int((*pixels)[at]));
                worst = std::max(worst, off);
                sum += off;
            }
            meanWorst = std::max(meanWorst, double(sum) / double(shown.size()));
            ++compared;
        }
    }
    std::printf("  worst difference %d, worst level's mean %.2f, of 255\n", worst, meanWorst);
    check(sized, "a copy has every level at its size, partial blocks counted whole");
    if (sized && compared != 2 * int(kLevels)) return harnessFailure("not every level was compared");
    check(!sized || (worst <= 12 && meanWorst <= 3), "every level of a copy is close to its picture's");

    we::Texture flat, blocks, two, volume;
    blocks.format = we::TextureFormat::Bc1;
    two.format = we::TextureFormat::Rg8;
    volume.flags = 0x40;
    check(we::compressible(flat) && !we::compressible(blocks) && !we::compressible(two) && !we::compressible(volume),
          "only flat pictures of four bytes a pixel get a copy");

    const auto opens = [&](const std::string& bytes) {
        const fs::path other = dir / "other.bc7";
        if (!we_item::writeFile(other, bytes)) harnessFailure("a copy could not be written");
        return we::PictureCopy::open(other, original).has_value();
    };
    if (!opens(*encoded)) return harnessFailure("the copy written again does not open");
    check(!opens(encoded->substr(0, encoded->size() - 16)) && !opens(*encoded + std::string(16, '\0')), "a copy of another length than its picture's is not used");
    // The other image's first level is 187 x 301 in the header: as many blocks, laid out otherwise.
    std::string turned = *encoded;
    std::swap_ranges(turned.begin() + 16, turned.begin() + 20, turned.begin() + 20);
    std::string magic = *encoded;
    magic[7] = '2';
    check(!opens(turned) && !opens(magic), "a copy whose header is not of its picture is not used");
}

// GOAL (P4.449): the plan counts a copied picture at the bytes of its blocks, and halves it only by dropping a top level
//       below which another is stored.
// CONTROL: control_batch.sh, T52b, each restored green, --phase plan, backend/daemon/we_compat/texture_plan.cpp: counted at
//       four bytes a pixel (p_size) -> "FAIL: copies count at ..."; halved with one level stored (p_halve) -> "FAIL: a copy
//       is halved only ...".
void plan() {
    const auto single = we::TextureFile::parse(tex({chain(64, 64, 0, 1)}));
    const auto two = we::TextureFile::parse(tex({chain(64, 64, 0, 2)}));
    if (!single || !two) return harnessFailure("the pictures are not read");
    const we::Texture* const textures[] = {&single->texture(), &two->texture()};
    const we::BudgetPlan whole = we::planBudget(textures, true, UINT64_MAX, {true, true});
    check(whole.bytes == 4096 + 4096 + 1024, "copies count at their compressed size in the plan");
    const we::BudgetPlan least = we::planBudget(textures, true, 0, {true, true});
    check(!least.shapes[0].halved && least.shapes[1].halved && least.shapes[1].images[0].firstLevel == 1 && least.bytes == 4096 + 1024,
          "a copy is halved only by dropping its top level, where a lower one is stored");
}

// ---- a scene on screen ----------------------------------------------------------------------------------------

// GOAL (P4.450): a scene shown before its copies are ready is built again with them while shown: its screens keep their
//       picture meanwhile, the old pictures are there until the new are, its clock goes on, and every screen of it goes on
//       after; switching off brings the originals back the same way. (P4.449) The shaders asked for are the same.
// WHY-THIS-SHAPE: the build is held at its first read, so "meanwhile" is looked at and not hoped for; watching from outside
//       would mostly miss a build of 20 ms. The clock has two seconds behind it before, which a scene begun again has not.
//       Not asserted: new pictures during the build. There are none, as a screen a pass is owed to is not drawn by the clock.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase shown, in backend/daemon/wallpaper_manager_scenes.cpp:
//       no pass asked for copies (s_never) -> "FAIL: copies are taken while the scene is shown"; none asked for the originals
//       (s_off) -> "FAIL: the originals are back once switched off while ..."; the old scene given back before the build
//       (s_early) -> "...: every screen has its picture while ..." and "...: the old pictures are there until ..."; the
//       second screen's picture not carried over nor a pass asked for it (s_screens) -> "...: every screen goes on after"; the clock not carried over, at all
//       (s_clock) or to a scene without copies (s_clockoff) -> "...: the scene's clock goes on". backend/daemon/we_compat/picture_copy.cpp compressing no green (s_pixels)
//       -> "...: the picture is drawn as it was". backend/daemon/we_render/scene_renderer.cpp telling the shaders of BC3
//       (s_key) -> "FAIL: a scene drawn from copies asks for the shaders it had". 2027-01-01 (T90d), software driver:
//       no scene ever shared -> "FAIL (harness): two screens do not share one scene ...".
void shown(const Scenes& w, const fs::path& dir) {
    const auto d = desk(dir);
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    if (!drawn(*d, {0, 1}, "P4.450")) return;
    if (!becomes(1, 0) || scenesHeld() != 1) return harnessFailure("two screens do not share one scene of a plain picture to begin with");
    // Over two seconds of the scene's clock, which a scene begun again would not have behind it at once.
    if (!waitFor(20s, [&] { const auto seen = centre(*d, 0); return seen && seen->r >= 60; })) return notVerified("P4.450", "the scene's clock could not be read");
    const std::set<std::string> programs = namesIn(dir / "shaders");

    // Has the scene built again by `change`, held at its first read of `heldAt`; whether it was begun.
    const auto swap = [&](const std::string& what, bool toCopies, const std::function<void()>& change) {
        const auto before = centre(*d, 0);
        std::atomic<bool> oldThere{false};
        gate([&](const VkImageCreateInfo& info) {
            if (info.extent.width == kPicture.width && (info.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) && (info.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
                oldThere = (toCopies ? plain() : compressed()) == 1;
            }
            return true;
        });
        struct Ungate { ~Ungate() { gate({}); } } ungate;
        const reads::Ruled hold([&](const std::string& file, off_t) {
            return (toCopies ? reads::isCopy(file) : file == w.a() + "/scene.pkg") ? reads::kHold : reads::kPass;
        });
        change();
        if (!waitFor(30s, reads::held)) return check(false, what + " while the scene is shown"), false;
        bool seen = true;
        for (const int m : {0, 1}) {
            const auto pixel = centre(*d, m);
            const MonitorStatus status = statusOf(*d, m);
            seen = seen && pixel && std::abs(pixel->g - kGreen) <= 2 && status.hasFrame && status.lastError.empty();
        }
        check(seen && (toCopies ? plain() : compressed()) == 1, what + ": every screen has its picture while the new scene is built");
        reads::rule({});
        if (!becomes(toCopies ? 0 : 1, toCopies ? 1 : 0)) return check(false, what + " while the scene is shown"), false;
        check(oldThere, what + ": the old pictures are there until the new are");
        check(goOn(*d, {0, 1}), what + ": every screen goes on after");
        const auto after = centre(*d, 0);
        check(before && after && after->r >= before->r, what + ": the scene's clock goes on");
        check(after && std::abs(after->g - kGreen) <= 2 && std::abs(after->b - kBlue) <= 2, what + ": the picture is drawn as it was");
        if (before && after) std::printf("  red %d, then %d; green %d, blue %d\n", before->r, after->r, after->g, after->b);
        return true;
    };
    if (!swap("copies are taken", true, [&] { d->manager.startPreparing(); })) return;
    const std::set<std::string> after = namesIn(dir / "shaders");
    check(!programs.empty() && after == programs, "a scene drawn from copies asks for the shaders it had");
    if (!swap("the originals are back once switched off", false, [&] { compress(*d, "off"); })) return;
}

// ---- a scene that cannot have them ----------------------------------------------------------------------------

// GOAL (P4.451): a scene shown that is short of what reading its copies takes keeps its originals, every screen of it says
//       so, what was given back before it failed brings no new try, what is given back after does, and the note then goes.
// WHY-THIS-SHAPE: the build is held while another scene is given back, and only then falls short: a count taken as the
//       build began would have it tried again. Reads work again from the failure on, so any try made would succeed and show.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase swapShort, in backend/daemon/wallpaper_manager_scenes.cpp: the
//       note left empty (w_say) -> "FAIL: every screen of a scene that cannot take its copies says so"; recorded at
//       the count as the build began (w_before) -> "FAIL: a shortage is not tried again ..."; never tried again (w_never) ->
//       "FAIL: a scene short of its copies takes them ..."; the failure carried into the new scene (w_note) -> "FAIL: the
//       note goes from every screen ...". 2027-01-01 (T90d), software driver: no scene ever shared -> "FAIL (harness): two
//       screens do not share one scene ...".
void swapShort(const Scenes& w, const fs::path& dir) {
    const auto d = desk(dir);
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    set(*d, 2, w.other(true));
    if (!drawn(*d, {0, 1, 2}, "P4.451") || !becomes(1, 0)) return;
    if (scenesHeld() != 2) return harnessFailure("two screens do not share one scene, beside the third's");
    {
        // Short only once something was given back meanwhile.
        const reads::Ruled hold([&](const std::string& file, off_t) { return reads::isCopy(file) ? reads::kHold : reads::kPass; });
        d->manager.startPreparing();
        if (!waitFor(30s, reads::held)) return check(false, "a scene shown asks for its copies");
        // Not giveBack(): screen 2's next scene is drawn only after the build, its last one given back meanwhile.
        set(*d, 2, w.other(false));
        if (!waitFor(20s, [&] { return imagesOf({64, 64}) == 0; })) return harnessFailure("screen 2's scene was not given back during the build");
        // Short until the failure is told of: a try made at once after it would have the copies.
        reads::rule([&](const std::string& file, off_t) { return reads::isCopy(file) && noteOf(*d, 0).empty() ? EMFILE : reads::kPass; });
        if (!waitFor(20s, [] { return reads::g_failed > 0; }) || !goOn(*d, {0, 1, 2}, 20)) return check(false, "the screens go on after a build that fell short");
        check(plain() == 1 && compressed() == 0, "a shortage is not tried again for what was given back before it");
        if (plain() != 1) return;
        check(noted(*d, {0, 1}, true), "every screen of a scene that cannot take its copies says so");
        std::printf("  %s\n", noteOf(*d, 1).c_str());
    }
    if (!giveBack(*d, w)) return;
    check(becomes(0, 1) && goOn(*d, {0, 1}), "a scene short of its copies takes them once something is given back");
    check(noted(*d, {0, 1}, false), "the note goes from every screen once the copies are taken");
}

// GOAL (P4.451): a scene first built short of what reading its copies takes is drawn from its originals, with the note,
//       and takes the copies once something is given back; a screen leaving a scene others still show gives nothing back.
// WHY-THIS-SHAPE: for the last, only the first build is short: were each one, a second try would fail too and look as none.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase firstShort, in backend/daemon/wallpaper_manager_scenes.cpp:
//       the shortage passed on as the scene's failure (f_throw) -> "FAIL: a scene whose copies cannot be read for now is
//       drawn"; not recorded (f_note) -> "FAIL: a scene first built short of its copies ..."; never tried again (w_never) ->
//       "FAIL: a scene first built short of them takes ..."; the leaving counted (f_leave) -> "FAIL: leaving a scene ...".
//       2027-01-01 (T90d), software driver: no scene ever shared -> "FAIL (harness): two screens do not share one scene ...";
//       scenes with other values shared -> "FAIL: a screen given other values gets a scene of its own".
void firstShort(const Scenes& w, const fs::path& dir) {
    const auto d = desk(dir);
    d->manager.startPreparing();
    d->manager.prepareScenes({w.a()}, false);
    set(*d, 2, w.other(true));
    if (!drawn(*d, {2}, "P4.451")) return;
    if (!waitFor(30s, [&] { return !finishedIn(dir / "pictures").empty(); })) return harnessFailure("no copies were made");
    {
        const reads::Ruled rule(reads::copiesFail(EMFILE));
        set(*d, 0, w.a());
        set(*d, 1, w.a());
        if (!drawn(*d, {0, 1}, "P4.451 (first build)")) return check(false, "a scene whose copies cannot be read for now is drawn");
        check(plain() == 1 && compressed() == 0 && goOn(*d, {0, 1}) && noted(*d, {0, 1}, true),
              "a scene first built short of its copies is drawn from its originals, with the note");
    }
    if (!giveBack(*d, w)) return;
    if (!becomes(0, 1)) return check(false, "a scene first built short of them takes its copies once something is given back");
    if (scenesHeld() != 2) return harnessFailure("two screens do not share one scene, beside the third's");

    // Screen 1 leaves the scene it shares, which stays, for one of its own. Only the first build is short: another
    // would have the copies.
    const reads::Ruled rule([](const std::string& file, off_t) { return reads::isCopy(file) && plain() == 0 ? EMFILE : reads::kPass; });
    if (d->manager.setWallpaperProperties(1, {{"scene.extra", true}})) d->worker.post(1);
    d->worker.wake();
    if (!waitFor(20s, [&] { return scenesHeld() == 3 && imagesOf(kPicture) == 2; })) return check(false, "a screen given other values gets a scene of its own");
    check(goOn(*d, {0, 1}, 20) && plain() == 1 && compressed() == 1 && !noteOf(*d, 1).empty(),
          "leaving a scene other screens still show is nothing given back for a scene short of its copies");
}

// GOAL (P4.451): where the item is what failed, its scene keeps its originals, says so, and is not tried again for what is
//       given back; switching off takes the note away, and on again tries again.
// WHY-THIS-SHAPE: its package reads again before anything is given back, so a try made then would succeed and show.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase itemFault, in backend/daemon/wallpaper_manager_scenes.cpp: the
//       note left empty (w_say) -> "FAIL: every screen of a scene whose item ..."; recorded as a shortage (i_again) -> "FAIL: an
//       item at fault is not tried again ..."; the note left when the failure is forgotten (i_gone) -> "FAIL: the note goes
//       once ..."; the failure not forgotten by switching off (i_offon) -> "FAIL: an item at fault is tried again ...".
//       2027-01-01 (T90d), software driver: no scene ever shared -> "FAIL (harness): two screens do not share one scene ...".
void itemFault(const Scenes& w, const fs::path& dir) {
    const auto d = desk(dir);
    set(*d, 0, w.a());
    set(*d, 1, w.a());
    set(*d, 2, w.other(true));
    d->manager.startPreparing();
    if (!drawn(*d, {0, 1, 2}, "P4.451") || !becomes(0, 1)) return check(false, "a scene shown takes its copies");
    if (scenesHeld() != 2) return harnessFailure("two screens do not share one scene, beside the third's");
    compress(*d, "off");
    if (!becomes(1, 0)) return check(false, "a scene shown gives up its copies");
    {
        const reads::Ruled rule([&](const std::string& file, off_t) { return file == w.a() + "/scene.pkg" ? EIO : reads::kPass; });
        compress(*d, "on");
        if (!noted(*d, {0, 1}, true)) return check(false, "every screen of a scene whose item cannot be read again says so");
        std::printf("  %s\n", noteOf(*d, 1).c_str());
    }
    if (!giveBack(*d, w) || !giveBack(*d, w)) return;
    check(goOn(*d, {0, 1}, 20) && plain() == 1 && compressed() == 0 && !noteOf(*d, 1).empty(),
          "an item at fault is not tried again for what is given back");
    compress(*d, "off");
    check(noted(*d, {0, 1}, false) && plain() == 1, "the note goes once no copies are wanted");
    compress(*d, "on");
    check(becomes(0, 1) && noted(*d, {0, 1}, false) && goOn(*d, {0, 1}), "an item at fault is tried again after off and on");
}

// GOAL (P4.451): copies that fit and cannot be read give a scene from its originals, with no error, and are put away; where
//       they cannot be put away either, they are not tried again in that run.
// WHY-THIS-SHAPE: a loop needs something to make the daemon look again, so a scene is given back twice and the failed reads
//       are counted over it. The folders are made unwritable, so moving and deleting both fail as they would on a disk.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase unreadable: backend/daemon/wallpaper_manager_scenes.cpp passing
//       the failure on (u_fallback) -> "FAIL: a scene whose copies cannot be read is drawn ..."; backend/daemon/scene_preparer.cpp
//       discard() doing nothing (u_away) -> "FAIL: copies that cannot be read are put away"; answering again for copies still
//       there (u_loop) -> "FAIL: copies that can be neither read nor removed ...".
void unreadable(const Scenes& w, const fs::path& dir) {
    for (const bool stuck : {false, true}) {
        const fs::path own = dir / (stuck ? "stuck" : "free");
        const fs::path pictures = own / "pictures";
        const auto d = desk(own);
        d->manager.startPreparing();
        d->manager.prepareScenes({w.a()}, false);
        set(*d, 2, w.other(true));
        if (!drawn(*d, {2}, "P4.451")) return;
        if (!waitFor(30s, [&] { return !finishedIn(pictures).empty(); })) return harnessFailure("no copies were made");
        const fs::path copies = finishedIn(pictures);
        struct Locked {
            std::vector<fs::path> folders;
            ~Locked() {
                std::error_code ec;
                for (const fs::path& folder : folders) fs::permissions(folder, fs::perms::owner_all, ec);
            }
        } locked;
        if (stuck) {
            for (const fs::path& folder : {copies, pictures}) {
                std::error_code ec;
                fs::permissions(folder, fs::perms::owner_read | fs::perms::owner_exec, ec);
                locked.folders.push_back(folder);
            }
            std::error_code ec;
            fs::rename(copies, pictures / "moved", ec);
            if (!ec) return notVerified("P4.451 (copies that cannot be removed)", "this user can move files out of a folder it may not write");
        }
        // The copy fits its picture, and its blocks cannot be read.
        const reads::Ruled rule([](const std::string& file, off_t offset) { return reads::isCopy(file) && offset > 0 ? EIO : reads::kPass; });
        const int before = reads::g_failed;
        set(*d, 0, w.a());
        const bool built = waitFor(30s, [&] { return d->pictures(0) > 0 || !statusOf(*d, 0).lastError.empty(); }) && goOn(*d, {0}) && plain() == 1 && compressed() == 0;
        if (reads::g_failed == before) return harnessFailure("no copy was read");
        check(built, "a scene whose copies cannot be read is drawn from its originals");
        if (!built) return;
        if (!stuck) {
            check(finishedIn(pictures).empty(), "copies that cannot be read are put away");
            continue;
        }
        if (finishedIn(pictures).empty()) return harnessFailure("the copies were removed after all");
        const int failed = reads::g_failed;
        if (!giveBack(*d, w) || !giveBack(*d, w)) return;
        check(goOn(*d, {0}, 20) && reads::g_failed == failed && plain() == 1, "copies that can be neither read nor removed are not tried again in that run");
        if (reads::g_failed != failed) std::fprintf(stderr, "  %d more reads of them failed\n", reads::g_failed - failed);
    }
}

// GOAL (P4.451): the note is in GetStatus and in /config, and gone from both once it no longer holds.
// WHY-THIS-SHAPE: the spawned daemon, whose own fault here is an item written anew while shown: no read need be answered.
// CONTROL: control_batch.sh, T52b, NVIDIA, each restored green, --phase overBus: left out of backend/daemon/wallpaper_manager_scenes.cpp
//       toJson() (o_status) -> "FAIL: GetStatus says why ..."; out of backend/daemon/http_server.cpp's answer (o_config) ->
//       "FAIL: /config says it ..."; not taken back as the failure is forgotten (i_gone) -> "FAIL: neither says it ...".
void overBus(const Scenes& w, const fs::path& dir) {
    if (!w.write("404", w.picture)) return harnessFailure("the item could not be written");
    const std::string item = w.library.item("404").string();
    NameWatcher names;
    scene_rig::Rig rig(names, {"XDG_CACHE_HOME=" + (dir / "cache").string()});
    if (!rig.up()) return;
    const auto set = [&](const char* action) {
        rig.proxy().callMethod("SetPictureCompression").onInterface(wallpaperx::DbusService::kInterface).withTimeout(60s).withArguments(std::string(action));
    };
    const auto copiesUsed = [&] { return scene_rig::count(rig.daemon().output(), "pictures compressed where there is a copy"); };
    scene_rig::screen(rig, 0, "COP-0", 64, 32);
    setWallpaperWithProperties(rig.proxy(), "scene", item, 0, {});
    if (!rig.awaitFrame(0, 0)) return notVerified("P4.451 over the bus", "the scene drew no picture");
    if (!waitFor(40s, [&] { return copiesUsed() == 1; })) return check(false, "the daemon takes the copies of a scene shown");
    const std::size_t builds = rig.built(0);
    set("off");
    if (!waitFor(20s, [&] { return rig.built(0) == builds + 1; })) return check(false, "the daemon gives up the copies of a scene shown");
    // Anew on disk, so what is shown cannot be built again: the item's own fault.
    if (!w.write("404", w.picture)) return harnessFailure("the item could not be written again");
    set("on");
    const auto inStatus = [&]() -> std::string {
        const nlohmann::json entry = rig.wallpaper(0);
        return entry.contains("scene") && entry["scene"].is_object() ? entry["scene"].value("pictures_not_compressed", std::string()) : "(no scene)";
    };
    const auto inConfig = [&]() -> std::string {
        httplib::Client http = makeClient(wallpaperx::HttpServer::kDefaultPort);
        const HttpReply reply = get(http, "/config?monitor=0");
        if (!reply.hasJsonObject() || !reply.json.contains("scene") || !reply.json["scene"].is_object()) return "(no scene)";
        return reply.json["scene"].value("pictures_not_compressed", std::string());
    };
    const std::string begins = "its pictures are drawn as the item holds them";
    const bool said = waitFor(20s, [&] { return inStatus().starts_with(begins); });
    check(said, "GetStatus says why a scene's pictures are not compressed");
    std::printf("  %s\n", inStatus().c_str());
    check(!said || inConfig() == inStatus(), "/config says it as GetStatus does");
    set("off");
    check(waitFor(20s, [&] { return inStatus().empty() && inConfig().empty(); }), "neither says it once no copies are wanted");
    rig.stop();
}

// ---- the setting, the list and the thread ---------------------------------------------------------------------

// GOAL (P4.452): "Compress pictures" is in the config file once chosen and not before; after a restart it is told, and in
//       force for scenes got ready ahead; a value this version does not know is told as not known and kept as read.
// WHY-THIS-SHAPE: one config file through three managers, so what the next one has can only come from the file. The scenes
//       are gone over in the order given and each leaves its record first: once the one listed after 401 has one, 401 is done
//       and its missing copies are no look taken too soon. Then "on" makes them, so there was something to compress.
// CONTROL: control_batch.sh 2026-12-15 (T52c), NVIDIA, each alone, restored green, --phase saved, in
//       backend/daemon/wallpaper_manager.cpp: configToWriteLocked() writing none (s_write) -> "FAIL: picture compression is in the
//       config file once chosen ..."; the constructor not taking it from the file (s_unread) -> "... is told after a restart"; telling
//       the preparer on (s_notinforce) -> "FAIL: no picture is compressed after a restart ..."; leaving an unknown value out
//       (s_dropped) -> "... is kept as read ..."; snapshot() telling one as on (s_told) -> "... is told as not known".
void saved(const Scenes& w, const fs::path& dir) {
    const fs::path file = dir / "config.json", pictures = dir / "pictures";
    const auto start = [&] {
        WallpaperManager::Config c = config();
        c.configFile = file;
        c.pictureCacheDir = pictures;
        c.shaderCacheDir = dir / "shaders";
        auto d = std::make_unique<Desk>(std::move(c));
        static_cast<void>(d->manager.restoreSaved());
        return d;
    };
    const auto onDisk = [&] {
        std::ifstream in(file);
        const nlohmann::json config = nlohmann::json::parse(in, nullptr, false);
        return config.is_object() ? config.value("picture_compression", nlohmann::json("(none)")) : nlohmann::json("(no file)");
    };
    {
        const auto d = start();
        d->manager.setSound(false);
        d->manager.flushConfig();
        const nlohmann::json before = onDisk();
        d->manager.setPictureCompression("off");
        d->manager.flushConfig();
        check(before == "(none)" && onDisk() == "off", "picture compression is in the config file once chosen, and not before");
    }
    {
        const auto d = start();
        check(d->manager.snapshot().sceneQuality.pictureCompression == wallpaperx::PictureCompression::Off, "picture compression chosen is told after a restart");
        d->screen(2, kScreens[2], kSizes[2]);
        set(*d, 2, w.other(true));
        if (!drawn(*d, {2}, "P4.452")) return;
        d->manager.startPreparing();
        d->manager.prepareScenes({w.a(), w.other(false)}, true);
        const auto goneOver = [&] { return std::ranges::count_if(namesIn(pictures), [](const std::string& name) { return name.ends_with(".item"); }); };
        if (!waitFor(40s, [&] { return goneOver() == 3; })) return harnessFailure("the three scenes were not gone over");
        check(finishedIn(pictures).empty(), "no picture is compressed after a restart with compression chosen off");
        compress(*d, "on");
        if (!waitFor(40s, [&] { return !finishedIn(pictures).empty(); })) return harnessFailure("switched on, no picture was compressed either");
    }
    std::ifstream in(file);
    nlohmann::json newer = nlohmann::json::parse(in, nullptr, false);
    if (!newer.is_object()) return harnessFailure("the config file could not be read back");
    newer["picture_compression"] = {{"quality", 3}};
    std::ofstream(file, std::ios::trunc) << newer.dump();
    const auto d = start();
    check(!d->manager.snapshot().sceneQuality.pictureCompression, "a picture compression this version does not know is told as not known");
    d->manager.setSound(true);
    d->manager.flushConfig();
    check(onDisk() == newer["picture_compression"], "a picture compression this version does not know is kept as read through another setting's save");
}

// GOAL (P4.452): PrepareScenes refuses, as InvalidArgs, a list with a relative, an empty or an over-long path, and a list of too
//       many; it takes the longest path and the longest list there may be.
// WHY-THIS-SHAPE: each bound from both sides, written out here. A bad path stands last, so a check of the first alone shows.
// CONTROL: control_batch.sh 2026-12-15 (T52c), each alone, restored green, --phase lists, backend/daemon/dbus_service.cpp
//       requireSceneFolder() and prepareScenes(), each the FAIL line of its own row: the look at the first byte and for an empty path dropped (l_relative),
//       the length not looked at (l_long) or its bound itself refused (l_longest), and the same of the count (l_many, l_most).
//       The first three again 2026-12-27 (T85a), Lavapipe, in the function they moved to.
//       LIMIT: the empty path has no break of its own: the look at the first byte refuses it too.
void lists() {
    NameWatcher names;
    scene_rig::Rig rig(names);
    if (!rig.up()) return;
    const auto answer = [&](const std::vector<std::string>& folders) -> std::string {
        try {
            rig.proxy().callMethod("PrepareScenes").onInterface(wallpaperx::DbusService::kInterface).withTimeout(60s).withArguments(folders, false);
            return "taken";
        } catch (const sdbus::Error& e) {
            return e.getName();
        }
    };
    const auto path = [](std::size_t bytes) { return "/" + std::string(bytes - 1, char(97)); };
    const std::string refused = "org.freedesktop.DBus.Error.InvalidArgs";
    const auto graded = [&](const char* what, const std::vector<std::string>& folders, const std::string& want) {
        const std::string got = answer(folders);
        check(got == want, std::string("PrepareScenes, ") + what + ": " + got);
    };
    graded("a relative path", {"/a", "a/b"}, refused);
    graded("an empty path", {"/a", ""}, refused);
    graded("a path of 4097 bytes", {"/a", path(4097)}, refused);
    graded("a path of 4096 bytes", {"/a", path(4096)}, "taken");
    graded("65537 folders", std::vector<std::string>(65537, "/a"), refused);
    graded("65536 folders", std::vector<std::string>(65536, "/a"), "taken");
    rig.stop();
}

// GOAL (P4.453): where the preparer's thread cannot start, the daemon goes on without it: a scene is drawn from its own pictures,
//       with no error and nothing said of copies, and a library list and the switch are taken as ever.
// WHY-THIS-SHAPE: the refusal is this test's answer to the one pthread_create of startPreparing(), what main() calls with no guard
//       of its own; the count of refusals shows it was met. In process: nothing outside tells that thread of a spawned daemon
//       from the others.
// CONTROL: control_batch.sh 2026-12-15 (T52c), NVIDIA, each alone, restored green, --phase noThread, in
//       backend/daemon/wallpaper_manager.cpp: startPreparing() throwing it on (t_thrown) -> "FAIL: the daemon goes on where ...";
//       renderPassLocked() noting every scene as short of copies (t_note, again 2026-12-24, T76c) -> "FAIL: without the preparer's thread a scene is drawn ...".
void noThread(const Scenes& w, const fs::path& dir) {
    const auto d = desk(dir);
    // That this machine draws scenes at all is no question here.
    set(*d, 1, w.other(false));
    if (!drawn(*d, {1}, "P4.453")) return;
    t_threadsRefused = 0;
    t_noThreads = true;
    std::string thrown;
    try {
        d->manager.startPreparing();
    } catch (const std::exception& e) {
        thrown = e.what();
    }
    t_noThreads = false;
    if (t_threadsRefused != 1) return harnessFailure("startPreparing() met " + std::to_string(t_threadsRefused) + " refusals of a thread, not one");
    check(thrown.empty(), "the daemon goes on where the preparer's thread cannot start: " + thrown);
    set(*d, 0, w.a());
    d->manager.prepareScenes({w.a()}, true);
    compress(*d, "off");
    compress(*d, "on");
    check(d->settle() && goOn(*d, {0}) && becomes(1, 0) && noteOf(*d, 0).empty(), "without the preparer's thread a scene is drawn from its own pictures");
}

}  // namespace

int main() {
    g_testName = "picture_copies_test";
    if (!listingPhasesOnly()) {
        if (const std::optional<int> refused = refuseUnlessPrivateBus()) return *refused;
    }
    ScratchDir scratch("picture-copies");
    const ScratchStateHome stateHome;
    const Scenes w(scratch.path());
    if (!scratch.ok() || !stateHome.ok() || !w.ok) {
        harnessFailure("the wallpapers could not be written; no phase was run");
    } else {
        const auto own = [&](const char* name) { return scratch.path() / name; };
        if (phaseSelected("codec")) guardedPhase("codec", [&] { codec(own("codec")); });
        if (phaseSelected("plan")) guardedPhase("plan", plan);
        if (phaseSelected("shown")) guardedPhase("shown", [&] { shown(w, own("shown")); });
        if (phaseSelected("swapShort")) guardedPhase("swapShort", [&] { swapShort(w, own("swapShort")); });
        if (phaseSelected("firstShort")) guardedPhase("firstShort", [&] { firstShort(w, own("firstShort")); });
        if (phaseSelected("itemFault")) guardedPhase("itemFault", [&] { itemFault(w, own("itemFault")); });
        if (phaseSelected("unreadable")) guardedPhase("unreadable", [&] { unreadable(w, own("unreadable")); });
        if (phaseSelected("overBus")) guardedPhase("overBus", [&] { overBus(w, own("overBus")); });
        if (phaseSelected("saved")) guardedPhase("saved", [&] { saved(w, own("saved")); });
        if (phaseSelected("lists")) guardedPhase("lists", lists);
        if (phaseSelected("noThread")) guardedPhase("noThread", [&] { noThread(w, own("noThread")); });
    }
    const bool failed = reportCheckFailures();
    if (reportHarnessFaults("in picture_copies_test's own staging or the host, not in the daemon")) return 1;
    if (failed) return 1;
    return reportNotVerifiedOrPassed();
}
