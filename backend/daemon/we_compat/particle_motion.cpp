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
// Of one advance() (ParticleMotion::told()); no more than so many could set something off.
constexpr std::size_t kMostTold = 2 * kMaxLiveParticles;
// Kept at once (ParticleMotion::keepPeriods()), about: no further back than so many can begin in.
constexpr double kMostPeriods = 4096;

double factor(double value) { return std::isfinite(value) ? std::clamp(value, 0.0, kMostFactor) : 1; }

// Whether anything of a particle given off with these is ever seen.
bool seen(const ParticleFactors& factors) { return factors.alpha > 0 && factors.lifetime > 0; }

double endOf(const ParticleEmitter& emitter) { return emitter.duration > 0 ? emitter.duration : std::numeric_limits<double>::infinity(); }

std::uint64_t seedOf(std::uint64_t seed) { return mixed(seed + 0x9e3779b97f4a7c15ull); }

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

// Of the way from first to last, what one's place among those put along it one after another comes to, `count` of them and `steps` to the last.
double shareOf(std::uint64_t place, double count, double steps, bool backAndForth)
{
    if (!(steps > 0)) return 0;
    return backAndForth ? roundOf(double(place) / steps, true) : std::min(std::fmod(double(place), count) / steps, 1.0);
}

// Hue, saturation and brightness of a colour, all from 0 to 1, and back.
ParticleVec huesOf(const ParticleVec& color)
{
    const auto [r, g, b] = color;
    const double most = std::max({r, g, b}), wide = most - std::min({r, g, b});
    if (!(wide > 0)) return {0, 0, most};
    const double sixth = most == r ? (g - b) / wide : most == g ? 2 + (b - r) / wide : 4 + (r - g) / wide;
    return {sixth / 6 - std::floor(sixth / 6), wide / most, most};
}
ParticleVec colorOf(const ParticleVec& hues)
{
    ParticleVec out;
    for (std::size_t c = 0; c < 3; ++c) {
        const double from = hues[0] + (3 - double(c)) / 3 - std::floor(hues[0] + (3 - double(c)) / 3);
        out[c] = hues[2] * std::lerp(1.0, std::clamp(std::abs(from * 6 - 3) - 1, 0.0, 1.0), hues[1]);
    }
    return out;
}

// 0 to 1.
ParticleVec coloredBy(const ParticleColoring& coloring, Dice& dice)
{
    if (const auto* hues = std::get_if<ParticleHues>(&coloring)) {
        ParticleVec out;
        for (std::size_t i = 0; i < 3; ++i) {
            double share = dice.even();
            if (i == 0 && hues->steps >= 1) share = std::floor(share * (hues->steps + 1)) / hues->steps;
            out[i] = std::lerp(hues->min[i], hues->max[i], share);
        }
        return colorOf(out);
    }
    const auto& palette = std::get<ParticlePalette>(coloring);
    const ParticleVec& picked = palette.colors[std::size_t(dice.even() * double(palette.count))];
    if (palette.noise == ParticleVec{}) return picked;
    ParticleVec out = huesOf(picked);
    for (std::size_t i = 0; i < 3; ++i) out[i] += dice.between(-1, 1) * palette.noise[i];
    return colorOf({out[0], std::clamp(out[1], 0.0, 1.0), std::clamp(out[2], 0.0, 1.0)});
}

// 0 to 1, for a value that went that far through its range. INFERRED: from the documentation's "for sine wave, 2 gives one full wave", that one of the
// others is whole at 1.
double waved(const ParticleRemap& remap, double at, std::uint64_t system, std::uint64_t seed)
{
    const double through = at * remap.waveScale, share = through - std::floor(through);
    switch (remap.wave) {
    case ParticleRemap::Wave::None: return at;
    case ParticleRemap::Wave::Sine: return std::sin(through * std::numbers::pi);
    case ParticleRemap::Wave::Square: return share < 0.5 ? 1 : 0;
    case ParticleRemap::Wave::Saw: return share;
    case ParticleRemap::Wave::Triangle: return 1 - std::abs(2 * share - 1);
    case ParticleRemap::Wave::Noise:
    case ParticleRemap::Wave::Layered: break;
    }
    // Each particle goes through a part of its own.
    Dice dice(seed);
    const double aside = dice.between(0, 1024), along = dice.between(0, 1024);
    return 0.5 + axisNoise({mixed(system + 5), 0, 0}, {1, 0, 0}, {along + through, aside, 0}, remap.noises())[0] / 2;
}

// What a system's operator counts for among its forces (kForcesALook), being the `before`-th.
std::size_t weightOf(const ParticleOperator& each, std::size_t before)
{
    if (!isForce(each)) return 0;
    if (std::holds_alternative<ParticleTurbulence>(each) || std::holds_alternative<ParticleVortex>(each)) return 3;
    if (std::holds_alternative<ParticleFlocking>(each)) return 12;
    if (std::holds_alternative<ParticleTravel>(each)) return 3;
    if (std::holds_alternative<ParticleCurrent>(each)) return 6;
    // One that goes by a particle's look has that worked out in each step.
    const auto* remap = std::get_if<ParticleRemap>(&each);
    const auto* wall = std::get_if<ParticleWall>(&each);
    const bool looks = (remap != nullptr && remap->readsLook()) || (wall != nullptr && wall->byEdge);
    return (wall != nullptr && (wall->point || wall->shape == ParticleWall::Shape::Bones) ? 3 : 1) + (remap != nullptr ? std::size_t(remap->noises()) : 0) + (looks ? before / 2 : 0);
}

} // namespace

double ParticleRemap::of(double own, double value, double times) const
{
    switch (by) {
    case By::Set: return value;
    case By::Multiply: return times == 1 ? own * value : own * std::copysign(std::pow(std::abs(value), times), value);
    case By::Add: return own + value * times;
    case By::Subtract: return own - value * times;
    }
    return own;
}

