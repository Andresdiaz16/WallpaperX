// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A particle system running: its living particles at a moment of the scene, on the processor, drawing nothing.
//
// What moves a particle is worked out exactly over any length of time (a constant pull and a drag have a closed form), and
// each is emitted at its own moment, given values that follow from the system's seed and its number alone. So where the
// particles are does not depend on how often advance() is called; and a system started late, or left standing for longer than
// a particle lives, is brought up to date by emitting only those that may still be alive, never by running through the time
// between. Where maxcount holds particles back, which of them were held back follows from the history, so a system taken over
// by another renderer is handed over whole (SceneParticles, particle_copies.h).
//
// Forces that depend on where a particle is or how fast it goes have no closed form. A system with any (ParticleSystem::stepped()) takes steps, of its
// own time and never of the frames': each particle is held at the step past the clock and the one before, and shown between them
// (particle_steps.cpp). So these do not depend on the frames either.
//
// A control point and the sound are known only at the frames: a point is taken to go evenly from one to the next, and a sound to hold
// until it. Where particles stay in the scene that is the way the point goes there, its layer's own movement with it. As a step ends
// past the clock, where no point is known yet, a stepped system finds each where it was one step earlier: that is known by then,
// whatever the frame rate, and no part of the way is left out or gone twice. What was not there, or was silent, gives nothing off
// for the time before it came.
//
// Behind the particles of a rope trail the places they were at are kept, at even times of the system's own (ParticleSprite::Rope::Trail),
// so that the way does not depend on the frames either, stands while its time does, and is there at once after a late start or a gap.
//
// Two rules bound a scene, whatever its files say:
// - The systems share kMaxSceneParticles by how many each can have alive (count()). Where that is more, one past its even share
//   runs as if its file asked for as much less: of all it would give off and may hold, the same part.
// - In a frame no more than kMaxSceneLooks emissions are looked at, and kMaxUnseenLooks of systems that are only run, counted as it is done.
//   What a frame does not come to is never given off. Forces are counted among them, kForcesALook to one; as they run out steps grow longer,
//   and then go without.

#include "particle_bones.h"
#include "particle_flock.h"
#include "particle_math.h"
#include "particle_path.h"
#include "particle_picture.h"
#include "particles.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace wallpaperx::we {

class Dice;
class ParticleMotion;

// As many of a stepped system's forces on one particle take about as long as giving one off; a turbulence and a vortex count for
// three.
inline constexpr std::size_t kForcesALook = 4;
// And of particles or copies that are only counted through.
inline constexpr std::size_t kCountedALook = 16;

// What a scene's scripts last had a layer's systems do; as made, what runs from the scene's start, untouched.
struct ParticleRun {
    // It gives off particles, from its beginning on or from where it paused.
    bool playing = true;
    // How often everything alive was cleared. Playing after that begins anew, as it did when the scene started.
    std::uint64_t clears = 0;
    // How many particles each emitter was asked for besides, at once, since the last clear.
    std::uint64_t asked = 0;

    bool operator==(const ParticleRun&) const = default;
};

// A layer's "instanceoverride" at a moment, and its scripts' word. `rate` is the speed its whole time runs at and `count` multiplies
// the emission, what is emitted at once excepted; the others are given to each particle as it is emitted, which keeps them, but for
// `speed`, which gravity and the other forces follow as they go.
struct ParticleFactors {
    double alpha = 1;
    double size = 1;
    double lifetime = 1;
    double speed = 1;
    double count = 1;
    double rate = 1;
    // 0 to 1. Multiplies every particle's, and stands for what a colour's initializer would give, so that one with such an initializer has it twice.
    std::optional<ParticleVec> color;
    // Where its control points are and how they are turned, in place of what the file says; not one that follows the pointer or a
    // parent's.
    std::array<std::optional<ParticleVec>, kControlPoints> points{};
    std::array<std::optional<ParticleVec>, kControlPoints> angles{};
    ParticleRun run;

    bool operator==(const ParticleFactors&) const = default;
};

// Where a system's control points are in its layer's space and how they are turned, and past them the pointer. Nothing: it is not there,
// so what starts from it gives nothing off, and what acts by it does not act. The last is the layer itself, which ParticleMotion alone follows, for
// walls among particles that stay in the scene. Between them, in ParticleLoan's order, the layers it takes something from, whole: from their space to its
// own.
using ParticlePoints = std::array<std::optional<PuppetMatrix>, kControlPoints + 2 + kParticleLoans>;
using ParticlePointsUsed = std::array<bool, kControlPoints + 2 + kParticleLoans>;
constexpr std::size_t pointOf(ParticleLoan loan) { return kControlPoints + 1 + std::size_t(loan); }
inline constexpr std::size_t kLayerItself = kControlPoints + 1 + kParticleLoans;

