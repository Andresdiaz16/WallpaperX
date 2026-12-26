// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The systems that a system's particles set off (ParticleChild): each time a copy, a ParticleMotion of its own that starts where and when the particle
// came to be or died, not at the frame after; and what runs beside such a copy, one for each. All copies of one child are drawn together, in a space they
// share. What runs beside the first system is no copy but a system as that is (SceneParticles::Running).
//
// What a script has the layer do is for the systems that run as the layer does. A copy goes by what set it off, its own beginning and its end: what a
// particle sets off as the layer stands paused, or as a script asks for particles while it is stopped, plays all the same, and a trail goes on until its
// particle dies. Only stop() ends copies too, with everything else that lives (INFERRED).
//
// What a system gives off before it is first shown (ParticleSystem::startTime) sets off nothing by coming to be, as the clips of the stock fireflies and
// shooting stars show; by dying after that it does.
//
// They go by the time of the system they all come of, its rate among it. A copy lies in that system's space, or in the scene where what set it off
// stays there: turned and scaled as the files say, the same for all copies of a child, each from an origin of its own (INFERRED: a particle's own turn
// does not turn what it sets off). One that follows a particle goes evenly from where that is at one frame to where it is at the next; where frames are
// more than a 25th of a second apart, and copies leave particles in the scene or take a value of the one they follow, the way is gone in parts.
//
// What bounds them, whatever the files say:
// - Of one child no more copies are there than kMaxCopies, or than hold as many particles together as one system may; children share the scene's particles
//   as systems do, and kMaxSceneCopies in the same way. With less room there are fewer copies, not thinner ones.
// - Each copy costs looks (kMaxSceneLooks) as it is brought up to date and as it is set off; without any left none is set off. What runs beside a copy is
//   not lost then: it begins as soon as there are some. Those of a child that is not drawn take none from one that is.
// - Whether a child's own number of copies is reached is decided by when each is over at the latest, its longest particle's life, so the frames do not show.

#include "particle_motion.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace wallpaperx::we {

// What a frame has left of its looks, for the systems drawn and for those only run.
struct ParticleLooks {
    std::size_t drawn = kMaxSceneLooks;
    std::size_t unseen = kMaxUnseenLooks;

    std::size_t& of(bool draws) { return draws ? drawn : unseen; }
};

class ParticleCopies {
public:
    // One child, after the one it is a child of.
    struct Child {
        std::shared_ptr<const ParticleSystem> system;
        ParticleChild how;
        // Among these; nothing for a child of the system they all come of.
        std::optional<std::size_t> parent;
        // Of the sprite sheet it is drawn with, until setSheetFrames().
        std::uint32_t frames = 1;
    };
    struct Copy {
        ParticleMotion motion;
        // Its own number, higher than any before it; that of the copy it comes of, 0 for the first system; and of the particle that set it off.
        std::uint64_t number = 0;
        std::uint64_t of = 0;
        std::uint64_t by = 0;
        // Of the first system's time: when it began, when it stops giving off, and when nothing of it is left at the latest.
        double began = 0;
        double stops = 0;
        double ends = 0;
        // Its origin at two such times.
        ParticleVec was{};
        ParticleVec origin{};
        double wasAt = 0;
        double at = 0;
        bool stopped = false;
        // How many of its parent's particles there were up to the one it follows, that one too.
        std::size_t follows = 0;
        std::optional<ParticleHeritage> heritage;
        // One, for a child some of whose points, or of those its children take from it, are not simply its own.
        std::vector<ParticlePoints> points;
    };
    // What the copies of a child may hold together.
    struct Room {
        double particles = 0;
        double copies = 0;
        // One of them alone.
        double each = 1;
        // Whether that child is drawn.
        bool draws = true;
    };

    ParticleCopies() = default;
    // `written`: as ParticleMotion's.
    ParticleCopies(std::shared_ptr<const ParticleSystem> first, std::vector<Child> children, std::uint64_t seed, const ParticleFactors& written);

