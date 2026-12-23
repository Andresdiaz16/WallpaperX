// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>

namespace wallpaperx {

// What a person knows a wallpaper by.
struct WallpaperLabel {
    // Its author's words as one line of valid UTF-8; the file's or folder's own name where no title is found. Never empty.
    std::string title;
    // The preview picture's absolute path, a regular file inside the wallpaper's folder; else empty.
    std::string preview;
};

// The label of the wallpaper SetWallpaper took as `type` and `path`, from the wallpaper.json or project.json that names
// that very file, so a stray one in a folder further up is never believed. Reads the disk at each call, but nothing on a
// file system wallpapers are not read from, where a server that stopped answering would hold the caller.
WallpaperLabel wallpaperLabel(const std::string& type, const std::string& path);

// The sides of the two squares Plasma's settings page is sent of a preview: the one it is shown in, and the small blurred one
// spread behind it. The page (config.qml) holds the same numbers, in its pictures' headers. Both divide by 4, as a BMP file's
// rows must.
inline constexpr int kStillSide = 512;
inline constexpr int kBackdropSide = 48;
constexpr std::size_t squareTextBytes(int side) { return std::size_t(side) * std::size_t(side) * 4; }

// Pixels in base64, bottom row first, blue green red, so of one length whatever the file holds.
struct StillPixels {
    // squareTextBytes(kStillSide): the whole preview in the top left corner, `width` by `height` of it, black around it. Made
    // smaller to fit, never larger.
    std::string picture;
    int width = 0;
    int height = 0;
    // squareTextBytes(kBackdropSide): the preview stretched over all of it.
    std::string backdrop;
};

struct WallpaperStill {
    // Which file it is of, as opaque text that says nothing of where: another at the same path, or a change to it, differs.
    std::string of;
    // Nothing when the asker holds them, or none could be made this time.
    std::optional<StillPixels> pixels;
};

// The picture file `preview` as those two squares; of a moving picture, the frame the app shows. Without pixels, and without
// a read, when `held` is what WallpaperStill::of says of it now.
// Read by a process of its own (album_picture.h), waited for here, unless it is the one made last and has not changed. The
// wait ends early when `stopFd` becomes readable, and soon after `askerGone` says that nobody waits for the answer.
WallpaperStill wallpaperStill(const std::string& preview, const std::string& held, int stopFd, const std::function<bool()>& askerGone);

}  // namespace wallpaperx
