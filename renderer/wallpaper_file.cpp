// SPDX-License-Identifier: GPL-3.0-or-later

#include "wallpaper_file.h"

#include "refused_filesystem.h"
#include "vulkan/gpu_fault.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>

namespace wallpaperx {

namespace {

[[noreturn]] void throwShortage(const char* component, int err, const std::string& file) {
    throw ResourceExhausted(describeRejection(component, resourceShortageReason(err), file));
}

// The mount table's answer. Nothing when it cannot be read -- a sandbox may hide it -- and ResourceExhausted
// when that is the daemon's shortage, since a descriptor is then also what the wallpaper's own open lacks.
std::optional<std::string> tableAnswer(std::expected<std::string, int> type, const char* component) {
    if (type) return std::move(*type);
    if (isResourceShortage(type.error())) {
        throw ResourceExhausted(std::string(component) + ": cannot tell what filesystem the wallpaper is on, "
                                "the mount table is unreadable (" + std::strerror(type.error()) + ")");
    }
    return std::nullopt;
}

// The check after the open, by the device `file` lives on: what catches a mount the path walk could
// not see, such as an automount the walk itself triggered. When the table cannot be read, `fd`'s
// filesystem is asked its magic number instead. Nothing when neither can answer.
std::string refusedFilesystemOfOpen(int fd, const struct stat& file, const char* component) {
    if (std::optional<std::string> type = tableAnswer(refusedTypeOfDevice(file.st_dev), component)) return std::move(*type);
    struct statfs fs{};
    if (::fstatfs(fd, &fs) != 0) return {};
    return refusedTypeOfMagic(static_cast<std::uint32_t>(fs.f_type));
}

}  // namespace

std::string refusedFilesystemOf(const std::string& path, const char* component) {
    return tableAnswer(refusedTypeAtPath(path), component).value_or(std::string());
}

std::string refusedFilesystemReason(const std::string& type) {
    if (type.starts_with(kFusePrefix)) {
        return "the wallpaper is on a FUSE filesystem (" + type +
               "), which is not read from unless it is a known local disk driver: a network drive behind it "
               "that stops answering would freeze every screen; copy it to a local disk";
    }
    return "the wallpaper is on a network filesystem (" + type +
           "), which is not read from: a server that stops answering would freeze every screen; copy it to a "
           "local disk";
}

WallpaperOpen openWallpaper(const std::string& file, const char* component) {
    // Before the open: opening a file on a mount whose server has gone is itself the wait.
    if (const std::string type = refusedFilesystemOf(file, component); !type.empty()) {
        return WallpaperOpen::Refused{refusedFilesystemReason(type)};
    }

    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        const int failed = errno;
        if (isResourceShortage(failed)) throwShortage(component, failed, file);
        return WallpaperOpen::Failed{failed};
    }

    struct stat info{};
    if (::fstat(fd, &info) != 0) {
        const int failed = errno;
        ::close(fd);
        if (isResourceShortage(failed)) throwShortage(component, failed, file);
        return WallpaperOpen::Failed{failed};
    }
    if (!S_ISREG(info.st_mode)) {
        ::close(fd);
        return WallpaperOpen::Refused{"the wallpaper is not a regular file"};
    }
    std::string refused;
    try {
        refused = refusedFilesystemOfOpen(fd, info, component);
    } catch (...) {
        ::close(fd);
        throw;
    }
    if (!refused.empty()) {
        ::close(fd);
        return WallpaperOpen::Refused{refusedFilesystemReason(refused)};
    }
    // The open is what it was for, and a regular file's reads ignore it; cleared so nothing reading
    // through this descriptor has to be written against one set two ways.
    if (const int flags = ::fcntl(fd, F_GETFL); flags >= 0) ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    return WallpaperOpen::Opened{fd};
}

int openWallpaperFile(const std::string& file, const char* component) {
    const WallpaperOpen opened = openWallpaper(file, component);
    if (const auto* refused = std::get_if<WallpaperOpen::Refused>(&opened.result)) {
        throw WallpaperContentError(describeRejection(component, refused->reason, file));
    }
    if (const auto* failed = std::get_if<WallpaperOpen::Failed>(&opened.result)) {
        errno = failed->error;
        return -1;
    }
    return std::get<WallpaperOpen::Opened>(opened.result).fd;
}

std::string describeRejection(const char* component, const std::string& reason, const std::string& path) {
    return std::string(component) + ": " + reason + ": " + path;
}

}  // namespace wallpaperx
