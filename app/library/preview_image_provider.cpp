// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_image_provider.h"

#include "media_file.h"
#include "wpx_package.h"

#include <QBuffer>
#include <QCache>
#include <QImageIOHandler>
#include <QImageReader>
#include <QMutex>
#include <QQuickWindow>
#include <QSGTexture>

#include <algorithm>
#include <optional>
#include <utility>

namespace wallpaperx {

namespace {

// The id's file stamp is from the last library scan, so a file rewritten since keeps its id: a start is
// kept with the contents it was worked out from.
struct Known {
    AnimationStart start;
    size_t contents;
};

size_t contentsOf(const QByteArray& bytes)
{
    return qHash(bytes);
}

// By image id. Usually filled by the provider's still; a hover that comes first, or after the entry is
// let go, works the start out itself.
struct Starts {
    QMutex lock;
    QCache<QString, Known> byId{4096};
};

// Never destroyed: a hover's read on a pool thread that is never joined can still reach it at exit.
Starts& starts()
{
    static Starts* const known = new Starts;
    return *known;
}

void remember(const QString& id, size_t contents, AnimationStart start)
{
    Starts& known = starts();
    const QMutexLocker locked(&known.lock);
    known.byId.insert(id, new Known{start, contents});
}

} // namespace

PreviewStart previewStartOf(const QByteArray& bytes)
{
    QBuffer buffer;
    buffer.setData(bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    QImage first = reader.read();
    if (first.isNull() || !reader.supportsAnimation()) {
        return {{}, std::move(first)};
    }
    const qint64 framePixels = qint64(first.width()) * first.height();
    const auto next = [&reader]() -> std::optional<TimedFrame<QImage>> {
        QImage image = reader.read();
        if (image.isNull()) {
            return std::nullopt;
        }
        return TimedFrame<QImage>{std::move(image), shownForMs(reader.nextImageDelay())};
    };
    auto [start, image] = startOfAnimation(TimedFrame<QImage>{std::move(first), shownForMs(reader.nextImageDelay())}, framePixels, next, frameLook);
    // A bound can stop it just after the last frame, which ends the file as surely as a failed read.
    if (start.unfinished && start.frame >= reader.imageCount()) {
        start = {};
    }
    return {start, std::move(image)};
}

AnimationStart animationStartOf(const QString& id, const QByteArray& bytes)
{
    const size_t contents = contentsOf(bytes);
    {
        Starts& known = starts();
        const QMutexLocker locked(&known.lock);
        if (const Known* kept = known.byId.object(id); kept != nullptr && kept->contents == contents) {
            return kept->start;
        }
    }
    const AnimationStart start = previewStartOf(bytes).start;
    remember(id, contents, start);
    return start;
}

std::optional<QString> previewIdOf(const QUrl& source)
{
    const QString prefix = QStringLiteral("image://%1/").arg(QString::fromLatin1(kPreviewProviderId));
    const QString text = source.toString(QUrl::FullyEncoded);
    if (!text.startsWith(prefix)) {
        return std::nullopt;
    }
    return text.mid(prefix.size());
}

namespace {

bool opaque(const QImage& image)
{
    if (!image.hasAlphaChannel()) {
        return true;
    }
    // A copy only of a picture in neither format. Alpha is the same byte in both.
    const QImage pixels = image.format() == QImage::Format_ARGB32 ? image : image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < pixels.height(); ++y) {
        const QRgb* const line = reinterpret_cast<const QRgb*>(pixels.constScanLine(y));
        if (!std::all_of(line, line + pixels.width(), [](QRgb pixel) { return qAlpha(pixel) == 255; })) {
            return false;
        }
    }
    // Null where there was no memory for the copy.
    return !pixels.isNull();
}

// As a file again, far smaller than its pixels. Empty where there is no memory for it.
QByteArray compressed(const QImage& image)
{
    // JPEG at a third of PNG's size and a tenth of its time; its loss is seen by nobody in a still shown this small.
    return opaque(image) ? encoded(image, "JPEG", 95) : encoded(image, "PNG", 80);
}

// QML's own holds the picture for as long as the item is shown, beside the texture made of it. This one holds it
// until the first texture, and a compressed copy for those after: a second window's, or one whose scene graph was let go.
class PreviewTexture : public QQuickTextureFactory {
public:
    // On QML's loading thread, so the copy is made here: createTexture() holds up the window's drawing.
    explicit PreviewTexture(QImage image) : m_size(image.size()), m_compressed(compressed(image)), m_image(std::move(image)) {}

    QSGTexture* createTexture(QQuickWindow* window) const override
    {
        return window->createTextureFromImage(picture(Keep::IfOnlyCopy), QQuickWindow::TextureCanUseAtlas);
    }

    QSize textureSize() const override { return m_size; }
    int textureByteCount() const override { return m_size.width() * m_size.height() * 4; }

    QImage image() const override { return picture(Keep::Yes); }

private:
    enum class Keep { Yes, IfOnlyCopy };

    QImage picture(Keep keep) const
    {
        QImage image;
        {
            const QMutexLocker locked(&m_lock);
            image = keep == Keep::Yes || m_compressed.isEmpty() ? m_image : std::exchange(m_image, {});
        }
        return image.isNull() ? QImage::fromData(m_compressed) : image;
    }

    const QSize m_size;
    const QByteArray m_compressed;
    // Asked for on a render thread, and image() on any.
    mutable QMutex m_lock;
    mutable QImage m_image;
};

} // namespace

PreviewImageProvider::PreviewImageProvider()
    : QQuickImageProvider(QQuickImageProvider::Texture, QQuickImageProvider::ForceAsynchronousImageLoading)
{
}

QQuickTextureFactory* PreviewImageProvider::requestTexture(const QString& id, QSize* size, const QSize& requestedSize)
{
    QImage still = previewStill(id, requestedSize, size);
    return still.isNull() ? nullptr : new PreviewTexture(std::move(still));
}

QImage previewStill(const QString& id, const QSize& requestedSize, QSize* size)
{
    const auto location = parsePreviewImageId(id);
    if (!location) {
        return {};
    }
    auto bytes = readWallpaperEntry(location->folderPath, location->entryName, kMaxPreviewBytes);
    if (!bytes) {
        return {};
    }
    QBuffer buffer(&*bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);

    // size() and setScaledSize() are in the stored orientation; the image comes out turned.
    const bool turned = (reader.transformation() & QImageIOHandler::TransformationRotate90) != 0;
    const QSize stored = reader.size();
    const QSize full = turned ? stored.transposed() : stored;
    if (size != nullptr) {
        *size = full;
    }
    // Covers the requested box, so a cropped tile has no gap; never enlarged.
    std::optional<QSize> target;
    if (!full.isEmpty() && (requestedSize.width() > 0 || requestedSize.height() > 0)) {
        QSize box = requestedSize;
        if (box.width() <= 0) {
            box.setWidth(full.width() * box.height() / full.height());
        } else if (box.height() <= 0) {
            box.setHeight(full.height() * box.width() / full.width());
        }
        if (const QSize covering = full.scaled(box, Qt::KeepAspectRatioByExpanding); covering.width() < full.width()) {
            target = covering;
        }
    }
    if (reader.supportsAnimation()) {
        const PreviewStart start = previewStartOf(*bytes);
        remember(id, contentsOf(*bytes), start.start);
        return target ? start.image.scaled(*target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation) : start.image;
    }
    if (target) {
        reader.setScaledSize(turned ? target->transposed() : *target);
    }
    return reader.read();
}

} // namespace wallpaperx
