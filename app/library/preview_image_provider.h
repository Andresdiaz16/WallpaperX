// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QImage>
#include <QQuickImageProvider>
#include <QUrl>

#include <optional>

namespace wallpaperx {

// Where an animation's hover starts: frames before `frame` are never drawn.
struct AnimationStart {
    int frame = 0;
    // The search reached its bounds with every frame read blank: `frame` is the first it did not read, and
    // the start is the first frame from there that previewFrameBlank() does not call blank.
    bool unfinished = false;
};

struct PreviewStart {
    AnimationStart start;
    // The still: the start frame at the animation's own size, or the first frame if unfinished; null if
    // nothing could be read.
    QImage image;
};

// Of a whole image file, judged at its own size, so the choice never depends on the size asked for. The
// first frame, unless it is blank, recorded before its scene drew or fading in from black; then the first
// frame near the brightest of the first second after one is not, within bounded decoding. An image that is
// not animated, and an animation blank to its end, start on their first frame; one still blank where the
// bounds stop the search, with frames left, starts `unfinished`.
PreviewStart previewStartOf(const QByteArray& bytes);

// Recorded before the scene drew: black or clear, with at most a small overlay or faint noise.
bool previewFrameBlank(const QImage& frame);

// previewStartOf(bytes).start for the image `id` serves, worked out once for the still and the hover:
// remembered from the provider when it read the same contents, else from `bytes`. Safe on any thread.
AnimationStart animationStartOf(const QString& id, const QByteArray& bytes);

// The id in a Wallpaper::previewSource() URL; nothing for any other URL.
std::optional<QString> previewIdOf(const QUrl& source);

// What the provider serves for `id`: the preview read from its wallpaper folder, scaled to cover
// `requestedSize` unless that is empty, never enlarged; for an animation, its previewStartOf() still, whose
// start it remembers for animationStartOf(). Null when it cannot be read. `size`, when given, gets the
// picture's own size. Safe on any thread.
QImage previewStill(const QString& id, const QSize& requestedSize, QSize* size = nullptr);

// Serves image://wallpaperx-preview/<id>, where the id comes from Wallpaper::previewSource(): previewStill().
// Runs on QML's image loader threads.
class PreviewImageProvider : public QQuickImageProvider {
public:
    PreviewImageProvider();

    QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;
};

} // namespace wallpaperx