// What those layers have, in their own spaces: each there where its ParticlePoints is.
struct ParticleLent {
    const PathLine* path = nullptr;
    const ParticlePicture* picture = nullptr;
    // Its layer's.
    ParticleVec tint{1, 1, 1};
    // Of a picture on a puppet's mesh, null for any other; and of the puppet that particles do not pass.
    const PuppetPoses* bends = nullptr;
    const PuppetPoses* bones = nullptr;
};
// The sound's levels in 16 bands, the lowest first, 0 to 1.
struct ParticleSound {
    std::array<float, 16> left{};
    std::array<float, 16> right{};
};

// What a particle is to the systems it sets off, as it is seen; its velocity and place in its layer's space, or for one that stays in the
// scene in that.
struct ParticleGiven {
    ParticleVec position{};
    ParticleVec velocity{};
    ParticleVec rotation{};
    ParticleVec turning{};
    ParticleVec color{1, 1, 1};
    double alpha = 1;
    double size = 0;
    // What of the layer's factors is in its colour, its alpha and its size, however it came there.
    ParticleVec tintedBy{1, 1, 1};
    double fadedBy = 1;
    double sizedBy = 1;
};
// The one that set a system off, in that system's space, at two times of that system's own.
struct ParticleHeritage {
    ParticleGiven was;
    ParticleGiven now;
    double wasAt = 0;
    double nowAt = 0;
    // Whether it still did at the later of them.
    bool lives = true;

    ParticleGiven at(double time) const;
};
// Of a system that is to tell (ParticleTelling): a particle came to be, or died, at that time of the system's own.
struct ParticleEvent {
    enum class What { Birth, Death };
    What what = What::Birth;
    double at = 0;
    // The particle's own number (ParticleMotion::id()), the same whatever the frame rate.
    std::uint64_t by = 0;
    // Of a birth: when it is to die.
    double ends = 0;
    ParticleGiven given;
};
struct ParticleTelling {
    bool births = false;
    bool deaths = false;
    // All of what a particle is; else where it is alone, the rest of ParticleEvent::given as it is made.
    bool whole = false;
    // For how long after a particle's death what it set off may still be seen: so far back they are told of after a late start or a gap.
    double reach = 0;
};
// A period of an emitter began, at that time of the system's own; `by` a number of its own, the same whatever the frame rate.
struct ParticlePeriod {
    double at = 0;
    std::uint64_t by = 0;

    auto operator<=>(const ParticlePeriod&) const = default;
};
// How a system that runs beside its parent begins, as the files have it.
struct ParticleBeginning {
    // That something does, by its system's seed (ParticleMotion's).
    struct Turn {
        std::uint64_t seed = 0;
        double probability = 1;
    };
    // Its own, and those of all it runs beside: where one of them does not come, neither does this. It gives nothing off until the next time then.
    std::vector<Turn> turns;
    // It begins again with each of its parent's periods, not before the first: the shortest time between two. 0 for one that begins once.
    double every = 0;
};

// What of the scene its remapped values and walls go by.
struct ParticleScene {
    // Its canvas reaches from 0 to these; none without.
    std::array<double, 2> size{};
    // Seconds since it started, and how much of the day is over.
    double runtime = 0;
    double day = 0;
    // How fast the time a system is given goes against these: a layer's rate for what its particles set off, as that goes by the layer's own time.
    double rate = 1;

    // As it was so many of its seconds ago.
    ParticleScene earlier(double seconds) const
    {
        ParticleScene out = *this;
        out.runtime -= seconds;
        out.day -= seconds / kDaySeconds;
        return out;
    }
};

