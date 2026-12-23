// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_motion.h"

#include "particle_math.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>
#include <span>
#include <utility>

namespace wallpaperx::we {

namespace {

// Far past any real factor.
constexpr double kMostFactor = 1e4;
// As far as a double counts one by one.
constexpr double kMostGiven = 0x1p53;
// The longest a periodic emitter's stretches are followed through one by one to where they are, and how many of them take about as long
// as giving a particle off.
constexpr double kFollowedFor = 86400;
constexpr std::uint64_t kStretchesALook = 16;
// Added to the numbers of what is given off again as a period begins, and of what a script asks for, so that no two particles have the same.
// They stay under 2^58, as made() multiplies them.
constexpr std::uint64_t kAgain = std::uint64_t(1) << 56;
constexpr std::uint64_t kAsked = std::uint64_t(1) << 57;

double factor(double value) { return std::isfinite(value) ? std::clamp(value, 0.0, kMostFactor) : 1; }

// Whether anything of a particle given off with these is ever seen.
bool seen(const ParticleFactors& factors) { return factors.alpha > 0 && factors.lifetime > 0; }

// A swing of one particle at an age: how far it has turned, in radians, how far it swings, and its head start.
struct SwingNow {
    double turns;
    double scale;
    double phase;

    SwingNow(const ParticleSwing& swing, std::uint64_t seed, double age)
    {
        Dice dice(seed);
        const double fast = dice.even();
        turns = std::lerp(swing.frequencyMin, swing.frequencyMax, fast) * age;
        scale = std::lerp(swing.scaleMin, swing.scaleMax, fast);
        phase = dice.between(swing.phaseMin, swing.phaseMax);
    }
};

// How far a count has come round, 0 to 1, or there and back.
double roundOf(double turns, bool backAndForth)
{
    const double share = turns - std::floor(turns);
    if (!backAndForth) return share;
    const double both = turns / 2 - std::floor(turns / 2);
    return both < 0.5 ? 2 * both : 2 - 2 * both;
}

} // namespace

ParticleMotion::ParticleMotion(std::shared_ptr<const ParticleSystem> system, std::uint64_t seed, std::uint32_t sheetFrames, const ParticleFactors& written)
    : m_system(std::move(system)), m_seed(mixed(seed + 0x9e3779b97f4a7c15ull)), m_sheetFrames(std::max(sheetFrames, 1u)), m_places(m_system->places()),
      m_longestLife(m_system->longestLife()), m_stepped(m_system->stepped()), m_hears(m_system->hears()), m_points(m_system->pointsUsed()),
      m_every(m_system->trailEvery), m_emissions(m_system->emitters.size())
{
    for (const ParticleOperator& each : m_system->operators) {
        if (const auto* movement = std::get_if<ParticleMovement>(&each); movement != nullptr && m_movement == nullptr) m_movement = movement;
        const bool dear = std::holds_alternative<ParticleTurbulence>(each) || std::holds_alternative<ParticleVortex>(each);
        m_forces += dear ? 3 : isForce(each);
    }
    m_forces = std::max<std::size_t>(m_forces, 1);
    // Placing a particle by a noise of 3 octaves takes about as long as all else a plain one is given.
    std::size_t octaves = 0;
    for (const ParticleInitializer& given : m_system->initializers) {
        if (const auto* stray = std::get_if<ParticleStray>(&given.placing)) octaves += std::size_t(stray->octaves);
    }
    m_each = 1 + octaves / 3;
    // In a system whose particles stay in the scene every point moves as the layer does.
    m_byPoints = m_stepped || m_system->worldSpace;
    for (const ParticleEmitter& emitter : m_system->emitters) {
        const ParticlePointRule rule = emitter.controlPoint ? m_system->pointRules[*emitter.controlPoint] : ParticlePointRule{};
        m_byPoints = m_byPoints || rule != ParticlePointRule{};
    }
    const auto placed = [](const ParticleInitializer& given) { return !std::holds_alternative<std::monostate>(given.placing); };
    m_byPoints = m_byPoints || std::ranges::any_of(m_system->initializers, placed);
    m_restarts = std::ranges::any_of(m_system->initializers, [](const ParticleInitializer& given) {
        const auto* line = std::get_if<ParticleLine>(&given.placing);
        return line != nullptr && line->restarts;
    });
    m_swings = std::ranges::any_of(m_system->operators, [](const ParticleOperator& each) {
        const auto* swing = std::get_if<ParticleSwing>(&each);
        return swing != nullptr && swing->of == ParticleSwing::Of::Position;
    });
    for (const ParticleSprite& sprite : m_system->sprites) {
        if (!sprite.rope) continue;
        m_roped = m_roped || !sprite.rope->trail;
        // As far back as the longest, one past it for the last piece, and those a step ahead of the clock.
        if (sprite.rope->trail) m_kept = std::max(m_kept, m_system->trailPlaces(*sprite.rope->trail) + 4);
    }
    const ParticleFactors given = taken(written);
    m_ropeRepeat = m_system->ropeRepeat(given.count, given.lifetime);
}

ParticleFactors ParticleMotion::taken(ParticleFactors factors) const
{
    for (double* f : {&factors.alpha, &factors.size, &factors.lifetime, &factors.speed, &factors.count, &factors.rate}) *f = factor(*f);
    const ParticleSystem::Ignored& ignored = m_system->ignored;
    if (ignored.count) factors.count = 1;
    if (ignored.lifetime) factors.lifetime = 1;
    if (ignored.size) factors.size = 1;
    if (ignored.speed) factors.speed = 1;
    if (ignored.color) factors.color.reset();
    return factors;
}

double ParticleMotion::clockAt(double seconds, const ParticleFactors& held) const
{
    // One the scene only comes to now has run since the scene's start, as one begun with it has.
    return m_clock + (m_seconds ? (seconds - *m_seconds) * held.rate : m_system->startTime + seconds * held.rate);
}

std::uint64_t ParticleMotion::askedFor(const ParticleFactors& factors) const
{
    const std::uint64_t before = anew(factors) ? 0 : m_factors.run.asked;
    return factors.run.asked - std::min(factors.run.asked, before);
}

double ParticleMotion::count(double seconds, const ParticleFactors& factors) const
{
    const ParticleFactors given = taken(factors);
    const bool fresh = anew(given);
    const ParticleFactors& held = fresh ? given : m_factors;
    const double clock = clockAt(seconds, m_seconds ? m_factors : given);
    const double life = m_longestLife * held.lifetime;
    // As much from its start on, so that no system's share shrinks while another fills.
    double all = seen(given) ? double(askedFor(given)) * double(m_system->emitters.size()) : 0;
    // The same of what gives off nothing more.
    double over = 0;
    const bool begun = !fresh && m_behind;
    if (given.run.playing || (begun && held.run.playing)) {
        const double behind = begun ? *m_behind : clock - begunFor(clock, given);
        const double from = begun ? m_clock - behind : 0;
        const double to = begun && !held.run.playing ? from : clock - behind;
        // Of what is given off at once and was not yet.
        const double burstEnds = seen(given) ? (begun ? clock : behind) + m_longestLife * given.lifetime : 0;
        for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
            const ParticleEmitter& emitter = m_system->emitters[i];
            const double lasts = emitter.duration > 0 ? emitter.duration : std::numeric_limits<double>::infinity();
            const bool goesOn = seen(held) && to < lasts + life;
            if (goesOn) (from < lasts ? all : over) += emitter.mostAlive(life, held.count);
            if (goesOn && emitter.burstsAgain()) continue;
            const bool burst = begun && m_emissions[i].burst;
            if (clock < (burst ? m_burstEnds : burstEnds)) (burst ? over : all) += emitter.instantaneous;
        }
    } else {
        over = places();
    }
    all = std::min<double>(all, places());
    if (over == 0 && double(m_particles.size()) <= all) return all;
    const double living = fresh ? 0 : double(std::ranges::count_if(m_particles, [clock](const Particle& particle) { return particle.end() > clock; }));
    // Those alive may have been given off with factors that let more live.
    return std::max(living, std::min<double>(all + std::min(over, living), places()));
}

