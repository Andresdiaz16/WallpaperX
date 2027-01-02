// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QImage>
#include <QString>

#include <atomic>
#include <expected>
#include <span>

namespace wallpaperx {

// A kind of video or picture file that can become a wallpaper, told by its name's ending.
struct MediaFormat {
    enum class Holds { Mp4, Matroska, Png, Jpeg, WebP };
    // Lower case, without the dot.
    const char* suffix;
    // For a sentence: "an MP4 video".
    const char* name;
    Holds holds;

    bool isVideo() const { return holds == Holds::Mp4 || holds == Holds::Matroska; }
};
std::span<const MediaFormat> mediaFormats();
// By `fileName`'s ending, in any case; null for any other.
const MediaFormat* mediaFormatOf(QByteArrayView fileName);

struct MediaRead {
    // A still of it, for the library: small, opaque. A video's is a frame that is not blank, where one was found.
    QImage preview;
    // The picture to keep in place of one the daemon would not show as the preview does: one it cannot read whole, would
    // show lying on its side, or see-through, which it does not blend, or too long for a graphics card. Null for one to
    // be kept as it is.
    QImage redrawn;
};

// The sentence for an import that was stopped.
QString importStopped();

// Reads the file open as `fd`, which stays the caller's, whole enough to know that it is a `format` the daemon can show.
// The error is a sentence for the user, also when `cancelled` stopped it. Opens no other file. Blocks; for a worker
// thread. Leaves the descriptor's offset anywhere.
std::expected<MediaRead, QString> readMedia(int fd, const MediaFormat& format, const std::atomic<bool>& cancelled);

// `picture` as a file of `format`, as QImage::save() names it. Empty when it cannot be made.
QByteArray encoded(const QImage& picture, const char* format, int quality);

} // namespace wallpaperx