// A layer's space against the scene's, and what of the scene reaches its systems.
struct ParticleSpace {
    PuppetMatrix toScene{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // Nothing for a layer squashed flat.
    std::optional<PuppetMatrix> toLayer = toScene;
    // Null: as particlePoints() places them without a pointer or a parent.
    const ParticlePoints* points = nullptr;
    // Null for silence.
    const ParticleSound* sound = nullptr;
    // Null for a system no particle set off.
    const ParticleHeritage* heritage = nullptr;
    // Of one with ParticleBeginning::every: its parent, brought up to date before it. Null for any other.
    const ParticleMotion* parent = nullptr;
    ParticleScene scene{};
    ParticleLent lent{};
};

// Gives back what a burst took, once it is over.
template <class T> void giveBack(std::vector<T>& held)
{
    constexpr std::size_t kSmall = 32;
    if (held.capacity() > kSmall && held.capacity() > 4 * held.size()) held.shrink_to_fit();
}

// As a system takes them: each within what a factor may be, and those its file passes over left out.
ParticleFactors takenBy(const ParticleSystem& system, ParticleFactors factors);

// The points of a system there, its space's own `points` not asked. `pointer`: in the layer's space, nothing while it is not over the
// scene's screen. `parent`: those of the system it is a child of, `fromParent` leading from that one's space to this one's; null for
// a layer's own. `used`: only those, null for all of them; the others are not there.
ParticlePoints particlePoints(const ParticleSystem& system, const ParticleFactors& factors, const ParticleSpace& space,
                              const std::optional<ParticleVec>& pointer, const ParticlePoints* parent, const PuppetMatrix& fromParent,
                              const ParticlePointsUsed* used = nullptr);

// A particle as it is drawn: every number finite.
struct ParticleLook {
    // In its layer's space.
    std::array<float, 3> position{};
    std::array<float, 3> rotation{};
    std::array<float, 3> velocity{};
    // How wide it is drawn: half the size it was given, as Wallpaper Engine draws it.
    float width = 0;
    std::array<float, 4> color{};
    // Where in its sprite sheet it is, 0 up to 1.
    float sheet = 0;
};

// A place a particle was at, in its layer's space, so many seconds of its system's ago.
struct ParticlePast {
    ParticleVec position{};
    double ago = 0;
    // It did not go from there to the one before this: it was put elsewhere.
    bool apart = false;
};

class ParticleMotion {
    // Steps a second of a stepped system's time. Each is of second order; at this many the stock systems' fastest swirls are within a pixel or
    // so of what far finer steps give.
    static constexpr double kSteps = 60;

public:
    // `sheetFrames`: of the sprite sheet it is drawn with, 1 for a plain picture. `written`: the layer's count and lifetime as its file has them,
    // whatever a setting, an animation or a script makes of them later.
    ParticleMotion(std::shared_ptr<const ParticleSystem> system, std::uint64_t seed, std::uint32_t sheetFrames, const ParticleFactors& written = {},
                   const ParticleBeginning& beginning = {});
    // Another of the same system, from its beginning; of one not advanced yet.
    ParticleMotion another(std::uint64_t seed, std::uint32_t sheetFrames) const;
    // It is drawn with another sprite sheet from now on.
    void setSheetFrames(std::uint32_t frames) { m_sheetFrames = std::max(frames, 1u); }

    // How many it can have alive then: what its emitters give off in the longest life, with what they give off at once, or what
    // lives if that is more; no more than maxcount and kMaxLiveParticles. Emitters that give off nothing more, or are paused, count
    // together for no more than what lives.
    double count(double seconds, const ParticleFactors& factors) const;
    // To the scene's time `seconds`; the last asked for again only gives other factors, and one before it nothing. The first call finds the system as long
    // running as its start time says. `factors` hold from this call on: until it, those of the last one did. None is emitted
    // while as many live as maxcount and kMaxLiveParticles allow. Where count() is more than `share`, no more than that live:
    // its emitters give off as much less, each evenly, and of more alive the oldest go. `looks` is what the frame has left of
    // kMaxSceneLooks, less those taken here; at 0 nothing is given off.
    void advance(double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share, std::size_t& looks);
    // The scene's time it stands at; 0 before the first advance().
    double time() const { return m_seconds.value_or(0); }
    std::size_t alive() const { return m_particles.size(); }
    // Whether it was advanced at all; the system's own time; and that at a moment of the scene from there on, with those factors for the first.
    bool begun() const { return m_seconds.has_value(); }
    double clock() const { return m_clock; }
    double clockAt(double seconds, const ParticleFactors& first) const { return ownTime(seconds, begun() ? m_factors : takenBy(*m_system, first)); }
    // Its own time as it was first seen, or again after a script cleared it or a period of its parent's began it anew: what it gave off before that was
    // never seen to come.
    double shown() const { return m_shown; }
    // How long nothing of it is left after it began, with those factors.
    double lasts() const { return spanOf(*m_system, m_factors.lifetime).lasts; }
    // Which points its particles go by.
    const ParticlePointsUsed& pointsUsed() const { return m_points; }
    // As advance() was last given them.
    const ParticleFactors& factors() const { return m_factors; }