void ParticleMotion::advance(double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share, std::size_t& looks)
{
    const bool first = !m_seconds;
    if (!std::isfinite(seconds) || (!first && seconds < *m_seconds)) return;
    const ParticleFactors given = taken(factors);
    // What was given before held until now.
    const ParticleFactors held = first ? given : m_factors;
    if (!first && seconds == *m_seconds && given.run == held.run) {
        m_factors = given;
        return;
    }
    std::size_t most = places();
    double part = 1;
    // Of the system as it was until now, which is what count() goes by.
    const double all = m_stepped || std::isfinite(share) ? count(seconds, factors) : 0;
    if (all > share) {
        part = share / all;
        most = std::size_t(share);
    }

    const double from = m_clock;
    const double to = clockAt(seconds, held);
    const bool fresh = anew(given);
    const std::uint64_t asked = askedFor(given);
    const double begins = begunFor(to, given);
    m_factors = given;
    m_seconds = seconds;
    m_clock = to;
    if (fresh) {
        m_particles.clear();
        m_stepping.clear();
        m_past.clear();
        m_onRope.clear();
        m_nextOnRope = 0;
        m_ropeEnds = 0;
        std::ranges::fill(m_emissions, Emission{});
        m_behind.reset();
        m_burstEnds = 0;
        // Or it would look the same each time it begins again.
        if (given.run.clears > 0) m_seed = mixed(m_seed + given.run.clears);
    }
    lookAround(given, space, from, fresh);
    // Those past its share are moved once more before they go.
    if (m_stepped) makeRoom(std::max(std::min(all, double(most)), double(m_particles.size())), looks);
    if (!fresh) {
        moveAll(to - from, held.speed, space, looks);
        if (m_behind && held.run.playing) {
            emit(from - *m_behind, to - *m_behind, *m_behind, held, space, most, part, looks);
        } else if (m_behind) {
            *m_behind += to - from;
        }
        bury(most);
    }
    if (given.run.playing) {
        if (!m_behind) {
            m_behind = to - begins;
            // Only the burst was given off that long ago: what a script asked for while it stood is where it is.
            const std::size_t asBefore = m_particles.size();
            burst(*m_behind, to, space, most, part, looks);
            moveAll(begins, given.speed, space, looks, asBefore);
            emit(0, begins, *m_behind, given, space, most, part, looks);
            bury(most);
        }
        burst(to, to, space, most, part, looks);
    }
    giveOff(asked, space, most, part, looks);
    // What a burst took is given back once it is over.
    if (m_particles.capacity() > 4 * m_particles.size()) {
        m_particles.shrink_to_fit();
        m_stepping.shrink_to_fit();
        m_past.shrink_to_fit();
        m_onRope.shrink_to_fit();
    }
}

ParticleMotion::Place* ParticleMotion::pastOf(std::size_t i)
{
    if (m_kept == 0) return nullptr;
    if (m_past.size() < (i + 1) * m_kept) m_past.resize((i + 1) * m_kept);
    return m_past.data() + i * m_kept;
}

void ParticleMotion::remember(Place* past, std::int64_t time, const Particle& particle, const ParticleVec& position, const ParticleVec& velocity,
                              double at, const ParticleSpace& space) const
{
    ParticleVec place = position;
    if (m_swings) {
        const ParticleVec speed = m_system->worldSpace && space.toLayer ? applied(*space.toLayer, velocity, 0) : velocity;
        const ParticleVec off = swung(particle, {}, speed, at - particle.born);
        place = place + (m_system->worldSpace ? applied(space.toScene, off, 0) : off);
    }
    past[std::size_t(time % std::int64_t(m_kept))] = kept(place);
}

