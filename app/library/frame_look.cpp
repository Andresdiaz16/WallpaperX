// SPDX-License-Identifier: GPL-3.0-or-later

#include "frame_look.h"

#include <algorithm>

namespace wallpaperx {

// An opaque pixel is lit with a colour channel of 32 or more, bright with one of 64 or more; a see-through
// one is neither: nothing is drawn there. Blank: at most 1 pixel in 50 is lit, and the bright ones are at
// most 1 in 100,000 or all lie in one box a quarter of the frame's width and height. So a black or clear
// frame with a logo, a cursor, a loading mark or faint noise is blank; a dark picture lights more than 1 in
// 50, and stars spread wider than the box.
FrameLook frameLook(const QImage& frame)
{
    // All hold 0xAARRGGBB, opaque in RGB32; what a GIF decodes to, so it is read without a copy. Premultiplied
    // differs only where alpha is partial, which a GIF never has.
    const QImage::Format format = frame.format();
    const bool direct = format == QImage::Format_ARGB32 || format == QImage::Format_RGB32 ||
                        format == QImage::Format_ARGB32_Premultiplied;
    const QImage argb = direct ? frame : frame.convertToFormat(QImage::Format_ARGB32);
    const int width = argb.width();
    const int height = argb.height();
    const qint64 litAllowed = qint64(width) * height / 50;
    const qint64 specks = qint64(width) * height / 100000;
    const int boxWidth = width / 4;
    const int boxHeight = height / 4;
    qint64 lit = 0;
    qint64 bright = 0;
    int left = width;
    int right = -1;
    int top = height;
    int bottom = -1;
    bool blank = true;
    for (int y = 0; y < height && blank; ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(argb.constScanLine(y));
        for (int x = 0; x < width; ++x) {
            const QRgb p = line[x];
            if ((p & 0x80000000u) == 0 || (p & 0x00E0E0E0u) == 0) {
                continue;
            }
            ++lit;
            if ((p & 0x00C0C0C0u) != 0) {
                ++bright;
                left = std::min(left, x);
                right = std::max(right, x);
                top = std::min(top, y);
                bottom = y;
            }
            if (lit > litAllowed || (bright > specks && (right - left >= boxWidth || bottom - top >= boxHeight))) {
                blank = false;
                break;
            }
        }
    }
    constexpr int kSamples = 64;
    const int stepX = std::max(1, argb.width() / kSamples);
    const int stepY = std::max(1, argb.height() / kSamples);
    int seen = 0;
    double sum = 0;
    for (int y = stepY / 2; y < argb.height(); y += stepY) {
        const auto* line = reinterpret_cast<const QRgb*>(argb.constScanLine(y));
        for (int x = stepX / 2; x < argb.width(); x += stepX) {
            ++seen;
            sum += qAlpha(line[x]) >= 128 ? qGray(line[x]) : 0;
        }
    }
    return {blank, seen > 0 ? sum / seen : 0};
}

bool previewFrameBlank(const QImage& frame)
{
    return frameLook(frame).blank;
}

// Averaged down first, so the noise compression leaves in a plain card does not count.
bool oneColour(const QImage& frame)
{
    int least = 255;
    int most = 0;
    const QImage sample = frame.scaled(32, 32, Qt::IgnoreAspectRatio, Qt::SmoothTransformation).convertToFormat(QImage::Format_RGB32);
    for (int y = 0; y < sample.height(); ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(sample.constScanLine(y));
        for (int x = 0; x < sample.width(); ++x) {
            least = std::min({least, qRed(line[x]), qGreen(line[x]), qBlue(line[x])});
            most = std::max({most, qRed(line[x]), qGreen(line[x]), qBlue(line[x])});
        }
    }
    return most - least < 8;
}

} // namespace wallpaperx
