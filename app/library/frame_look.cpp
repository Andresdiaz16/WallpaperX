// SPDX-License-Identifier: GPL-3.0-or-later

#include "frame_look.h"

#include <algorithm>

namespace wallpaperx {

FrameLook frameLook(const QImage& frame)
{
    // All hold 0xAARRGGBB, opaque in RGB32; what a GIF decodes to, so it is read without a copy. Premultiplied
    // differs only where alpha is partial, which a GIF never has.
    const QImage::Format format = frame.format();
    const bool direct = format == QImage::Format_ARGB32 || format == QImage::Format_RGB32 ||
                        format == QImage::Format_ARGB32_Premultiplied;
    const QImage argb = direct ? frame : frame.convertToFormat(QImage::Format_ARGB32);
    const auto* const pixels = reinterpret_cast<const QRgb*>(argb.constBits());
    const qsizetype stride = argb.bytesPerLine() / qsizetype(sizeof(QRgb));
    return lookOf(argb.width(), argb.height(), [&](int x, int y) { return pixels[y * stride + x]; });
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