void ParticleMotion::rememberBirth(Place* past, const Particle& particle, const ParticleSpace& space) const
{
    remember(past, std::int64_t(std::floor(particle.born / m_every)), particle, exact(particle.position), exact(particle.velocity), particle.born, space);
}

void ParticleMotion::rememberWay(Place* past, const Particle& particle, double at, double speed, const ParticleSpace& space) const
{
    eachKept(at, m_clock, [&](std::int64_t time, double when) {
        Particle then = particle;
        if (m_movement != nullptr && when > at) fall(then, *m_movement, when - at, speed, space);
        remember(past, time, particle, exact(then.position), exact(then.velocity), when, space);
    });
}

void ParticleMotion::way(std::size_t i, const ParticleLook& now, const ParticleSprite::Rope::Trail& trail, const ParticleSpace& space,
                         std::vector<ParticlePast>& out) const
{
    const double length = trail.length;
    // One that fades is laid at even times of the trail's own, as many as reach along it: were it by the places kept, which slide along it from frame
    // to frame, how much of it is seen would go up and down with them.
    const std::uint32_t places = m_system->trailPlaces(trail), parts = trail.fades() ? places + 1 : 0;
    out.clear();
    out.push_back({exact(now.position), 0});
    const Particle& particle = m_particles[i];
    const Place* const past = m_past.data() + i * m_kept;
    std::int64_t time = std::int64_t(std::floor(m_clock / m_every));
    // Of one that fades, the place last read.
    ParticlePast before = out.front();
    // One place more than reach along it, for a clock between two of their times: as many parts as ParticleSystem::quadsEach() counts.
    for (std::uint32_t n = 0; n <= places && out.back().ago < length; ++n, --time) {
        const double when = double(time) * m_every;
        const double ago = m_clock - std::max(when, particle.born);
        ParticleVec place = exact(past[std::size_t(time % std::int64_t(m_kept))]);
        if (m_system->worldSpace && space.toLayer) place = applied(*space.toLayer, place, 1);
        if (parts > 0) {
            // The last place may lie short of the length by a rounding.
            const double reached = ago + 1e-6 * m_every;
            for (double at = 0; out.size() <= parts && ago > before.ago && (at = length * double(out.size()) / parts) <= reached;) {
                out.push_back({mix(before.position, place, (at - before.ago) / (ago - before.ago)), at});
            }
            before = {place, ago};
            if (when > particle.born) continue;
            if (out.size() <= parts && ago > out.back().ago) out.push_back(before);
            break;
        }
        const ParticlePast& after = out.back();
        if (ago > length) out.push_back({mix(after.position, place, (length - after.ago) / (ago - after.ago)), length});
        else if (ago > after.ago) out.push_back({place, ago});
        if (when <= particle.born) break;
    }
}

double ParticleMotion::onPicture(std::size_t i, double uvScale) const
{
    // Counted back from the newest, and that one's place without its whole repeats, so that it is as exact after months as at first.
    const double repeat = m_ropeRepeat * uvScale;
    return (double(m_onRope.back() - m_onRope[i]) - std::fmod(double(m_onRope.back()), repeat)) / repeat;
}

double ParticleMotion::alongRope(std::size_t i, bool smooth) const
{
    const std::size_t count = m_particles.size();
    if (count < 2) return 0;
    const double newer = double(count - 1 - i), all = double(count - 1);
    if (!smooth) return newer / all;
    const Particle& oldest = m_particles.front();
    const double span = m_particles.back().born - oldest.born;
    // The rope's end is where the oldest dies, or was born, for those it began with.
    const double end = oldest.born > m_ropeBegan ? std::max(double(oldest.life), age(0)) : age(0);
    // Longer without a new one than usual, it stops moving on.
    const double begin = std::max(age(count - 1) - span / all, 0.0);
    // Those given off at once are told apart by their number alone.
    constexpr double kApart = 1e-6;
    return std::clamp((age(i) - begin + newer * kApart) / std::max(end - begin + all * kApart, kApart), 0.0, 1.0);
}

void ParticleMotion::moveAll(double seconds, double speed, const ParticleSpace& space, std::size_t& looks, std::size_t first)
{
    if (!(seconds > 0)) return;
    for (std::size_t i = first; i < m_particles.size(); ++i) {
        if (!(m_particles[i].end() > m_clock)) continue;
        if (m_stepped) {
            follow(m_particles[i], m_stepping[i], pastOf(i), speed, space, looks);
            continue;
        }
        if (Place* past = pastOf(i)) rememberWay(past, m_particles[i], m_clock - seconds, speed, space);
        move(m_particles[i], seconds, speed, space);
    }
}

// After what was given off until now: until they died, the dead held places among maxcount.
void ParticleMotion::bury(std::size_t most)
{
    const auto living = [this](const Particle& particle) { return !(particle.end() <= m_clock); };
    std::size_t over = std::size_t(std::ranges::count_if(m_particles, living));
    over -= std::min(over, most);
    std::size_t held = 0;
    for (std::size_t i = 0; i < m_particles.size(); ++i) {
        if (!living(m_particles[i]) || (over > 0 && over-- > 0)) continue;
        if (held != i) {
            m_particles[held] = m_particles[i];
            if (m_stepped) m_stepping[held] = m_stepping[i];
            if (m_kept > 0) std::copy_n(m_past.data() + i * m_kept, m_kept, m_past.data() + held * m_kept);
            if (m_roped) m_onRope[held] = m_onRope[i];
        }
        ++held;
    }
    m_particles.resize(held);
    if (m_stepped) m_stepping.resize(held);
    m_past.resize(held * m_kept);
    if (m_roped) m_onRope.resize(held);
}