ParticleMotion::ParticleMotion(std::shared_ptr<const ParticleSystem> system, std::uint64_t seed, std::uint32_t sheetFrames, const ParticleFactors& written,
                               const ParticleBeginning& beginning)
    : m_system(std::move(system)), m_seed(seedOf(seed)), m_giving(m_seed), m_sheetFrames(std::max(sheetFrames, 1u)),
      m_beginning(beginning), m_places(m_system->places()),
      m_longestLife(m_system->longestLife()), m_stepped(m_system->stepped()), m_hears(m_system->hears()),
      m_every(m_system->trailEvery), m_emissions(m_system->emitters.size())
{
    std::ranges::copy(m_system->pointsUsed(), m_points.begin());
    const std::array<bool, kParticleLoans> borrows = m_system->borrows();
    std::ranges::copy(borrows, m_points.begin() + pointOf(ParticleLoan{}));
    for (const ParticleOperator& each : m_system->operators) {
        if (const auto* movement = std::get_if<ParticleMovement>(&each); movement != nullptr && m_movement == nullptr) m_movement = movement;
        if (const auto* travel = std::get_if<ParticleTravel>(&each)) {
            m_travel = travel;
            m_movement = &travel->own;
            m_flocksDie = m_flocksDie || travel->then == ParticleTravel::End::Delete;
        }
        if (const auto* pull = std::get_if<ParticlePull>(&each)) m_points[kControlPoints] = m_points[kControlPoints] || pull->underPointer;
        const std::size_t weight = weightOf(each, std::size_t(&each - m_system->operators.data()));
        m_forces += weight;
        if (const auto* wall = std::get_if<ParticleWall>(&each)) {
            m_walls += weight;
            m_boneWalls += wall->shape == ParticleWall::Shape::Bones;
            m_points[kLayerItself] = m_points[kLayerItself] || (m_system->worldSpace && wall->shape != ParticleWall::Shape::Edges);
            m_flocksDie = m_flocksDie || wall->then == ParticleWall::Then::Delete;
        }
        if (const auto* pull = std::get_if<ParticlePull>(&each)) m_flocksDie = m_flocksDie || pull->deletesWithin > 0;
        m_remaps = m_remaps || std::holds_alternative<ParticleRemap>(each);
        if (std::holds_alternative<ParticleFlocking>(each)) m_flocks.emplace_back();
    }
    m_forces = std::max<std::size_t>(m_forces, 1);
    m_flocksDie = m_flocksDie && !m_flocks.empty();
    // Placing a particle by a noise of 3 octaves takes about as long as all else a plain one is given.
    std::size_t octaves = 0;
    for (const ParticleInitializer& given : m_system->initializers) {
        if (const auto* stray = std::get_if<ParticleStray>(&given.placing)) octaves += std::size_t(stray->octaves);
        if (given.kind != ParticleInitializer::Kind::Remap) continue;
        octaves += std::size_t(given.remap.noises());
        m_remaps = true;
    }
    m_each = 1 + octaves / 3;
    // In a system whose particles stay in the scene every point moves as the layer does.
    m_byPoints = m_stepped || m_system->worldSpace || m_remaps || std::ranges::contains(borrows, true);
    for (const ParticleEmitter& emitter : m_system->emitters) {
        const ParticlePointRule rule = emitter.controlPoint ? m_system->pointRules[*emitter.controlPoint] : ParticlePointRule{};
        m_byPoints = m_byPoints || rule != ParticlePointRule{};
    }
    m_ownPoints = !m_points[kControlPoints] && !std::ranges::contains(borrows, true);
    for (std::size_t i = 0; i < kControlPoints; ++i) m_ownPoints = m_ownPoints && (!m_points[i] || m_system->pointRules[i].of == ParticlePointRule::Of::System);
    const auto placed = [](const ParticleInitializer& given) { return !std::holds_alternative<std::monostate>(given.placing); };
    m_byPoints = (m_byPoints || std::ranges::any_of(m_system->initializers, placed)) && std::ranges::contains(m_points, true);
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
    const ParticleFactors given = takenBy(*m_system, written);
    m_ropeRepeat = m_system->ropeRepeat(given.count, given.lifetime);
}

ParticleMotion ParticleMotion::another(std::uint64_t seed, std::uint32_t sheetFrames) const
{
    ParticleMotion out = *this;
    out.m_giving = out.m_seed = seedOf(seed);
    out.m_sheetFrames = std::max(sheetFrames, 1u);
    return out;
}

ParticleFactors takenBy(const ParticleSystem& system, ParticleFactors factors)
{
    for (double* f : {&factors.alpha, &factors.size, &factors.lifetime, &factors.speed, &factors.count, &factors.rate}) *f = factor(*f);
    const ParticleSystem::Ignored& ignored = system.ignored;
    if (ignored.count) factors.count = 1;
    if (ignored.lifetime) factors.lifetime = 1;
    if (ignored.size) factors.size = 1;
    if (ignored.speed) factors.speed = 1;
    if (ignored.color) factors.color.reset();
    if (factors.color) std::ranges::transform(*factors.color, factors.color->begin(), factor);
    return factors;
}

namespace {

// A value with so much of the layer's factor in it, with that much in its place. One that nothing of is seen stays so.
double as(double value, double in, double wanted) { return in > 0 && in != wanted ? value / in * wanted : value; }
// How much of it is in a value that would be `plain` without. INFERRED: none, where that is no share, as with one that is only seen for the layer's factor.
double factorIn(double value, double plain)
{
    const double share = value / plain;
    return share > 0 && std::isfinite(share) ? share : 1;
}

// Has a value take in another, each with so much of the layer's factor in it, as an inheritance or a remap does, as far as that works.
template <class How> void takeIn(double& value, double& in, double from, double its, const How& how, double works)
{
    const double was = value;
    value = bounded(std::lerp(was, how.of(was, from), works));
    // As much of it as before.
    if (its == (how.by == How::By::Multiply ? 1 : in)) return;
    const double plain = as(was, in, 1);
    in = factorIn(value, std::lerp(plain, how.of(plain, as(from, its, 1)), works));
}

// The same of one inherited, which comes to have the layer's factor as `own` has it: that of its system, or in what is multiplied by that later 1. INFERRED:
// nothing for a system that does not take it, which takes the other as it is seen. `times`: what a value of 1 is to it.
void inherit(double& value, double& in, double from, double its, const ParticleInherit& taken, const std::optional<double>& own, double works = 1, double times = 1)
{
    const double wanted = !own ? its : taken.by == ParticleInherit::By::Multiply ? 1 : *own;
    takeIn(value, in, as(from, its, wanted) * times, wanted, taken, works);
}

} // namespace

ParticleGiven ParticleHeritage::at(double time) const
{
    if (!(nowAt > wasAt)) return now;
    const double by = std::clamp((time - wasAt) / (nowAt - wasAt), 0.0, 1.0);
    ParticleGiven out{mix(was.position, now.position, by), mix(was.velocity, now.velocity, by), mix(was.rotation, now.rotation, by), mix(was.turning, now.turning, by),
                      mix(was.color, now.color, by), std::lerp(was.alpha, now.alpha, by), std::lerp(was.size, now.size, by)};
    const auto in = [by](double value, double before, double beforeIn, double after, double afterIn) {
        return beforeIn == afterIn ? afterIn : factorIn(value, std::lerp(as(before, beforeIn, 1), as(after, afterIn, 1), by));
    };
    for (std::size_t c = 0; c < 3; ++c) out.tintedBy[c] = in(out.color[c], was.color[c], was.tintedBy[c], now.color[c], now.tintedBy[c]);
    out.fadedBy = in(out.alpha, was.alpha, was.fadedBy, now.alpha, now.fadedBy);
    out.sizedBy = in(out.size, was.size, was.sizedBy, now.size, now.sizedBy);
    return out;
}