    // What it is to tell from now on, and what it told since that was last cleared: births in the order they are given off, as the particles are.
    void tell(const ParticleTelling& telling) { m_telling = telling; }
    std::vector<ParticleEvent>& told() { return m_told; }
    const std::vector<ParticleEvent>& told() const { return m_told; }
    // Periods are kept for a child that begins again with them: the latest, and those that ended no longer ago than its particles live, `life` of the
    // layer's lifetime.
    void keepPeriods(double life);
    // Whether one more may begin; and whether none was to by then, at least not where it stood since.
    bool periodsToCome(const ParticleFactors& factors) const;
    bool periodsOver(double seconds) const;
    // The i-th's own number, which no other of its system has.
    std::uint64_t id(std::size_t i) const { return m_particles[i].seed; }
    // Where alone it is, unless `whole`.
    ParticleGiven given(std::size_t i, const ParticleHeritage* heritage, bool whole) const;
    // Whether a later moment looks otherwise with these factors: something lives, may be emitted, or was asked for.
    // `again`: it is to begin with one more of its parent's periods.
    bool goesOn(const ParticleFactors& factors, bool again = false) const;
    // The scripts' word advance() last followed.
    const ParticleRun& run() const { return m_factors.run; }
    // Whether it has come to its end by itself by then: its emitters' durations are over, it gives nothing off at once any more,
    // and nothing lives. An emission a layer's `count` holds at 0 may go on, and is not over. `again` as for goesOn().
    bool finished(double seconds, bool again = false) const;

    // The i-th alive as advance() left it, oldest first; `brightness` multiplies its colour.
    ParticleLook look(std::size_t i, const ParticleSpace& space, double brightness = 1) const;
    // The way the i-th went that one of its system's rope trails shows, from where `now` has it to where it was so long ago, or was born:
    // in no more parts than ParticleSystem::quadsEach() counts for that rope.
    void way(std::size_t i, const ParticleLook& now, const ParticleSprite::Rope::Trail& trail, const ParticleSpace& space,
             std::vector<ParticlePast>& out) const;
    // How long the i-th has lived, in seconds of its system's.
    double age(std::size_t i) const { return m_clock - m_particles[i].born; }
    // Of a system with a rope through its particles: how far along that the i-th is, 0 at the newest and 1 at the oldest. `smooth`: by
    // their ages rather than by counting them, so that it does not jump as one comes or goes.
    double alongRope(std::size_t i, bool smooth) const;
    // And where it is on a picture that moves along with them and goes by once in ParticleSystem::ropeRepeat() times
    // `uvScale` of them: in repeats, the newest's within one of 0 and the older ones' further on. But for whole repeats, which do not show, it
    // keeps its place whatever comes or goes.
    double onPicture(std::size_t i, double uvScale) const;

private:
    struct Particle {
        // Of its system's time.
        double born = 0;
        // As it was given, which what changes it goes by shares of; and until its end, which a wall may bring sooner.
        float life = 0;
        float lasts = 0;
        float size = 0;
        float alpha = 0;
        // In the scene's space for a system that stays there, else the layer's.
        std::array<float, 3> position{};
        std::array<float, 3> velocity{};
        std::array<float, 3> rotation{};
        std::array<float, 3> turning{};
        std::array<float, 3> color{};
        // As ParticleGiven's, of the three above.
        float sizedBy = 1;
        float fadedBy = 1;
        std::array<float, 3> tintedBy{1, 1, 1};
        // How far along its path it is, 0 at its start and 1 at its end, and on past that (ParticleTravel).
        float way = 0;
        // What its swings and its frame are drawn from.
        std::uint64_t seed = 0;

        double end() const { return born + double(lasts); }
        // How much of its life is over at that age.
        double part(double age) const { return life > 0 ? std::clamp(age / life, 0.0, 1.0) : 1.0; }
    };
    // Of one of a stepped system: it is as at `to`, and was so at `from`; then the number of the step after.
    struct Stepping {
        double from = 0;
        double to = 0;
        std::int64_t next = 0;
        // How often it began its path anew.
        std::uint32_t lap = 0;
        std::array<float, 3> wasPosition{};
        std::array<float, 3> wasVelocity{};
        std::array<float, 3> wasRotation{};
    };
    // One of a stepped system as it is worked with, in its layer's space.
    struct Going {
        ParticleVec position;
        ParticleVec velocity;
        ParticleVec rotation;
        ParticleVec turning;
        // It went on from the other end of its path in the last step: where that is.
        std::optional<ParticleVec> jumped;
    };
    // What the last advance() found round the system.
    struct Around {
        // The points as given to it, and which of them were there the time before too.
        ParticlePoints given;
        ParticlePointsUsed stayed{};
        // Where its particles find each at three times of its own, going evenly from one to the next, and which go anywhere.
        std::array<double, 3> times{};
        std::array<ParticlePoints, 3> way;
        ParticlePointsUsed moves{};
        // Each stood where the file puts it at all three: until the layer moves they stay so.
        bool settled = false;
        // From the layer's space, which all these are in, to the scene's; nothing where the layer was squashed flat.
        std::optional<PuppetMatrix> toScene;
        // Until then, and from then on.
        ParticleSound heard;
        ParticleSound sound;
    };
    // A time on the way of the points: after which of its times, and how far from there to the next.
    struct Along {
        std::size_t after;
        double by;
    };
    struct Emission {
        // How many it has given off, whole ones and the share of the next.
        double given = 0;
        // Of a periodic one: when its present stretch began, how long it emits and then rests, and how many there were.
        double since = 0;
        double emits = 0;
        double rests = 0;
        std::uint64_t stretch = 0;
        // What it gives off at once as the system starts is given off.
        bool burst = false;