bool ParticleMotion::goesOn(const ParticleFactors& factors) const
{
    if (factors.run != m_factors.run) return true;
    const ParticleFactors given = taken(factors);
    if (given.rate == 0) return false;
    if (!m_particles.empty()) return true;
    if (!given.run.playing || !seen(given)) return false;
    const double emitted = m_clock - m_behind.value_or(0);
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        // Nothing comes of it until its point is there or it hears something, and then a frame is due all the same.
        if (!here(emitter)) continue;
        const bool steady = emitter.rate * given.count > 0 && (!emitter.hears || loud(*emitter.hears, &Around::sound) > 0);
        const bool more = (steady || emitter.burstsAgain()) && (emitter.duration == 0 || emitted < emitter.duration);
        if (more || (!m_emissions[i].burst && emitter.instantaneous > 0)) return true;
    }
    return false;
}

bool ParticleMotion::finished(double seconds) const
{
    if (!m_behind || !(seconds >= *m_seconds)) return false;
    const double clock = clockAt(seconds, m_factors);
    if (std::ranges::any_of(m_particles, [clock](const Particle& particle) { return particle.end() > clock; })) return false;
    // What it gave off since it was last brought up to date is not among those, but dead too once this long is over.
    const double life = m_longestLife * m_factors.lifetime;
    const double from = m_clock - *m_behind;
    const double to = m_factors.run.playing ? clock - *m_behind : from;
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        const bool more = (emitter.rate > 0 || emitter.burstsAgain()) && (emitter.duration == 0 || (from < emitter.duration && to < emitter.duration + life));
        if (more || (!m_emissions[i].burst && emitter.instantaneous > 0)) return false;
    }
    return true;
}

bool ParticleMotion::emitting(std::size_t emitter, double at, std::size_t& looks)
{
    if (!m_system->emitters[emitter].periodic) return true;
    const Emission& emission = m_emissions[emitter];
    while (at >= emission.next()) {
        if (!nextStretch(emitter, at, looks)) return false;
    }
    return at < emission.since + emission.emits;
}

bool ParticleMotion::nextStretch(std::size_t emitter, double until, std::size_t& looks)
{
    if (looks == 0) return false;
    const ParticleEmitter::Periodic& periodic = *m_system->emitters[emitter].periodic;
    Emission& emission = m_emissions[emitter];
    emission.since = std::max(emission.next(), until - kFollowedFor);
    Dice dice(m_seed ^ mixed(emitter * 8191 + ++emission.stretch));
    emission.emits = dice.between(periodic.durationMin, periodic.durationMax);
    emission.rests = std::max(dice.between(periodic.delayMin, periodic.delayMax), kShortestPeriod - emission.emits);
    if (emission.stretch % kStretchesALook == 0) --looks;
    return true;
}

double ParticleMotion::giveOne(std::size_t emitter, std::uint64_t number, std::uint64_t place, double at, double seconds, double until,
                               const ParticleFactors& factors, const ParticleSpace& space, std::size_t& looks)
{
    looks -= std::min(looks, m_each);
    const std::uint64_t onRope = m_nextOnRope++;
    Particle particle = made(emitter, number, at, factors, space, place);
    if (!(particle.end() > until)) return particle.end();
    Stepping stepping{.from = at, .to = at};
    Place* const past = pastOf(m_particles.size());
    if (past != nullptr) rememberBirth(past, particle, space);
    if (m_stepped) {
        follow(particle, stepping, past, factors.speed, space, looks);
    } else if (seconds > 0) {
        if (past != nullptr) rememberWay(past, particle, at, factors.speed, space);
        move(particle, seconds, factors.speed, space);
    }
    // A pull may delete it on the way.
    if (particle.end() > until) {
        m_particles.push_back(particle);
        if (m_stepped) m_stepping.push_back(stepping);
        if (m_roped) {
            m_onRope.push_back(onRope);
            if (m_onRope.size() == 1 || particle.born >= m_ropeEnds) m_ropeBegan = particle.born;
            m_ropeEnds = std::max(m_ropeEnds, particle.end());
        }
    }
    return particle.end();
}

void ParticleMotion::burst(double at, double to, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    if (!seen(m_factors)) return;
    const double ends = at + m_longestLife * m_factors.lifetime;
    std::size_t room = most - std::min(most, m_particles.size());
    // Whole ones, the shares left over going on to the next emitter; the nearest number of them all together.
    double owed = 0.5;
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        if (emitter.instantaneous == 0 || m_emissions[i].burst || !here(emitter)) continue;
        m_emissions[i].burst = true;
        m_burstEnds = std::max(m_burstEnds, ends);
        if (to >= ends) {
            m_nextOnRope += std::min<std::size_t>(emitter.instantaneous, room);
            continue;
        }
        owed += emitter.instantaneous * part;
        for (std::uint64_t n = 0; owed >= 1 && room > 0 && looks > 0; ++n, --owed, --room) giveOne(i, kAgain + n, n, at, 0, at, m_factors, space, looks);
    }
}

void ParticleMotion::giveOff(std::uint64_t each, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    const std::size_t emitters = m_system->emitters.size();
    if (!seen(m_factors) || emitters == 0) return;
    const std::uint64_t numbers = kAsked + (m_factors.run.asked - each);
    const double wanted = std::ceil(double(std::min<std::uint64_t>(each, kMaxLiveParticles)) * double(emitters) * part);
    for (std::uint64_t n = 0; double(n) < wanted && m_particles.size() < most && looks > 0; ++n) {
        if (here(m_system->emitters[n % emitters])) giveOne(n % emitters, numbers + n / emitters, n / emitters, m_clock, 0, m_clock, m_factors, space, looks);
        else --looks;
    }
}

