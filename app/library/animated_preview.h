// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QQuickItem>
#include <QUrl>

#include <memory>
#include <variant>

namespace wallpaperx {

struct AnimationStart;

// Plays an animated preview (a GIF) for as long as it exists: QML creates one only while the preview
// is looked at, and destroying it stops the decoding and frees the file's bytes. AnimatedImage cannot
// be used: it takes no image provider, and reads a file URL on the GUI thread, where a slow or vanished
// Steam folder would stall the window. Here the bytes are read, and the first frame to draw chosen, on a
// pool thread by the provider's own rules (readWallpaperEntry(), animationStartOf()), and only then
// decoded, frame by frame, on the GUI thread; each frame is
// handed to the scene graph at its own size, and scaled there. Draws nothing until the first frame, and
// nothing at all for a preview that is not a GIF or has one frame. Starts on the frame the still shows,
// or past the search's bounds on the first frame not blank, and never draws one before it, at the start or
// on a loop.
class AnimatedPreview : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    // A Wallpaper's previewSource.
    Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
    // Covers the item, cut at the edges, as a tile does; otherwise fits inside it.
    Q_PROPERTY(bool crop READ crop WRITE setCrop NOTIFY cropChanged)
    // A frame is drawn: a still picture beneath can be hidden.
    Q_PROPERTY(bool shown READ shown NOTIFY shownChanged)

public:
    explicit AnimatedPreview(QQuickItem* parent = nullptr);
    ~AnimatedPreview() override;

    QUrl source() const { return m_source; }
    void setSource(const QUrl& source);
    bool crop() const { return m_crop; }
    void setCrop(bool crop);
    bool shown() const;

signals:
    void sourceChanged();
    void cropChanged();
    void shownChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData* data) override;
    void geometryChange(const QRectF& now, const QRectF& before) override;

private:
    struct Playing;
    class Reading;

    void start();
    void play(QByteArray bytes, AnimationStart start);

    QUrl m_source;
    bool m_crop = false;
    // Nothing to play, the file being read, or the movie playing.
    std::variant<std::monostate, std::unique_ptr<Reading>, std::unique_ptr<Playing>> m_state;
};

} // namespace wallpaperx
