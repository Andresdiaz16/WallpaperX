// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_bones.h"

#include <algorithm>
#include <cmath>

namespace wallpaperx::we {

namespace {

// Of a mesh's corners, how many tell how thick its bones are, evenly from first to last.
constexpr std::size_t kMostCorners = 8192;

double apartFrom(const ParticleVec& place, const ParticleVec& a, const ParticleVec& b)
{
    const ParticleVec way = b - a, off = place - a;
    const double wide = dot(way, way);
    return length(off - way * (wide > 0 ? std::clamp(dot(off, way) / wide, 0.0, 1.0) : 0.0));
}

} // namespace

void PuppetPoses::addCapsules(const Puppet& puppet)
{
    if (!m_capsules.empty()) return;
    const std::size_t bones = puppet.bones.size();
    std::vector<ParticleVec> stands(bones);
    std::vector<std::vector<std::size_t>> children(bones);
    for (std::size_t i = 0; i < bones; ++i) {
        if (const auto rest = affineInverse(puppet.bones[i].unbound)) stands[i] = placeOf(*rest);
        if (puppet.bones[i].parent) children[*puppet.bones[i].parent].push_back(i);
    }
    struct Corner {
        ParticleVec place;
        double weight;
    };
    std::vector<std::vector<Corner>> corners(bones);
    const std::size_t stride = puppet.vertices.size() / kMostCorners + 1;
    for (std::size_t i = 0; i < puppet.vertices.size(); i += stride) {
        const PuppetVertex& vertex = puppet.vertices[i];
        for (std::size_t n = 0; n < 4; ++n) {
            if (vertex.weights[n] > 0 && vertex.bones[n] < bones) corners[vertex.bones[n]].push_back({exact(vertex.position), vertex.weights[n]});
        }
    }
    // INFERRED, as nothing says how thick they are: a bone reaches to each of its children, or as far as its own part of the mesh; and is twice as wide
    // to a side as that part lies from its line on average, which is its edge where it is filled evenly.
    for (std::size_t bone = 0; bone < bones; ++bone) {
        if (corners[bone].empty()) continue;
        const ParticleVec& start = stands[bone];
        std::vector<Rest> own;
        for (const std::size_t child : children[bone]) own.push_back({{start, stands[child]}, bone, child});
        if (own.empty()) {
            ParticleVec middle{};
            double all = 0;
            for (const Corner& corner : corners[bone]) {
                middle = middle + (corner.place - start) * corner.weight;
                all += corner.weight;
            }
            double far = 0;
            if (const double wide = length(middle); wide > 1e-9 * all) {
                middle = middle * (1 / wide);
                for (const Corner& corner : corners[bone]) far = std::max(far, dot(corner.place - start, middle));
            }
            own.push_back({{start, start + middle * far}, bone, bone});
        }
        std::vector<std::array<double, 2>> sums(own.size());
        for (const Corner& corner : corners[bone]) {
            std::size_t nearest = 0;
            double least = apartFrom(corner.place, own[0].capsule.a, own[0].capsule.b);
            for (std::size_t i = 1; i < own.size(); ++i) {
                if (const double far = apartFrom(corner.place, own[i].capsule.a, own[i].capsule.b); far < least) {
                    least = far;
                    nearest = i;
                }
            }
            // From its line, as what lies past an end tells nothing of its width.
            const ParticleVec way = own[nearest].capsule.b - start, off = corner.place - start;
            const double wide = length(way);
            sums[nearest][0] += (wide > 0 ? length(cross(way * (1 / wide), off)) : least) * corner.weight;
            sums[nearest][1] += corner.weight;
        }
        for (std::size_t i = 0; i < own.size(); ++i) {
            if (!(sums[i][0] > 0)) continue;
            BoneCapsule& capsule = own[i].capsule;
            capsule.radius = 2 * sums[i][0] / sums[i][1];
            // Its round end is what reaches as far as its part does.
            if (const double wide = length(capsule.b - capsule.a); children[bone].empty() && wide > 0) {
                capsule.b = capsule.a + (capsule.b - capsule.a) * (std::max(wide - capsule.radius, 0.0) / wide);
            }
            m_capsules.push_back(own[i]);
        }
    }
    for (PosedBones& each : m_held) lay(each);
    m_limbs.clear();
}

void PuppetPoses::lay(PosedBones& posed) const
{
    posed.capsules.clear();
    for (const Rest& rest : m_capsules) {
        const PuppetMatrix& at = posed.skin[rest.boneOfA];
        // As much wider as its bone is in the plane it lies in.
        const double wide = std::sqrt(std::abs(at[0] * at[5] - at[1] * at[4]));
        posed.capsules.push_back({bounded(applied(at, rest.capsule.a, 1)), bounded(applied(posed.skin[rest.boneOfB], rest.capsule.b, 1)), bounded(rest.capsule.radius * wide)});
    }
    for (std::size_t i = 0; i < posed.capsules.size(); ++i) {
        const BoneCapsule& each = posed.capsules[i];
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const double low = std::min(each.a[axis], each.b[axis]) - each.radius, high = std::max(each.a[axis], each.b[axis]) + each.radius;
            posed.least[axis] = i > 0 ? std::min(posed.least[axis], low) : low;
            posed.most[axis] = i > 0 ? std::max(posed.most[axis], high) : high;
        }
    }
}