        double next() const { return since + emits + rests; }
    };

    std::uint32_t places() const { return m_places; }
    // The point it starts from, or the layer.
    static std::optional<std::size_t> startOf(const ParticleEmitter& emitter)
    {
        const std::optional<ParticleLoan> loan = emitter.borrows();
        return loan ? std::optional(pointOf(*loan)) : emitter.controlPoint;
    }
    // That is there; and was since the advance() before.
    bool here(const ParticleEmitter& emitter) const { return !startOf(emitter) || m_around.empty() || m_around.front().given[*startOf(emitter)]; }
    bool stayed(const ParticleEmitter& emitter) const { return !startOf(emitter) || m_around.empty() || m_around.front().stayed[*startOf(emitter)]; }
    // The system's own time at the scene's `seconds`, which `held` lead up to.
    double ownTime(double seconds, const ParticleFactors& held) const;
    // Nothing of before is left with these: the first ones, or a script cleared it since.
    bool anew(const ParticleFactors& factors) const { return !m_seconds || factors.run.clears != m_factors.run.clears; }
    // How long it has given off particles by `clock` where it begins then: as long as the scene has run, for one no script
    // stopped before it was first seen.
    double begunFor(double clock, const ParticleFactors& given) const { return !m_seconds && given.run.clears == 0 ? clock : m_system->startTime; }

    // How many each emitter is asked for with these that it has not given off.
    std::uint64_t askedFor(const ParticleFactors& factors) const;

    // Whether what begins with that period, or 0, is not its turn.
    bool refused(std::uint64_t by) const;
    // Whether it is not its turn now; with `again`, whether it never is in any period to come.
    bool passedOver(bool again) const;
    // Its parent's periods it has not begun with yet, and when they are of its own time; but for those of which nothing can be left. Of those at once the
    // last.
    struct Again {
        double at;
        ParticlePeriod with;
    };
    std::vector<Again> beginnings(const ParticleSpace& space, double lifetime) const;
    // Its emission begins, so long ago, and is brought to where it was `rests` ago.
    void begin(double ago, double rests, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks);
    // What each emitter gives off at once, that part of it, born at `at`, unless it was already. That is as the system starts;
    // where nothing would have been seen of it then, its layer being at no opacity or lifetime or its point not there, as soon as
    // something is. None is made that is dead by `to`, unless others still live then.
    void burst(double at, double to, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks);
    // So many from each emitter now, in turn, that part of them.
    void giveOff(std::uint64_t each, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks);
    // Emits what falls between two times of the emission's, `behind` the system's, that part of it, moved to the clock, `now` of the emission's: in the
    // order it is born, what periodic emitters give off at once as their periods begin among the rest.
    void emit(double from, double to, double now, double behind, const ParticleFactors& factors, const ParticleSpace& space, std::size_t most, double part,
              std::size_t& looks);
    // One particle, born at `at` and moved on by `seconds`; held if it lives on after `until`. When it dies.
    double giveOne(std::size_t emitter, std::uint64_t number, std::uint64_t place, double at, double seconds, double until,
                   const ParticleFactors& factors, const ParticleSpace& space, std::size_t& looks);
    // Moves what lives on by so long, from the `first` held on.
    void moveAll(double seconds, double speed, const ParticleSpace& space, std::size_t& looks, std::size_t first = 0);
    void bury(std::size_t most);
    // Whether a periodic one is in a stretch it emits in; not, where the looks run out before that is known.
    bool emitting(std::size_t emitter, double at, std::size_t& looks);
    // On to a periodic one's next stretch, on the way to `until`; not without looks.
    bool nextStretch(std::size_t emitter, double until, std::size_t& looks);
    // `place`: how many it gave off before it, for what puts them one after another.
    Particle made(std::size_t emitter, std::uint64_t number, double at, const ParticleFactors& factors, const ParticleSpace& space,
                  std::uint64_t place) const;
    // Within made(), in the layer's space, of an emitter that takes what it starts from from another layer: where, how fast, and how it is coloured.
    struct Start {
        // That layer's; nothing where it is not there.
        std::optional<PuppetMatrix> there;
        ParticleVec position{};
        ParticleVec velocity{};
        std::array<double, 4> color{1, 1, 1, 1};
        // ParticleTravel's.
        double way = 0;
    };
    Start startOn(const ParticleEmitter& emitter, std::uint64_t place, double at, Dice& dice) const;
    // Within made(), in the layer's space: where it goes and how fast, and by how much smaller it is.
    void put(const ParticleInitializer& given, std::size_t emitter, std::uint64_t place, double at, Dice& dice, ParticleVec& position,
             ParticleVec& velocity, double& smaller) const;
    // One of a system that is not stepped.
    void move(Particle& particle, double seconds, double speed, const ParticleSpace& space) const;
    // Its movement alone.
    void fall(Particle& particle, const ParticleMovement& movement, double seconds, double speed, const ParticleSpace& space) const;
    // `position`, in the layer's space, moved off by what swings it at that age.
    ParticleVec swung(const Particle& particle, ParticleVec position, const ParticleVec& velocity, double age) const;

