// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_noise.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

namespace wallpaperx::we {

namespace {

std::uint64_t hashOf(std::uint64_t seed, const std::array<std::int64_t, 3>& point)
{
    return mixed(seed ^ (std::uint64_t(point[0]) * 0x9e3779b97f4a7c15ull + std::uint64_t(point[1]) * 0xc2b2ae3d27d4eb4full +
                         std::uint64_t(point[2]) * 0x165667b19e3779f9ull));
}

// How far `v` goes along one of the twelve ways from a cube's middle to the middles of its edges.
double leaned(std::uint64_t hash, const ParticleVec& v)
{
    const std::size_t still = std::size_t(hash % 3);
    const double a = v[(still + 1) % 3], b = v[(still + 2) % 3];
    return ((hash >> 8 & 1) != 0 ? a : -a) + ((hash >> 9 & 1) != 0 ? b : -b);
}

// simplexNoise() of each of `seeds` at one place: where in the lattice that is, is the same for all.
void simplexNoises(std::span<const std::uint64_t> seeds, const ParticleVec& at, std::span<double> out)
{
    // The lattice is that of whole numbers pressed together along its diagonal, by which its cubes fall into six even tetrahedra each.
    ParticleVec place;
    // Further than any lattice needs; past it a double no longer tells neighbours apart.
    for (std::size_t axis = 0; axis < 3; ++axis) place[axis] = std::clamp(at[axis], -0x1p40, 0x1p40);
    const double pulled = (place[0] + place[1] + place[2]) / 3;
    std::array<std::int64_t, 3> corner;
    for (std::size_t axis = 0; axis < 3; ++axis) corner[axis] = std::int64_t(std::floor(place[axis] + pulled));
    const double pressed = double(corner[0] + corner[1] + corner[2]) / 6;
    ParticleVec from;
    for (std::size_t axis = 0; axis < 3; ++axis) from[axis] = place[axis] - (double(corner[axis]) - pressed);

    // The tetrahedron's corners lie one step on after another, first along the axis the place is furthest along.
    std::array<std::size_t, 3> order{0, 1, 2};
    if (from[order[0]] < from[order[1]]) std::swap(order[0], order[1]);
    if (from[order[1]] < from[order[2]]) std::swap(order[1], order[2]);
    if (from[order[0]] < from[order[1]]) std::swap(order[0], order[1]);

    std::ranges::fill(out, 0);
    for (std::size_t step = 0;; ++step) {
        const double near = 0.6 - (from[0] * from[0] + from[1] * from[1] + from[2] * from[2]);
        if (near > 0) {
            const double strength = near * near * near * near;
            for (std::size_t i = 0; i < seeds.size(); ++i) out[i] += strength * leaned(hashOf(seeds[i], corner), from);
        }
        if (step == 3) break;
        ++corner[order[step]];
        for (double& axis : from) axis += 1.0 / 6;
        from[order[step]] -= 1;
    }
    for (double& each : out) each *= 32;
}

} // namespace

double simplexNoise(std::uint64_t seed, const ParticleVec& at)
{
    double out = 0;
    simplexNoises({&seed, 1}, at, {&out, 1});
    return out;
}

ParticleVec axisNoise(const std::array<std::uint64_t, 3>& seeds, const ParticleVec& along, const ParticleVec& at, int octaves)
{
    std::array<std::size_t, 3> axes{};
    std::array<std::uint64_t, 3> used{};
    std::size_t count = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (along[axis] == 0) continue;
        axes[count] = axis;
        used[count++] = seeds[axis];
    }
    ParticleVec out{};
    double whole = 0;
    double strength = 1;
    ParticleVec place = at;
    for (int octave = 0; octave < octaves; ++octave) {
        std::array<double, 3> noises;
        simplexNoises(std::span(used).first(count), place, std::span(noises).first(count));
        for (std::size_t i = 0; i < count; ++i) out[axes[i]] += strength * noises[i];
        whole += strength;
        strength /= 2;
        for (double& axis : place) axis *= 2;
        for (std::uint64_t& seed : used) ++seed;
    }
    for (double& axis : out) axis /= whole;
    return out;
}

} // namespace wallpaperx::we
