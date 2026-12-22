// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The largest pictures: what the daemon decodes of a still, for the app too, which imports none it would
// refuse, and what the app itself takes.

#include <cstdint>

namespace wallpaperx {

// Peak host memory allowed for one decode -- the PEAK, not the finished buffer. Several
// allocations are live at once, so bounding only `w*h*4` lets a 16-bit 8192x8192 PNG sit
// exactly on a 256 MiB cap and then reach ~1.5 GB.
//
// This is the ONLY size gate a JPEG meets before memory is spent: stb's
// `stbi__mad3sizes_valid` sits after `if (scan != STBI__SCAN_load) return 1;`
// (stb_image.h:3296-3298), so stbi_info never reaches it. PNG has an IHDR bound that does
// run at header time, but most wallpapers are JPEG.
//
// 768 MiB admits every real geometry (8K ~532 MiB, five 4K panels ~664 MiB), putting the
// square ceiling near 7094x7094, and stays under the 1.2 GB limit of the original kill.
inline constexpr std::uint64_t kMaxPeakDecodeBytes = 768ull * 1024 * 1024;

// Multiples of the final RGBA buffer live at once, worst case, counted out of stb_image.h:
// inflated scanline data alongside `a->out`, Adam7's `final` plus its largest pass, and for
// 16-bit the 2x source buffer plus its 8-bit conversion target. Plus our staging copy.
//
// UNVERIFIED as upper bounds -- see GOALS.md S4.10. Interlacing is not probeable through
// any stb API, so it has to be carried in the factor rather than detected.
inline constexpr std::uint64_t kPeakFactor8Bit = 4;
inline constexpr std::uint64_t kPeakFactor16Bit = 6;

constexpr std::uint64_t peakDecodeBytes(std::uint32_t width, std::uint32_t height, bool sixteenBit)
{
    return std::uint64_t(width) * height * 4 * (sixteenBit ? kPeakFactor16Bit : kPeakFactor8Bit);
}

// The longest side of a still the app stores, scaling a longer one down to it: the daemon draws a still
// from one GPU image, and the app does not know the card. Every current desktop card holds this much.
inline constexpr int kMaxPictureSide = 16384;

// The most pixels in one frame of a video the app reads: 8K has half of it. The app decodes in software
// a file nobody has checked, and each frame it keeps meanwhile takes 100 MB at this size, 200 at 10 bits.
inline constexpr std::int64_t kMaxVideoPixels = std::int64_t(8192) * 8192;

} // namespace wallpaperx
