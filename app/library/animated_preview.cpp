// SPDX-License-Identifier: GPL-3.0-or-later

#include "animated_preview.h"

#include "background_read.h"
#include "preview_image_provider.h"
#include "wpx_package.h"

#include <QBuffer>
#include <QMovie>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QtConcurrent/QtConcurrentRun>

#include <expected>
#include <optional>
#include <utility>

namespace wallpaperx {

// Destroyed in reverse: the movie before the buffer it reads, the buffer before the bytes.
struct AnimatedPreview::Playing {
    Playing(QByteArray data, AnimationStart start)
        : bytes(std::move(data)), buffer(&bytes), movie(&buffer), first(start.frame), looking(start.unfinished)
    {
    }

    QByteArray bytes;
    QBuffer buffer;
    QMovie movie;
    // Frames before it are never drawn. While looking it is the next frame to judge, and moves past each
    // blank one until the first that is not, which ends the looking.
    int first;
    bool looking;
    // The last frame drawn, null before one is; and whether the scene graph has taken it yet. Never the
    // movie's current frame, which can be one passed over.
    QImage frame;
    bool fresh = false;
};

namespace {

// QMovie times a frame by the speed when it reads it: frames passed over are read at this one, so they go
// at once rather than holding the last frame drawn. An animation drawn from its first frame stays at 100.
constexpr int kPassingOver = 1'000'000;

struct Loaded {
    QByteArray bytes;
    AnimationStart start;
};

} // namespace

class AnimatedPreview::Reading : public CancellingWatcher<std::expected<Loaded, QString>> {};

namespace {

struct Source {
    QString id;
    PreviewLocation location;
};

std::optional<Source> sourceOf(const QUrl& source)
{
    std::optional<QString> id = previewIdOf(source);
    if (!id) {
        return std::nullopt;
    }
    auto location = parsePreviewImageId(*id);
    // Only a GIF is read: a still preview would be read again for nothing each time it is looked at.
    if (!location || !location->entryName.endsWith(QStringLiteral(".gif"), Qt::CaseInsensitive)) {
        return std::nullopt;
    }
    return Source{std::move(*id), std::move(*location)};
}

// A pointer crossing a row of tiles queues a read per tile, and those of the tiles it has left are
// cancelled while they wait, so at most kReaders run that nobody wants, each up to kMaxPreviewBytes. A
// read stuck on a stalled folder holds one of them; the others keep serving.
QThreadPool* readers()
{
    constexpr int kReaders = 4;
    static QThreadPool* const pool = unownedPool(kReaders);
    return pool;
}

} // namespace

AnimatedPreview::AnimatedPreview(QQuickItem* parent) : QQuickItem(parent)
{
    setFlag(ItemHasContents);
    // Well past the 100 ms without a frame callback after which Qt on Wayland calls a window unexposed.
    constexpr int kLetGoAfterMs = 3000;
    m_unseen.setSingleShot(true);
    m_unseen.setInterval(kLetGoAfterMs);
    connect(&m_unseen, &QTimer::timeout, this, [this] {
        // A read that ended Still holds nothing, and kept would spare reading it again.
        if (!std::holds_alternative<Still>(m_state)) {
            letGo();
        }
    });
}

AnimatedPreview::~AnimatedPreview() = default;

void AnimatedPreview::setSource(const QUrl& source)
{
    if (source == m_source) {
        return;
    }
    m_source = source;
    emit sourceChanged();
    letGo();
    follow();
}

void AnimatedPreview::setCrop(bool crop)
{
    if (crop == m_crop) {
        return;
    }
    m_crop = crop;
    emit cropChanged();
    update();
}

void AnimatedPreview::setPaused(bool paused)
{
    if (paused == m_paused) {
        return;
    }
    m_paused = paused;
    emit pausedChanged();
    follow();
}

bool AnimatedPreview::shown() const
{
    const auto* playing = std::get_if<std::unique_ptr<Playing>>(&m_state);
    return playing != nullptr && !(*playing)->frame.isNull();
}

void AnimatedPreview::follow()
{
    const bool seen = isVisible() && window() != nullptr && window()->isExposed();
    const bool holding = !std::holds_alternative<Idle>(m_state) && !std::holds_alternative<Still>(m_state);
    if (seen || !holding) {
        m_unseen.stop();
    } else if (!m_unseen.isActive()) {
        m_unseen.start();
    }
    const bool standing = m_paused || !seen;
    if (const auto* playing = std::get_if<std::unique_ptr<Playing>>(&m_state)) {
        QMovie& movie = (*playing)->movie;
        // Asked of its state: a movie past its last loop would start again.
        if (movie.state() == (standing ? QMovie::Running : QMovie::Paused)) {
            movie.setPaused(standing);
        }
    } else if (std::holds_alternative<Idle>(m_state) && !standing) {
        read();
    }
}

void AnimatedPreview::letGo()
{
    const bool wasShown = shown();
    m_state = Idle{};
    if (wasShown) {
        emit shownChanged();
        update();
    }
}

void AnimatedPreview::read()
{
    auto source = sourceOf(m_source);
    if (!source) {
        m_state = Still{};
        return;
    }
    auto reading = std::make_unique<Reading>();
    // Only the watcher m_state holds can finish: one replaced is destroyed, and its signal with it.
    connect(reading.get(), &Reading::finished, this, [this] {
        // Freed later, not here: it is still emitting.
        Reading* watcher = std::get<std::unique_ptr<Reading>>(m_state).release();
        watcher->deleteLater();
        m_state = Still{};
        if (auto loaded = watcher->result()) {
            play(std::move(loaded->bytes), loaded->start);
        }
    });
    reading->setFuture(QtConcurrent::run(readers(), [source = std::move(*source)]() -> std::expected<Loaded, QString> {
        auto bytes = readWallpaperEntry(source.location.folderPath, source.location.entryName, kMaxPreviewBytes);
        if (!bytes) {
            return std::unexpected(std::move(bytes.error()));
        }
        const AnimationStart start = animationStartOf(source.id, *bytes);
        return Loaded{std::move(*bytes), start};
    }));
    m_state = std::move(reading);
}

void AnimatedPreview::play(QByteArray bytes, AnimationStart start)
{
    auto playing = std::make_unique<Playing>(std::move(bytes), start);
    QMovie& movie = playing->movie;
    movie.setCacheMode(QMovie::CacheNone);
    const int frames = movie.frameCount();
    // Without a count the loop's end cannot be foreseen, and the frames passed over there would hold the last
    // one drawn: the still is left instead.
    if (!movie.isValid() || frames == 1 || (start.frame > 0 && frames <= 0)) {
        return;
    }
    movie.setSpeed(start.frame > 0 || start.unfinished ? kPassingOver : 100);
    connect(&movie, &QMovie::frameChanged, this, [this, frames](int frame) {
        Playing& current = *std::get<std::unique_ptr<Playing>>(m_state);
        bool drawn = frame >= current.first;
        if (drawn && current.looking) {
            if (previewFrameBlank(current.movie.currentImage())) {
                drawn = false;
                // Blank to the end: every frame is drawn from the next loop on.
                const bool last = frame + 1 >= frames;
                current.first = last ? 0 : frame + 1;
                current.looking = !last;
            } else {
                current.looking = false;
            }
        }
        const int next = frame + 1 >= frames ? 0 : frame + 1;
        // While looking, the next frame may be blank too.
        current.movie.setSpeed(current.looking || next < current.first ? kPassingOver : 100);
        if (!drawn) {
            return;
        }
        const bool wasShown = !current.frame.isNull();
        current.frame = current.movie.currentImage();
        current.fresh = true;
        if (!wasShown) {
            emit shownChanged();
        }
        update();
    });
    m_state = std::move(playing);
    std::get<std::unique_ptr<Playing>>(m_state)->movie.start();
    // Paused while the file was read.
    follow();
}

void AnimatedPreview::itemChange(ItemChange change, const ItemChangeData& data)
{
    QQuickItem::itemChange(change, data);
    if (change == ItemSceneChange) {
        if (m_watched) {
            m_watched->removeEventFilter(this);
        }
        m_watched = data.window;
        if (m_watched) {
            m_watched->installEventFilter(this);
        }
    }
    if (change == ItemSceneChange || change == ItemVisibleHasChanged) {
        follow();
    }
}

// Not QWindow::visibility: on Wayland it never says minimised, while the window is no longer exposed.
bool AnimatedPreview::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::Expose) {
        follow();
    }
    return QQuickItem::eventFilter(watched, event);
}

