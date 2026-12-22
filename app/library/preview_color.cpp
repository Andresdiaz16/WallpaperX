// SPDX-License-Identifier: GPL-3.0-or-later

#include "preview_color.h"

#include "background_read.h"
#include "preview_image_provider.h"

#include <QCache>
#include <QMutex>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <numeric>
#include <utility>

namespace wallpaperx {

namespace {

// Each pixel stands for a small patch of the picture: enough to tell its colours apart, quick to go over.
constexpr QSize kSampleSize(64, 36);
constexpr int kHues = 36;
constexpr int kLightnesses = 20;
// In OKLab, whose lightness and chroma are as the eye sees them. A pixel's tint is seen from the first of a pair on, and
// whole from the second. Black hides it.
constexpr std::array kTinted{0.006, 0.02};
constexpr std::array kLit{0.12, 0.3};
// The strongest colours count whole, and the faintest tint this much: a small vivid spot does not beat a large pale one.
constexpr double kFaintCounts = 0.35;
constexpr double kStrongChroma = 0.13;
// How many of the 36 hues on either side go with a hue: as many as go by one name, for a picture's clear main colour; for
// a picture that only leans to a tint, a third of them all. The last on either side counts for half.
constexpr int kOneColour = 2;
constexpr int kOneTint = 6;
// The share of the picture a main colour covers, counted as above; and that of a tint, every pixel counting for one that is
// not black and whose chroma is no mere rounding of a grey's.
constexpr double kColourShare = 0.08;
constexpr double kTintShare = 0.3;
constexpr double kTintChroma = 0.004;
// How many of the 20 lightnesses on either side are the same colour, the last for half.
constexpr int kOneShade = 3;
// The relative luminance the colour is lightened to. Near-black text on it, and it as text on the near-black ground, both
// reach a contrast of 4.6:1, and white on it would read worse.
constexpr double kMinLuminance = 0.2;

struct Rgb {
    double red;
    double green;
    double blue;
};

double toLinear(double channel)
{
    return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
}
double fromLinear(double channel)
{
    return channel <= 0.0031308 ? channel * 12.92 : 1.055 * std::pow(channel, 1 / 2.4) - 0.055;
}

// https://bottosson.github.io/posts/oklab/, whose numbers these are.
struct Oklab {
    double lightness = 0;
    double a = 0;
    double b = 0;

    double chroma() const { return std::hypot(a, b); }
};

Oklab oklabOf(QRgb pixel)
{
    const double red = toLinear(qRed(pixel) / 255.0);
    const double green = toLinear(qGreen(pixel) / 255.0);
    const double blue = toLinear(qBlue(pixel) / 255.0);
    const double l = std::cbrt(0.4122214708 * red + 0.5363325363 * green + 0.0514459929 * blue);
    const double m = std::cbrt(0.2119034982 * red + 0.6806995451 * green + 0.1073969566 * blue);
    const double s = std::cbrt(0.0883024619 * red + 0.2817188376 * green + 0.6299787005 * blue);
    return {0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s, 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
            0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s};
}

// Linear, and outside 0 to 1 where the screen cannot show it.
Rgb linearOf(const Oklab& color)
{
    const auto cube = [](double x) { return x * x * x; };
    const double l = cube(color.lightness + 0.3963377774 * color.a + 0.2158037573 * color.b);
    const double m = cube(color.lightness - 0.1055613458 * color.a - 0.0638541728 * color.b);
    const double s = cube(color.lightness - 0.0894841775 * color.a - 1.2914855480 * color.b);
    return {4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s, -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
            -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s};
}

struct Sum {
    double weight = 0;
    Oklab color;

