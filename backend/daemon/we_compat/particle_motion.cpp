// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_motion.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <span>
#include <utility>

namespace wallpaperx::we {

namespace {

// Far past any real factor.
constexpr double kMostFactor = 1e4;
// The most any number of a particle is kept or drawn at, either way: a float holds it, and what a shader works out from it.
constexpr double kMostKept = 1e12;
// As far as a double counts one by one.
constexpr double kMostGiven = 0x1p53;
// The shortest stretch and rest of a periodic emitter together, and the longest without a particle its stretches are followed
// through one by one.
constexpr double kShortestPeriod = 0.05;
constexpr double kFollowedFor = 60;

double factor(double value) { return std::isfinite(value) ? std::clamp(value, 0.0, kMostFactor) : 1; }

ParticleFactors bounded(ParticleFactors factors)
{
    for (double* f : {&factors.alpha, &factors.size, &factors.lifetime, &factors.speed, &factors.count, &factors.rate}) *f = factor(*f);
    return factors;
}

// Whether anything of a particle given off with these is ever seen.
bool seen(const ParticleFactors& factors) { return factors.alpha > 0 && factors.lifetime > 0; }

std::uint64_t mixed(std::uint64_t x)
{
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// Even numbers that follow from a seed: the n-th asked for is the same whenever it is asked.
class Dice {
public:
    explicit Dice(std::uint64_t seed) : m_state(seed) {}

    std::uint64_t bits() { return mixed(m_state += 0x9e3779b97f4a7c15ull); }
    // 0 up to 1.
    double even() { return double(bits() >> 11) * 0x1p-53; }
    double between(double a, double b) { return a + (b - a) * even(); }

private:
    std::uint64_t m_state;
};

template <class... Each> struct Overloaded : Each... {
    using Each::operator()...;
};

ParticleVec applied(const PuppetMatrix& m, const ParticleVec& v, double w)
{
    ParticleVec out;
    for (std::size_t r = 0; r < 3; ++r) out[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * w;
    return out;
}

// The one way from what is worked out to what a particle keeps or is drawn with: whatever products of the file's numbers, the
// layer's and its space came to, it is finite.
float kept(double v) { return std::isnan(v) ? 0.0f : float(std::clamp(v, -kMostKept, kMostKept)); }
std::array<float, 3> kept(const ParticleVec& v) { return {kept(v[0]), kept(v[1]), kept(v[2])}; }
ParticleVec exact(const std::array<float, 3>& v) { return {v[0], v[1], v[2]}; }

// Over `seconds` with a constant pull and drag: how far something goes, and what is left of its speed.
struct Glide {
    double seconds;
    double drag;
    double left;
    // The integral of the speed left.
    double span;

    Glide(double seconds, double drag) : seconds(seconds), drag(drag), left(std::exp(-drag * seconds)), span(drag * seconds > 1e-6 ? (1 - left) / drag : seconds) {}

    void apply(double& place, double& speed, double pull) const
    {
        if (drag * seconds > 1e-6) {
            const double settled = pull / drag;
            place += settled * seconds + (speed - settled) * span;
            speed = settled + (speed - settled) * left;
        } else {
            place += speed * seconds + pull * seconds * seconds / 2;
            speed += pull * seconds;
        }
    }
};

} // namespace

ParticleMotion::ParticleMotion(std::shared_ptr<const ParticleSystem> system, std::uint64_t seed, std::uint32_t sheetFrames)
    : m_system(std::move(system)), m_seed(mixed(seed + 0x9e3779b97f4a7c15ull)), m_sheetFrames(std::max(sheetFrames, 1u)),
      m_longestLife(m_system->longestLife()), m_emissions(m_system->emitters.size())
{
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
    const ParticleFactors given = bounded(factors);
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
        for (const ParticleEmitter& emitter : m_system->emitters) {
            const double lasts = emitter.duration > 0 ? emitter.duration : std::numeric_limits<double>::infinity();
            if (seen(held) && to < lasts + life) (from < lasts ? all : over) += std::ceil(emitter.rate * held.count * std::min(life, lasts));
        }
        const bool burst = begun && m_burstEnds;
        const double burstEnds = burst ? *m_burstEnds : seen(given) ? (begun ? clock : behind) + m_longestLife * given.lifetime : 0;
        if (clock < burstEnds) {
            for (const ParticleEmitter& emitter : m_system->emitters) (burst ? over : all) += emitter.instantaneous;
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

bool ParticleMotion::canWait(double seconds, const ParticleFactors& factors, double share) const
{
    return m_seconds && m_factors == bounded(factors) && double(m_particles.size()) <= std::min(share, count(seconds, factors));
}

void ParticleMotion::advance(double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share, std::size_t& looks)
{
    const bool first = !m_seconds;
    if (!std::isfinite(seconds) || (!first && seconds < *m_seconds)) return;
    const ParticleFactors given = bounded(factors);
    // What was given before held until now.
    const ParticleFactors held = first ? given : m_factors;
    if (!first && seconds == *m_seconds && given.run == held.run) {
        m_factors = given;
        return;
    }
    std::size_t most = places();
    double part = 1;
    if (std::isfinite(share)) {
        if (const double all = count(seconds, factors); all > share) {
            part = share / all;
            most = std::size_t(share);
        }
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
        std::ranges::fill(m_emissions, Emission{});
        m_behind.reset();
        m_burstEnds.reset();
        // Or it would look the same each time it begins again.
        if (given.run.clears > 0) m_seed = mixed(m_seed + given.run.clears);
    } else {
        moveAll(to - from, held.speed, space);
        if (m_behind && held.run.playing) emit(from - *m_behind, to - *m_behind, *m_behind, held, space, most, part, looks);
        else if (m_behind) *m_behind += to - from;
        bury(most);
    }
    if (given.run.playing) {
        if (!m_behind) {
            m_behind = to - begins;
            // Only the burst was given off that long ago: what a script asked for while it stood is where it is.
            const std::size_t asBefore = m_particles.size();
            burst(*m_behind, to, space, most, part, looks);
            moveAll(begins, given.speed, space, asBefore);
            emit(0, begins, *m_behind, given, space, most, part, looks);
            bury(most);
        }
        burst(to, to, space, most, part, looks);
    }
    giveOff(asked, space, most, part, looks);
    // What a burst took is given back once it is over.
    if (m_particles.capacity() > 4 * m_particles.size()) m_particles.shrink_to_fit();
}

void ParticleMotion::moveAll(double seconds, double speed, const ParticleSpace& space, std::size_t first)
{
    if (!(seconds > 0)) return;
    for (Particle& particle : std::span(m_particles).subspan(first)) {
        if (particle.end() > m_clock) move(particle, seconds, speed, space);
    }
}

// After what was given off until now: until they died, the dead held places among maxcount.
void ParticleMotion::bury(std::size_t most)
{
    std::erase_if(m_particles, [&](const Particle& particle) { return particle.end() <= m_clock; });
    if (m_particles.size() > most) m_particles.erase(m_particles.begin(), m_particles.end() - std::ptrdiff_t(most));
}

bool ParticleMotion::goesOn(const ParticleFactors& factors) const
{
    if (factors.run != m_factors.run) return true;
    if (factor(factors.rate) == 0) return false;
    if (!m_particles.empty()) return true;
    if (!factors.run.playing || factor(factors.alpha) == 0 || factor(factors.lifetime) == 0) return false;
    const double emitted = m_clock - m_behind.value_or(0);
    return std::ranges::any_of(m_system->emitters, [&](const ParticleEmitter& emitter) {
        const bool more = emitter.rate * factor(factors.count) > 0 && (emitter.duration == 0 || emitted < emitter.duration);
        return more || (!m_burstEnds && emitter.instantaneous > 0);
    });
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
    return std::ranges::none_of(m_system->emitters, [&](const ParticleEmitter& emitter) {
        const bool more = emitter.rate > 0 && (emitter.duration == 0 || (from < emitter.duration && to < emitter.duration + life));
        return more || (!m_burstEnds && emitter.instantaneous > 0);
    });
}

bool ParticleMotion::emitting(std::size_t emitter, double at, std::size_t& looks)
{
    const auto& periodic = m_system->emitters[emitter].periodic;
    if (!periodic) return true;
    Emission& emission = m_emissions[emitter];
    if (at - emission.since > kFollowedFor + emission.emits + emission.rests) emission.since = at - emission.emits - emission.rests;
    while (at >= emission.since + emission.emits + emission.rests) {
        if (looks == 0) return false;
        --looks;
        emission.since += emission.emits + emission.rests;
        Dice dice(m_seed ^ mixed(emitter * 8191 + ++emission.stretch));
        emission.emits = dice.between(periodic->durationMin, periodic->durationMax);
        emission.rests = std::max(dice.between(periodic->delayMin, periodic->delayMax), kShortestPeriod - emission.emits);
    }
    return at < emission.since + emission.emits;
}

void ParticleMotion::burst(double at, double to, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    if (m_burstEnds || !seen(m_factors)) return;
    m_burstEnds = at + m_longestLife * m_factors.lifetime;
    if (to >= *m_burstEnds) return;
    std::size_t room = most - std::min(most, m_particles.size());
    // Whole ones, the shares left over going on to the next emitter; the nearest number of them all together.
    double owed = 0.5;
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        owed += m_system->emitters[i].instantaneous * part;
        for (std::uint64_t n = 0; owed >= 1 && room > 0; ++n, --owed, --room) {
            if (looks == 0) return;
            --looks;
            const Particle particle = made(i, (std::uint64_t(1) << 62) + n, at, m_factors, space);
            if (particle.end() > at) m_particles.push_back(particle);
        }
    }
}

void ParticleMotion::giveOff(std::uint64_t each, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    const std::size_t emitters = m_system->emitters.size();
    if (!seen(m_factors) || emitters == 0) return;
    // Numbers no other particle of the system has.
    const std::uint64_t numbers = (std::uint64_t(1) << 57) + (m_factors.run.asked - each);
    const double wanted = std::ceil(double(std::min<std::uint64_t>(each, kMaxLiveParticles)) * double(emitters) * part);
    for (std::uint64_t n = 0; double(n) < wanted && m_particles.size() < most && looks > 0; ++n) {
        --looks;
        const Particle particle = made(n % emitters, numbers + n / emitters, m_clock, m_factors, space);
        if (particle.end() > m_clock) m_particles.push_back(particle);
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
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        const double rate = emitter.rate * factors.count * part;
        const double until = emitter.duration > 0 ? std::min(to, emitter.duration) : to;
        if (!(rate > 0) || !(until > from)) continue;
        const double before = std::exchange(m_emissions[i].given, std::min(m_emissions[i].given + rate * (until - from), kMostGiven));
        Next next{i, rate, from - before / rate, std::uint64_t(m_emissions[i].given), 0, 0};
        if (!next.to(std::uint64_t(before) + 1)) continue;
        pending[emitters++] = next;
    }
    if (emitters == 0 || !seen(factors)) return;

    // Those before this are dead by now.
    const double begin = to - m_longestLife * factors.lifetime;
    double due = double(m_particles.size());
    for (std::size_t i = 0; i < emitters;) {
        if (begin > from && !pending[i].skip(begin)) {
            drop(i);
            continue;
        }
        due += double(pending[i].last - pending[i].number + 1);
        ++i;
    }

    // Only then does it matter who dies first.
    const bool full = due > double(most);
    std::size_t alive = m_particles.size();
    // When those alive die, soonest at the front.
    std::vector<double> ends;
    if (full) {
        for (const Particle& particle : m_particles) ends.push_back(particle.end() - behind);
        std::ranges::make_heap(ends, std::greater{});
    }
    const auto soonestDies = [&] {
        std::ranges::pop_heap(ends, std::greater{});
        ends.pop_back();
        --alive;
    };
    // Each emitter's `given` and the clock are past them all already: what is left as the looks run out does not come back.
    while (emitters > 0 && looks > 0) {
        --looks;
        std::size_t next = 0;
        for (std::size_t i = 1; i < emitters; ++i) {
            if (pending[i].at < pending[next].at) next = i;
        }
        const double at = std::min(pending[next].at, to);
        while (full && !ends.empty() && ends.front() <= at) soonestDies();
        if (alive >= most) {
            // None is given off until the next one dies.
            if (ends.empty() || ends.front() > to) return;
            const double room = ends.front();
            soonestDies();
            for (std::size_t i = 0; i < emitters;) {
                if (pending[i].skip(room)) ++i;
                else drop(i);
            }
            continue;
        }
        const std::uint64_t number = pending[next].number;
        const std::size_t emitter = pending[next].emitter;
        if (!pending[next].to(number + 1)) drop(next);
        if (!emitting(emitter, at, looks)) continue;
        Particle particle = made(emitter, number, at + behind, factors, space);
        if (full) {
            ++alive;
            ends.push_back(particle.end() - behind);
            std::ranges::push_heap(ends, std::greater{});
        }
        if (particle.end() <= m_clock) continue;
        move(particle, to - at, factors.speed, space);
        m_particles.push_back(particle);
    }
}

ParticleMotion::Particle ParticleMotion::made(std::size_t emitter, std::uint64_t number, double at, const ParticleFactors& factors,
                                              const ParticleSpace& space) const
{
    const ParticleEmitter& from = m_system->emitters[emitter];
    Particle out;
    out.born = at;
    out.seed = mixed(m_seed ^ mixed(number * kMaxParticleModules + emitter));
    Dice dice(out.seed);

    ParticleVec origin = from.origin;
    if (from.controlPoint) {
        const ParticleVec start = factors.points[*from.controlPoint].value_or(m_system->controlPoints[*from.controlPoint]);
        for (std::size_t axis = 0; axis < 3; ++axis) origin[axis] += start[axis];
    }
    // Which way from the origin: evenly round the axes the emitter spreads along (INFERRED), each kept to its side.
    ParticleVec way{};
    ParticleVec position{};
    if (from.shape == ParticleEmitter::Shape::Sphere) {
        double length = 0;
        // A point in a ball, taken again until it is not outside one: no way is likelier than another.
        for (int tries = 0; tries < 16 && !(length > 1e-3 && length <= 1); ++tries) {
            for (std::size_t axis = 0; axis < 3; ++axis) way[axis] = from.directions[axis] != 0 ? dice.between(-1, 1) : 0;
            length = std::hypot(way[0], way[1], way[2]);
        }
        const double distance = dice.between(from.distanceMin[0], from.distanceMax[0]);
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

    double life = kDefaultParticleLife;
    double size = kDefaultParticleSize;
    double alpha = 1;
    ParticleVec color{255, 255, 255};
    ParticleVec rotation{};
    ParticleVec turning{};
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
            for (std::size_t axis = 0; axis < 3; ++axis) velocity[axis] += more[axis];
            break;
        }
        case ParticleInitializer::Kind::Rotation: rotation = each(); break;
        case ParticleInitializer::Kind::AngularVelocity: turning = each(); break;
        }
    }
    for (double& axis : velocity) axis *= factors.speed;
    if (m_system->worldSpace) {
        position = applied(space.toScene, position, 1);
        velocity = applied(space.toScene, velocity, 0);
    }
    out.life = kept(life * factors.lifetime);
    out.size = kept(size * factors.size);
    out.alpha = kept(alpha * factors.alpha);
    out.position = kept(position);
    out.velocity = kept(velocity);
    out.rotation = kept(rotation);
    out.turning = kept(turning);
    for (std::size_t c = 0; c < 3; ++c) out.color[c] = kept(factors.color ? (*factors.color)[c] : color[c] / 255);
    return out;
}

void ParticleMotion::move(Particle& particle, double seconds, double speed, const ParticleSpace& space) const
{
    // Without its operator nothing moves or turns, whatever it was given.
    const auto glide = [seconds](std::array<float, 3>& place, std::array<float, 3>& velocity, const ParticleVec& pull, double drag) {
        const Glide over(seconds, drag);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            double at = place[axis];
            double moving = velocity[axis];
            over.apply(at, moving, pull[axis]);
            place[axis] = kept(at);
            velocity[axis] = kept(moving);
        }
    };
    const Overloaded run{
        [&](const ParticleMovement& movement) {
            ParticleVec pull = movement.gravity;
            for (double& axis : pull) axis *= speed;
            // From the axes gravity is given along to those the particle is held in.
            if (m_system->worldSpace && !movement.worldGravity) pull = applied(space.toScene, pull, 0);
            if (!m_system->worldSpace && movement.worldGravity && space.toLayer) pull = applied(*space.toLayer, pull, 0);
            glide(particle.position, particle.velocity, pull, movement.drag);
        },
        [&](const ParticleTurning& turning) { glide(particle.rotation, particle.turning, turning.force, turning.drag); },
        // What only its age decides is worked out as it is looked at.
        [](const ParticleFade&) {}, [](const ParticleChange&) {}, [](const ParticleSwing&) {}};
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

ParticleLook ParticleMotion::look(std::size_t i, const ParticleSpace& space, double brightness) const
{
    const Particle& particle = m_particles[i];
    const double age = m_clock - particle.born;
    const double part = std::clamp(age / particle.life, 0.0, 1.0);
    ParticleVec position = exact(particle.position);
    ParticleVec velocity = exact(particle.velocity);
    if (m_system->worldSpace && space.toLayer) {
        position = applied(*space.toLayer, position, 1);
        velocity = applied(*space.toLayer, velocity, 0);
    }
    double alpha = particle.alpha;
    double size = particle.size;
    ParticleVec color = exact(particle.color);
    std::uint64_t which = 0;
    const Overloaded run{
        [](const ParticleMovement&) {}, [](const ParticleTurning&) {},
        [&](const ParticleFade& fade) {
            if (fade.in > 0 && part < fade.in) alpha *= part / fade.in;
            if (fade.out < 1 && part > fade.out) alpha *= (1 - part) / (1 - fade.out);
        },
        [&](const ParticleChange& change) {
            const double along = change.end > change.start ? std::clamp((part - change.start) / (change.end - change.start), 0.0, 1.0)
                                                           : double(part >= change.start);
            switch (change.of) {
            case ParticleChange::Of::Alpha: alpha *= std::lerp(change.from[0], change.to[0], along); break;
            case ParticleChange::Of::Size: size *= std::lerp(change.from[0], change.to[0], along); break;
            case ParticleChange::Of::Color:
                for (std::size_t c = 0; c < 3; ++c) color[c] *= std::lerp(change.from[c], change.to[c], along);
                break;
            }
        },
        [&](const ParticleSwing& swing) {
            Dice dice(particle.seed ^ mixed(which));
            // INFERRED: frequencies are in radians a second. In turns a second, the stock fireflies' 10 to 20 would flicker
            // faster than most screens show, and falling snow shake.
            const auto wave = [&] {
                const double frequency = dice.between(swing.frequencyMin, swing.frequencyMax);
                return std::sin(frequency * age + dice.between(swing.phaseMin, swing.phaseMax));
            };
            switch (swing.of) {
            case ParticleSwing::Of::Alpha: alpha *= std::lerp(swing.scaleMin, swing.scaleMax, 0.5 + wave() / 2); break;
            case ParticleSwing::Of::Size: size *= std::lerp(swing.scaleMin, swing.scaleMax, 0.5 + wave() / 2); break;
            case ParticleSwing::Of::Position:
                // INFERRED: each axis swings by itself, or every particle would swing along the one slant `mask` gives.
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    position[axis] += swing.mask[axis] * dice.between(swing.scaleMin, swing.scaleMax) * wave();
                }
                break;
            }
        }};
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        std::visit(run, each);
    }

    ParticleLook out;
    out.position = kept(position);
    out.velocity = kept(velocity);
    out.rotation = particle.rotation;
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
