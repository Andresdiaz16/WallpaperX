// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Who flies near whom: a system's particles by the squares they are in, so that one asks after its neighbours without going through all. However
// crowded a square is, no more than kMostNear are looked at for one particle: an even part of those there, which stand for the rest.

#include "particles.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace wallpaperx::we {

class ParticleFlock {
public:
    static constexpr std::size_t kMostNear = 64;

    struct Member {
        ParticleVec position;
        ParticleVec velocity;
        // Its particle's own number.
        std::uint64_t id;
    };
    // Of those near a place, the means of where they are and how they go; and of the ways from those too near, each by how much too near it is.
    struct Near {
        ParticleVec middle{};
        ParticleVec velocity{};
        ParticleVec away{};
        std::size_t count = 0;
    };

    // Every place finite.
    void gather(std::span<const Member> members, double reach);
    void clear() { m_members.clear(); }
    // Without the one of that number.
    Near near(const ParticleVec& place, std::uint64_t id, double apart) const;

private:
    using Square = std::array<std::int64_t, 3>;
    struct Placed {
        Member member;
        Square square;
    };

    Square squareOf(const ParticleVec& place, double off) const;
    std::size_t bucketOf(const Square& square) const;

    double m_reach = 0;
    // By bucket, and where each of those begins among them, with the end after the last.
    std::vector<Placed> m_members;
    std::vector<std::uint32_t> m_begins;
};

} // namespace wallpaperx::we