void PuppetPoses::put(double seconds, std::span<const PuppetMatrix> skin)
{
    if (!m_held.empty() && seconds < m_held.back().seconds) m_held.clear();
    if (m_held.empty() || seconds > m_held.back().seconds) {
        // One goes for it where those on both its sides are near enough without it, or the oldest.
        std::size_t gone = 1;
        while (gone + 1 < m_held.size() && m_held[gone + 1].seconds - m_held[gone - 1].seconds >= (seconds - m_held[gone + 1].seconds) * kApart) ++gone;
        if (gone + 1 >= m_held.size()) gone = m_held.size() < kHeld ? m_held.size() : 0;
        if (gone == m_held.size()) m_held.emplace_back();
        else std::rotate(m_held.begin() + std::ptrdiff_t(gone), m_held.begin() + std::ptrdiff_t(gone) + 1, m_held.end());
    }
    PosedBones& now = m_held.back();
    now.seconds = seconds;
    now.skin.assign(skin.begin(), skin.end());
    lay(now);
    for (Limbs& each : m_limbs) each.at.reset();
}

const std::vector<PuppetPoses::Limb>& PuppetPoses::limbs(double seconds, std::int64_t step) const
{
    if (m_limbs.empty()) m_limbs.resize(kMoments);
    Limbs& out = m_limbs[std::uint64_t(step) % kMoments];
    if (out.at != seconds) {
        out.at = seconds;
        out.all.clear();
        out.all.reserve(m_capsules.size());
        const When posed = at(seconds);
        for (std::size_t i = 0; i < m_capsules.size(); ++i) out.all.emplace_back(capsule(posed, i));
    }
    return out.all;
}

PuppetPoses::When PuppetPoses::at(double seconds) const
{
    // Most look back a frame or two.
    std::size_t after = m_held.size() - 1;
    if (!(seconds < m_held[after].seconds)) return {&m_held[after], &m_held[after], 0};
    while (after > 0 && seconds < m_held[after - 1].seconds) --after;
    if (after == 0) return {&m_held.front(), &m_held.front(), 0};
    const PosedBones &before = m_held[after - 1], &next = m_held[after];
    return {&before, &next, (seconds - before.seconds) / (next.seconds - before.seconds)};
}

ParticleVec PuppetPoses::placed(const When& when, const std::array<float, 3>& rest, const std::array<std::uint8_t, 4>& bones, const std::array<float, 4>& weights)
{
    const auto at = [&](const PosedBones& posed) {
        ParticleVec out{};
        for (std::size_t n = 0; n < 4; ++n) {
            if (weights[n] > 0 && bones[n] < posed.skin.size()) out = out + applied(posed.skin[bones[n]], exact(rest), 1) * weights[n];
        }
        return out;
    };
    return when.before == when.after ? at(*when.after) : mix(at(*when.before), at(*when.after), when.by);
}

BoneCapsule PuppetPoses::capsule(const When& when, std::size_t i)
{
    const BoneCapsule &was = when.before->capsules[i], &now = when.after->capsules[i];
    return {mix(was.a, now.a, when.by), mix(was.b, now.b, when.by), std::lerp(was.radius, now.radius, when.by)};
}

bool PuppetPoses::mayMeet(const When& from, const When& to, const ParticleVec& was, const ParticleVec& is, double edge)
{
    for (std::size_t axis = 0; axis < 3; ++axis) {
        double least = from.before->least[axis], most = from.before->most[axis];
        for (const PosedBones* const each : {from.after, to.before, to.after}) {
            least = std::min(least, each->least[axis]);
            most = std::max(most, each->most[axis]);
        }
        if (std::max(was[axis], is[axis]) + edge < least || std::min(was[axis], is[axis]) - edge > most) return false;
    }
    return true;
}

} // namespace wallpaperx::we
