// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The sound the computer plays as scenes are given it (sound_watch.h): how loud each band of it is, the left and the right
// each of its own side, 1 for a steady sound, more for a moment where it suddenly grows louder, 0 in silence.

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>

namespace wallpaperx::we {

struct SoundLevels {
    // Band 0 the lowest. A scene asks for 16, 32 or 64 (bands()): 16 and 32 are each the loudest of the ones here it spans, and the
    // 64 are these, the lowest and the highest few made quieter (kEdges), as Wallpaper Engine's were measured to be.
    static constexpr std::size_t kBands = 64;
    std::array<float, kBands> left{};
    std::array<float, kBands> right{};
    // Sound has come that is still to be heard, though these may all be 0.
    bool coming = false;

    bool operator==(const SoundLevels&) const = default;
    bool silent() const { return std::ranges::all_of(left, isZero) && std::ranges::all_of(right, isZero); }
    // What is drawn with them may differ from one moment to the next.
    bool moves() const { return coming || !silent(); }

    static constexpr bool bands(std::size_t count) { return count == 16 || count == 32 || count == 64; }
    // Band `index` of `count`, which bands() allows.
    static float band(std::span<const float, kBands> of, std::size_t count, std::size_t index)
    {
        if (count == kBands) return of[index] * kEdges[index];
        const std::size_t span = kBands / count;
        return std::ranges::max(of.subspan(index * span, span));
    }

private:
    static constexpr std::array<float, kBands> kEdges = [] {
        std::array<float, kBands> edges{};
        for (std::size_t b = 0; b < kBands; ++b) {
            edges[b] = b < 4 || b >= 60 ? 0.8019f : b < 6 || b >= 58 ? 0.9261f : b < 8 || b >= 56 ? 0.9010f : 1.0f;
        }
        return edges;
    }();

    static bool isZero(float level) { return level == 0; }
};

} // namespace wallpaperx::we
