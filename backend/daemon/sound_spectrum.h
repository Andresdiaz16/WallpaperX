// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "we_scripts/sound_levels.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace wallpaperx {

// Turns the sound into what scenes are given of it (we::SoundLevels), as Wallpaper Engine's levels were measured to behave
// (docs/phase4/R35_sound_levels_investigation.md). Left and right are heard apart, each with references of its own.
//
// Each update reads the newest 29 ms of a channel, untapered, at the bins of a transform half as long again (22.97 Hz apart at
// any rate). A band is the largest of its bins times a fixed weight that rises with pitch. The 64 bands are 8 groups of 8, and a
// band's level is its value over its group's reference: that moves a fixed amount a second towards the group's loudest band, or
// 0.4 of the loudest anywhere where that is more, so a beat stands over 1 and a steady sound settles at 1. Above about 390 Hz a
// group's loudest counts 2.5 times over, up to the loudest anywhere, so treble reads against the bass. A level moves at most
// 20 a second. Where every reference has run down to 0, the next sound sets them all to its loudest band at once.
class SoundSpectrum {
public:
    // How many samples of each channel take() is to be given at `rate`.
    static std::size_t windowFor(std::uint32_t rate);

    SoundSpectrum();
    ~SoundSpectrum();
    SoundSpectrum(const SoundSpectrum&) = delete;
    SoundSpectrum& operator=(const SoundSpectrum&) = delete;

    // The levels for windowFor(rate) samples of each channel, ending with what is heard now, `seconds` after the last call.
    // Throws std::bad_alloc.
    const we::SoundLevels& take(std::span<const float> left, std::span<const float> right, std::uint32_t rate, double seconds);

private:
    static constexpr std::size_t kGroups = 8;
    using References = std::array<float, kGroups>;
    struct Transform;

    // One channel's update of `levels`.
    void hear(std::span<const float> samples, References& references, std::span<float, we::SoundLevels::kBands> levels,
              double seconds);

    std::unique_ptr<Transform> m_transform;
    // The left's, then the right's.
    std::array<References, 2> m_references{};
    we::SoundLevels m_levels;
};

} // namespace wallpaperx