void ParticleMotion::emit(double from, double to, double behind, const ParticleFactors& factors, const ParticleSpace& space, std::size_t most,
                          double part, std::size_t& looks)
{
    struct Next {
        std::size_t emitter;
        double rate;
        // When number 0 would have been given off.
        double zero;
        // The last number to be given off, the next one, and when that is.
        std::uint64_t last;
        std::uint64_t number;
        double at;

        // On to that number; whether there is one.
        bool to(std::uint64_t next)
        {
            number = next;
            at = zero + double(number) / rate;
            return number <= last;
        }
        // On to the first at `time` or after it.
        bool skip(double time) { return to(std::max(number, std::uint64_t(std::ceil(std::clamp((time - zero) * rate, 0.0, double(last) + 1))))); }
    };
    std::array<Next, kMaxParticleModules> pending;
    std::size_t emitters = 0;
    const auto drop = [&](std::size_t i) { pending[i] = pending[--emitters]; };
    // Those that give off at once again as their periods begin, and how much.
    std::array<std::size_t, kMaxParticleModules> again;
    std::size_t bursting = 0;
    const auto wanted = [&](std::size_t emitter) { return std::ceil(m_system->emitters[emitter].instantaneous * part); };
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        if (emitter.burstsAgain() && stayed(emitter)) again[bursting++] = i;
        double rate = emitter.rate * factors.count * part;
        if (emitter.hears) rate *= loud(*emitter.hears, &Around::heard);
        if (emitter.singly) rate = std::min(rate, kMostSingly * part);
        const double until = emitter.duration > 0 ? std::min(to, emitter.duration) : to;
        if (!(rate > 0) || !(until > from)) continue;
        const double before = std::exchange(m_emissions[i].given, std::min(m_emissions[i].given + rate * (until - from), kMostGiven));
        Next next{i, rate, from - before / rate, std::uint64_t(m_emissions[i].given), 0, 0};
        if (!next.to(std::uint64_t(before) + 1) || !stayed(emitter)) continue;
        pending[emitters++] = next;
    }
    if (emitters + bursting == 0 || !seen(factors)) return;

    // Those before this are dead by now.
    const double begin = to - m_longestLife * factors.lifetime;
    double due = double(m_particles.size());
    for (std::size_t i = 0; i < emitters;) {
        if (begin > from) {
            const std::uint64_t number = pending[i].number;
            const bool more = pending[i].skip(begin);
            m_nextOnRope += pending[i].number - number;
            if (!more) {
                drop(i);
                continue;
            }
        }
        due += double(pending[i].last - pending[i].number + 1);
        ++i;
    }
    const auto lasts = [&](std::size_t emitter) {
        const double duration = m_system->emitters[emitter].duration;
        return duration > 0 ? duration : std::numeric_limits<double>::infinity();
    };
    // Whether its next period begins by then, and within its duration.
    const auto begins = [&](std::size_t emitter, double by) { return m_emissions[emitter].next() <= by && m_emissions[emitter].next() < lasts(emitter); };
    // Past the periods that begin before then, giving nothing off.
    const auto pass = [&](double until) {
        for (const std::size_t emitter : std::span(again).first(bursting)) {
            const double by = std::min(until, lasts(emitter));
            while (m_emissions[emitter].next() < by && nextStretch(emitter, by, looks)) {}
        }
    };
    pass(std::max(begin, from));
    // No fewer than will be: one period more than fit, as their lengths are rounded.
    for (const std::size_t emitter : std::span(again).first(bursting)) {
        if (!begins(emitter, to)) continue;
        const ParticleEmitter::Periodic& periodic = *m_system->emitters[emitter].periodic;
        const double shortest = std::max(periodic.durationMin + periodic.delayMin, kShortestPeriod);
        due += wanted(emitter) * (std::ceil((to - m_emissions[emitter].next()) / shortest) + 1);
    }

    // Only then does it matter who dies first.
    const bool full = due > double(most);
    std::size_t alive = m_particles.size();
    // When those alive die, soonest at the front.
    std::vector<double> ends;
    if (full) {
        ends.reserve(m_particles.size());
        for (const Particle& particle : m_particles) ends.push_back(particle.end() - behind);
        std::ranges::make_heap(ends, std::greater{});
    }
    const auto soonestDies = [&] {
        std::ranges::pop_heap(ends, std::greater{});
        ends.pop_back();
        --alive;
    };
    // With no room left, on to when the next one dies, past all that would have been given off until then; not where none does.
    const auto onToRoom = [&] {
        if (looks == 0) return false;
        --looks;
        if (ends.empty() || ends.front() > to) return false;
        const double room = ends.front();
        pass(room);
        soonestDies();
        for (std::size_t i = 0; i < emitters;) {
            if (pending[i].skip(room)) ++i;
            else drop(i);
        }
        return true;
    };
    const auto give = [&](std::size_t emitter, std::uint64_t number, std::uint64_t place, double at) {
        const double dies = giveOne(emitter, number, place, at + behind, to - at, m_clock, factors, space, looks);
        if (!full) return;
        ++alive;
        ends.push_back(dies - behind);
        std::ranges::push_heap(ends, std::greater{});
    };
    // The one whose next period begins soonest, by then; nothing for none.
    const auto soonestAgain = [&](double by) {
        std::optional<std::size_t> out;
        for (const std::size_t emitter : std::span(again).first(bursting)) {
            if (begins(emitter, by) && (!out || m_emissions[emitter].next() < m_emissions[*out].next())) out = emitter;
        }
        return out;
    };
    // Each turn gives a particle off or takes a look, but for an emitter's first stretch: what a frame does is bounded by the looks.
    // Each emitter's `given` and the clock are past them all already: what is left as the looks run out does not come back.
    while (looks > 0) {
        std::size_t next = 0;
        for (std::size_t i = 1; i < emitters; ++i) {
            if (pending[i].at < pending[next].at) next = i;
        }
        const double at = emitters > 0 ? std::min(pending[next].at, to) : to;
        // Before what is due as the period begins, which is in it.
        if (const auto emitter = soonestAgain(at)) {
            if (!nextStretch(*emitter, at, looks)) return;
            const Emission& emission = m_emissions[*emitter];
            // The first is what the system gives off as it starts.
            if (!(emission.since > 0)) continue;
            while (full && !ends.empty() && ends.front() <= emission.since) soonestDies();
            if (full && alive >= most) {
                if (!onToRoom()) return;
                continue;
            }
            const std::uint64_t numbers = kAgain + emission.stretch * kMaxLiveParticles;
            const double each = wanted(*emitter);
            for (std::uint64_t n = 0; double(n) < each && (!full || alive < most) && looks > 0; ++n) give(*emitter, numbers + n, n, emission.since);
            continue;
        }
        if (emitters == 0) return;
        while (full && !ends.empty() && ends.front() <= at) soonestDies();
        if (alive >= most) {
            if (!onToRoom()) return;
            continue;
        }
        const std::uint64_t number = pending[next].number;
        const std::size_t emitter = pending[next].emitter;
        const Next last = pending[next];
        if (!pending[next].to(number + 1)) drop(next);
        if (!emitting(emitter, at, looks)) {
            looks -= std::min<std::size_t>(looks, 1);
            continue;
        }
        // Its place among those of its emitter, or of its present stretch.
        std::uint64_t place = number - 1;
        if (m_restarts && m_system->emitters[emitter].periodic) {
            place = number - std::min(number, std::uint64_t(std::ceil(std::max((m_emissions[emitter].since - last.zero) * last.rate, 1.0))));
        }
        give(emitter, number, place, at);
    }
}

