// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The line of a scene's path layer, for what starts particles on it, moves them along it or drives them by it.

#include "particles.h"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace wallpaperx::we {

inline constexpr std::size_t kMaxPathPoints = 256;
// The furthest a point or a handle lies out, in the layer's units.
inline constexpr double kMostPathReach = 1e6;

struct PathPoint {
    ParticleVec position{};
    // Handles, from the point: towards the one before it and the one after it. Without either the way there is straight.
    ParticleVec incoming{};
    ParticleVec outgoing{};
};

class PathLine {
public:
    PathLine(std::span<const PathPoint> points, bool closed);

    bool closed() const { return m_closed; }
    bool empty() const { return m_places.empty(); }
    double length() const { return m_along.empty() ? 0 : m_along.back(); }

    struct Spot {
        ParticleVec place{};
        // Which way it goes there, of length 1; 0 for a path that goes nowhere.
        ParticleVec along{};
    };
    // So much of its length from its start. Not of an empty one.
    Spot at(double share) const;
    // The nearest to `place` between two such shares, the lesser first, as `matrix` has the path: there, too, `along` is of length 1.
    Spot nearest(const PuppetMatrix& matrix, const ParticleVec& place, double from, double to) const;

private:
    // Pieces a ball is laid round, so that most are passed over by it.
    static constexpr std::size_t kBundle = 16;
    struct Ball {
        ParticleVec middle{};
        double radius = 0;
    };

    // Of the piece from the i-th place to the next, 0 for one of no length.
    ParticleVec wayOf(std::size_t i) const;
    // The piece of any length that comes next after it, or before it, between two distances along the path.
    std::optional<std::size_t> beside(std::size_t piece, bool after, double low, double high) const;

    bool m_closed;
    // Straight pieces from each to the next, and how far along each lies.
    std::vector<ParticleVec> m_places;
    std::vector<double> m_along;
    std::vector<Ball> m_balls;
};

} // namespace wallpaperx::we
