// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>

#include <memory>
#include <variant>

namespace wallpaperx {

struct AnimationStart;

// Plays an animated preview (a GIF) while it can be seen and is not `paused`. Once it cannot be seen, the item
// hidden, or its window minimised, hidden or for any other reason off the screen, it stands still at once, and
// after a few seconds unseen holds neither the file's bytes nor a frame and reads nothing; it begins anew once it
// can. The wait outlasts a stall of the desktop, which Qt on Wayland also reports as the window going off the
// screen. One covered by another window is still on the screen as far as KWin tells.
//
// AnimatedImage cannot be used: it takes no image provider, and reads a file URL on the GUI thread, where a
// slow or vanished Steam folder would stall the window. Here the bytes are read, and the first frame to draw
// chosen, on a pool thread by the provider's own rules (readWallpaperEntry(), animationStartOf()), and only
// then decoded, frame by frame, on the GUI thread; each frame is handed to the scene graph at its own size,
// and scaled there. Draws nothing until the first frame, and nothing at all for a preview that is not a GIF or
// has one frame. Starts on the frame the still shows, or past the search's bounds on the first frame not
// blank, and never draws one before it, at the start or on a loop.
class AnimatedPreview : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    // A Wallpaper's previewSource.
    Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
    // Covers the item, cut at the edges, as a tile does; otherwise fits inside it.
    Q_PROPERTY(bool crop READ crop WRITE setCrop NOTIFY cropChanged)
    // Stays on the frame it is at, decoding nothing, and goes on from there after. A file not read yet waits too.
    Q_PROPERTY(bool paused READ paused WRITE setPaused NOTIFY pausedChanged)
    // A frame is drawn: a still picture beneath can be hidden.
    Q_PROPERTY(bool shown READ shown NOTIFY shownChanged)

public:
    explicit AnimatedPreview(QQuickItem* parent = nullptr);
    ~AnimatedPreview() override;

    QUrl source() const { return m_source; }
    void setSource(const QUrl& source);
    bool crop() const { return m_crop; }
    void setCrop(bool crop);
    bool paused() const { return m_paused; }
    void setPaused(bool paused);
    bool shown() const;

signals:
    void sourceChanged();
    void cropChanged();
    void pausedChanged();
    void shownChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData* data) override;
    void geometryChange(const QRectF& now, const QRectF& before) override;
    void itemChange(ItemChange change, const ItemChangeData& data) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    // The file not read, or let go of.
    struct Idle {};
    // Read, and nothing in it moves, or it could not be: only another source is worth a read.
    struct Still {};
    class Reading;
    struct Playing;

    // Brings the state to what the source, `paused` and whether this can be seen ask for, after any of them changed.
    void follow();
    void letGo();
    void read();
    void play(QByteArray bytes, AnimationStart start);

    QUrl m_source;
    bool m_crop = false;
    bool m_paused = false;
    // The window whose expose events come through eventFilter().
    QPointer<QQuickWindow> m_watched;
    // Runs while a file read or being read is unseen; lets go of it when it ends.
    QTimer m_unseen;
    std::variant<Idle, Still, std::unique_ptr<Reading>, std::unique_ptr<Playing>> m_state;
};

} // namespace wallpaperx