void ParticleMotion::put(const ParticleInitializer& given, std::size_t emitter, std::uint64_t place, double at, Dice& dice, ParticleVec& position,
                         ParticleVec& velocity, double& smaller) const
{
    const auto each = [&dice](const ParticleVec& min, const ParticleVec& max) {
        ParticleVec out;
        for (std::size_t axis = 0; axis < 3; ++axis) out[axis] = dice.between(min[axis], max[axis]);
        return out;
    };
    const Overloaded by{
        [](const std::monostate&) {},
        [&](const ParticleGust& gust) {
            const double wide = (gust.phaseMax - gust.phaseMin) * (gust.hears ? loud(*gust.hears, at < m_clock ? &Around::heard : &Around::sound) : 1);
            const double turn = simplexNoise(mixed(m_seed + 1), {(at + gust.phaseMin + wide * dice.even()) * gust.timeScale, 0, 0});
            const double angle = turn * gust.scale * std::numbers::pi + gust.offset;
            velocity = velocity + turnedAbout(gust.normal, gust.forward, angle) * dice.between(gust.speedMin, gust.speedMax);
        },
        [&](const ParticleCarry& carry) { velocity = velocity + speedAt(carry.point, at) * dice.between(carry.min, carry.max); },
        [&](const ParticleRing& ring) {
            const auto point = pointAt(ring.point, at);
            if (!point) return;
            const ParticleVec axis = turned(*point, ring.axis);
            // Counted from a quarter before the point's own right, towards it, and from its up for a ring about that (INFERRED).
            ParticleVec first = cross(axis, turned(*point, {1, 0, 0}));
            if (length(first) < 1e-6) first = turned(*point, {0, 1, 0});
            first = normalized(first - axis * dot(first, axis));
            const double share = std::lerp(ring.bounds[0], ring.bounds[1], roundOf(double(place) / ring.count, ring.backAndForth));
            const ParticleVec out = turnedAbout(axis, first, -share * 2 * std::numbers::pi);
            const ParticleVec off = position - placeOf(*point);
            const double along = dot(off, axis);
            position = placeOf(*point) + axis * along + out * length(off - axis * along);
            const ParticleVec speed = each(ring.speedMin, ring.speedMax);
            velocity = velocity + cross(out, axis) * speed[0] + out * speed[1] + axis * speed[2];
        },
        [&](const ParticleLine& line) {
            const auto from = placeAt(line.from, at), to = placeAt(line.to, at);
            if (!from || !to) return;
            // Both ends are among them, so back and forth each is taken once.
            const double steps = std::max(line.count - 1, 0.0);
            double share = 0;
            if (steps > 0) share = line.backAndForth ? roundOf(double(place) / steps, true) : std::min(std::fmod(double(place), line.count) / steps, 1.0);
            share = std::lerp(line.bounds[0], line.bounds[1], share);
            // 0 at either end and 1 in the middle.
            const double middle = std::clamp(4 * share * (1 - share), 0.0, 1.0);
            const ParticleEmitter& started = m_system->emitters[emitter];
            const auto start = started.controlPoint ? placeAt(*started.controlPoint, at) : std::nullopt;
            const ParticleVec off = position - start.value_or(ParticleVec{});
            const ParticleVec way = *to - *from;
            position = *from + way * share + off * (line.narrows ? middle : 1) + line.bulge * (line.arc * length(way) * middle);
            if (line.calms) velocity = velocity * middle;
            smaller *= 1 - line.shrink * (1 - middle);
        },
        [&](const ParticleStray& stray) {
            const ParticleVec in{position[0] * stray.scale, position[1] * stray.scale, position[2] * stray.scale + at * stray.timeScale};
            const ParticleVec noise = axisNoise({mixed(m_seed + 2), mixed(m_seed + 3), mixed(m_seed + 4)}, stray.directions, in, stray.octaves);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                double off = noise[axis];
                if (stray.sign[axis] != 0) off = std::abs(off) * stray.sign[axis];
                position[axis] += off * stray.distance * stray.directions[axis];
            }
        }};
    std::visit(by, given.placing);
}

