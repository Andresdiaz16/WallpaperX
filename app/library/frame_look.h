// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QImage>

namespace wallpaperx {

struct FrameLook {
    bool blank;
    // Of opaque points on a fixed grid; only compared between frames of one animation or video.
    double brightness;
};

FrameLook frameLook(const QImage& frame);

// Recorded before the scene drew: black or clear, with at most a small overlay or faint noise.
bool previewFrameBlank(const QImage& frame);

// One colour all over, as a white card in a video is. Not part of blank: a preview GIF may be nothing but plain colours,
// and its start follows blank.
bool oneColour(const QImage& frame);

} // namespace wallpaperx
