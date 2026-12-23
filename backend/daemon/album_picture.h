// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Album pictures are strangers' files -- a browser writes what a web page gave it -- so each is read and decoded by a
// process of its own, wallpaperx-album-picture, which can do nothing else by then. A wallpaper's preview is its author's
// file, and Plasma's settings page has it read here too (wallpaperStill()). PNG, JPEG and GIF; of a moving one, the frame
// the app shows (preview_start.h).
//
//   standard input    a stream socket: the file's path, until the daemon closes its side of it; none when the memory file
//                     holds the picture
//   standard output   a memory file of at least kAlbumFileBytes, shared with the daemon: at first the picture in base64,
//                     up to a 0 byte or its end, or nothing; then an AlbumPictureHeader and the levels as
//                     MediaPicture::levels
//   exit status       an AlbumPictureExit

#include "unique_fd.h"
#include "wallpaper_manifest.h"
#include "we_scripts/media_state.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include <sys/types.h>

namespace wallpaperx {

// A larger picture is made smaller, keeping its shape, until no side is longer.
inline constexpr std::uint32_t kAlbumSide = 1024;
// The file as it is stored.
inline constexpr std::size_t kMaxAlbumFileBytes = manifest::kMaxPreviewBytes;
// Of a picture of 16 MiB: it comes in a message.
inline constexpr std::size_t kMaxAlbumBase64Bytes = ((16u << 20) + 2) / 3 * 4;

// Any other is a failure too.
enum class AlbumPictureExit : int { Read = 0, Failed = 1, NotFound = 2, NotAFile = 3, TooLarge = 4, NotAPicture = 5 };

// The bytes of a picture's levels, down to 1 by 1.
constexpr std::size_t albumLevelBytes(std::uint32_t width, std::uint32_t height)
{
    std::size_t bytes = 0;
    for (;; width = std::max(width / 2, 1u), height = std::max(height / 2, 1u)) {
        bytes += std::size_t(width) * height * 4;
        if (width == 1 && height == 1) return bytes;
    }
}

struct AlbumPictureHeader {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // As MediaPicture's, in its order.
    double colors[5][3] = {};
};
inline constexpr std::size_t kAlbumFileBytes = sizeof(AlbumPictureHeader) + albumLevelBytes(kAlbumSide, kAlbumSide);

// One picture being read. Waits for nothing, its end included: a disk that does not answer holds up the process alone.
class AlbumPictureLoad {
public:
    enum class From { File, Base64 };
    // `text` is the file's path, or the picture itself, of at most kMaxAlbumBase64Bytes.
    static std::expected<AlbumPictureLoad, std::string> start(From from, std::string_view text);
    ~AlbumPictureLoad();
    AlbumPictureLoad(AlbumPictureLoad&& other) noexcept;
    AlbumPictureLoad& operator=(AlbumPictureLoad&& other) noexcept;

    // Hangs up (POLLHUP) once the process is done.
    int fd() const { return m_socket.get(); }
    // Only then. Never null; else why there is none, in a few words.
    std::expected<std::shared_ptr<const we::MediaPicture>, std::string_view> finish();
    // By when it is to be done, or given up.
    std::chrono::steady_clock::time_point deadline() const { return m_deadline; }

private:
    AlbumPictureLoad() = default;
    void end() noexcept;

    pid_t m_pid = -1;
    UniqueFd m_socket;
    UniqueFd m_file;
    std::chrono::steady_clock::time_point m_deadline;
};

} // namespace wallpaperx