    bool empty() const { return m_children.empty(); }
    // Of the sprite sheet that child is drawn with, for the copies there are too.
    void setSheetFrames(std::size_t child, std::uint32_t frames);
    // The most each child's copies can come to with these, before what bounds the scene. Asked before each advance(), which goes by what is found out here.
    std::vector<Room> wanted(const ParticleFactors& factors);
    // `first` as ParticleMotion::advance() with the first of these, and what it sets off with it; `rooms` as wanted() gave them for the same factors, cut to
    // what there is. `draws`: whether the first is drawn. `pointer`: in the layer's space, nothing while it is away.
    void advance(ParticleMotion& first, bool draws, double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share,
                 std::span<const Room> rooms, const std::optional<ParticleVec>& pointer, ParticleLooks& looks);
    bool goesOn() const;
    // Of the first system's time: whether nothing is left of any copy by then; and how long after its last particle's death what that set off goes on at
    // the latest, infinite for ever.
    bool over(double clock) const;
    double after() const { return m_after; }

    std::span<const Copy> of(std::size_t child) const { return m_children[child].copies; }
    // From the space the copies of a child are drawn in to the first system's; and in that one where a copy's origin is, nothing where no way leads there.
    const PuppetMatrix& linear(std::size_t child) const { return m_children[child].linear; }
    std::optional<ParticleVec> originIn(std::size_t child, const Copy& copy, const ParticleSpace& space) const;

private:
    // One too short to be seen, as it was over before the frame, still counts among the child's own number for the rest of it.
    struct Over {
        std::uint64_t of;
        double began;
        double ends;
    };
    struct State {
        Child child;
        std::uint64_t seed = 0;
        // What each copy begins as.
        std::optional<ParticleMotion> model;
        // Turned and scaled as all of its parents and itself are, without a place: into the first system's space. And its parent's, and back from there.
        PuppetMatrix linear;
        PuppetMatrix above;
        std::optional<PuppetMatrix> inverse;
        std::optional<PuppetMatrix> fromParent;
        // As m_twice.
        bool twice = false;
        // Its origins are in the scene, not in the first system's space; and they move.
        bool inScene = false;
        bool moves = false;
        // It takes something of what set it off.
        bool inherits = false;
        ParticleTelling telling;
        // The points it goes by, or that those beneath it take from it; and whether any of them is more than its own.
        ParticlePointsUsed points{};
        bool pointed = false;
        // As the layer has it now: how long one lasts with what runs beside it; and as after(), for one of its copies.
        ParticleSpan span;
        double after = 0;
        // As space of the first system has it now, but for the origin.
        PuppetMatrix toScene{};
        std::optional<PuppetMatrix> toOwn;
        std::size_t most = 0;
        double share = 0;
        bool draws = true;
        std::vector<Copy> copies;
        std::vector<Over> over;
        // Of one that runs beside its parent: the number of the first copy of that one it has not begun beside.
        std::uint64_t next = 0;
    };
    // The first system, or a copy of a child, as what sets others off.
    struct Parent {
        const ParticleMotion& motion;
        const ParticleSystem& system;
        // Null for the first system.
        const Copy* copy;
        // Among its child's copies.
        std::size_t index;
        PuppetMatrix toScene;

        std::uint64_t number() const { return copy != nullptr ? copy->number : 0; }
        // Its own time 0, of the first system's.
        double zero() const { return copy != nullptr ? copy->began - system.startTime : 0; }
        ParticleGiven given(std::size_t i, bool whole) const { return motion.given(i, copy != nullptr && copy->heritage ? &*copy->heritage : nullptr, whole); }
    };
    // Where the particles of one parent are, by their numbers.
    class Whereabouts;