ParticleMotion::Particle ParticleMotion::made(std::size_t emitter, std::uint64_t number, double at, const ParticleFactors& factors,
                                              const ParticleSpace& space, std::uint64_t place) const
{
    const ParticleEmitter& from = m_system->emitters[emitter];
    Particle out;
    out.born = at;
    out.seed = mixed(m_seed ^ mixed(number * kMaxParticleModules + emitter));
    Dice dice(out.seed);

    ParticleVec origin = from.origin;
    std::optional<PuppetMatrix> point;
    if (from.controlPoint) {
        ParticleVec start;
        if (m_around.empty()) {
            start = m_system->controlPoints[*from.controlPoint];
        } else {
            point = pointAt(*from.controlPoint, at);
            if (point) start = placeOf(*point);
        }
        for (std::size_t axis = 0; axis < 3; ++axis) origin[axis] += start[axis];
    }
    // Which way from the origin, along the axes the emitter spreads along, each kept to its side.
    ParticleVec way{};
    ParticleVec position{};
    if (from.shape == ParticleEmitter::Shape::Sphere) {
        double length = 0;
        // A point in a ball, taken again until it is not outside one: no part of it is likelier than another.
        for (int tries = 0; tries < 16 && !(length > 1e-3); ++tries) {
            for (double& axis : way) axis = dice.between(-1, 1);
            const bool inside = std::hypot(way[0], way[1], way[2]) <= 1;
            for (std::size_t axis = 0; axis < 3; ++axis) way[axis] = from.directions[axis] != 0 ? way[axis] : 0;
            length = inside ? std::hypot(way[0], way[1], way[2]) : 0;
        }
        // What is left of the way to its rim once pressed flat is the way between the two distances.
        const double distance = std::lerp(from.distanceMin[0], from.distanceMax[0], length);
        for (double& axis : way) axis = length > 0 ? axis / length : 0;
        ParticleVec place = way;
        for (double& axis : place) axis *= distance;
        position = place;
    } else {
        ParticleVec place{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            place[axis] = dice.between(from.distanceMin[axis], from.distanceMax[axis]) * (dice.bits() & 1 ? 1 : -1);
        }
        const double length = std::hypot(place[0], place[1], place[2]);
        for (std::size_t axis = 0; axis < 3; ++axis) way[axis] = length > 0 ? place[axis] / length : 0;
        position = place;
    }
    ParticleVec velocity{};
    const double speed = dice.between(from.speedMin, from.speedMax);
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (from.sign[axis] != 0) {
            position[axis] = std::abs(position[axis]) * from.sign[axis];
            way[axis] = std::abs(way[axis]) * from.sign[axis];
        }
        position[axis] = origin[axis] + position[axis] * from.directions[axis];
        velocity[axis] = way[axis] * from.directions[axis] * speed;
    }
    // A point that is turned turns what starts from it.
    if (point) {
        const PuppetMatrix upright = translationMatrix((*point)[12], (*point)[13], (*point)[14]);
        if (*point != upright) {
            position = placeOf(*point) + turned(*point, position - placeOf(*point));
            velocity = turned(*point, velocity);
        }
    }

    double life = kDefaultParticleLife;
    double size = kDefaultParticleSize;
    double alpha = 1;
    ParticleVec color{255, 255, 255};
    ParticleVec rotation{};
    ParticleVec turning{};
    // Of the speed, what the layer's does not reach.
    ParticleVec own{};
    double smaller = 1;
    for (const ParticleInitializer& given : m_system->initializers) {
        const auto one = [&](double min, double max) {
            const double r = dice.even();
            return min + (max - min) * (given.exponent == 1 ? r : std::pow(r, given.exponent));
        };
        const auto each = [&] { return ParticleVec{one(given.min[0], given.max[0]), one(given.min[1], given.max[1]), one(given.min[2], given.max[2])}; };
        switch (given.kind) {
        case ParticleInitializer::Kind::Lifetime: life = one(given.min[0], given.max[0]); break;
        case ParticleInitializer::Kind::Size: size = one(given.min[0], given.max[0]); break;
        case ParticleInitializer::Kind::Alpha: alpha = one(given.min[0], given.max[0]); break;
        case ParticleInitializer::Kind::Color: {
            // INFERRED: a colour on the line between the two.
            const double along = one(0, 1);
            for (std::size_t c = 0; c < 3; ++c) color[c] = std::lerp(given.min[c], given.max[c], along);
            break;
        }
        case ParticleInitializer::Kind::Velocity: {
            const ParticleVec more = each();
            for (std::size_t axis = 0; axis < 3; ++axis) (given.own ? own : velocity)[axis] += more[axis];
            break;
        }
        case ParticleInitializer::Kind::Placing: put(given, emitter, place, at, dice, position, given.own ? own : velocity, smaller); break;
        case ParticleInitializer::Kind::Rotation: rotation = each(); break;
        case ParticleInitializer::Kind::AngularVelocity: turning = each(); break;
        }
    }
    for (double& axis : velocity) axis *= factors.speed;
    if (own != ParticleVec{}) velocity = velocity + own;
    if (m_system->worldSpace) {
        position = applied(space.toScene, position, 1);
        velocity = applied(space.toScene, velocity, 0);
    }
    out.life = kept(life * factors.lifetime);
    out.size = kept(size * factors.size * smaller);
    out.alpha = kept(alpha * factors.alpha);
    out.position = kept(position);
    out.velocity = kept(velocity);
    out.rotation = kept(rotation);
    out.turning = kept(turning);
    for (std::size_t c = 0; c < 3; ++c) out.color[c] = kept(factors.color ? (*factors.color)[c] : color[c] / 255);
    return out;
}

namespace {

void glide(std::array<float, 3>& place, std::array<float, 3>& velocity, const ParticleVec& pull, double drag, double seconds)
{
    const Glide over(seconds, drag);
    for (std::size_t axis = 0; axis < 3; ++axis) {
        double at = place[axis];
        double moving = velocity[axis];
        over.apply(at, moving, pull[axis]);
        place[axis] = kept(at);
        velocity[axis] = kept(moving);
    }
}

} // namespace

void ParticleMotion::fall(Particle& particle, const ParticleMovement& movement, double seconds, double speed, const ParticleSpace& space) const
{
    ParticleVec pull = movement.gravity;
    if (!movement.term.ownSpeed) {
        for (double& axis : pull) axis *= speed;
    }
    // Particles that stay in the scene are pulled along its axes, however their layer is turned.
    if (!m_system->worldSpace && movement.worldGravity && space.toLayer) pull = applied(*space.toLayer, pull, 0);
    glide(particle.position, particle.velocity, pull, movement.drag, seconds);
}

