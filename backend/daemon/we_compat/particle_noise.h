// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Smooth noise: the same for the same seed and place, on any processor.

#include "particles.h"

#include <cstdint>

namespace wallpaperx::we {

// Of 64 bits, others that look like chance.
inline std::uint64_t mixed(std::uint64_t x)
{
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// Simplex noise, as Wallpaper Engine has it: 0 at the origin, whatever the seed, and at every point of its lattice; -1 to 1, 0.43 on the
// whole (root mean square); alike over about 0.4 of a unit. Its reach is a little more than its lattice allows, so it has steps, of no more
// than 0.01.
double simplexNoise(std::uint64_t seed, const ParticleVec& at);
// One for each axis at the same place, by its own seed; 0 along those `along` is 0 for. `octaves` of it on one another, each twice as
// fine and half as strong as the one before; -1 to 1 still.
ParticleVec axisNoise(const std::array<std::uint64_t, 3>& seeds, const ParticleVec& along, const ParticleVec& at, int octaves = 1);

} // namespace wallpaperx::we