    // Of one at `clock`: where it is seen, look(), and what it is to those it sets off; `stepping` null for one that stands where it is held.
    Going seenAt(const Particle& particle, const Stepping* stepping, double clock, const ParticleSpace& space) const;
    // `now`: given what that is made of.
    ParticleLook lookOf(const Particle& particle, const Stepping* stepping, double clock, const ParticleSpace& space, double brightness, ParticleGiven& now) const;
    ParticleGiven givenOf(const Particle& particle, const Stepping* stepping, double clock, const ParticleHeritage* heritage, bool whole) const;
    // What the first `operators` of the system make of a particle's look at `clock`.
    void dress(ParticleGiven& now, const Particle& particle, double clock, const ParticleSpace& space, std::size_t operators) const;
    // What it gives one that is `now` so, in the layer's space, at `time` of the system's; nothing where a point it goes by is not there.
    std::optional<ParticleVec> remapped(const ParticleRemap& remap, const ParticleGiven& now, double part, double time, std::uint64_t seed) const;
    void remapFirst(const ParticleRemap& remap, ParticleGiven& now, ParticleVec& own, double& life, double at, double speed, std::uint64_t seed) const;
    void tellBirth(const Particle& particle, const ParticleSpace& space, std::size_t& looks);
    // Of one that is held as it was at `at` and dies by the clock, or that is brought to its end already.
    void tellDeath(Particle particle, Stepping stepping, double at, double speed, const ParticleSpace& space, std::size_t& looks);
    // Keeps the periods begun by then that nothing was due in yet.
    void passPeriods(double until, std::size_t& looks);
    bool keepsPeriods(const ParticleEmitter& emitter) const { return m_keeps && emitter.periodic; }
    // Those added to the first `sorted` of them take their places, and those long gone go.
    void sortPeriods(std::size_t sorted);
    // Whether one may begin once it has given off particles for so long.
    bool periodsAfter(double emitted) const;

    // With Stepping::lap as it was there.
    struct Place {
        std::array<float, 3> position{};
        std::uint32_t lap = 0;
    };
    // The places kept of the i-th's way, m_kept of them, the n-th even time's at n modulo that; null without any. Room is made for a new one.
    Place* pastOf(std::size_t i);
    // Calls `keep` for each even time after `from`, and up to `to`, that is still kept by then.
    template <class Keep> void eachKept(double from, double to, Keep&& keep) const;
    // Of a particle as it was at `at`: where it was then, in the space it is held in.
    void remember(Place* past, std::int64_t time, const Particle& particle, const ParticleVec& position, const ParticleVec& velocity, double at,
                  const ParticleSpace& space, std::uint32_t lap = 0) const;
    // Where it is born, which its way ends at.
    void rememberBirth(Place* past, const Particle& particle, const ParticleSpace& space) const;
    // Of a system that is not stepped, on from `at` to the clock.
    void rememberWay(Place* past, const Particle& particle, double at, double speed, const ParticleSpace& space) const;

