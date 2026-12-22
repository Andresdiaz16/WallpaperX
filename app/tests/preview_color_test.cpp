// SPDX-License-Identifier: GPL-3.0-or-later

// app/library/preview_color.cpp: the colour a wallpaper is known by. No bus. Goals S15.1341-S15.1343 in GOALS.md.

#include "media_fixtures.h"
#include "preview_color.h"
#include "wpx_package.h"

#include <QGuiApplication>
#include <QTemporaryDir>

#include <cmath>

using namespace wallpaperx;
using namespace wallpaperx::apptest;
using wallpaperx::testing::notVerified;

namespace {

constexpr int kWaitMs = 10000;

QString nameOf(const std::optional<QColor>& colour) {
    return colour ? colour->name() : QStringLiteral("none");
}

double luminance(const QColor& colour) {
    const auto linear = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    return 0.2126 * linear(colour.redF()) + 0.7152 * linear(colour.greenF()) + 0.0722 * linear(colour.blueF());
}

double contrast(const QColor& a, const QColor& b) {
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

// `parts` side by side, each as wide as its number says.
QImage bands(std::initializer_list<std::pair<QColor, int>> parts) {
    int width = 0;
    for (const auto& [colour, share] : parts) width += share;
    QImage image(width, 36, QImage::Format_ARGB32);
    int x = 0;
    for (const auto& [colour, share] : parts) {
        for (int end = x + share; x < end; ++x) {
            for (int y = 0; y < 36; ++y) image.setPixelColor(x, y, colour);
        }
    }
    return image;
}

// S15.1341
void mainColour() {
    const QColor clear(255, 0, 0, 0);
    struct Case {
        const char* what;
        QImage picture;
        QColor like;
        // How far each channel may be from it.
        int within;
    };
    const Case cases[] = {
        {"a strong blue beside black", bands({{QColor(60, 140, 235), 40}, {Qt::black, 60}}), QColor(60, 140, 235), 3},
        {"a dull brown", bands({{QColor(140, 125, 110), 70}, {QColor(60, 60, 60), 30}}), QColor(140, 125, 110), 3},
        {"a pale tint with a small red spot", bands({{QColor(176, 196, 190), 90}, {QColor(230, 20, 30), 10}}), QColor(176, 196, 190), 3},
        {"a faint slate over most of it", bands({{QColor(125, 130, 135), 60}, {QColor(20, 20, 20), 40}}), QColor(125, 130, 135), 2},
        {"light grey on black", bands({{QColor(200, 200, 200), 30}, {Qt::black, 70}}), QColor(200, 200, 200), 3},
        {"white all over", bands({{Qt::white, 100}}), QColor(255, 255, 255), 3},
        // Black has no colour of its own to be read: a grey, as light as one must be.
        {"black all over", bands({{Qt::black, 100}}), QColor(125, 125, 125), 3},
        {"a green with see-through red beside it", bands({{QColor(60, 160, 80), 30}, {clear, 70}}), QColor(60, 160, 80), 3},
        // Under more light: brighter, and as red as before.
        {"a dark red", bands({{QColor(70, 8, 10), 80}, {Qt::black, 20}}), QColor(233, 46, 49), 16},
    };
    for (const Case& c : cases) {
        // GOAL: S15.1341 -- a wallpaper's colour is the one that covers the most of it, dull ones and greys too: no small vivid spot,
        //       no colour from behind a see-through part, and never a red it does not have.
        // WHY-THIS-SHAPE: solid bands, so which colour covers the most is not a matter of taste; every channel is compared, since
        //       one that kept only the hue would turn a brown into orange.
        // CONTROL: test6c-kit, control_batch.sh 2026-12-22, app/library/preview_color.cpp, each reverted: seen()'s std::lerp() made
        //       the square of the chroma -> red on the pale tint; kTintShare made 2 -> red on the slate; the greys' branch answering
        //       nothing -> red on both greys and white; the qAlpha() test deleted -> red on the green; legible()'s `light` made 1
        //       -> red on the dark red, "came out #".
        const auto got = pictureColor(c.picture);
        const bool near = got && std::abs(got->red() - c.like.red()) <= c.within && std::abs(got->green() - c.like.green()) <= c.within
                          && std::abs(got->blue() - c.like.blue()) <= c.within;
        expect(near, QStringLiteral("S15.1341: %1 came out %2, not about %3").arg(QLatin1StringView(c.what), nameOf(got), c.like.name()));
    }
    // GOAL: S15.1341 -- a picture with nothing in it to see has none.
    const auto none = pictureColor(bands({{clear, 100}}));
    expect(!none && !pictureColor(QImage()), QStringLiteral("S15.1341: a wholly see-through picture came out %1").arg(nameOf(none)));
}

// S15.1342
void readable() {
    const QColor ground(0x0a, 0x0b, 0x0d);  // Theme.qml's ground and onAccent
    int seen = 0;
    double least = 100;
    QColor worst, worstOf;
    for (int red = 0; red <= 255; red += 51) {
        for (int green = 0; green <= 255; green += 51) {
            for (int blue = 0; blue <= 255; blue += 51) {
                const QColor from(red, green, blue);
                const auto colour = pictureColor(bands({{from, 100}}));
                const double had = colour ? contrast(*colour, ground) : 0;
                ++seen;
                if (had < least) {
                    least = had;
                    worst = colour.value_or(QColor());
                    worstOf = from;
                }
            }
        }
    }
    // GOAL: S15.1342 -- whatever the wallpaper, its colour is light enough to read as text on the window's ground, and for the
    //       near-black text drawn on it: a contrast of 4.5 to 1 at the least, which is what plain text needs.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, reverted: preview_color.cpp's kMinLuminance made 0.1 -> red, "S15.1342: the
    //       colour of #... has a contrast of".
    // COVERAGE-ASSERT: every one of the 216 colours is counted.
    expect(seen == 216 && least >= 4.5,
           QStringLiteral("S15.1342: the colour of %1, %2, has a contrast of %3; %4 were tried").arg(worstOf.name(), worst.name()).arg(least).arg(seen));
}

// S15.1343
void ofPreviews(const QString& root) {
    const QColor plain(0xff, 0x4d, 0x6d), dark(60, 60, 60), grey(150, 150, 150), blue(60, 140, 235);
    const auto made = [&root](const char* name, const QColor& colour) {
        const QString folder = root + u'/' + QLatin1StringView(name);
        Entries entries = planEntries(QByteArray(kPlanManifest));
        entries[1].second = imageBytes(plainPicture(colour, {640, 360}), "PNG");
        return writeFolder(folder, entries).isEmpty() ? readWallpaperFolder(folder) : Wallpaper();
    };
    const Wallpaper one = made("grey", grey), two = made("blue", blue), lost = made("lost", dark);
    if (!one.usable() || !two.usable() || !lost.usable() || !QFile::remove(lost.filePath + QStringLiteral("/preview.png"))) {
        fault("S15.1343", QStringLiteral("the wallpapers could not be built"));
        return;
    }
    PreviewColor colour;
    colour.setProperty("plain", plain);
    QStringList shown;
    QObject::connect(&colour, &PreviewColor::colorChanged, [&] {
        const QVariant now = colour.color();
        shown.append(now.isValid() ? now.value<QColor>().name() : QStringLiteral("undefined"));
    });
    const auto becomes = [&](const QUrl& source) {
        shown.clear();
        colour.setSource(source);
        static_cast<void>(waitUntil([&] { return !shown.isEmpty(); }, kWaitMs));
        return shown.join(u", ");
    };
    const auto about = [](const QString& said, const QColor& want) {
        const QColor got(said);
        return got.isValid() && std::abs(got.red() - want.red()) <= 3 && std::abs(got.green() - want.green()) <= 3 && std::abs(got.blue() - want.blue()) <= 3;
    };
    // GOAL: S15.1343 -- the logo's red stands only for a wallpaper with no preview, or one that cannot be read; a grey one gives its
    //       grey. Going from one to the next, no colour in between is shown; with no wallpaper there is none.
    // WHY-THIS-SHAPE: every change announced is compared, not only the last: a flash of red between two pictures is what the user
    //       would see.
    // CONTROL: test6c-kit, control_batch.sh 2026-12-22, preview_color.cpp, each reverted: follow() showing Answer() before it reads ->
    //       red, "S15.1343: the grey one gave #ff4d6d"; its `!id` branch showing nothing -> red on the one with no preview; its
    //       `!m_source` branch showing Answer() -> red, "with no wallpaper".
    const QString first = becomes(one.previewSource());
    const QString second = becomes(two.previewSource());
    const QString unread = becomes(lost.previewSource());
    const QString back = becomes(one.previewSource());
    const QString without = becomes(QUrl());
    colour.setSource(two.previewSource());
    static_cast<void>(waitUntil([&] { return about(colour.color().value<QColor>().name(), blue); }, kWaitMs));
    shown.clear();
    colour.resetSource();
    expect(about(first, grey), QStringLiteral("S15.1343: the grey one gave %1").arg(first));
    expect(about(second, blue), QStringLiteral("S15.1343: the blue one after it gave %1").arg(second));
    expect(unread == plain.name(), QStringLiteral("S15.1343: one whose preview is gone gave %1").arg(unread));
    expect(about(back, grey), QStringLiteral("S15.1343: the grey one again gave %1").arg(back));
    expect(without == plain.name(), QStringLiteral("S15.1343: one with no preview gave %1").arg(without));
    expect(shown == QStringList{QStringLiteral("undefined")}, QStringLiteral("S15.1343: with no wallpaper it gave %1").arg(shown.join(u", ")));
}

} // namespace

int main(int argc, char* argv[]) {
    wallpaperx::testing::g_testName = "preview_color";
    QTemporaryDir scratch;
    if (!scratch.isValid()) {
        notVerified("S15.1341-S15.1343", "no temporary folder could be made");
        return wallpaperx::testing::reportNotVerifiedOrPassed();
    }
    isolateXdg(scratch.path());
    QGuiApplication app(argc, argv);
    runPhase("mainColour", mainColour);
    runPhase("readable", readable);
    runPhase("ofPreviews", [&] { ofPreviews(scratch.path()); });
    return verdict();
}
