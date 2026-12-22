// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which decoded pictures the video draw takes, by their layout and colour. Shared by the daemon and
// the app, which imports no video the daemon would refuse. Header-only and free of Vulkan and Qt: the
// app includes it without linking the renderer.

extern "C" {
#include <libavutil/pixdesc.h>
}

#include <cstdint>
#include <cstring>
#include <optional>

namespace wallpaperx::accepted_video {

// Planar Y'CbCr, Y' on its own plane, Cb and Cr interleaved on the second or on a plane each, every
// sample the same depth.
inline bool planarYcbcr(const AVPixFmtDescriptor* desc) {
    if (desc == nullptr || desc->nb_components < 3) return false;
    constexpr uint64_t unreadable = AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BITSTREAM |
                                    AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_BAYER |
                                    AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_XYZ;
    if ((desc->flags & unreadable) != 0 || (desc->flags & AV_PIX_FMT_FLAG_PLANAR) == 0) return false;

    const AVComponentDescriptor& y = desc->comp[0];
    const AVComponentDescriptor& cb = desc->comp[1];
    const AVComponentDescriptor& cr = desc->comp[2];
    const int bytes = y.depth > 8 ? 2 : 1;
    const bool sameSamples = cb.depth == y.depth && cr.depth == y.depth && cb.shift == y.shift && cr.shift == y.shift;
    if (!sameSamples || y.depth < 8 || y.depth > 16 || y.step != bytes || y.plane == cb.plane) return false;
    if (cb.plane == cr.plane) {
        const bool interleaved = cb.step == 2 * bytes && cr.step == 2 * bytes &&
                                 ((cb.offset == 0 && cr.offset == bytes) || (cb.offset == bytes && cr.offset == 0));
        return interleaved && cb.plane == 1;
    }
    return cb.step == bytes && cr.step == bytes && cb.plane <= 2 && cr.plane <= 2;
}

struct Coefficients {
    double kr, kb;
};

// The matrix of a stream coded at `width` by `height`, its cropped edges included. An untagged one gets
// the guess every player makes: standard definition is BT.601, anything larger is BT.709.
inline AVColorSpace matrixOf(AVColorSpace matrix, uint32_t width, uint32_t height) {
    if (matrix != AVCOL_SPC_UNSPECIFIED) return matrix;
    return width >= 1280 || height > 576 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
}

// The luma coefficients of every non-constant-luminance matrix ffmpeg names that can be rendered
// here, and nothing for the rest. The size is matrixOf()'s.
inline std::optional<Coefficients> coefficientsFor(AVColorSpace matrix, uint32_t width, uint32_t height) {
    switch (matrixOf(matrix, width, height)) {
        case AVCOL_SPC_BT709: return Coefficients{0.2126, 0.0722};
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M: return Coefficients{0.299, 0.114};
        case AVCOL_SPC_SMPTE240M: return Coefficients{0.212, 0.087};
        case AVCOL_SPC_FCC: return Coefficients{0.30, 0.11};
        default: return std::nullopt;
    }
}

// The primaries written out as they are, with no gamut conversion.
inline bool primariesWithoutConversion(AVColorPrimaries primaries) {
    switch (primaries) {
        case AVCOL_PRI_BT709:
        case AVCOL_PRI_UNSPECIFIED:
        case AVCOL_PRI_BT470BG:
        case AVCOL_PRI_SMPTE170M:
        case AVCOL_PRI_SMPTE240M: return true;
        default: return false;
    }
}

// The SDR gamma transfers written out as they are. BT2020_10 and BT2020_12 are BT.709's curve;
// their primaries are refused separately.
inline bool transferWithoutConversion(AVColorTransferCharacteristic transfer) {
    switch (transfer) {
        case AVCOL_TRC_BT709:
        case AVCOL_TRC_UNSPECIFIED:
        case AVCOL_TRC_SMPTE170M:
        case AVCOL_TRC_GAMMA22:
        case AVCOL_TRC_GAMMA28:
        case AVCOL_TRC_SMPTE240M:
        case AVCOL_TRC_IEC61966_2_1:
        case AVCOL_TRC_BT2020_10:
        case AVCOL_TRC_BT2020_12: return true;
        default: return false;
    }
}

// Whether a stream so tagged is drawn at all: the whole of the decision by colour, for the daemon and
// the app both. What it refuses each words for itself.
inline bool coloursWithoutConversion(AVColorTransferCharacteristic transfer, AVColorPrimaries primaries, AVColorSpace matrix) {
    return transferWithoutConversion(transfer) && primariesWithoutConversion(primaries) &&
           coefficientsFor(matrix, 0, 0).has_value();
}

// The "J" formats are ffmpeg's legacy spelling of full range; a frame in one that carries no
// range tag is full range.
inline bool fullRange(AVColorRange range, AVPixelFormat format) {
    if (range != AVCOL_RANGE_UNSPECIFIED) return range == AVCOL_RANGE_JPEG;
    const char* name = av_get_pix_fmt_name(format);
    return name != nullptr && std::strncmp(name, "yuvj", 4) == 0;
}

}  // namespace wallpaperx::accepted_video