    // particle_steps.cpp. Puts the clock's points and sound in m_around, which it was `from` before; with `fresh`, nothing was before.
    void lookAround(const ParticleFactors& factors, const ParticleSpace& space, double from, bool fresh);
    Along along(double time) const;
    std::optional<PuppetMatrix> pointAt(std::size_t point, double time) const;
    std::optional<ParticleVec> placeAt(std::size_t point, double time) const;
    // Units a second; of what is at `off` in the point's own space.
    ParticleVec speedAt(std::size_t point, double time, const ParticleVec& off = {}) const;
    // The system's seconds to one of the scene's, and how long so many of them are there: for one that stands, nothing.
    double fast() const { return m_factors.rate * m_scene.rate; }
    double inScene(double seconds) const { return fast() > 0 ? seconds / fast() : 0; }
    // The moment of the scene at which what is lent is seen as the points are, at that time of the system's.
    double sceneAt(double time) const { return m_scene.earlier(inScene(m_clock - time + (m_stepped ? 1 / kSteps : 0))).runtime; }
    // Of the one that ends then.
    static std::int64_t stepAt(double time) { return std::llround(time * kSteps); }
    // 0 to 1, of Around::heard for what happened since the advance() before, or of Around::sound from now on.
    double loud(const ParticleHearing& hearing, ParticleSound Around::* sound) const;
    // How many steps each of so many particles may take now, and how loud it was for each operator: a step ends past the clock but
    // sees what was at its beginning, as it does the points.
    void makeRoom(double most, std::size_t looks);
    // By its steps to the one past the clock; or by one to `flocks`, for one of a flock.
    void follow(Particle& particle, Stepping& stepping, Place* past, double speed, const ParticleSpace& space, std::size_t& looks,
                std::optional<std::int64_t> flocks = {});
    // All of a system that flocks, together: each step sees where the others were at its beginning.
    void followAll(double speed, const ParticleSpace& space, std::size_t& looks);
    // Of one of a layer that is not squashed flat.
    Going goingOf(const Particle& particle, const ParticleSpace& space) const;
    // Whether a remap put it elsewhere than it was given off.
    bool fasten(Going& at, const Particle& particle, double speed, const ParticleSpace& space) const;
    // Until when: sooner than `to` where a wall deleted it on the way.
    double step(Going& at, Particle& particle, double from, double to, double speed, const ParticleSpace& space);
    // Along its path for so long; 0 to `seconds`, how much of that it was let go for.
    double travel(Going& at, Particle& particle, const ParticleTravel& travel, double from, double to, double speed, std::uint64_t which) const;
    // Of a remap that carries, `times` as often as Wallpaper Engine would in a 60th of a second.
    void carry(Going& at, const ParticleRemap& remap, const Particle& particle, double time, double times, double speed, const ParticleSpace& space,
               std::size_t which) const;
    // Counts one more pass over the walls.
    void passWalls()
    {
        m_unpaid += m_walls;
        m_again += double(m_walls);
    }
    // A wall as one step finds it. `began` and `now` lead from where its file has it to where it is in the layer's space, as the step begins and ends.
    struct Faced {
        const ParticleWall* wall;
        // Else it is where its file has it, and none of the matrices is there.
        bool placed;
        bool moves;
        PuppetMatrix began;
        PuppetMatrix beganBack;
        PuppetMatrix now;
        PuppetMatrix back;
        // Of the particle at the step's end; 0 for one that goes by its middle. And how much larger that is than at its beginning.
        double edge;
        double grew;

        // The first among the bones, as wide as their layer is.
        double edgeAtBones() const { return edge * std::sqrt(std::abs(back[0] * back[5] - back[1] * back[4])); }
    };
    // Out of every one of these that has it where it is as the step ends: they may lie over each other, and what one of them put it out of may be in the next.
    // Nowhere where there is no way out.
    void clearOf(Going& at, std::span<const Faced> walls, const Particle& particle, double to, const ParticleSpace& space);
    // Keeps a particle that was `began` so from passing any wall on the straight way it goes, in the order it comes to them. As step().
    double meet(Going& at, const Going& began, Particle& particle, double from, double to, const ParticleSpace& space);
    // From where its file has a wall that is not the scene's edges to where it is in the layer's space.
    std::optional<PuppetMatrix> whereIs(const ParticleWall& wall, double time) const;
    // Half as wide as one that is `at` so is drawn, by the first `operators`.
    double edgeOf(const Going& at, const Particle& particle, double time, const ParticleSpace& space, std::size_t operators) const;
    // How far along `way` one may be from where it was put, by the rounding of what it is kept as.
    double roundedBy(const ParticleVec& place, const ParticleVec& way, const ParticleSpace& space) const;

