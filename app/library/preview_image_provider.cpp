// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_image_provider.h"

#include "wpx_package.h"

#include <QBuffer>
#include <QCache>
#include <QImageIOHandler>
#include <QImageReader>
#include <QMutex>

#include <algorithm>
#include <deque>
#include <optional>
#include <utility>

namespace wallpaperx {

namespace {

// How far into an animation the start may be: by its own timing, and by pixels decoded, which bounds
// the work for a large GIF.
constexpr int kStartWithinMs = 3000;
constexpr qint64 kStartWithinPixels = 32 << 20;
constexpr int kFadeMs = 1000;
// A frame this close to the brightest of the fade window ends the fade.
constexpr double kNearBrightest = 0.9;
// Frames kept while a fade is read. Past it the earliest are let go, so the start moves later in the fade.
constexpr qint64 kKeptPixels = 8 << 20;

// Of the frame just read. Browsers show a frame given no length, or 10 ms or less, for 100 ms.
int lengthOf(const QImageReader& reader)
{
    const int ms = reader.nextImageDelay();
    return ms <= 10 ? 100 : ms;
}

struct Candidate {
    int frame;
    double brightness;
    QImage image;
};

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

// Reads on for kFadeMs after the first frame that is not blank, far enough to finish a fade, whose
// brightness rises in steps with plateaus between, so "the first frame no brighter than the one before"
// would stop inside it. Starting on the first frame near the brightest rather than on the brightest keeps
// a scene that only varies a little from losing its first second on every loop.
PreviewStart previewStartOf(const QByteArray& bytes)
{
    QBuffer buffer;
    buffer.setData(bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    PreviewStart first{{}, reader.read()};
    if (first.image.isNull() || !reader.supportsAnimation() || !frameLook(first.image).blank) {
        return first;
    }
    const qint64 framePixels = qint64(first.image.width()) * first.image.height();
    qint64 decoded = framePixels;
    int startsAt = lengthOf(reader);
    std::optional<int> litAt;
    // The frames that can still be the start, in order: each brighter than every lit frame before it, and
    // all within kNearBrightest of the last, the brightest so far. The start is the first left.
    std::deque<Candidate> candidates;
    int frame = 1;
    bool ended = false;
    for (; startsAt <= kStartWithinMs && decoded + framePixels <= kStartWithinPixels &&
           (!litAt || startsAt <= *litAt + kFadeMs);
         ++frame) {
        QImage image = reader.read();
        if (image.isNull()) {
            ended = true;
            break;
        }
        decoded += framePixels;
        const int at = std::exchange(startsAt, startsAt + lengthOf(reader));
        const FrameLook look = frameLook(image);
        if (look.blank || (!candidates.empty() && look.brightness <= candidates.back().brightness)) {
            continue;
        }
        litAt = litAt.value_or(at);
        while (!candidates.empty() && (candidates.front().brightness < kNearBrightest * look.brightness ||
                                       qint64(candidates.size() + 1) * framePixels > kKeptPixels)) {
            candidates.pop_front();
        }
        candidates.push_back({frame, look.brightness, std::move(image)});
    }
    if (!candidates.empty()) {
        return {{candidates.front().frame}, std::move(candidates.front().image)};
    }
    // A bound can stop it just after the last frame, which ends the file as surely as a failed read.
    if (!ended && frame < reader.imageCount()) {
        first.start = {frame, true};
    }
    return first;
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

PreviewImageProvider::PreviewImageProvider()
    : QQuickImageProvider(QQuickImageProvider::Image, QQuickImageProvider::ForceAsynchronousImageLoading)
{
}

QImage PreviewImageProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize)
{
    return previewStill(id, requestedSize, size);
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
