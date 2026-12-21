// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_color.h"

#include "background_read.h"
#include "preview_image_provider.h"

#include <QCache>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace wallpaperx {

namespace {

// Each pixel stands for a small patch of the picture: enough to tell its colours apart, quick to go over.
constexpr QSize kSampleSize(64, 36);
constexpr int kHues = 36;
// Saturation times brightness under which a pixel is grey: black, white, greys and near-greys.
constexpr double kGreyBelow = 0.12;
// A picture whose coloured pixels hold less than this, averaged over all its opaque ones, is taken as grey.
constexpr double kGreyPicture = 0.03;
// The lightness the colour is brought within, then raised until its relative luminance reaches kMinLuminance:
// near-black text on it, and it as text on the near-black ground, both reach a contrast of about 6:1.
constexpr double kMinLightness = 0.55;
constexpr double kMaxLightness = 0.8;
constexpr double kRaisedUpTo = 0.85;
constexpr double kMinLuminance = 0.28;

struct Sum {
    double weight = 0;
    double red = 0;
    double green = 0;
    double blue = 0;

    void add(double w, QRgb pixel)
    {
        weight += w;
        red += w * qRed(pixel);
        green += w * qGreen(pixel);
        blue += w * qBlue(pixel);
    }
    Sum& operator+=(const Sum& other)
    {
        weight += other.weight;
        red += other.red;
        green += other.green;
        blue += other.blue;
        return *this;
    }
    QColor mean() const { return QColor::fromRgbF(red / weight / 255, green / weight / 255, blue / weight / 255); }
};

double linear(double channel)
{
    return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
}

double luminance(const QColor& color)
{
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) + 0.0722 * linear(color.blueF());
}

QColor legible(const QColor& color)
{
    float hue = 0;
    float saturation = 0;
    float lightness = 0;
    color.getHslF(&hue, &saturation, &lightness);
    if (hue < 0) {
        hue = 0;
        saturation = 0;
    }
    double raised = std::clamp(double(lightness), kMinLightness, kMaxLightness);
    QColor out = QColor::fromHslF(hue, saturation, float(raised));
    while (luminance(out) < kMinLuminance && raised < kRaisedUpTo) {
        raised = std::min(kRaisedUpTo, raised + 0.02);
        out = QColor::fromHslF(hue, saturation, float(raised));
    }
    return out;
}

// One read at a time, apart from QML's image loaders and the library's scans.
QThreadPool* reader()
{
    static QThreadPool* const pool = unownedPool(1);
    return pool;
}

// By preview id, which names the file as the library's last scan found it: only colours read, so a picture that
// could not be read is tried again the next time it is asked for. GUI thread only.
QCache<QString, QColor>& known()
{
    static QCache<QString, QColor> cache(512);
    return cache;
}

} // namespace

std::optional<QColor> pictureColor(const QImage& picture)
{
    const QImage argb = picture.convertToFormat(QImage::Format_ARGB32);
    std::array<Sum, kHues> hues{};
    Sum all;
    for (int y = 0; y < argb.height(); ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(argb.constScanLine(y));
        for (int x = 0; x < argb.width(); ++x) {
            const QRgb pixel = line[x];
            if (qAlpha(pixel) < 128) {
                continue;
            }
            all.add(1, pixel);
            float hue = 0;
            float saturation = 0;
            float value = 0;
            QColor::fromRgb(pixel).getHsvF(&hue, &saturation, &value);
            const double colour = double(saturation) * value;
            if (hue >= 0 && colour >= kGreyBelow) {
                hues[std::min(kHues - 1, int(hue * kHues))].add(colour, pixel);
            }
        }
    }
    if (all.weight == 0) {
        return std::nullopt;
    }
    double coloured = 0;
    for (const Sum& bin : hues) {
        coloured += bin.weight;
    }
    if (coloured < kGreyPicture * all.weight) {
        return legible(all.mean());
    }
    // Each bin is judged with its two neighbours, so a hue split by a bin's edge counts whole.
    const auto around = [&hues](int bin) {
        Sum sum = hues[(bin + kHues - 1) % kHues];
        sum += hues[bin];
        sum += hues[(bin + 1) % kHues];
        return sum;
    };
    int best = 0;
    for (int bin = 1; bin < kHues; ++bin) {
        if (around(bin).weight > around(best).weight) {
            best = bin;
        }
    }
    return legible(around(best).mean());
}

class PreviewColor::Reading : public CancellingWatcher<std::optional<QColor>> {};

PreviewColor::PreviewColor(QObject* parent) : QObject(parent) {}

PreviewColor::~PreviewColor() = default;

void PreviewColor::setSource(const QUrl& source)
{
    if (source == m_source) {
        return;
    }
    m_source = source;
    emit sourceChanged();
    m_reading.reset();
    const std::optional<QString> id = previewIdOf(source);
    if (!id) {
        show(std::nullopt);
        return;
    }
    if (const QColor* kept = known().object(*id)) {
        show(*kept);
        return;
    }
    auto reading = std::make_unique<Reading>();
    // As AnimatedPreview's: only the watcher m_reading holds can finish, and it is freed once done emitting.
    connect(reading.get(), &Reading::finished, this, [this, id = *id] {
        Reading* watcher = m_reading.release();
        watcher->deleteLater();
        const std::optional<QColor> color = watcher->result();
        if (color) {
            known().insert(id, new QColor(*color));
        }
        show(color);
    });
    reading->setFuture(QtConcurrent::run(reader(), [id = *id] { return pictureColor(previewStill(id, kSampleSize)); }));
    m_reading = std::move(reading);
}

void PreviewColor::show(std::optional<QColor> color)
{
    if (color == m_color) {
        return;
    }
    m_color = color;
    emit colorChanged();
}

} // namespace wallpaperx
