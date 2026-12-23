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

// The size of a preview in Plasma's settings page. The page (config.qml) holds the same numbers, in its picture's header.
inline constexpr int kStillWidth = 448;
inline constexpr int kStillHeight = 252;
inline constexpr std::size_t kStillTextBytes = std::size_t(kStillWidth) * kStillHeight * 4;

struct WallpaperStill {
    // Which file it is of, as opaque text that says nothing of where: another at the same path, or a change to it, differs.
    std::string of;
    // Bare pixels in base64, bottom row first, blue green red, so kStillTextBytes whatever the file holds. Nothing when
    // none could be made this time.
    std::optional<std::string> pixels;
};

// The picture file `preview` as a still of that size, cropped to fill it; of a moving picture, the frame the app shows.
// Read by a process of its own (album_picture.h), waited for here, unless it is the one made last and has not changed. The
// wait ends early when `stopFd` becomes readable, and soon after `askerGone` says that nobody waits for the answer.
WallpaperStill wallpaperStill(const std::string& preview, int stopFd, const std::function<bool()>& askerGone);

}  // namespace wallpaperx