void AnimatedPreview::geometryChange(const QRectF& now, const QRectF& before)
{
    QQuickItem::geometryChange(now, before);
    if (now.size() != before.size()) {
        update();
    }
}

// Runs on the render thread with the GUI thread blocked, so the frame holds still while it is read.
QSGNode* AnimatedPreview::updatePaintNode(QSGNode* old, UpdatePaintNodeData*)
{
    auto* node = static_cast<QSGImageNode*>(old);
    auto* playing = std::get_if<std::unique_ptr<Playing>>(&m_state);
    if (playing == nullptr || (*playing)->frame.isNull() || width() <= 0 || height() <= 0) {
        delete node;
        return nullptr;
    }
    Playing& movie = **playing;
    if (node == nullptr || movie.fresh) {
        if (node == nullptr) {
            node = window()->createImageNode();
            node->setFiltering(QSGTexture::Linear);
        }
        // Whether setTexture() deletes an owned texture it replaces is not documented: owning none
        // across the swap makes the old one this code's to delete.
        std::unique_ptr<QSGTexture> replaced(node->texture());
        node->setOwnsTexture(false);
        node->setTexture(window()->createTextureFromImage(movie.frame));
        node->setOwnsTexture(true);
        movie.fresh = false;
    }

    const QSizeF box(width(), height());
    const QSizeF image = node->texture()->textureSize();
    if (m_crop) {
        // The middle of the frame, of the item's shape.
        const QSizeF seen = box.scaled(image, Qt::KeepAspectRatio);
        node->setRect(QRectF(QPointF(0, 0), box));
        node->setSourceRect(
            QRectF(QPointF((image.width() - seen.width()) / 2, (image.height() - seen.height()) / 2), seen));
    } else {
        const QSizeF drawn = image.scaled(box, Qt::KeepAspectRatio);
        node->setRect(
            QRectF(QPointF((box.width() - drawn.width()) / 2, (box.height() - drawn.height()) / 2), drawn));
        node->setSourceRect(QRectF(QPointF(0, 0), image));
    }
    return node;
}

} // namespace wallpaperx