void ParticleMotion::move(Particle& particle, double seconds, double speed, const ParticleSpace& space) const
{
    // Without its operator nothing moves or turns, whatever it was given.
    const Overloaded run{
        [&](const ParticleMovement& movement) { fall(particle, movement, seconds, speed, space); },
        [&](const ParticleTurning& turning) { glide(particle.rotation, particle.turning, turning.force, turning.drag, seconds); },
        // What only its age decides is worked out as it is looked at.
        [](const auto&) {}};
    for (const ParticleOperator& each : m_system->operators) std::visit(run, each);
}

double evenShare(std::vector<double>& counts, double whole)
{
    std::ranges::sort(counts);
    for (std::size_t i = 0; i < counts.size(); ++i) {
        const double share = whole / double(counts.size() - i);
        if (counts[i] > share) return std::max(share, 1.0);
        whole -= counts[i];
    }
    return std::numeric_limits<double>::infinity();
}

ParticleVec ParticleMotion::swung(const Particle& particle, ParticleVec position, const ParticleVec& velocity, double age) const
{
    const double part = std::clamp(age / particle.life, 0.0, 1.0);
    std::uint64_t which = 0;
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        const auto* swing = std::get_if<ParticleSwing>(&each);
        if (swing == nullptr || swing->of != ParticleSwing::Of::Position) continue;
        const SwingNow now(*swing, particle.seed ^ mixed(which), age);
        // y has twice the phase of x, and z three times (INFERRED).
        for (std::size_t axis = 0; axis < 3; ++axis) {
            double off = swing->mask[axis] * now.scale * std::sin(now.turns + now.phase * double(axis + 1));
            if (!swing->term.always()) off *= swing->term.at(part);
            // INFERRED: it dies down over the last unit a second, or it would leap to where the particle rests.
            if (swing->onlyMoving) off *= std::min(length(velocity), 1.0);
            position[axis] += off;
        }
    }
    return position;
}

ParticleLook ParticleMotion::look(std::size_t i, const ParticleSpace& space, double brightness) const
{
    const Particle& particle = m_particles[i];
    const double age = m_clock - particle.born;
    const double part = std::clamp(age / particle.life, 0.0, 1.0);
    ParticleVec position = exact(particle.position);
    ParticleVec velocity = exact(particle.velocity);
    ParticleVec rotation = exact(particle.rotation);
    if (m_stepped && m_stepping[i].to > m_stepping[i].from) {
        const Stepping& was = m_stepping[i];
        const double along = std::clamp((m_clock - was.from) / (was.to - was.from), 0.0, 1.0);
        position = mix(exact(was.wasPosition), position, along);
        velocity = mix(exact(was.wasVelocity), velocity, along);
        rotation = mix(exact(was.wasRotation), rotation, along);
    }
    if (m_system->worldSpace && space.toLayer) {
        position = applied(*space.toLayer, position, 1);
        velocity = applied(*space.toLayer, velocity, 0);
    }
    if (m_swings) position = swung(particle, position, velocity, age);
    double alpha = particle.alpha;
    double size = particle.size;
    ParticleVec color = exact(particle.color);
    std::uint64_t which = 0;
    // What a part of the look is multiplied by, as far as its operator works then.
    const auto reached = [part](const ParticleTerm& term, double by) { return term.always() ? by : std::lerp(1.0, by, term.at(part)); };
    const Overloaded run{
        [&](const ParticleFade& fade) {
            if (fade.in > 0 && part < fade.in) alpha *= reached(fade.term, part / fade.in);
            if (fade.out < 1 && part > fade.out) alpha *= reached(fade.term, (1 - part) / (1 - fade.out));
        },
        [&](const ParticleChange& change) {
            const double along = change.end > change.start ? std::clamp((part - change.start) / (change.end - change.start), 0.0, 1.0)
                                                           : double(part >= change.start);
            switch (change.of) {
            case ParticleChange::Of::Alpha: alpha *= reached(change.term, std::lerp(change.from[0], change.to[0], along)); break;
            case ParticleChange::Of::Size: size *= reached(change.term, std::lerp(change.from[0], change.to[0], along)); break;
            case ParticleChange::Of::Color:
                for (std::size_t c = 0; c < 3; ++c) color[c] *= reached(change.term, std::lerp(change.from[c], change.to[c], along));
                break;
            }
        },
        [&](const ParticleSwing& swing) {
            if (swing.of == ParticleSwing::Of::Position) return;
            const SwingNow now(swing, particle.seed ^ mixed(which), age);
            double& swings = swing.of == ParticleSwing::Of::Alpha ? alpha : size;
            swings *= reached(swing.term, std::lerp(swing.scaleMin, now.scale, 0.5 + std::sin(now.turns + now.phase) / 2));
        },
        [](const auto&) {}};
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        std::visit(run, each);
    }

    ParticleLook out;
    out.position = kept(position);
    out.velocity = kept(velocity);
    out.rotation = kept(rotation);
    out.width = kept(std::max(size, 0.0) / 2);
    for (std::size_t c = 0; c < 3; ++c) out.color[c] = kept(std::max(color[c], 0.0) * factor(brightness));
    out.color[3] = kept(std::max(alpha, 0.0));
    if (m_system->sheet == ParticleSystem::Sheet::RandomFrame) {
        out.sheet = float((double(mixed(particle.seed + 1) % m_sheetFrames) + 0.5) / m_sheetFrames);
    } else {
        // The shader takes the fraction, which at the very end of the last run would be its first frame again.
        const double played = part * m_system->sequenceMultiplier;
        out.sheet = float(std::min(played - std::floor(played), 1 - 1e-6));
        if (part >= 1) out.sheet = 1 - 1e-6f;
    }
    return out;
}

} // namespace wallpaperx::we