double ParticleMotion::ownTime(double seconds, const ParticleFactors& held) const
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
    const ParticleFactors given = takenBy(*m_system, factors);
    const bool fresh = anew(given);
    const ParticleFactors& held = fresh ? given : m_factors;
    const double clock = ownTime(seconds, m_seconds ? m_factors : given);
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
        // As many as can still have some alive of all its beginnings.
        if (m_beginning.every > 0) all += (std::floor(life / m_beginning.every) + 2) * m_system->livesAtOnce(given.count, held.lifetime);
        const bool once = m_beginning.every == 0 && !(m_refused && !fresh);
        for (std::size_t i = 0; once && i < m_system->emitters.size(); ++i) {
            const ParticleEmitter& emitter = m_system->emitters[i];
            const double lasts = endOf(emitter);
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
    const ParticleFactors given = takenBy(*m_system, factors);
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
    const double to = ownTime(seconds, held);
    const bool fresh = anew(given);
    const std::uint64_t asked = askedFor(given);
    const double begins = begunFor(to, given);
    m_factors = given;
    m_seconds = seconds;
    m_clock = to;
    m_scene = space.scene;
    m_toLayer = space.toLayer;
    m_lent = space.lent;
    // Each passed over takes about a fifth of a force.
    const std::size_t capsules = m_lent.bones != nullptr ? m_boneWalls * m_lent.bones->capsules() / 5 : 0;
    const std::size_t more = capsules - std::exchange(m_capsules, capsules);
    m_forces += more;
    m_walls += more;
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
        m_giving = m_seed;
        m_refused = refused(0);
        m_beganWith.reset();
        m_periods.clear();
    }
    if (m_keeps) m_keeps->since = to - std::min(m_keeps->life * std::max(factor(factors.lifetime), 1.0), kMostPeriods * m_system->periodsEvery());
    const std::size_t periods = m_periods.size();
    const std::vector<Again> again = given.run.playing || (!fresh && held.run.playing) ? beginnings(space, given.lifetime) : std::vector<Again>();
    lookAround(given, space, from, fresh);
    // Those past its share are moved once more before they go.
    if (m_stepped) makeRoom(std::max(std::min(all, double(most)), double(m_particles.size())), looks);
    // What flocks is brought up to date together, with what was just given off among it.
    const auto settle = [&](double speed) {
        if (!m_flocks.empty()) followAll(speed, space, looks);
        bury(most);
    };
    if (!fresh) {
        moveAll(to - from, held.speed, space, looks);
        if (m_behind && held.run.playing) {
            // Until it begins again.
            const double until = (again.empty() ? to : again.front().at) - *m_behind;
            emit(from - *m_behind, until, to - *m_behind, *m_behind, held, space, most, part, looks);
            passPeriods(until, looks);
        } else if (m_behind) {
            *m_behind += to - from;
        }
        settle(held.speed);
    }
    // Each counts through all that live. Once half of the looks are gone, on to the latest, which is the one to go on from.
    const std::size_t enough = looks / 2;
    for (std::size_t i = 0; i < again.size() && looks > 0; ++i) {
        if (looks < enough) i = again.size() - 1;
        looks -= std::min(looks, 1 + m_particles.size() / kCountedALook);
        m_beganWith = again[i].with.at;
        m_giving = mixed(m_seed ^ again[i].with.by);
        m_refused = refused(again[i].with.by);
        begin(m_system->startTime + (to - again[i].at), i + 1 < again.size() ? to - again[i + 1].at : 0, space, most, part, looks);
    }
    if (!again.empty()) settle(given.speed);
    if (given.run.playing) {
        if (!m_behind && m_beginning.every == 0) {
            begin(begins, 0, space, most, part, looks);
            settle(given.speed);
        }
        if (m_behind) burst(to, to, space, most, part, looks);
    }
    giveOff(asked, space, most, part, looks);
    if (!m_flocks.empty()) settle(given.speed);
    if (m_periods.size() > periods) sortPeriods(periods);
    giveBack(m_told);
    giveBack(m_particles);
    giveBack(m_stepping);
    giveBack(m_past);
    giveBack(m_onRope);
}

bool ParticleMotion::refused(std::uint64_t by) const
{
    // By each one's seed as its own particles go by it, so that all of a layer's agree, whichever of them are run.
    const std::uint64_t clears = m_factors.run.clears;
    return std::ranges::any_of(m_beginning.turns, [&](const ParticleBeginning::Turn& turn) {
        const std::uint64_t seed = seedOf(turn.seed);
        return refuses(turn.probability, clears > 0 ? mixed(seed + clears) : seed, by);
    });
}

std::vector<ParticleMotion::Again> ParticleMotion::beginnings(const ParticleSpace& space, double lifetime) const
{
    std::vector<Again> out;
    if (!(m_beginning.every > 0) || space.parent == nullptr) return out;
    // Both have run as long since they were first shown, but for a rounding.
    const double later = m_system->startTime - space.parent->m_system->startTime;
    const double gone = m_clock - m_longestLife * lifetime;
    const std::vector<ParticlePeriod>& periods = space.parent->m_periods;
    auto next = m_beganWith ? std::ranges::upper_bound(periods, *m_beganWith, {}, &ParticlePeriod::at) : periods.begin();
    for (; next != periods.end() && next->at + later <= m_clock + 1e-9; ++next) {
        const double at = next->at + later;
        // The one before ends as it begins.
        if (at <= gone) out.clear();
        else if (!out.empty() && out.back().with.at == next->at) out.pop_back();
        out.push_back({std::min(at, m_clock), *next});
    }
    return out;
}

void ParticleMotion::begin(double ago, double rests, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    m_behind = m_clock - ago;
    // But for a rounding. It can be later than now: what is brought up in steps begins before it is shown.
    m_shown = *m_behind + m_system->startTime - 1e-9;
    std::ranges::fill(m_emissions, Emission{});
    // Only the burst was given off that long ago: what lives, or a script asked for while it stood, is where it is.
    const std::size_t asBefore = m_particles.size();
    burst(*m_behind, m_clock, space, most, part, looks);
    moveAll(ago, m_factors.speed, space, looks, asBefore);
    emit(0, ago - rests, ago, *m_behind, m_factors, space, most, part, looks);
    passPeriods(ago - rests, looks);
}

ParticleMotion::Place* ParticleMotion::pastOf(std::size_t i)
{
    if (m_kept == 0) return nullptr;
    if (m_past.size() < (i + 1) * m_kept) m_past.resize((i + 1) * m_kept);
    return m_past.data() + i * m_kept;
}

