// SPDX-License-Identifier: GPL-3.0-or-later

#include "wallpaper_label.h"

#include "album_picture.h"
#include "display_text.h"
#include "log_escape.h"
#include "record_file.h"
#include "refused_filesystem.h"
#include "unique_fd.h"
#include "wallpaper_manifest.h"
#include "we_project.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>

namespace wallpaperx {

namespace {

constexpr std::size_t kMaxTitleBytes = 1024;

// Empty when nothing in `text` can be seen.
std::string shownTitle(std::string_view text) {
    std::string title = oneLine(text, kMaxTitleBytes);
    return title.find_first_not_of(' ') == std::string::npos ? std::string() : title;
}

// The label the folder `folder` gives, when its manifest names `asset` there. An empty `asset` stands for the folder
// itself, which is how a scene is set. The caller has checked the folder's file system.
std::optional<WallpaperLabel> labelIn(const std::string& folder, const std::string& asset) {
    const UniqueFd dir(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dir) return std::nullopt;

    manifest::FolderContents files(dir.get());
    std::string title;
    std::string previewName;
    if (const auto own = manifest::readManifest(files); own && !asset.empty() && own->manifest.assetName == asset) {
        title = own->manifest.title;
        previewName = own->manifest.previewName;
    } else {
        const auto text = files.read(we::kProjectName, we::kMaxProjectBytes);
        if (!text) return std::nullopt;
        const auto project = we::parseProject(text->bytes);
        if (!project) return std::nullopt;
        const bool named = asset.empty() ? project->kind == we::Project::Kind::Scene : project->file == asset;
        if (!named) return std::nullopt;
        title = project->title;
        previewName = project->preview;
    }

    WallpaperLabel label{shownTitle(title), {}};
    if (!previewName.empty() && files.find(previewName)) label.preview = folder + '/' + previewName;
    return label;
}

// Below the settings page's own patience (ConfigRead::kTimeoutMs), so a slow picture costs only itself.
constexpr std::chrono::milliseconds kStillWait{3000};
// How often that wait looks whether its asker has gone: the server gives no descriptor to wait on.
constexpr std::chrono::milliseconds kAskerLook{100};

// The middle of `picture`, as wallpaperStill() answers it.
std::string pixelsOf(const we::MediaPicture& picture) {
    // The smallest level that need not be made larger, or the first.
    const std::uint8_t* level = picture.levels.data();
    std::uint32_t width = picture.width;
    std::uint32_t height = picture.height;
    while (width / 2 >= std::uint32_t(kStillWidth) && height / 2 >= std::uint32_t(kStillHeight)) {
        level += std::size_t(width) * height * 4;
        width /= 2;
        height /= 2;
    }
    const double scale = std::min(double(width) / kStillWidth, double(height) / kStillHeight);
    struct At {
        std::uint32_t first;
        std::uint32_t second;
        double share;
    };
    const auto at = [scale](int i, int most, std::uint32_t length) {
        const double place = std::clamp((length - most * scale) / 2 + (i + 0.5) * scale - 0.5, 0.0, double(length - 1));
        const auto first = std::uint32_t(place);
        return At{first, std::min(first + 1, length - 1), place - first};
    };
    // On black, as a frame with nothing on it is black to preview_start.h.
    const auto shade = [&](std::uint32_t x, std::uint32_t y, int channel) {
        const std::uint8_t* pixel = level + (std::size_t(y) * width + x) * 4;
        return pixel[channel] * pixel[3] / 255.0;
    };

    constexpr std::string_view kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(kStillTextBytes);
    for (int row = kStillHeight - 1; row >= 0; --row) {
        const At y = at(row, kStillHeight, height);
        for (int column = 0; column < kStillWidth; ++column) {
            const At x = at(column, kStillWidth, width);
            std::uint32_t three = 0;
            for (const int channel : {2, 1, 0}) {
                const double above = std::lerp(shade(x.first, y.first, channel), shade(x.second, y.first, channel), x.share);
                const double below = std::lerp(shade(x.first, y.second, channel), shade(x.second, y.second, channel), x.share);
                three = three << 8 | std::uint32_t(std::lround(std::lerp(above, below, y.share)));
            }
            for (const int shift : {18, 12, 6, 0}) out += kDigits[three >> shift & 63];
        }
    }
    return out;
}

// WallpaperStill::of for the file at `path` now.
std::string stillOf(const std::string& path) {
    std::string text = path;
    struct stat is {};
    if (::stat(path.c_str(), &is) == 0) {
        const FileIdentity file = fileIdentityFrom(is);
        // The time of change too: a file rewritten in place may be given its old modified time back.
        for (const std::int64_t part : {std::int64_t(file.device), std::int64_t(file.inode), file.size, file.modifiedNs,
                                        std::int64_t(is.st_ctim.tv_sec), std::int64_t(is.st_ctim.tv_nsec)}) {
            text += '\0' + std::to_string(part);
        }
    }
    return std::to_string(std::hash<std::string>{}(text));
}

// The last still that was made, as Plasma's settings page asks again at every change to any screen. Never held during a
// read.
struct {
    std::mutex mutex;
    WallpaperStill still;
    // The last line logged, not said twice in a row.
    std::string logged;
} kept;

void logStillFault(const std::string& preview, std::string_view why) {
    std::string line = "the preview " + sanitizeForLog(preview) + " cannot be shown in Plasma's settings: " + std::string(why);
    const std::lock_guard<std::mutex> lock(kept.mutex);
    if (line == kept.logged) return;
    std::fprintf(stderr, "wallpaperx-daemon: %s\n", line.c_str());
    kept.logged = std::move(line);
}

}  // namespace

WallpaperLabel wallpaperLabel(const std::string& type, const std::string& path) {
    std::string set = path;
    while (set.size() > 1 && set.ends_with('/')) set.pop_back();
    const std::filesystem::path file(set);
    std::optional<WallpaperLabel> found;
    // Checked once: the check covers every folder on the way to this one, which are all that is read.
    const std::string deepest = type == "scene" ? set : file.parent_path().native();
    if (file.is_absolute() && refusedTypeAtPath(deepest).value_or("unknown").empty()) {
        if (type == "scene") {
            found = labelIn(set, {});
        } else {
            std::string asset = file.filename().native();
            std::filesystem::path folder = file.parent_path();
            while (!found && folder.has_relative_path()) {
                found = labelIn(folder.native(), asset);
                asset = folder.filename().native() + '/' + asset;
                folder = folder.parent_path();
            }
        }
    }
    WallpaperLabel label = found.value_or(WallpaperLabel{});
    if (label.title.empty()) label.title = shownTitle(file.filename().native());
    if (label.title.empty()) label.title = type;
    return label;
}

WallpaperStill wallpaperStill(const std::string& preview, int stopFd, const std::function<bool()>& askerGone) {
    // Before the read, so what is read is never older than what this names.
    WallpaperStill still{stillOf(preview), std::nullopt};
    {
        const std::lock_guard<std::mutex> lock(kept.mutex);
        if (kept.still.of == still.of) return kept.still;
    }
    const auto failed = [&](std::string_view why) {
        logStillFault(preview, why);
        return still;
    };
    // poll() passes over a descriptor of -1, and nothing could then end the wait.
    if (stopFd < 0) return failed("the service has no stop signal");
    auto load = AlbumPictureLoad::start(AlbumPictureLoad::From::File, preview);
    if (!load) return failed(load.error());
    const auto until = std::chrono::steady_clock::now() + kStillWait;
    pollfd waits[] = {{load->fd(), 0, 0}, {stopFd, POLLIN, 0}};
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
        if (left.count() <= 0) return failed("reading it takes too long");
        const int ready = ::poll(waits, std::size(waits), int(std::min(left, kAskerLook).count()));
        if (ready < 0 && errno != EINTR) return failed("waiting for it failed");
        if (waits[1].revents != 0 || (ready <= 0 && askerGone())) return still;
        if (ready > 0) break;
    }
    const auto picture = load->finish();
    if (!picture) return failed(picture.error());
    // Half of the old and half of the new may still decode.
    if (stillOf(preview) != still.of) return failed("it changed while it was read");
    still.pixels = pixelsOf(**picture);
    const std::lock_guard<std::mutex> lock(kept.mutex);
    kept.still = still;
    return still;
}

}  // namespace wallpaperx