    ParticleFactors sized(bool twice, ParticleFactors factors) const;
    void stepTo(ParticleMotion& first, bool draws, double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share,
                const std::optional<ParticleVec>& pointer, ParticleLooks& looks);
    Parent parentIn(const State& state, std::size_t index) const;
    // Nothing where that copy is gone.
    std::optional<Parent> parentOf(const State& state, const Copy& copy, const ParticleMotion& first) const;
    PuppetMatrix toSceneOf(const State& state, const Copy& copy) const;
    void setOff(State& state, const Parent& parent, std::size_t& looks);
    // One more, unless too many are there then.
    void begin(State& state, const Parent& parent, std::uint64_t by, double at, double stops, const ParticleGiven* given, std::size_t& looks);
    // `where`: of its parent's particles; null for one that follows none, or whose parent is gone.
    void bringUp(State& state, Copy& copy, const std::optional<Parent>& parent, Whereabouts* where, std::size_t& looks);
    void go(State& state, Copy& copy, const std::optional<Parent>& parent, double clock, bool playing, std::size_t& looks) const;
    // Of a copy that comes of that place in its parent's space, or of the parent's own origin, at a time.
    ParticleVec originFrom(const State& state, const Parent& parent, const ParticleVec* place, double at) const;
    void inherit(const State& state, Copy& copy, const Parent& parent, const ParticleGiven& given, double at) const;

    std::shared_ptr<const ParticleSystem> m_first;
    std::vector<State> m_children;
    ParticleFactors m_written;
    ParticleTelling m_telling;
    // Those of the first system's points that are taken from it.
    ParticlePointsUsed m_pointsTaken{};
    double m_after = 0;
    // The way copies go matters, not only where they are.
    bool m_byWay = false;
    // The first system stays in the scene and its particles set others off: the layer's size counts twice for it, as it does for what they set off
    // to stay there. Seen in the clips of the stock rain splashes and power up; systems in the scene without such children have it once.
    bool m_twice = false;
    std::uint64_t m_numbers = 0;
    // As stepTo() is under way: the first system's time, its space, its points where something goes by them, and what copies are given.
    double m_clock = 0;
    ParticleSpace m_space;
    std::optional<ParticlePoints> m_points;
    std::optional<ParticleVec> m_pointer;
    ParticleFactors m_factors;
    // As the last advance() left them, and what it was given.
    ParticleFactors m_held;
    PuppetMatrix m_wasScene{};
    std::optional<ParticlePoints> m_wasPoints;
};

// Puts the control points of a system from `from` on where the particles of another are, in their order; those its file places in another way are passed over
// (ParticleChild::pointsFrom). `itself`: of what one of those particles set off, that one, which comes first and is where the system is. One without a
// particle, or with no `other` any more, stays where `motion`, the system, last had it. `toOwn`: from the space the other's are held in.
void pointsAtParticles(const ParticleSystem& system, std::size_t from, std::optional<std::uint64_t> itself, const ParticleMotion& motion,
                       const ParticleMotion* other, const PuppetMatrix& toOwn, ParticleFactors& factors);

// The systems of a scene, held apart from what draws them so that another renderer of the same scene goes on with them: those
// its latest renderer runs, which a renderer before it may share.
struct SceneParticles {
    struct Key {
        std::int64_t object = 0;
        // Among the layer's (placedParticles()).
        std::size_t place = 0;
        std::string file;
        // Those of the layer's whose copies it runs, and whether it is drawn itself: another renderer may have refused others.
        std::vector<std::size_t> children;
        bool draws = true;
        bool operator==(const Key&) const = default;
    };
    struct Running {
        Key key;
        ParticleMotion motion;
        // What it sets off.
        ParticleCopies copies;
        // The one it runs beside, where it begins again with that one's periods.
        std::shared_ptr<const Running> parent;

        // As ParticleMotion's, with what it sets off and the periods it begins again with. The layer's factors, which are the same for all of its systems but
        // for their points.
        bool goesOn(const ParticleFactors& factors) const;
        // No frame need have been drawn since the last of it died. One that is only there for others to go by never has anything left itself.
        bool finished(double seconds) const;
    };
    std::vector<std::shared_ptr<Running>> systems;

    // The latest scene time any of them stands at. None goes back, so the clock of whoever goes on with them starts no earlier.
    double time() const
    {
        double latest = 0;
        for (const auto& each : systems) latest = std::max(latest, each->motion.time());
        return latest;
    }
};

} // namespace wallpaperx::we