void ParticleMotion::remember(Place* past, std::int64_t time, const Particle& particle, const ParticleVec& position, const ParticleVec& velocity,
                              double at, const ParticleSpace& space, std::uint32_t lap) const
{
    ParticleVec place = position;
    if (m_swings) {
        const ParticleVec speed = m_system->worldSpace && space.toLayer ? applied(*space.toLayer, velocity, 0) : velocity;
        const ParticleVec off = swung(particle, {}, speed, at - particle.born);
        place = place + (m_system->worldSpace ? applied(space.toScene, off, 0) : off);
    }
    past[std::size_t(time % std::int64_t(m_kept))] = {kept(place), lap};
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
    // The place last read; and whether the next point laid does not go on from the one before it.
    ParticlePast before = out.front();
    std::uint32_t lap = m_stepped ? m_stepping[i].lap : 0;
    bool apart = false;
    // One place more than reach along it, for a clock between two of their times: as many parts as ParticleSystem::quadsEach() counts.
    for (std::uint32_t n = 0; n <= places && out.back().ago < length; ++n, --time) {
        const double when = double(time) * m_every;
        const double ago = m_clock - std::max(when, particle.born);
        const Place& held = past[std::size_t(time % std::int64_t(m_kept))];
        ParticleVec place = exact(held.position);
        if (m_system->worldSpace && space.toLayer) place = applied(*space.toLayer, place, 1);
        // Between these two it was put elsewhere.
        const bool gap = held.lap != std::exchange(lap, held.lap), owed = std::exchange(apart, apart || gap);
        if (parts > 0) {
            // The last place may lie short of the length by a rounding.
            const double reached = ago + 1e-6 * m_every;
            for (double at = 0; out.size() <= parts && ago > before.ago && (at = length * double(out.size()) / parts) <= reached;) {
                const double along = (at - before.ago) / (ago - before.ago);
                // At a gap, at the end of it that is nearer.
                if (gap && along < 0.5) out.push_back({before.position, at, owed});
                else out.push_back({gap ? place : mix(before.position, place, along), at, std::exchange(apart, false)});
            }
            before = {place, ago};
            if (when > particle.born) continue;
            if (out.size() <= parts && ago > out.back().ago) out.push_back({place, ago, apart});
            break;
        }
        if (ago > length) {
            if (!apart) out.push_back({mix(before.position, place, (length - before.ago) / (ago - before.ago)), length});
            break;
        }
        if (ago > before.ago) {
            out.push_back({place, ago, std::exchange(apart, false)});
            before = out.back();
        }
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
    const double end = oldest.born > m_ropeBegan ? std::max(double(oldest.lasts), age(0)) : age(0);
    // Longer without a new one than usual, it stops moving on.
    const double begin = std::max(age(count - 1) - span / all, 0.0);
    // Those given off at once are told apart by their number alone.
    constexpr double kApart = 1e-6;
    return std::clamp((age(i) - begin + newer * kApart) / std::max(end - begin + all * kApart, kApart), 0.0, 1.0);
}

void ParticleMotion::moveAll(double seconds, double speed, const ParticleSpace& space, std::size_t& looks, std::size_t first)
{
    if (!(seconds > 0) || !m_flocks.empty()) return;
    for (std::size_t i = first; i < m_particles.size(); ++i) {
        if (!(m_particles[i].end() > m_clock)) {
            if (m_telling.deaths) tellDeath(m_particles[i], m_stepped ? m_stepping[i] : Stepping{}, m_clock - seconds, speed, space, looks);
            continue;
        }
        if (m_stepped) {
            follow(m_particles[i], m_stepping[i], pastOf(i), speed, space, looks);
            if (m_telling.deaths && !(m_particles[i].end() > m_clock)) tellDeath(m_particles[i], m_stepping[i], m_clock, speed, space, looks);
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

bool ParticleMotion::passedOver(bool again) const
{
    return again ? std::ranges::any_of(m_beginning.turns, [](const ParticleBeginning::Turn& turn) { return turn.probability <= 0; }) : m_refused;
}

bool ParticleMotion::goesOn(const ParticleFactors& factors, bool again) const
{
    if (factors.run != m_factors.run) return true;
    const ParticleFactors given = takenBy(*m_system, factors);
    if (given.rate == 0) return false;
    if (!m_particles.empty()) return true;
    if (!given.run.playing) return false;
    const double emitted = m_clock - m_behind.value_or(0);
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        const bool lasts = again || emitted < endOf(emitter);
        // Nothing comes of it until its point is there or it hears something, and then a frame is due all the same.
        if (passedOver(again) || !seen(given) || !here(emitter)) continue;
        const bool steady = emitter.rate * given.count > 0 && (!emitter.hears || loud(*emitter.hears, &Around::sound) > 0);
        const bool more = (steady || emitter.burstsAgain()) && lasts;
        if (more || ((again || !m_emissions[i].burst) && emitter.instantaneous > 0)) return true;
    }
    return false;
}

bool ParticleMotion::finished(double seconds, bool again) const
{
    if (!m_behind || !(seconds >= *m_seconds)) return false;
    const double clock = ownTime(seconds, m_factors);
    if (std::ranges::any_of(m_particles, [clock](const Particle& particle) { return particle.end() > clock; })) return false;
    // What it gave off since it was last brought up to date is not among those, but dead too once this long is over.
    const double life = m_longestLife * m_factors.lifetime;
    const double from = m_clock - *m_behind;
    const double to = m_factors.run.playing ? clock - *m_behind : from;
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        const bool lasts = again || (from < endOf(emitter) && to < endOf(emitter) + life);
        const bool more = (emitter.rate > 0 || emitter.burstsAgain()) && lasts;
        if (!passedOver(again) && (more || ((again || !m_emissions[i].burst) && emitter.instantaneous > 0))) return false;
    }
    return true;
}

bool ParticleMotion::periodsAfter(double emitted) const
{
    return std::ranges::any_of(m_system->emitters, [emitted](const ParticleEmitter& emitter) { return emitter.periodic && emitted < endOf(emitter); });
}

bool ParticleMotion::periodsToCome(const ParticleFactors& factors) const
{
    return factors.run.playing && factors.rate > 0 && periodsAfter(m_behind ? m_clock - *m_behind : 0);
}

bool ParticleMotion::periodsOver(double seconds) const
{
    if (!m_behind) return false;
    return !periodsAfter((m_factors.run.playing ? std::max(ownTime(seconds, m_factors), m_clock) : m_clock) - *m_behind);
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
    Dice dice(m_giving ^ mixed(emitter * 8191 + ++emission.stretch));
    emission.emits = dice.between(periodic.durationMin, periodic.durationMax);
    emission.rests = std::max(dice.between(periodic.delayMin, periodic.delayMax), kShortestPeriod - emission.emits);
    if (emission.stretch % kStretchesALook == 0) --looks;
    if (!keepsPeriods(m_system->emitters[emitter])) return true;
    const double duration = endOf(m_system->emitters[emitter]);
    // The next one's beginning is what ends it for them.
    const double shown = *m_behind + m_system->startTime, next = *m_behind + emission.next();
    if (!(emission.since < duration) || (emission.next() < duration && next <= std::max(shown, m_keeps->since))) return true;
    m_periods.push_back({std::max(*m_behind + emission.since, shown), mixed(m_giving ^ (emission.stretch * kMaxParticleModules + emitter))});
    return true;
}

void ParticleMotion::keepPeriods(double life)
{
    // Asked again for a system that another renderer still draws: nothing is written then.
    if (m_keeps && m_keeps->life >= life) return;
    m_keeps = Keeping{life, m_keeps ? m_keeps->since : 0};
}

void ParticleMotion::sortPeriods(std::size_t sorted)
{
    const auto added = m_periods.begin() + std::ptrdiff_t(sorted);
    std::sort(added, m_periods.end());
    std::inplace_merge(std::lower_bound(m_periods.begin(), added, *added), added, m_periods.end());
    // All before the last that ended by then; not each time, as those after them move up.
    const auto ended = std::ranges::upper_bound(m_periods, m_keeps->since, {}, &ParticlePeriod::at) - m_periods.begin();
    if (ended > 1 && std::size_t(ended) >= m_periods.size() / 2) m_periods.erase(m_periods.begin(), m_periods.begin() + (ended - 1));
    giveBack(m_periods);
}

void ParticleMotion::passPeriods(double until, std::size_t& looks)
{
    for (std::size_t i = 0; i < m_emissions.size(); ++i) {
        if (!keepsPeriods(m_system->emitters[i])) continue;
        const double by = std::min(until, endOf(m_system->emitters[i]));
        while (m_emissions[i].next() <= by && nextStretch(i, by, looks)) {}
    }
}

ParticleGiven ParticleMotion::givenOf(const Particle& particle, const Stepping* stepping, double clock, const ParticleHeritage* heritage, bool whole) const
{
    // Of a system that stays in the scene, with nothing to lead from there.
    ParticleSpace space;
    if (!whole) return {.position = exact(kept(seenAt(particle, stepping, clock, space).position))};
    space.heritage = heritage;
    ParticleGiven now;
    const ParticleLook look = lookOf(particle, stepping, clock, space, 1, now);
    return {exact(look.position), exact(look.velocity), exact(look.rotation), exact(particle.turning),
            {look.color[0], look.color[1], look.color[2]}, look.color[3], 2.0 * look.width, now.tintedBy, now.fadedBy, now.sizedBy};
}

ParticleGiven ParticleMotion::given(std::size_t i, const ParticleHeritage* heritage, bool whole) const
{
    return givenOf(m_particles[i], m_stepped ? &m_stepping[i] : nullptr, m_clock, heritage, whole);
}

void ParticleMotion::tellBirth(const Particle& particle, const ParticleSpace& space, std::size_t& looks)
{
    if (m_told.size() >= kMostTold) return;
    looks -= std::min<std::size_t>(looks, 1);
    Particle born = particle;
    if (m_stepped && space.toLayer) {
        Going at = goingOf(particle, space);
        fasten(at, particle, m_factors.speed, space);
        born.position = kept(m_system->worldSpace ? applied(space.toScene, at.position, 1) : at.position);
        born.velocity = kept(m_system->worldSpace ? applied(space.toScene, at.velocity, 0) : at.velocity);
    }
    m_told.push_back({ParticleEvent::What::Birth, born.born, born.seed, born.end(), givenOf(born, nullptr, born.born, space.heritage, m_telling.whole)});
}

void ParticleMotion::tellDeath(Particle particle, Stepping stepping, double at, double speed, const ParticleSpace& space, std::size_t& looks)
{
    if (m_told.size() >= kMostTold) return;
    looks -= std::min<std::size_t>(looks, 1);
    if (particle.end() > at) {
        if (m_stepped) follow(particle, stepping, nullptr, speed, space, looks);
        else move(particle, particle.end() - at, speed, space);
    }
    const double end = particle.end();
    m_told.push_back({ParticleEvent::What::Death, end, particle.seed, end, givenOf(particle, m_stepped ? &stepping : nullptr, end, space.heritage, m_telling.whole)});
}

double ParticleMotion::giveOne(std::size_t emitter, std::uint64_t number, std::uint64_t place, double at, double seconds, double until,
                               const ParticleFactors& factors, const ParticleSpace& space, std::size_t& looks)
{
    looks -= std::min(looks, m_each);
    const std::uint64_t onRope = m_nextOnRope++;
    Particle particle = made(emitter, number, at, factors, space, place);
    if (m_telling.births) tellBirth(particle, space, looks);
    Stepping stepping{.from = at, .to = at};
    if (!(particle.end() > until)) {
        if (m_telling.deaths) tellDeath(particle, stepping, at, factors.speed, space, looks);
        return particle.end();
    }
    double ends = particle.end();
    Place* const past = pastOf(m_particles.size());
    if (past != nullptr) rememberBirth(past, particle, space);
    if (m_stepped) {
        if (m_flocks.empty()) {
            follow(particle, stepping, past, factors.speed, space, looks);
        } else if (m_flocksDie) {
            // Followed all together later: this is about when it dies, as it would alone. One gone by now already is gone so.
            Particle alone = particle;
            Stepping its = stepping;
            follow(alone, its, nullptr, factors.speed, space, looks);
            ends = alone.end();
            if (!(ends > until)) {
                particle = alone;
                stepping = its;
            }
        }
    } else if (seconds > 0) {
        if (past != nullptr) rememberWay(past, particle, at, factors.speed, space);
        move(particle, seconds, factors.speed, space);
    }
    // A pull or a wall may delete it on the way.
    if (particle.end() > until) {
        m_particles.push_back(particle);
        if (m_stepped) m_stepping.push_back(stepping);
        if (m_roped) {
            m_onRope.push_back(onRope);
            if (m_onRope.size() == 1 || particle.born >= m_ropeEnds) m_ropeBegan = particle.born;
            m_ropeEnds = std::max(m_ropeEnds, particle.end());
        }
    } else if (m_telling.deaths) {
        tellDeath(particle, stepping, particle.end(), factors.speed, space, looks);
    }
    return std::min(ends, particle.end());
}

void ParticleMotion::burst(double at, double to, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    if (!seen(m_factors) || m_refused) return;
    const double ends = at + m_longestLife * m_factors.lifetime;
    // Found only once something is due, as this is asked every frame. Until they died, the dead held places.
    std::optional<std::size_t> room;
    // Whole ones, the shares left over going on to the next emitter; the nearest number of them all together.
    double owed = 0.5;
    for (std::size_t i = 0; i < m_system->emitters.size(); ++i) {
        const ParticleEmitter& emitter = m_system->emitters[i];
        if (emitter.instantaneous == 0 || m_emissions[i].burst || !here(emitter)) continue;
        m_emissions[i].burst = true;
        m_burstEnds = std::max(m_burstEnds, ends);
        if (!room) room = most - std::min(most, std::size_t(std::ranges::count_if(m_particles, [at](const Particle& particle) { return particle.end() > at; })));
        if (to >= ends + m_telling.reach) {
            m_nextOnRope += std::min<std::size_t>(emitter.instantaneous, *room);
            continue;
        }
        owed += emitter.instantaneous * part;
        for (std::uint64_t n = 0; owed >= 1 && *room > 0 && looks > 0; ++n, --owed, --*room) giveOne(i, kAgain + n, n, at, 0, at, m_factors, space, looks);
    }
}

void ParticleMotion::giveOff(std::uint64_t each, const ParticleSpace& space, std::size_t most, double part, std::size_t& looks)
{
    const std::size_t emitters = m_system->emitters.size();
    if (!seen(m_factors) || m_refused || emitters == 0) return;
    const std::uint64_t numbers = kAsked + (m_factors.run.asked - each);
    const double wanted = std::ceil(double(std::min<std::uint64_t>(each, kMaxLiveParticles)) * double(emitters) * part);
    for (std::uint64_t n = 0; double(n) < wanted && m_particles.size() < most && looks > 0; ++n) {
        if (here(m_system->emitters[n % emitters])) giveOne(n % emitters, numbers + n / emitters, n / emitters, m_clock, 0, m_clock, m_factors, space, looks);
        else --looks;
    }
}

void ParticleMotion::emit(double from, double to, double now, double behind, const ParticleFactors& factors, const ParticleSpace& space, std::size_t most,
                          double part, std::size_t& looks)
{
    if (m_refused) return;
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

    // Those before this are dead by now, and what they set off gone.
    const double begin = now - m_longestLife * factors.lifetime - m_telling.reach;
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
    const auto lasts = [&](std::size_t emitter) { return endOf(m_system->emitters[emitter]); };
    // Whether its next period begins by then, and within its duration.
    const auto begins = [&](std::size_t emitter, double by) { return m_emissions[emitter].next() <= by && m_emissions[emitter].next() < lasts(emitter); };
    // Past the periods that begin before then, giving nothing off.
    const auto pass = [&](double until) {
        for (const std::size_t emitter : std::span(again).first(bursting)) {
            const double by = std::min(until, lasts(emitter));
            while (m_emissions[emitter].next() < by && nextStretch(emitter, by, looks)) {}
        }
    };
    pass(std::min(std::max(begin, from), to));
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
        for (std::size_t i = 0; i < m_particles.size(); ++i) {
            Particle particle = m_particles[i];
            if (Stepping its; m_flocksDie) follow(particle, its = m_stepping[i], nullptr, factors.speed, space, looks);
            ends.push_back(particle.end() - behind);
        }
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
        const double dies = giveOne(emitter, number, place, at + behind, now - at, m_clock, factors, space, looks);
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
            const double share = std::lerp(line.bounds[0], line.bounds[1], shareOf(place, line.count, line.count - 1, line.backAndForth));
            // 0 at either end and 1 in the middle.
            const double middle = std::clamp(4 * share * (1 - share), 0.0, 1.0);
            const ParticleEmitter& started = m_system->emitters[emitter];
            const auto begun = startOf(started);
            const auto start = begun ? placeAt(*begun, at) : std::nullopt;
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

ParticleMotion::Start ParticleMotion::startOn(const ParticleEmitter& emitter, std::uint64_t place, double at, Dice& dice) const
{
    Start out;
    const std::size_t point = *startOf(emitter);
    if (!m_around.empty()) out.there = pointAt(point, at);
    const std::optional<PuppetMatrix>& there = out.there;
    if (!there) return out;
    if (emitter.shape == ParticleEmitter::Shape::Path && m_lent.path != nullptr) {
        const ParticleEmitter::Along& along = emitter.along;
        const PathLine& path = *m_lent.path;
        double share = 0;
        if (along.sequential) {
            // Of a whole closed path one end is the other, and is taken once.
            const bool round = path.closed() && !along.backAndForth && std::abs(along.end - along.start) >= 1;
            share = shareOf(place, along.count, round ? along.count : along.count - 1, along.backAndForth);
        } else {
            share = std::pow(dice.even(), along.exponent);
        }
        share = std::lerp(along.start, along.end, share);
        const PathLine::Spot spot = path.at(share);
        out.position = applied(*there, spot.place, 1);
        const std::array<ParticleVec, 3> ways{spot.along, cross({0, 0, 1}, spot.along), {0, 0, 1}};
        ParticleVec way{};
        for (std::size_t i = 0; i < 3; ++i) {
            const ParticleVec one = applied(*there, ways[i], 0);
            if (const double wide = length(one); wide > 0) way = way + one * (along.directions[i] / wide);
        }
        const double speed = dice.between(emitter.speedMin, emitter.speedMax);
        if (const double wide = length(way); wide > 0) out.velocity = way * (speed / wide);
        if (m_travel != nullptr && m_travel->end != m_travel->start) {
            out.way = std::clamp((share - m_travel->start) / (m_travel->end - m_travel->start), 0.0, 1.0);
            // One that is to start again at the end does so at once.
            if (out.way == 1 && m_travel->endOn(path.closed()) == ParticleTravel::End::Repeat) out.way = 0;
        }
    }
    if (emitter.shape == ParticleEmitter::Shape::Picture && m_lent.picture != nullptr) {
        const ParticleEmitter::Within& within = emitter.within;
        const std::size_t picked = m_lent.picture->pick(dice.even());
        const ParticlePicture::Cell& cell = m_lent.picture->cell(picked);
        const ParticlePicture::Bent* const bent = m_lent.bends != nullptr ? m_lent.picture->bent(picked) : nullptr;
        const auto standsAt = [&](double seconds) {
            return bent != nullptr ? PuppetPoses::placed(m_lent.bends->at(seconds), cell.place, bent->bones, bent->weights) : exact(cell.place);
        };
        const double now = sceneAt(at);
        const ParticleVec stands = standsAt(now);
        out.position = applied(*there, stands, 1);
        for (std::size_t axis = 0; axis < 3; ++axis) out.position[axis] += dice.between(within.offMin[axis], within.offMax[axis]);
        if (within.carried) {
            // As fast as its bones took it there within a 60th of a second of the scene's, by the system's own time as the points' speed is.
            constexpr double kBefore = 1.0 / 60;
            const bool goes = bent != nullptr && fast() > 0;
            const ParticleVec bends = goes ? applied(*there, stands - standsAt(now - kBefore), 0) * (1 / (kBefore * fast())) : ParticleVec{};
            out.velocity = (speedAt(point, at, stands) + bends) * dice.between((*within.carried)[0], (*within.carried)[1]);
        }
        if (within.takesColor) {
            for (std::size_t c = 0; c < 4; ++c) out.color[c] = cell.color[c] / 255.0 * (c < 3 ? m_lent.tint[c] : 1);
        }
    }
    return out;
}

ParticleMotion::Particle ParticleMotion::made(std::size_t emitter, std::uint64_t number, double at, const ParticleFactors& factors,
                                              const ParticleSpace& space, std::uint64_t place) const
{
    const ParticleEmitter& from = m_system->emitters[emitter];
    Particle out;
    out.born = at;
    out.seed = mixed(m_giving ^ mixed(number * kMaxParticleModules + emitter));
    Dice dice(out.seed);

    ParticleVec position{};
    ParticleVec velocity{};
    std::optional<PuppetMatrix> point;
    std::array<double, 4> painted{1, 1, 1, 1};
    if (from.borrows()) {
        const Start start = startOn(from, place, at, dice);
        position = start.position;
        velocity = start.velocity;
        painted = start.color;
        out.way = kept(start.way);
        // It has turned those already; what else gives a speed is turned with the layer they start on, as with a point.
        point = start.there;
    } else {
        ParticleVec origin = from.origin;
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
        const double speed = dice.between(from.speedMin, from.speedMax);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (from.sign[axis] != 0) {
                position[axis] = std::abs(position[axis]) * from.sign[axis];
                way[axis] = std::abs(way[axis]) * from.sign[axis];
            }
            position[axis] = origin[axis] + position[axis] * from.directions[axis];
            velocity[axis] = way[axis] * from.directions[axis] * speed;
        }
        // Pressed unevenly it goes another way, but no slower than along the axis it spreads along the most.
        const ParticleVec& spread = from.directions;
        const double most = std::max({std::abs(spread[0]), std::abs(spread[1]), std::abs(spread[2])});
        if (std::ranges::any_of(spread, [most](double axis) { return axis != 0 && std::abs(axis) != most; })) {
            const double pressed = std::hypot(way[0] * spread[0], way[1] * spread[1], way[2] * spread[2]);
            for (std::size_t axis = 0; axis < 3; ++axis) velocity[axis] = pressed > 0 ? way[axis] * spread[axis] / pressed * most * speed : 0;
        }
        // A point that is turned turns what starts from it, whatever gives it its speed.
        if (point && *point == translationMatrix((*point)[12], (*point)[13], (*point)[14])) point.reset();
        if (point) {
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
    const ParticleVec tint = factors.color.value_or(ParticleVec{1, 1, 1});
    // What of the layer's factors came into its colour and its size with what it inherits, besides its system's own, which they are multiplied by at the end.
    ParticleVec tinted{1, 1, 1};
    double sized = 1, faded = 1;
    for (const ParticleInitializer& given : m_system->initializers) {
        const auto one = [&](double min, double max) {
            const double r = dice.even();
            return min + (max - min) * (given.exponent == 1 ? r : std::pow(r, given.exponent));
        };
        const auto each = [&] { return ParticleVec{one(given.min[0], given.max[0]), one(given.min[1], given.max[1]), one(given.min[2], given.max[2])}; };
        switch (given.kind) {
        case ParticleInitializer::Kind::Lifetime: life = one(given.min[0], given.max[0]); break;
        case ParticleInitializer::Kind::Size:
            size = one(given.min[0], given.max[0]);
            sized = 1;
            break;
        case ParticleInitializer::Kind::Alpha: alpha = one(given.min[0], given.max[0]); break;
        case ParticleInitializer::Kind::Color: {
            if (!std::holds_alternative<std::monostate>(given.coloring)) {
                color = coloredBy(given.coloring, dice) * 255;
            } else {
                // INFERRED: a colour on the line between the two.
                const double along = one(0, 1);
                for (std::size_t c = 0; c < 3; ++c) color[c] = std::lerp(given.min[c], given.max[c], along);
            }
            // The layer's in its place, by which it is multiplied besides; INFERRED but for a colour between two.
            if (factors.color) color = tint * 255;
            tinted = {1, 1, 1};
            break;
        }
        case ParticleInitializer::Kind::Velocity: {
            ParticleVec more = each();
            if (point) more = turned(*point, more);
            for (std::size_t axis = 0; axis < 3; ++axis) (given.own ? own : velocity)[axis] += more[axis];
            break;
        }
        case ParticleInitializer::Kind::Placing: put(given, emitter, place, at, dice, position, given.own ? own : velocity, smaller); break;
        case ParticleInitializer::Kind::Rotation: rotation = each(); break;
        case ParticleInitializer::Kind::AngularVelocity: turning = each(); break;
        case ParticleInitializer::Kind::Inherit: {
            if (space.heritage == nullptr) break;
            const ParticleInherit& taken = given.inherit;
            const ParticleGiven of = space.heritage->at(at);
            const auto take = [&taken](ParticleVec& value, const ParticleVec& from) {
                for (std::size_t axis = 0; axis < 3; ++axis) value[axis] = taken.of(value[axis], from[axis]);
            };
            const auto layers = [](bool ignored) { return ignored ? std::nullopt : std::optional(1.0); };
            switch (taken.what) {
            case ParticleInherit::What::Color:
                for (std::size_t c = 0; c < 3; ++c) {
                    inherit(color[c], tinted[c], of.color[c], of.tintedBy[c], taken, layers(m_system->ignored.color), 1, taken.by == ParticleInherit::By::Multiply ? 1 : 255);
                }
                break;
            case ParticleInherit::What::Opacity: inherit(alpha, faded, of.alpha, of.fadedBy, taken, layers(false)); break;
            case ParticleInherit::What::Size: inherit(size, sized, of.size, of.sizedBy, taken, layers(m_system->ignored.size)); break;
            case ParticleInherit::What::Rotation: take(rotation, of.rotation); break;
            case ParticleInherit::What::AngularVelocity: take(turning, of.turning); break;
            case ParticleInherit::What::Velocity:
                take(own, of.velocity);
                if (taken.by == ParticleInherit::By::Set) velocity = {};
                if (taken.by == ParticleInherit::By::Multiply) take(velocity, of.velocity);
                break;
            }
            break;
        }
        case ParticleInitializer::Kind::Remap: {
            ParticleGiven now{position, velocity, rotation, turning, color * (1 / 255.0), alpha, size, tinted, faded, sized};
            remapFirst(given.remap, now, own, life, at, factors.speed, dice.bits());
            position = now.position;
            velocity = now.velocity;
            rotation = now.rotation;
            turning = now.turning;
            color = now.color * 255;
            alpha = now.alpha;
            size = now.size;
            tinted = now.tintedBy;
            sized = now.sizedBy;
            break;
        }
        }
    }
    alpha *= painted[3];
    for (double& axis : velocity) axis *= factors.speed;
    if (own != ParticleVec{}) velocity = velocity + own;
    if (m_system->worldSpace) {
        position = applied(space.toScene, position, 1);
        velocity = applied(space.toScene, velocity, 0);
    }
    // As ParticleSystem::longestLife() counts on.
    if (m_remaps) life = std::min(life, m_longestLife);
    out.life = out.lasts = kept(life * factors.lifetime);
    out.size = kept(size * factors.size * smaller);
    out.alpha = kept(alpha * factors.alpha);
    out.sizedBy = kept(sized * factors.size);
    out.fadedBy = kept(factors.alpha);
    out.position = kept(position);
    out.velocity = kept(velocity);
    out.rotation = kept(rotation);
    out.turning = kept(turning);
    for (std::size_t c = 0; c < 3; ++c) {
        out.color[c] = kept(color[c] / 255 * tint[c] * painted[c]);
        out.tintedBy[c] = kept(tinted[c] * tint[c]);
    }
    return out;
}

std::optional<ParticleVec> ParticleMotion::remapped(const ParticleRemap& remap, const ParticleGiven& now, double part, double time, std::uint64_t seed) const
{
    using enum ParticleRemap::Input;
    std::array<std::optional<ParticleVec>, 2> points;
    if (remap.readsPoint()) {
        points[0] = placeAt(remap.from[0], time);
        if (remap.input == Between) points[1] = placeAt(remap.from[1], time);
        if (!points[0] || (remap.input == Between && !points[1])) return std::nullopt;
    }
    double one = 0;
    const ParticleVec* three = nullptr;
    switch (remap.input) {
    case Life: one = part; break;
    case Day:
        one = m_scene.earlier(inScene(m_clock - time)).day;
        one -= std::floor(one);
        break;
    // INFERRED: 0 for what is given off before the scene starts.
    case Runtime: one = std::max(m_scene.earlier(inScene(m_clock - time)).runtime, 0.0); break;
    case SystemTime: one = time - m_behind.value_or(0); break;
    case Speed: one = length(now.velocity); break;
    case Size: one = now.size; break;
    case Opacity: one = now.alpha; break;
    case Color: three = &now.color; break;
    case Position: three = &now.position; break;
    case Velocity: three = &now.velocity; break;
    case Rotation: three = &now.rotation; break;
    case AngularVelocity: three = &now.turning; break;
    case Point: three = &*points[0]; break;
    case Distance: one = length(now.position - *points[0]); break;
    case Between: one = length(*points[1] - *points[0]); break;
    }
    const auto through = [&](double value) {
        const double wide = remap.inputMax - remap.inputMin;
        double at = wide != 0 ? (value - remap.inputMin) / wide : double(value >= remap.inputMax);
        if (remap.clamps) at = std::clamp(at, 0.0, 1.0);
        return waved(remap, at, m_seed, seed);
    };
    ParticleVec at;
    using Output = ParticleRemap::Output;
    const bool single = remap.output == Output::Size || remap.output == Output::Opacity || remap.output == Output::Speed || remap.output == Output::Distance ||
                        remap.output == Output::Lifetime;
    if (three != nullptr && remap.taken == ParticleRemap::Part::All && !single) {
        for (std::size_t i = 0; i < 3; ++i) at[i] = through((*three)[i]);
    } else {
        if (three != nullptr) {
            const auto [x, y, z] = *three;
            switch (remap.taken) {
            case ParticleRemap::Part::X: one = x; break;
            case ParticleRemap::Part::Y: one = y; break;
            case ParticleRemap::Part::Z: one = z; break;
            case ParticleRemap::Part::Sum: one = x + y + z; break;
            case ParticleRemap::Part::Most: one = std::max({x, y, z}); break;
            case ParticleRemap::Part::Least: one = std::min({x, y, z}); break;
            case ParticleRemap::Part::All:
            case ParticleRemap::Part::Average: one = (x + y + z) / 3; break;
            }
        }
        at.fill(through(one));
    }
    ParticleVec out;
    for (std::size_t i = 0; i < 3; ++i) {
        out[i] = bounded(remap.outputMin[i] + (remap.outputMax[i] - remap.outputMin[i]) * at[i]);
        if (remap.limits) out[i] = std::clamp(out[i], 0.0, 1.0);
    }
    return out;
}

void ParticleMotion::remapFirst(const ParticleRemap& remap, ParticleGiven& now, ParticleVec& own, double& life, double at, double speed, std::uint64_t seed) const
{
    ParticleGiven seen = now;
    seen.velocity = now.velocity * speed + own;
    const std::optional<ParticleVec> value = remapped(remap, seen, 0, at, seed);
    if (!value) return;
    const auto each = [&](ParticleVec& out) {
        for (std::size_t i = 0; i < 3; ++i) {
            if (remap.gives(i)) out[i] = remap.of(out[i], (*value)[i]);
        }
    };
    const double one = (*value)[0];
    switch (remap.output) {
    case ParticleRemap::Output::Size: takeIn(now.size, now.sizedBy, one, 1, remap, 1); break;
    case ParticleRemap::Output::Opacity: takeIn(now.alpha, now.fadedBy, one, 1, remap, 1); break;
    case ParticleRemap::Output::Lifetime: life = std::clamp(remap.of(life, one), 0.0, kLongestParticleLife); break;
    case ParticleRemap::Output::Color:
        for (std::size_t c = 0; c < 3; ++c) {
            if (remap.gives(c)) takeIn(now.color[c], now.tintedBy[c], (*value)[c], 1, remap, 1);
        }
        break;
    case ParticleRemap::Output::Position: each(now.position); break;
    case ParticleRemap::Output::Rotation: each(now.rotation); break;
    case ParticleRemap::Output::AngularVelocity: each(now.turning); break;
    case ParticleRemap::Output::Velocity:
        for (std::size_t i = 0; i < 3; ++i) {
            if (!remap.gives(i)) continue;
            if (remap.by == ParticleRemap::By::Set) own[i] = 0;
            if (remap.by == ParticleRemap::By::Multiply) own[i] *= (*value)[i];
        }
        each(now.velocity);
        break;
    case ParticleRemap::Output::Speed: {
        // One that stands has no way to go.
        const double fast = length(now.velocity + own);
        const double by = fast > 0 ? remap.of(fast, one) / fast : 1;
        now.velocity = now.velocity * by;
        own = own * by;
        break;
    }
    case ParticleRemap::Output::Distance:
        if (const auto point = placeAt(remap.to, at)) {
            const ParticleVec off = now.position - *point;
            if (const double far = length(off); far > 0) now.position = *point + off * (remap.of(far, one) / far);
        }
        break;
    }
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
    const double part = particle.part(age);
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
    ParticleGiven now;
    return lookOf(m_particles[i], m_stepped ? &m_stepping[i] : nullptr, m_clock, space, brightness, now);
}

ParticleMotion::Going ParticleMotion::seenAt(const Particle& particle, const Stepping* stepping, double clock, const ParticleSpace& space) const
{
    Going out{exact(particle.position), exact(particle.velocity), exact(particle.rotation), exact(particle.turning)};
    if (stepping != nullptr && stepping->to > stepping->from) {
        const Stepping& was = *stepping;
        const double along = std::clamp((clock - was.from) / (was.to - was.from), 0.0, 1.0);
        out.position = mix(exact(was.wasPosition), out.position, along);
        out.velocity = mix(exact(was.wasVelocity), out.velocity, along);
        out.rotation = mix(exact(was.wasRotation), out.rotation, along);
    }
    if (m_system->worldSpace && space.toLayer) {
        out.position = applied(*space.toLayer, out.position, 1);
        out.velocity = applied(*space.toLayer, out.velocity, 0);
    }
    if (m_swings) out.position = swung(particle, out.position, out.velocity, clock - particle.born);
    return out;
}

ParticleLook ParticleMotion::lookOf(const Particle& particle, const Stepping* stepping, double clock, const ParticleSpace& space, double brightness,
                                    ParticleGiven& now) const
{
    const auto [position, velocity, rotation, turning, jumped] = seenAt(particle, stepping, clock, space);
    now = {position, velocity, rotation, turning, exact(particle.color), particle.alpha, particle.size};
    dress(now, particle, clock, space, m_system->operators.size());

    ParticleLook out;
    out.position = kept(now.position);
    out.velocity = kept(now.velocity);
    out.rotation = kept(now.rotation);
    out.width = kept(std::max(now.size, 0.0) / 2);
    for (std::size_t c = 0; c < 3; ++c) out.color[c] = kept(std::max(now.color[c], 0.0) * factor(brightness));
    out.color[3] = kept(std::max(now.alpha, 0.0));
    if (m_system->sheet == ParticleSystem::Sheet::RandomFrame) {
        out.sheet = float((double(mixed(particle.seed + 1) % m_sheetFrames) + 0.5) / m_sheetFrames);
    } else {
        // The shader takes the fraction, which at the very end of the last run would be its first frame again.
        const double part = particle.part(clock - particle.born), played = part * m_system->sequenceMultiplier;
        out.sheet = float(std::min(played - std::floor(played), 1 - 1e-6));
        if (part >= 1) out.sheet = 1 - 1e-6f;
    }
    return out;
}

void ParticleMotion::dress(ParticleGiven& now, const Particle& particle, double clock, const ParticleSpace& space, std::size_t operators) const
{
    const double age = clock - particle.born;
    const double part = particle.part(age);
    double &alpha = now.alpha, &size = now.size;
    ParticleVec &color = now.color, &rotation = now.rotation;
    now.tintedBy = exact(particle.tintedBy);
    now.fadedBy = particle.fadedBy;
    now.sizedBy = particle.sizedBy;
    const ParticleSystem::Ignored& ignored = m_system->ignored;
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
        [&](const ParticleInherit& taken) {
            if (space.heritage == nullptr) return;
            const ParticleGiven& of = space.heritage->now;
            const double works = taken.term.at(part);
            const auto own = [](bool ignored, double factor) { return ignored ? std::nullopt : std::optional(factor); };
            switch (taken.what) {
            case ParticleInherit::What::Opacity: inherit(alpha, now.fadedBy, of.alpha, of.fadedBy, taken, own(false, particle.fadedBy), works); break;
            case ParticleInherit::What::Size: inherit(size, now.sizedBy, of.size, of.sizedBy, taken, own(ignored.size, particle.sizedBy), works); break;
            case ParticleInherit::What::Color:
                for (std::size_t c = 0; c < 3; ++c) inherit(color[c], now.tintedBy[c], of.color[c], of.tintedBy[c], taken, own(ignored.color, particle.tintedBy[c]), works);
                break;
            case ParticleInherit::What::Rotation:
                for (std::size_t axis = 0; axis < 3; ++axis) rotation[axis] = std::lerp(rotation[axis], taken.of(rotation[axis], of.rotation[axis]), works);
                break;
            // Of its motion (step()).
            case ParticleInherit::What::Velocity:
            case ParticleInherit::What::AngularVelocity: break;
            }
        },
        [&](const ParticleRemap& remap) {
            if (remap.carries()) return;
            const bool away = m_system->worldSpace && m_toLayer;
            ParticleGiven seen;
            if (away) {
                seen = now;
                seen.position = applied(*m_toLayer, applied(space.toScene, now.position, 1), 1);
                seen.velocity = applied(*m_toLayer, applied(space.toScene, now.velocity, 0), 0);
            }
            const std::optional<ParticleVec> value = remapped(remap, away ? seen : now, part, clock, particle.seed ^ mixed(which));
            if (!value) return;
            const double works = remap.term.at(part);
            // What it is given in place of its own is as the layer had it as it was emitted all the same.
            const auto give = [&](double& own, double& in, double value, double factor) {
                const double its = remap.by != ParticleRemap::By::Multiply && !remap.term.ownSpeed ? factor : 1;
                takeIn(own, in, value * its, its, remap, works);
            };
            if (remap.output == ParticleRemap::Output::Size) give(size, now.sizedBy, (*value)[0], ignored.size ? 1 : particle.sizedBy);
            if (remap.output == ParticleRemap::Output::Opacity) give(alpha, now.fadedBy, (*value)[0], particle.fadedBy);
            if (remap.output == ParticleRemap::Output::Color) {
                for (std::size_t c = 0; c < 3; ++c) {
                    if (remap.gives(c)) give(color[c], now.tintedBy[c], (*value)[c], ignored.color ? 1 : particle.tintedBy[c]);
                }
            }
        },
        [](const auto&) {}};
    for (const ParticleOperator& each : std::span(m_system->operators).first(operators)) {
        ++which;
        std::visit(run, each);
    }
}

} // namespace wallpaperx::we
