// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_path.h"

#include "particle_math.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace wallpaperx::we {

namespace {

// Of all bent parts between two points together, and of one of them.
constexpr std::size_t kMostPieces = 1024;
constexpr std::size_t kPiecesABend = 32;
// Bent pieces and straight ones, of which there is no more than one for each point.
constexpr std::size_t kMostPlaces = kMostPieces + kMaxPathPoints;

} // namespace

PathLine::PathLine(std::span<const PathPoint> points, bool closed) : m_closed(closed)
{
    points = points.first(std::min(points.size(), kMaxPathPoints));
    if (points.empty()) return;
    const std::size_t parts = points.size() - (closed ? 0 : 1);
    const auto bent = [&](std::size_t i) { return points[i].outgoing != ParticleVec{} || points[(i + 1) % points.size()].incoming != ParticleVec{}; };
    std::size_t bends = 0;
    for (std::size_t i = 0; i < parts; ++i) bends += bent(i);
    const std::size_t each = std::clamp<std::size_t>(kMostPieces / std::max<std::size_t>(bends, 1), 1, kPiecesABend);
    const auto add = [&](const ParticleVec& place) {
        m_along.push_back(m_places.empty() ? 0 : m_along.back() + we::length(place - m_places.back()));
        m_places.push_back(place);
    };
    add(points.front().position);
    for (std::size_t i = 0; i < parts; ++i) {
        const PathPoint &from = points[i], &to = points[(i + 1) % points.size()];
        const ParticleVec a = from.position, b = a + from.outgoing, d = to.position, c = d + to.incoming;
        for (std::size_t n = 1; bent(i) && n < each; ++n) {
            const double t = double(n) / double(each), u = 1 - t;
            add(a * (u * u * u) + b * (3 * u * u * t) + c * (3 * u * t * t) + d * (t * t * t));
        }
        add(d);
    }
    for (std::size_t first = 0; first + 1 < m_places.size(); first += kBundle) {
        const auto held = std::span(m_places).subspan(first, std::min(kBundle + 1, m_places.size() - first));
        ParticleVec least = held.front(), most = held.front();
        for (const ParticleVec& place : held) {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                least[axis] = std::min(least[axis], place[axis]);
                most[axis] = std::max(most[axis], place[axis]);
            }
        }
        Ball& ball = m_balls.emplace_back(Ball{mix(least, most, 0.5)});
        for (const ParticleVec& place : held) ball.radius = std::max(ball.radius, we::length(place - ball.middle));
    }
}

ParticleVec PathLine::wayOf(std::size_t i) const
{
    const double wide = m_along[i + 1] - m_along[i];
    return wide > 0 ? (m_places[i + 1] - m_places[i]) * (1 / wide) : ParticleVec{};
}

PathLine::Spot PathLine::at(double share) const
{
    if (!(length() > 0)) return {m_places.front(), {}};
    const double along = std::clamp(share, 0.0, 1.0) * length();
    // Never at a piece of no length.
    const auto after = std::min(std::ranges::upper_bound(m_along, along), std::ranges::lower_bound(m_along, length()));
    const std::size_t i = std::size_t(after - m_along.begin()) - 1;
    const ParticleVec way = wayOf(i);
    return {m_places[i] + way * (along - m_along[i]), way};
}

PathLine::Spot PathLine::nearest(const PuppetMatrix& matrix, const ParticleVec& place, double from, double to) const
{
    const auto seen = [&](Spot spot) {
        const ParticleVec way = applied(matrix, spot.along, 0);
        const double wide = we::length(way);
        return Spot{applied(matrix, spot.place, 1), wide > 0 ? way * (1 / wide) : ParticleVec{}};
    };
    if (!(length() > 0) || !(to > from)) return seen(at(from));
    const double low = from * length(), high = to * length();
    // No way through the matrix is longer than this many times what it was.
    double stretch = 0;
    for (const std::size_t i : {0, 1, 2, 4, 5, 6, 8, 9, 10}) stretch += matrix[i] * matrix[i];
    stretch = std::sqrt(stretch);
    double apart = std::numeric_limits<double>::infinity();
    std::size_t piece = 0;
    double share = 0;
    const auto look = [&](std::size_t bundle) {
        for (std::size_t i = bundle * kBundle; i < std::min((bundle + 1) * kBundle, m_places.size() - 1); ++i) {
            const double wide = m_along[i + 1] - m_along[i];
            if (!(wide > 0) || m_along[i + 1] <= low || m_along[i] >= high) continue;
            const ParticleVec a = applied(matrix, m_places[i], 1), way = applied(matrix, m_places[i + 1] - m_places[i], 0), off = place - a;
            const double whole = dot(way, way);
            const double least = std::clamp((low - m_along[i]) / wide, 0.0, 1.0), most = std::clamp((high - m_along[i]) / wide, least, 1.0);
            const double at = std::clamp(whole > 0 ? dot(off, way) / whole : 0, least, most);
            if (const double far = we::length(off - way * at); far < apart || (far == apart && i < piece)) {
                apart = far;
                piece = i;
                share = at;
            }
        }
    };
    // Of each bundle, how near it may come.
    std::array<double, (kMostPlaces + kBundle - 1) / kBundle> beyond;
    // The likeliest first, so that the others are passed over by what it gives.
    std::size_t first = 0;
    double nearest = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < m_balls.size(); ++i) {
        const bool between = m_along[std::min((i + 1) * kBundle, m_places.size() - 1)] > low && m_along[i * kBundle] < high;
        beyond[i] = between ? we::length(applied(matrix, m_balls[i].middle, 1) - place) - m_balls[i].radius * stretch : std::numeric_limits<double>::infinity();
        if (beyond[i] < nearest) {
            nearest = beyond[i];
            first = i;
        }
    }
    look(first);
    for (std::size_t i = 0; i < m_balls.size(); ++i) {
        if (i != first && beyond[i] <= apart) look(i);
    }
    Spot best = seen({mix(m_places[piece], m_places[piece + 1], share), wayOf(piece)});
    if (share > 0 && share < 1) return best;
    // Nearest to a corner, it is as near to the pieces on both sides of it. There the way turns with the place, from the one's to the other's.
    const bool ends = share >= 1;
    const std::optional<std::size_t> next = beside(piece, ends, low, high);
    if (!next) return best;
    const ParticleVec other = seen({{}, wayOf(*next)}).along, off = place - best.place;
    const ParticleVec &before = ends ? best.along : other, &after = ends ? other : best.along;
    const double past = std::max(dot(off, before), 0.0), ahead = std::max(-dot(off, after), 0.0);
    const ParticleVec way = before * ahead + after * past;
    if (const double wide = we::length(way); wide > 0) best.along = way * (1 / wide);
    return best;
}

std::optional<std::size_t> PathLine::beside(std::size_t piece, bool after, double low, double high) const
{
    const std::size_t pieces = m_places.size() - 1;
    for (std::size_t n = 1; n < pieces; ++n) {
        const bool round = after ? piece + n >= pieces : piece < n;
        // Over its seam only where all of a closed path counts.
        if (round && (!m_closed || low > 0 || high < length())) return std::nullopt;
        const std::size_t i = after ? (piece + n) % pieces : (piece + pieces - n) % pieces;
        if (!(m_along[i + 1] > m_along[i])) continue;
        return m_along[i + 1] > low && m_along[i] < high ? std::optional(i) : std::nullopt;
    }
    return std::nullopt;
}

} // namespace wallpaperx::we
