// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A particle system running: its living particles at a moment of the scene, on the processor, drawing nothing.
//
// What moves a particle is worked out exactly over any length of time (a constant pull and a drag have a closed form), and
// each is emitted at its own moment, given values that follow from the system's seed and its number alone. So where the
// particles are does not depend on how often advance() is called; and a system started late, or left standing for longer than
// a particle lives, is brought up to date by emitting only those that may still be alive, never by running through the time
// between. Where maxcount holds particles back, which of them were held back follows from the history, so a system taken over
// by another renderer is handed over whole (SceneParticles).
//
// Two rules bound a scene, whatever its files say:
// - The systems share kMaxSceneParticles by how many each can have alive (count()). Where that is more, one past its even share
//   runs as if its file asked for as much less: of all it would give off and may hold, the same part.
// - In a frame no more than kMaxSceneLooks emissions are looked at, counted as it is done. What a frame does not come to is
//   never given off.

#include "particles.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wallpaperx::we {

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
// `speed`, which gravity follows as it goes.
struct ParticleFactors {
    double alpha = 1;
    double size = 1;
    double lifetime = 1;
    double speed = 1;
    double count = 1;
    double rate = 1;
    // 0 to 1, in place of the one a particle would be given.
    std::optional<ParticleVec> color;
    // Where its control points are, in place of where the file puts them.
    std::array<std::optional<ParticleVec>, kControlPoints> points{};
    ParticleRun run;

    bool operator==(const ParticleFactors&) const = default;
};

// A layer's space against the scene's.
struct ParticleSpace {
    PuppetMatrix toScene{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // Nothing for a layer squashed flat.
    std::optional<PuppetMatrix> toLayer = toScene;
};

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

class ParticleMotion {
public:
    // `sheetFrames`: of the sprite sheet it is drawn with, 1 for a plain picture.
    ParticleMotion(std::shared_ptr<const ParticleSystem> system, std::uint64_t seed, std::uint32_t sheetFrames);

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
    // Whether an unseen system may be left where it is: an advance() at a later time finds it as one now and then would, and it
    // holds no more until then than it counts for.
    bool canWait(double seconds, const ParticleFactors& factors, double share) const;
    // The scene's time it stands at; 0 before the first advance().
    double time() const { return m_seconds.value_or(0); }
    std::size_t alive() const { return m_particles.size(); }
    // Whether a later moment looks otherwise with these factors: something lives, may be emitted, or was asked for.
    bool goesOn(const ParticleFactors& factors) const;
    // The scripts' word advance() last followed.
    const ParticleRun& run() const { return m_factors.run; }
    // Whether it has come to its end by itself by then: its emitters' durations are over, it gives nothing off at once any more,
    // and nothing lives. An emission a layer's `count` holds at 0 may go on, and is not over.
    bool finished(double seconds) const;

    // The i-th alive as advance() left it, oldest first; `brightness` multiplies its colour.
    ParticleLook look(std::size_t i, const ParticleSpace& space, double brightness = 1) const;

private:
    struct Particle {
        // Of its system's time.
        double born = 0;
        float life = 0;
        float size = 0;
        float alpha = 0;
        // In the scene's space for a system that stays there, else the layer's.
        std::array<float, 3> position{};
        std::array<float, 3> velocity{};
        std::array<float, 3> rotation{};
        std::array<float, 3> turning{};
        std::array<float, 3> color{};
        // What its swings and its frame are drawn from.
        std::uint64_t seed = 0;

        double end() const { return born + double(life); }
    };
    struct Emission {
        // How many it has given off, whole ones and the share of the next.
        double given = 0;
        // Of a periodic one: when its present stretch began, how long it emits and then rests, and how many there were.
        double since = 0;
        double emits = 0;
        double rests = 0;
        std::uint64_t stretch = 0;
    };

    std::uint32_t places() const { return std::min(m_system->maxCount, kMaxLiveParticles); }
    // The system's own time at the scene's `seconds`, which `held` lead up to.
    double clockAt(double seconds, const ParticleFactors& held) const;
    // Nothing of before is left with these: the first ones, or a script cleared it since.
    bool anew(const ParticleFactors& factors) const { return !m_seconds || factors.run.clears != m_factors.run.clears; }
    // How long it has given off particles by `clock` where it begins then: as long as the scene has run, for one no script
    // stopped before it was first seen.
    double begunFor(double clock, const ParticleFactors& given) const { return !m_seconds && given.run.clears == 0 ? clock : m_system->startTime; }

    // How many each emitter is asked for with these that it has not given off.
    std::uint64_t askedFor(const ParticleFactors& factors) const;

    // What the emitters give off at once, that part of it, born at `at`, unless it was already. That is as the system starts;
    // where nothing would have been seen of it then, its layer being at no opacity or lifetime, as soon as something is. None is
    // made that is dead by `to`, unless others still live then.
    void burst(double at, double to, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks);
    // So many from each emitter now, in turn, that part of them.
    void giveOff(std::uint64_t each, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks);
    // Emits what falls between two times of the emission's, `behind` the system's, that part of it, moved to the later one.
    void emit(double from, double to, double behind, const ParticleFactors& factors, const ParticleSpace& space, std::size_t most, double part,
              std::size_t& looks);
    // Moves what lives on by so long, from the `first` held on.
    void moveAll(double seconds, double speed, const ParticleSpace& space, std::size_t first = 0);
    void bury(std::size_t most);
    // Whether a periodic one is in a stretch it emits in; not, where the looks run out before that is known.
    bool emitting(std::size_t emitter, double at, std::size_t& looks);
    Particle made(std::size_t emitter, std::uint64_t number, double at, const ParticleFactors& factors, const ParticleSpace& space) const;
    void move(Particle& particle, double seconds, double speed, const ParticleSpace& space) const;

    std::shared_ptr<const ParticleSystem> m_system;
    std::uint64_t m_seed;
    std::uint32_t m_sheetFrames;
    double m_longestLife;
    // The scene's time last asked for, nothing before the first; and the system's own, which starts at 0 and runs at `rate`.
    std::optional<double> m_seconds;
    double m_clock = 0;
    // How far behind it the emission's time is, which stands while paused and starts over after a clear, and is what durations and
    // periods count; nothing until it begins.
    std::optional<double> m_behind;
    // As last given, each within what a factor may be.
    ParticleFactors m_factors;
    // Of the system's time, when the last of what is given off at once can be dead; nothing until it is given off.
    std::optional<double> m_burstEnds;
    std::vector<Particle> m_particles;
    std::vector<Emission> m_emissions;
};

// The most each may take for all of them to fit in `whole`: those of `counts` at or below it have all of theirs, whatever their
// order, and the rest as much as each other, one at least. Infinite where they all fit. Sorts `counts`.
double evenShare(std::vector<double>& counts, double whole);

// The systems of a scene, held apart from what draws them so that another renderer of the same scene goes on with them: those
// its latest renderer runs, which a renderer before it may share.
struct SceneParticles {
    struct Key {
        std::int64_t object = 0;
        // Among the layer's (placedParticles()).
        std::size_t place = 0;
        std::string file;
        bool operator==(const Key&) const = default;
    };
    struct Running {
        Key key;
        ParticleMotion motion;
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
