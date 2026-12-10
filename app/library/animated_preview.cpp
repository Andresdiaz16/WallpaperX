// SPDX-License-Identifier: GPL-2.0-or-later

#include "animated_preview.h"

#include "wpx_package.h"

#include <QBuffer>
#include <QFutureWatcher>
#include <QMovie>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <expected>
#include <optional>
#include <utility>

namespace wallpaperx {

// Destroyed in reverse: the movie before the buffer it reads, the buffer before the bytes.
struct AnimatedPreview::Playing {
    explicit Playing(QByteArray data) : bytes(std::move(data)), buffer(&bytes), movie(&buffer) {}

    QByteArray bytes;
    QBuffer buffer;
    QMovie movie;
    // A frame has arrived; and one has that the scene graph has not taken yet.
    bool painted = false;
    bool fresh = false;
};

// Dropping it cancels its read, and a cancelled read that has not started never does.
class AnimatedPreview::Reading : public QFutureWatcher<std::expected<QByteArray, QString>> {
public:
    ~Reading() override { future().cancel(); }
};

namespace {

std::optional<PreviewLocation> locationOf(const QUrl& source)
{
    const QString prefix = QStringLiteral("image://%1/").arg(QString::fromLatin1(kPreviewProviderId));
    const QString text = source.toString(QUrl::FullyEncoded);
    if (!text.startsWith(prefix)) {
        return std::nullopt;
    }
    auto location = parsePreviewImageId(text.mid(prefix.size()));
    // Only a GIF is read: a still preview would be read again for nothing each time it is looked at.
    if (!location || !location->entryName.endsWith(QStringLiteral(".gif"), Qt::CaseInsensitive)) {
        return std::nullopt;
    }
    return location;
}

// A pointer crossing a row of tiles queues a read per tile, and those of the tiles it has left are
// cancelled while they wait, so at most kReaders run that nobody wants, each up to kMaxPreviewBytes. A
// read stuck on a stalled folder holds one of them; the others keep serving.
// Never destroyed: ~QThreadPool waits for running reads, so owning it would let a stuck one hang exit.
QThreadPool* readers()
{
    constexpr int kReaders = 4;
    static QThreadPool* const pool = [] {
        auto* created = new QThreadPool;
        created->setMaxThreadCount(kReaders);
        return created;
    }();
    return pool;
}

} // namespace

AnimatedPreview::AnimatedPreview(QQuickItem* parent) : QQuickItem(parent)
{
    setFlag(ItemHasContents);
}

AnimatedPreview::~AnimatedPreview() = default;

void AnimatedPreview::setSource(const QUrl& source)
{
    if (source == m_source) {
        return;
    }
    m_source = source;
    emit sourceChanged();
    start();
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

bool AnimatedPreview::shown() const
{
    const auto* playing = std::get_if<std::unique_ptr<Playing>>(&m_state);
    return playing != nullptr && (*playing)->painted;
}

void AnimatedPreview::start()
{
    const bool wasShown = shown();
    m_state = std::monostate{};
    if (wasShown) {
        emit shownChanged();
        update();
    }
    const auto location = locationOf(m_source);
    if (!location) {
        return;
    }
    auto reading = std::make_unique<Reading>();
    // Only the watcher m_state holds can finish: one replaced is destroyed, and its signal with it.
    connect(reading.get(), &Reading::finished, this, [this] {
        // Freed later, not here: it is still emitting.
        Reading* watcher = std::get<std::unique_ptr<Reading>>(m_state).release();
        watcher->deleteLater();
        m_state = std::monostate{};
        if (auto bytes = watcher->result()) {
            play(std::move(*bytes));
        }
    });
    reading->setFuture(QtConcurrent::run(readers(), [location = *location] {
        return readWallpaperEntry(location.folderPath, location.entryName, kMaxPreviewBytes);
    }));
    m_state = std::move(reading);
}

void AnimatedPreview::play(QByteArray bytes)
{
    auto playing = std::make_unique<Playing>(std::move(bytes));
    QMovie& movie = playing->movie;
    movie.setCacheMode(QMovie::CacheNone);
    if (!movie.isValid() || movie.frameCount() == 1) {
        return;
    }
    connect(&movie, &QMovie::frameChanged, this, [this] {
        auto& current = std::get<std::unique_ptr<Playing>>(m_state);
        current->fresh = true;
        if (!current->painted) {
            current->painted = true;
            emit shownChanged();
        }
        update();
    });
    m_state = std::move(playing);
    std::get<std::unique_ptr<Playing>>(m_state)->movie.start();
}

void AnimatedPreview::geometryChange(const QRectF& now, const QRectF& before)
{
    QQuickItem::geometryChange(now, before);
    if (now.size() != before.size()) {
        update();
    }
}

// Runs on the render thread with the GUI thread blocked, so the movie holds still while it is read.
QSGNode* AnimatedPreview::updatePaintNode(QSGNode* old, UpdatePaintNodeData*)
{
    auto* node = static_cast<QSGImageNode*>(old);
    auto* playing = std::get_if<std::unique_ptr<Playing>>(&m_state);
    if (playing == nullptr || !(*playing)->painted || width() <= 0 || height() <= 0) {
        delete node;
        return nullptr;
    }
    Playing& movie = **playing;
    if (node == nullptr || movie.fresh) {
        const QImage frame = movie.movie.currentImage();
        if (frame.isNull() && node == nullptr) {
            return nullptr;
        }
        if (!frame.isNull()) {
            if (node == nullptr) {
                node = window()->createImageNode();
                node->setFiltering(QSGTexture::Linear);
            }
            // Whether setTexture() deletes an owned texture it replaces is not documented: owning none
            // across the swap makes the old one this code's to delete.
            std::unique_ptr<QSGTexture> replaced(node->texture());
            node->setOwnsTexture(false);
            node->setTexture(window()->createTextureFromImage(frame));
            node->setOwnsTexture(true);
        }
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
