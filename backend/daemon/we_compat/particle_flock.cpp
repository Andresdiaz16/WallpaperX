// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_flock.h"

#include "particle_math.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace wallpaperx::we {

// Twice as wide as the reach: what is within it lies in the eight squares nearest a place.
ParticleFlock::Square ParticleFlock::squareOf(const ParticleVec& place, double off) const
{
    Square out;
    for (std::size_t axis = 0; axis < 3; ++axis) out[axis] = std::int64_t(std::floor(std::clamp(place[axis] / (2 * m_reach) + off, -0x1p60, 0x1p60)));
    return out;
}

std::size_t ParticleFlock::bucketOf(const Square& square) const
{
    return std::size_t(mixed(mixed(mixed(std::uint64_t(square[0])) + std::uint64_t(square[1])) + std::uint64_t(square[2])) & (m_begins.size() - 2));
}

void ParticleFlock::gather(std::span<const Member> members, double reach)
{
    m_members.clear();
    m_reach = reach;
    if (!(reach > 0) || members.size() < 2) return;
    m_begins.assign(std::bit_ceil(members.size()) + 1, 0);
    std::vector<std::uint32_t>& ends = m_begins;
    for (const Member& each : members) ++ends[bucketOf(squareOf(each.position, 0))];
    std::uint32_t before = 0;
    for (std::uint32_t& each : ends) each = before += each;
    m_members.resize(members.size());
    // From the last on each bucket fills from its end, which leaves its beginning.
    for (std::size_t i = members.size(); i-- > 0;) {
        const Square square = squareOf(members[i].position, 0);
        m_members[--ends[bucketOf(square)]] = {members[i], square};
    }
}

ParticleFlock::Near ParticleFlock::near(const ParticleVec& place, std::uint64_t id, double apart) const
{
    Near out;
    if (m_members.empty()) return out;
    const Square first = squareOf(place, -0.5);
    std::array<Square, 8> squares;
    std::array<std::span<const Placed>, 8> there;
    std::size_t all = 0;
    for (std::size_t i = 0; i < squares.size(); ++i) {
        squares[i] = {first[0] + std::int64_t(i & 1), first[1] + std::int64_t(i >> 1 & 1), first[2] + std::int64_t(i >> 2)};
        const std::size_t bucket = bucketOf(squares[i]);
        there[i] = std::span(m_members).subspan(m_begins[bucket], m_begins[bucket + 1] - m_begins[bucket]);
        all += there[i].size();
    }
    const std::size_t every = (all + kMostNear - 1) / kMostNear;
    std::size_t next = every > 1 ? std::size_t(id % every) : 0;
    std::size_t close = 0;
    for (std::size_t i = 0; i < squares.size(); ++i) {
        for (; next < there[i].size(); next += every) {
            const auto& [member, square] = there[i][next];
            if (square != squares[i] || member.id == id) continue;
            const ParticleVec off = place - member.position;
            const double far = length(off);
            if (!(far < m_reach)) continue;
            ++out.count;
            out.middle = out.middle + member.position;
            out.velocity = out.velocity + member.velocity;
            if (!(far < apart)) continue;
            ++close;
            // On one place, each leaves by a way of its own.
            const double angle = far > 0 ? 0 : 2 * std::numbers::pi * Dice(~id).even();
            out.away = out.away + (far > 0 ? off * (apart / far - 1) : ParticleVec{std::cos(angle), std::sin(angle), 0} * apart);
        }
        next -= there[i].size();
    }
    if (out.count > 0) {
        out.middle = out.middle * (1 / double(out.count));
        out.velocity = out.velocity * (1 / double(out.count));
    }
    if (close > 0) out.away = out.away * (1 / double(close));
    return out;
}

} // namespace wallpaperx::we
