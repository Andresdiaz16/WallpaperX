// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Arithmetic of places, ways and matrices, for what reads, runs and draws particles.

#include "particle_noise.h"
#include "particles.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace wallpaperx::we {

// Even numbers that follow from a seed: the n-th asked for is the same whenever it is asked.
class Dice {
public:
    explicit Dice(std::uint64_t seed) : m_state(seed) {}

    std::uint64_t bits() { return mixed(m_state += 0x9e3779b97f4a7c15ull); }
    // 0 up to 1.
    double even() { return double(bits() >> 11) * 0x1p-53; }
    double between(double a, double b) { return a + (b - a) * even(); }

private:
    std::uint64_t m_state;
};

// Whether something with that probability does not come this time, by the seed of what it belongs to and the number of what would set it off.
inline bool refuses(double probability, std::uint64_t seed, std::uint64_t by)
{
    return probability < 1 && !(Dice(mixed(seed + 1) ^ by).even() < probability);
}

template <class... Each> struct Overloaded : Each... {
    using Each::operator()...;
};

inline ParticleVec applied(const PuppetMatrix& m, const ParticleVec& v, double w)
{
    ParticleVec out;
    for (std::size_t r = 0; r < 3; ++r) out[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * w;
    return out;
}

inline ParticleVec operator+(const ParticleVec& a, const ParticleVec& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
inline ParticleVec operator-(const ParticleVec& a, const ParticleVec& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
inline ParticleVec operator*(const ParticleVec& a, double by) { return {a[0] * by, a[1] * by, a[2] * by}; }
inline double dot(const ParticleVec& a, const ParticleVec& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline double length(const ParticleVec& v) { return std::sqrt(dot(v, v)); }
inline ParticleVec cross(const ParticleVec& a, const ParticleVec& b)
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
// Of one that has a length.
inline ParticleVec normalized(const ParticleVec& v)
{
    const double l = length(v);
    return {v[0] / l, v[1] / l, v[2] / l};
}
inline ParticleVec mix(const ParticleVec& a, const ParticleVec& b, double by) { return a + (b - a) * by; }
// From 0 to 1 as `share` goes there, setting off and arriving gently.
inline double eased(double share)
{
    const double t = std::clamp(share, 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

inline PuppetMatrix between(const PuppetMatrix& a, const PuppetMatrix& b, double by)
{
    PuppetMatrix out;
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = std::lerp(a[i], b[i], by);
    return out;
}

inline ParticleVec placeOf(const PuppetMatrix& m) { return {m[12], m[13], m[14]}; }
// Turned as the matrix turns things, not scaled.
inline ParticleVec turned(const PuppetMatrix& m, const ParticleVec& v)
{
    ParticleVec out{};
    for (std::size_t c = 0; c < 3; ++c) {
        const ParticleVec column{m[c * 4], m[c * 4 + 1], m[c * 4 + 2]};
        if (const double l = length(column); l > 0) out = out + column * (v[c] / l);
    }
    return out;
}
// Turned as it is, with none of its scale; what lies flat stays so.
inline PuppetMatrix unscaled(PuppetMatrix matrix)
{
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const double length = std::hypot(matrix[axis * 4], matrix[axis * 4 + 1], matrix[axis * 4 + 2]);
        if (!(length > 0) || !std::isfinite(length)) continue;
        for (std::size_t i = 0; i < 3; ++i) matrix[axis * 4 + i] /= length;
    }
    return matrix;
}

// What the matrix's result gains along `way` for each step along its own axes: of a plane's normal past the matrix, the normal before it.
inline ParticleVec steepest(const PuppetMatrix& m, const ParticleVec& way)
{
    return {m[0] * way[0] + m[1] * way[1] + m[2] * way[2], m[4] * way[0] + m[5] * way[1] + m[6] * way[2], m[8] * way[0] + m[9] * way[1] + m[10] * way[2]};
}
// `v` turned by so much about `axis`, which has length 1.
inline ParticleVec turnedAbout(const ParticleVec& axis, const ParticleVec& v, double radians)
{
    const double c = std::cos(radians);
    return v * c + cross(axis, v) * std::sin(radians) + axis * (dot(axis, v) * (1 - c));
}

// The most any number of a particle is kept or drawn at, either way: a float holds it, and what a shader works out from it.
inline constexpr double kMostKept = 1e12;
inline double bounded(double v) { return std::isnan(v) ? 0.0 : std::clamp(v, -kMostKept, kMostKept); }
inline ParticleVec bounded(const ParticleVec& v) { return {bounded(v[0]), bounded(v[1]), bounded(v[2])}; }
// The one way from what is worked out to what a particle keeps or is drawn with: whatever products of the file's numbers, the
// layer's and its space came to, it is finite.
inline float kept(double v) { return float(bounded(v)); }
inline std::array<float, 3> kept(const ParticleVec& v) { return {kept(v[0]), kept(v[1]), kept(v[2])}; }
inline ParticleVec exact(const std::array<float, 3>& v) { return {v[0], v[1], v[2]}; }

// Over `seconds` with a constant pull and drag: how far something goes, and what is left of its speed. A drag under 0 drives it on.
struct Glide {
    double seconds;
    double drag;
    double left;
    // The integral of the speed left.
    double span;

    Glide(double seconds, double drag)
        : seconds(seconds), drag(drag), left(std::exp(std::min(-drag * seconds, 40.0))), span(std::abs(drag * seconds) > 1e-6 ? (1 - left) / drag : seconds) {}

    void apply(double& place, double& speed, double pull) const
    {
        if (std::abs(drag * seconds) > 1e-6) {
            const double settled = pull / drag;
            place += settled * seconds + (speed - settled) * span;
            speed = settled + (speed - settled) * left;
        } else {
            place += speed * seconds + pull * seconds * seconds / 2;
            speed += pull * seconds;
        }
    }
    void apply(ParticleVec& place, ParticleVec& speed, const ParticleVec& pull) const
    {
        for (std::size_t axis = 0; axis < 3; ++axis) apply(place[axis], speed[axis], pull[axis]);
    }
};

} // namespace wallpaperx::we
