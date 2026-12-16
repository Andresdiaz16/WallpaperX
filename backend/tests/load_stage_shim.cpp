// SPDX-License-Identifier: GPL-3.0-or-later

// Preloaded into the real daemon by load_gives_way_test, to stage what no request can in the middle of a
// wallpaper's load. WALLPAPERX_TEST_STAGE names a folder; each file in it orders one thing, and the shim
// does nothing while there is none:
//
//   hold         holds the next read of a wallpaper whose path contains the file's text: a pread of a
//                package or the opening of an image's stream. The file is renamed to "held" as the hold
//                begins, so it holds one read, and the hold lasts until "held" is removed.
//   hold-decode  the same at the first read of an image's stream, which is its decoding's and not its opening's.
//   crash-read   the next read "hold" would take aborts instead.
//   crash-draw   the next queue submission aborts.
//   lose-device  every queue submission from then on returns VK_ERROR_DEVICE_LOST.
//   fail-draws   as many queue submissions as the file has bytes return VK_ERROR_OUT_OF_HOST_MEMORY.
//   fail-images  as many image creations as the file has bytes return VK_ERROR_OUT_OF_DEVICE_MEMORY; each
//                adds a byte to "failed-images".
//
// Reads by the daemon's background preparation of scenes are not touched: it goes over the package being loaded
// too, and would take a hold or a crash meant for the load. Its thread is the one that runs under SCHED_IDLE.
//
// The renders' submissions and image creations are all on one thread, so those counts need no lock.
// ffmpeg's go through a table of its own and are not seen. Not linked into anything shipped.

#include "support/forked_child.h"
#include "support/real_entry_point.h"

#include <vulkan/vulkan.h>

#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

namespace {

struct Path {
    char text[4096];
};

// False when the test set no folder.
bool order(const char* name, Path& out) {
    static const char* const dir = std::getenv("WALLPAPERX_TEST_STAGE");
    return dir != nullptr && *dir != '\0' && std::snprintf(out.text, sizeof out.text, "%s/%s", dir, name) < int(sizeof out.text);
}

bool ordered(const char* name, Path& out) { return order(name, out) && ::access(out.text, F_OK) == 0; }

ssize_t realPread(int fd, void* buffer, size_t count, off_t offset) {
    static const auto real = wallpaperx::testing::realEntryPoint<ssize_t (*)(int, void*, size_t, off_t)>("load_stage_shim", "pread");
    return real(fd, buffer, count, offset);
}

// Whether `fd` is open on a file whose path contains what the order's file says.
bool names(const Path& file, int fd) {
    char wanted[4096] = {};
    const int in = ::open(file.text, O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const ssize_t n = realPread(in, wanted, sizeof wanted - 1, 0);
    ::close(in);
    char link[64], target[4096] = {};
    std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    return n > 0 && ::readlink(link, target, sizeof target - 1) > 0 && std::strstr(target, wanted) != nullptr;
}

[[noreturn]] void die() {
    wallpaperx::testing::suppressCoreDump();
    std::abort();
}

void holdAt(const char* name, int fd) {
    Path file, held;
    if (!ordered(name, file) || !names(file, fd) || !order("held", held) || ::rename(file.text, held.text) != 0) return;
    const timespec pause{0, 1000000};
    while (::access(held.text, F_OK) == 0) ::nanosleep(&pause, nullptr);
}

void readingWallpaper(int fd) {
    if (::sched_getscheduler(0) == SCHED_IDLE) return;
    Path file;
    if (ordered("crash-read", file) && names(file, fd)) {
        ::unlink(file.text);
        die();
    }
    holdAt("hold", fd);
}

// Takes one byte off the order's file; false once it has none.
bool takeOne(const char* name) {
    Path file;
    struct stat st {};
    return ordered(name, file) && ::stat(file.text, &st) == 0 && st.st_size > 0 && ::truncate(file.text, st.st_size - 1) == 0;
}

}  // namespace

extern "C" ssize_t pread(int fd, void* buffer, size_t count, off_t offset) {
    readingWallpaper(fd);
    return realPread(fd, buffer, count, offset);
}

extern "C" FILE* fdopen(int fd, const char* mode) noexcept {
    static const auto real = wallpaperx::testing::realEntryPoint<FILE* (*)(int, const char*)>("load_stage_shim", "fdopen");
    readingWallpaper(fd);
    return real(fd, mode);
}

extern "C" size_t fread(void* buffer, size_t size, size_t count, FILE* stream) {
    static const auto real = wallpaperx::testing::realEntryPoint<size_t (*)(void*, size_t, size_t, FILE*)>("load_stage_shim", "fread");
    if (stream != nullptr) holdAt("hold-decode", ::fileno(stream));
    return real(buffer, size, count, stream);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    static const auto real = wallpaperx::testing::realEntryPoint<PFN_vkQueueSubmit>("load_stage_shim", "vkQueueSubmit");
    Path file;
    if (ordered("crash-draw", file)) {
        ::unlink(file.text);
        die();
    }
    if (ordered("lose-device", file)) return VK_ERROR_DEVICE_LOST;
    if (takeOne("fail-draws")) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return real(queue, count, submits, fence);
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkCreateImage(VkDevice device, const VkImageCreateInfo* info,
                                                        const VkAllocationCallbacks* allocator, VkImage* image) {
    static const auto real = wallpaperx::testing::realEntryPoint<PFN_vkCreateImage>("load_stage_shim", "vkCreateImage");
    if (takeOne("fail-images")) {
        Path log;
        if (order("failed-images", log)) {
            const int out = ::open(log.text, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
            if (out >= 0) {
                const ssize_t ignored = ::write(out, "x", 1);
                (void)ignored;
                ::close(out);
            }
        }
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return real(device, info, allocator, image);
}