    std::shared_ptr<const ParticleSystem> m_system;
    // Of the system, and of what it gives off and when, which is another one with each period it begins again with.
    std::uint64_t m_seed;
    std::uint64_t m_giving;
    std::uint32_t m_sheetFrames;
    ParticleBeginning m_beginning;
    std::uint32_t m_places;
    double m_longestLife;
    // What the file's parts make of it: goes by steps, the first of its movements, how many forces it has, hears the sound, which
    // points are used, the pointer last, and whether by more than emitters that start from one that stays.
    bool m_stepped;
    const ParticleMovement* m_movement = nullptr;
    std::size_t m_forces = 0;
    // Its walls round bones, and what their capsules count for, in m_forces and m_walls both.
    std::size_t m_boneWalls = 0;
    std::size_t m_capsules = 0;
    const ParticleTravel* m_travel = nullptr;
    ParticleLent m_lent;
    // Of them, its walls.
    std::size_t m_walls = 0;
    // What giving one particle off counts for among the looks.
    std::size_t m_each = 1;
    bool m_hears;
    ParticlePointsUsed m_points{};
    bool m_byPoints = false;
    // Something counts from each period's start.
    bool m_restarts = false;
    // Something swings its particles' places.
    bool m_swings = false;
    // A rope goes through its particles.
    bool m_roped = false;
    // Of rope trails: ParticleSystem::trailEvery, the even times a place is kept at, and how many of them are; none without a rope trail.
    double m_every = 0;
    std::uint32_t m_kept = 0;
    // The scene's time last asked for, nothing before the first; and the system's own, which starts at 0 and runs at `rate`.
    std::optional<double> m_seconds;
    double m_clock = 0;
    // How far behind it the emission's time is, which stands while paused and starts over after a clear, and is what durations and
    // periods count; nothing until it begins.
    std::optional<double> m_behind;
    double m_shown = 0;
    // It was not its turn as it last began.
    bool m_refused = false;
    // The last of its parent's periods it began with, of that one's time.
    std::optional<double> m_beganWith;
    // As last given, each within what a factor may be.
    ParticleFactors m_factors;
    // Of the system's time, when the last of what was given off at once as it started can be dead.
    double m_burstEnds = 0;
    std::vector<Particle> m_particles;
    // Of a stepped system, one for each of them.
    std::vector<Stepping> m_stepping;
    // Of a system with rope trails, m_kept for each of them, in the space they are held in.
    std::vector<Place> m_past;
    // Of a system with a rope through them, each one's number among all given off, those that were dead before they were seen too, and the next
    // one's; ParticleSystem::ropeRepeat(); when the first of those the rope has gone through since it was last empty was born, and when the last
    // of them dies.
    std::vector<std::uint64_t> m_onRope;
    std::uint64_t m_nextOnRope = 0;
    double m_ropeRepeat = 2;
    double m_ropeBegan = 0;
    double m_ropeEnds = 0;
    std::vector<Emission> m_emissions;
    ParticleTelling m_telling;
    std::vector<ParticleEvent> m_told;
    // keepPeriods(), and since when they are.
    struct Keeping {
        double life;
        double since;
    };
    std::optional<Keeping> m_keeps;
    // In the order they began. One that was going already when the system was first shown, or again, began then.
    std::vector<ParticlePeriod> m_periods;
    // Of a system with a remap: what advance() was last given; and the way back to its layer, for particles that stay in the scene.
    bool m_remaps = false;
    ParticleScene m_scene;
    std::optional<PuppetMatrix> m_toLayer;
    // One for each operator that flocks, empty but while they are followed together; and whether something may delete one of them.
    std::vector<ParticleFlock> m_flocks;
    bool m_flocksDie = false;
    // Every point used stands where the file puts it, unless a layer puts it elsewhere.
    bool m_ownPoints = true;
    // One, once the system needs it; most do not.
    std::vector<Around> m_around;
    // Of an advance(): how many steps a particle may take, 0 for no forces, and the forces run that no look was taken for yet.
    std::int64_t m_allowed = 0;
    std::size_t m_unpaid = 0;
    // Its steps, and what its walls took in them past the first time each looks at them, by which makeRoom() goes. Those of the advance() before count
    // half, and so on: in one between two steps only what is just given off takes any.
    double m_steps = 0;
    double m_again = 0;
    // By operator, 1 for one that does not listen; nothing for a system without any.
    std::vector<double> m_loud;
    // Of clearOf(), kept for its room alone.
    std::vector<std::array<double, 2>> m_stretches;
};

template <class Keep> void ParticleMotion::eachKept(double from, double to, Keep&& keep) const
{
    const auto last = std::int64_t(std::floor(to / m_every));
    for (std::int64_t time = std::max(std::int64_t(std::floor(from / m_every)) + 1, last - std::int64_t(m_kept) + 1); time <= last; ++time) {
        keep(time, std::clamp(double(time) * m_every, from, to));
    }
}

// The most each may take for all of them to fit in `whole`: those of `counts` at or below it have all of theirs, whatever their
// order, and the rest as much as each other, one at least. Infinite where they all fit. Sorts `counts`.
double evenShare(std::vector<double>& counts, double whole);

} // namespace wallpaperx::we
