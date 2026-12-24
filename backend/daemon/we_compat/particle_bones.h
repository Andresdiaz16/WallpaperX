// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A puppet's bones as particles find them: where they were at earlier frames, going evenly from one to the next, and a capsule round each.

#include "particle_math.h"
#include "particles.h"
#include "puppet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace wallpaperx::we {

struct BoneCapsule {
    ParticleVec a{};
    ParticleVec b{};
    double radius = 0;
};

// They as they were at one moment.
struct PosedBones {
    double seconds = 0;
    std::vector<PuppetMatrix> skin;
    std::vector<BoneCapsule> capsules;
    // Round all of them.
    ParticleVec least{};
    ParticleVec most{};
};

class PuppetPoses {
public:
    // A capsule round each bone too, at the moments already given as well, unless there are.
    void addCapsules(const Puppet& puppet);

    // The skin matrix of each bone at a moment of the scene; of one before the last given, it begins anew.
    void put(double seconds, std::span<const PuppetMatrix> skin);

    // A moment between two of those given. Before the first of them and after the last the bones stand as they were then.
    struct When {
        const PosedBones* before;
        const PosedBones* after;
        double by;
    };
    // Not before any is given.
    When at(double seconds) const;
    bool empty() const { return m_held.empty(); }

    // Where a place of the mesh at rest is then.
    static ParticleVec placed(const When& when, const std::array<float, 3>& rest, const std::array<std::uint8_t, 4>& bones, const std::array<float, 4>& weights);
    std::size_t capsules() const { return m_capsules.size(); }
    static BoneCapsule capsule(const When& when, std::size_t i);
    // A capsule, and how far it reaches from its middle.
    struct Limb {
        BoneCapsule capsule;
        ParticleVec middle;
        double reach;

        explicit Limb(const BoneCapsule& of) : capsule(of), middle(mix(of.a, of.b, 0.5)), reach(of.radius + length(of.b - of.a) / 2) {}
    };
    // All of them at a moment that the `step`-th step of many particles ends at, worked out for the first that asks. Good until a step a multiple of
    // kMoments from it is asked for, or the next moment is given. A prime past the steps one particle may take at a time (particle_steps.cpp), so that they
    // keep out of each other's way however long each is.
    static constexpr std::int64_t kMoments = 131;
    const std::vector<Limb>& limbs(double seconds, std::int64_t step) const;
    // Whether a way from one place to another, that much to either side, may come to a capsule between two moments.
    static bool mayMeet(const When& from, const When& to, const ParticleVec& was, const ParticleVec& is, double edge);

private:
    void lay(PosedBones& posed) const;

    // As the mesh rests, each end with the bone that moves it.
    struct Rest {
        BoneCapsule capsule;
        std::size_t boneOfA;
        std::size_t boneOfB;
    };
    std::vector<Rest> m_capsules;
    // Oldest first. The further back the further apart, by how long ago they were, as a system looks back by its own time: the slower it runs the further, and the
    // longer its steps are there. At 144 frames a second as many as this reach back 2 seconds, for a rate of 0.02.
    static constexpr std::size_t kHeld = 64;
    static constexpr double kApart = 1.0 / 8;
    std::vector<PosedBones> m_held;
    // By step modulo kMoments; empty until one is asked for. Each keeps its room.
    struct Limbs {
        std::optional<double> at;
        std::vector<Limb> all;
    };
    mutable std::vector<Limbs> m_limbs;
};

} // namespace wallpaperx::we