    // `more` times `w`.
    void add(double w, const Sum& more)
    {
        weight += w * more.weight;
        color.lightness += w * more.color.lightness;
        color.a += w * more.color.a;
        color.b += w * more.color.b;
    }
    Oklab mean() const { return {color.lightness / weight, color.a / weight, color.b / weight}; }
};

// Colours by lightness, darkest first.
using Shades = std::array<Sum, kLightnesses>;

int shadeOf(const Oklab& color)
{
    return std::clamp(int(color.lightness * kLightnesses), 0, kLightnesses - 1);
}

double weightOf(const Shades& shades)
{
    return std::accumulate(shades.begin(), shades.end(), 0.0, [](double sum, const Sum& one) { return sum + one.weight; });
}

// Of those that lie together, the ones that cover the most, a light one counting for more than a dark one.
Sum mainShade(const Shades& shades)
{
    Sum best;
    for (int middle = 0; middle < kLightnesses; ++middle) {
        Sum sum;
        for (int i = std::max(0, middle - kOneShade); i <= std::min(kLightnesses - 1, middle + kOneShade); ++i) {
            sum.add(std::abs(i - middle) == kOneShade ? 0.5 : 1, shades[i]);
        }
        // Its lightness is already times its weight, and none for black, which is there all the same.
        if (best.weight == 0 || sum.color.lightness > best.color.lightness) {
            best = sum;
        }
    }
    return best;
}

// A picture's pixels by hue and lightness.
class Wheel {
public:
    void add(double weight, const Oklab& color)
    {
        const double turn = std::atan2(color.b, color.a) / (2 * std::numbers::pi);
        const int hue = std::min(kHues - 1, int((turn < 0 ? turn + 1 : turn) * kHues));
        m_hues[hue][shadeOf(color)].add(weight, {1, color});
    }
    // The shades of the hue that weighs the most with those `beside` it.
    Shades heaviest(int beside) const
    {
        Shades best{};
        double most = 0;
        for (int hue = 0; hue < kHues; ++hue) {
            Shades shades{};
            for (int i = -beside; i <= beside; ++i) {
                const Shades& one = m_hues[(hue + i + kHues) % kHues];
                for (int shade = 0; shade < kLightnesses; ++shade) {
                    shades[shade].add(std::abs(i) == beside ? 0.5 : 1, one[shade]);
                }
            }
            if (const double weight = weightOf(shades); weight > most) {
                best = shades;
                most = weight;
            }
        }
        return best;
    }

private:
    std::array<Shades, kHues> m_hues{};
};

// From 0 at the first of `between` to 1 at the second.
double ramp(double x, const std::array<double, 2>& between)
{
    const double t = std::clamp((x - between[0]) / (between[1] - between[0]), 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

// How much of a pixel's colour is seen, from 0 to 1.
double seen(const Oklab& pixel)
{
    const double chroma = pixel.chroma();
    return ramp(chroma, kTinted) * ramp(pixel.lightness, kLit) * std::lerp(kFaintCounts, 1.0, std::min(1.0, chroma / kStrongChroma));
}

double luminance(const Rgb& linear)
{
    return 0.2126 * linear.red + 0.7152 * linear.green + 0.0722 * linear.blue;
}

// `color` as it is, or, too dark to be seen, as it would be under more light: its chroma grows with its lightness, as far as
// the screen can show, so it turns neither grey nor pale.
QColor legible(Oklab color)
{
    // Black has no light to be given more of.
    color.lightness = std::max(color.lightness, 0.01);
    const double light = std::max(1.0, std::cbrt(kMinLuminance / std::max(1e-6, luminance(linearOf(color)))));
    color = {color.lightness * light, color.a * light, color.b * light};
    // Weaker until the screen can show it, and lighter where that made it darker: white is both, so this ends.
    while (true) {
        const Rgb out = linearOf(color);
        const auto [least, most] = std::minmax({out.red, out.green, out.blue});
        if (least < -0.002 || most > 1.002) {
            color.a *= 0.98;
            color.b *= 0.98;
            color.lightness = std::min(color.lightness, 1.0);
        } else if (luminance(out) < kMinLuminance) {
            color.lightness += 0.005;
        } else {
            const auto channel = [](double linear) { return float(fromLinear(std::clamp(linear, 0.0, 1.0))); };
            return QColor::fromRgbF(channel(out.red), channel(out.green), channel(out.blue));
        }
    }
}

// One read at a time, apart from QML's image loaders and the library's scans. So a second read of the same preview begins
// only once the first has kept its answer.
QThreadPool* reader()
{
    static QThreadPool* const pool = unownedPool(1);
    return pool;
}

// By preview id, which names the file as the library's last scan found it: only pictures read, so one that could not
// be is tried again the next time it is asked for. Nothing in it for one with nothing to see.
struct Known {
    QMutex mutex;
    QCache<QString, std::optional<QColor>> colors{512};
};

Known& known()
{
    // Never destroyed: a read can still be running at exit.
    static Known* const kept = new Known;
    return *kept;
}

std::optional<std::optional<QColor>> knownColor(const QString& id)
{
    Known& all = known();
    const QMutexLocker lock(&all.mutex);
    if (const std::optional<QColor>* const color = all.colors.object(id)) {
        return std::optional<std::optional<QColor>>(std::in_place, *color);
    }
    return std::nullopt;
}

std::optional<QColor> readColor(const QString& id)
{
    if (const auto kept = knownColor(id)) {
        return *kept;
    }
    const QImage still = previewStill(id, kSampleSize);
    const std::optional<QColor> color = pictureColor(still);
    if (!still.isNull()) {
        Known& all = known();
        const QMutexLocker lock(&all.mutex);
        all.colors.insert(id, new std::optional<QColor>(color));
    }
    return color;
}

} // namespace

std::optional<QColor> pictureColor(const QImage& picture)
{
    const QImage argb = picture.convertToFormat(QImage::Format_ARGB32);
    // Every pixel, as much as its colour is seen; those with any tint, however faint; and all as greys.
    Wheel colours;
    Wheel tints;
    Shades greys{};
    double opaque = 0;
    for (int y = 0; y < argb.height(); ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(argb.constScanLine(y));
        for (int x = 0; x < argb.width(); ++x) {
            const QRgb pixel = line[x];
            if (qAlpha(pixel) < 128) {
                continue;
            }
            const Oklab color = oklabOf(pixel);
            ++opaque;
            // Never nothing, or a black picture would have no grey.
            const double lit = std::max(1e-6, ramp(color.lightness, kLit));
            greys[shadeOf(color)].add(lit, {1, {color.lightness, 0, 0}});
            if (const double weight = seen(color); weight > 0) {
                colours.add(weight, color);
            }
            if (color.chroma() >= kTintChroma && color.lightness >= kLit[0]) {
                tints.add(1, color);
            }
        }
    }
    if (opaque == 0) {
        return std::nullopt;
    }
    if (const Shades colour = colours.heaviest(kOneColour); weightOf(colour) >= kColourShare * opaque) {
        return legible(mainShade(colour).mean());
    }
    if (const Shades tint = tints.heaviest(kOneTint); weightOf(tint) >= kTintShare * opaque) {
        return legible(mainShade(tint).mean());
    }
    return legible(mainShade(greys).mean());
}

class PreviewColor::Reading : public CancellingWatcher<Answer> {};

PreviewColor::PreviewColor(QObject* parent) : QObject(parent) {}

PreviewColor::~PreviewColor() = default;

void PreviewColor::follow(std::optional<QUrl> source)
{
    if (source == m_source) {
        return;
    }
    m_source = std::move(source);
    emit sourceChanged();
    m_reading.reset();
    if (!m_source) {
        show(std::nullopt);
        return;
    }
    const std::optional<QString> id = previewIdOf(*m_source);
    if (!id) {
        show(Answer());
        return;
    }
    if (const std::optional<Answer> kept = knownColor(*id)) {
        show(kept);
        return;
    }
    auto reading = std::make_unique<Reading>();
    // As AnimatedPreview's: only the watcher m_reading holds can finish, and it is freed once done emitting.
    connect(reading.get(), &Reading::finished, this, [this] {
        Reading* watcher = m_reading.release();
        watcher->deleteLater();
        show(watcher->result());
    });
    reading->setFuture(QtConcurrent::run(reader(), readColor, *id));
    m_reading = std::move(reading);
}

void PreviewColor::show(std::optional<Answer> answer)
{
    if (answer == m_answer) {
        return;
    }
    m_answer = answer;
    emit colorChanged();
}

} // namespace wallpaperx
