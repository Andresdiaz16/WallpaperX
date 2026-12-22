// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which way up a video's pictures are shown. Shared by the daemon and the app, whose previews are turned alike.
// Header-only and free of Vulkan and Qt, as accepted_video.h is.

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <cmath>
#include <cstdint>
#include <cstring>

namespace wallpaperx {

// A quarter turn, a mirroring, or both: a step (x, y) in the stored picture is the step (a*x + c*y, b*x + d*y) in the
// shown one, y pointing down in each. Each of the four is -1, 0 or 1, one of a and b is 0, and one of c and d. Its
// inverse is its transpose.
struct Orientation {
    int8_t a = 1, b = 0, c = 0, d = 1;

    // Whether the shown picture is as wide as the stored one is high.
    bool swapsAxes() const { return a == 0; }
    bool operator==(const Orientation&) const = default;
};

// FFmpeg's display matrix, nine numbers by rows. One that turns by anything but quarters shows the picture as stored.
inline Orientation orientationFrom(const int32_t (&matrix)[9]) {
    // Each row's direction, to within about a degree of an axis; 0 and 0 for no axis.
    const auto axis = [](double across, double down, int8_t& x, int8_t& y) {
        const double length = std::hypot(across, down);
        const bool flat = std::abs(down) <= 0.02 * length;
        const bool upright = std::abs(across) <= 0.02 * length;
        x = length > 0 && flat ? (across > 0 ? 1 : -1) : 0;
        y = length > 0 && upright ? (down > 0 ? 1 : -1) : 0;
    };
    Orientation turned;
    axis(matrix[0], matrix[1], turned.a, turned.b);
    axis(matrix[3], matrix[4], turned.c, turned.d);
    const bool whole = turned.a * turned.d - turned.b * turned.c != 0;
    return whole ? turned : Orientation{};
}

// What the file says of the stream. A mark inside the coded pictures is not followed: FFmpeg passes it on only with the
// picture that carried it, so the ones after it would turn back.
inline Orientation orientationOf(const AVCodecParameters& stream) {
    int32_t matrix[9];
    const AVPacketSideData* mark =
        av_packet_side_data_get(stream.coded_side_data, stream.nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (mark == nullptr || mark->size < sizeof matrix) {
        return {};
    }
    std::memcpy(matrix, mark->data, sizeof matrix);
    return orientationFrom(matrix);
}

}  // namespace wallpaperx
