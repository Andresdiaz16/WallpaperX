// SPDX-License-Identifier: GPL-3.0-or-later

// The part of ParticleMotion that follows a system step by step, where a force depends on where a particle is: the points it goes by,
// the sound it hears, and one step. particle_motion.h says what for.

#include "particle_math.h"
#include "particle_motion.h"

#include <cmath>
#include <limits>
#include <numbers>
#include <span>
#include <tuple>
#include <utility>

namespace wallpaperx::we {

namespace {

// Those a particle takes to be brought up to date after a gap, or where it was born long before the system is first seen, are longer
// where there would be more than this many: it is then as settled, and not to the pixel where it would have been.
constexpr std::int64_t kMostSteps = 128;
static_assert(PuppetPoses::kMoments > kMostSteps, "the steps one particle takes at a time share no place among a puppet's moments: a prime past them");
// INFERRED: in the layer's units, how far apart the ends of a path may lie and still be one place to the eye.
constexpr double kMeet = 1;
// Slower than this, in units a second, a particle is at rest (INFERRED, as are the documentation's other "only while moving").
constexpr double kAtRest = 0.01;
// Of a gentle pull, how near the point it gives way, in units (INFERRED: "very close").
constexpr double kNear = 16;
// Of the speed a second that a pull, a vortex or a turbulence is written with, what Wallpaper Engine's preview clips show it give. Not of
// gravity's. All of them step 1/20 s; that it is the same at other frame rates is INFERRED.
constexpr double kForce = 0.616;

// From one value up to `inner` to another from `outer` on.
double between(double distance, double inner, double outer, double from, double to)
{
    if (distance <= inner) return from;
    return distance >= outer ? to : std::lerp(from, to, eased((distance - inner) / (outer - inner)));
}

// As often a particle may come to a wall in one step. After that only rectangles, which could lose it, are looked at, for as often again; then it stays.
constexpr int kMostHits = 4;

// Nearer than this, in units, a particle is in the very middle of what it is held about, and in no direction from it.
constexpr double kMiddle = 1e-9;

// Which way one held at a distance leaves the middle by: on as it moves, or one of its own if it rests.
ParticleVec outward(const ParticleVec& speed, std::uint64_t seed)
{
    if (const double fast = length(speed); fast > kMiddle) return speed * (1 / fast);
    const double angle = 2 * std::numbers::pi * Dice(~seed).even();
    return {std::cos(angle), std::sin(angle), 0};
}

// On from `was`, as far from a middle that went from `before` to `now` as `distance` says, or for one with an `axis` that far from it: the
// way it went becomes a way round, and of its speed what led away or nearer goes. `held` of 0 leaves it be. `slowing`: of its speed round,
// what it loses for the square of the angle it went.
void hold(ParticleVec& place, ParticleVec& speed, const ParticleVec& was, const ParticleVec& before, const ParticleVec& now, double distance,
          std::uint64_t seed, const ParticleVec* axis, double held, double slowing = 0)
{
    if (!(held > 0)) return;
    const auto across = [axis](const ParticleVec& v) { return axis != nullptr ? v - *axis * dot(v, *axis) : v; };
    const ParticleVec from = across(was - before);
    const double far = length(from);
    const ParticleVec out = far > kMiddle ? from * (1 / far) : outward(speed, seed);
    const ParticleVec went = far > kMiddle ? across(place - was) : ParticleVec{};
    const ParticleVec round = went - out * dot(went, out);
    const ParticleVec sped = across(speed);
    const ParticleVec spedRound = sped - out * dot(sped, out);
    const double way = length(round);
    const ParticleVec ahead = way > 0 ? round * (1 / way) : ParticleVec{};
    const double angle = way > 0 ? way / far : 0;
    const ParticleVec outNow = out * std::cos(angle) + ahead * std::sin(angle);
    const ParticleVec aheadNow = ahead * std::cos(angle) - out * std::sin(angle);
    const double along = dot(spedRound, ahead);
    const double left = along / (1 + slowing * angle * angle);
    ParticleVec placed = now + outNow * distance;
    ParticleVec going = aheadNow * left + (spedRound - ahead * along);
    if (axis != nullptr) {
        placed = placed + *axis * dot(place - now, *axis);
        going = going + *axis * dot(speed, *axis);
    }
    place = mix(place, placed, held);
    speed = mix(speed, going, held);
}

} // namespace

ParticlePoints particlePoints(const ParticleSystem& system, const ParticleFactors& factors, const ParticleSpace& space,
                              const std::optional<ParticleVec>& pointer, const ParticlePoints* parent, const PuppetMatrix& fromParent,
                              const ParticlePointsUsed* used)
{
    using enum ParticlePointRule::Of;
    ParticlePoints out;
    std::optional<PuppetMatrix> under;
    if (pointer) under = translationMatrix((*pointer)[0], (*pointer)[1], (*pointer)[2]);
    if (used == nullptr || (*used)[kControlPoints]) out[kControlPoints] = under;
    for (std::size_t i = 0; i < kControlPoints; ++i) {
        if (used != nullptr && !(*used)[i]) continue;
        const ParticlePointRule& rule = system.pointRules[i];
        const bool layers = rule.of == System || rule.of == Scene;
        const PuppetMatrix own = poseMatrix({.position = layers ? factors.points[i].value_or(system.controlPoints[i]) : system.controlPoints[i],
                                             .angles = layers ? factors.angles[i].value_or(rule.angles) : rule.angles});
        switch (rule.of) {
        case System: out[i] = own; break;
        case Scene:
            if (space.toLayer) out[i] = product(*space.toLayer, own);
            break;
        case Pointer:
            if (under) out[i] = product(*under, own);
            break;
        case Parent:
        case ParentRaw:
            // Only a child has a parent to go by.
            if (parent == nullptr) out[i] = own;
            else if ((*parent)[rule.parent]) out[i] = rule.of == Parent ? product(fromParent, *(*parent)[rule.parent]) : (*parent)[rule.parent];
            break;
        }
    }
    return out;
}

void ParticleMotion::lookAround(const ParticleFactors& factors, const ParticleSpace& space, double from, bool fresh)
{
    const auto given = [&](std::size_t i) { return m_points[i] && (factors.points[i] || factors.angles[i]); };
    bool put = false;
    for (std::size_t i = 0; i < kControlPoints && !put; ++i) put = given(i);
    if (!m_byPoints && !m_hears && m_around.empty() && !put) return;
    const bool first = m_around.empty();
    if (first) m_around.emplace_back();
    Around& around = m_around.front();
    if (m_hears) {
        const ParticleSound sound = space.sound != nullptr ? *space.sound : ParticleSound{};
        around.heard = first || fresh ? sound : around.sound;
        around.sound = sound;
    }

    // Where a step ends the points are found as they were at its beginning, the last of these times to have passed.
    const double lag = m_stepped ? 1 / kSteps : 0;
    const double known = m_stepped ? std::floor(m_clock * kSteps) / kSteps : m_clock;
    const bool on = !m_stepped || known + lag > around.times[2];
    const auto goOn = [&] {
        if (on) around.times = {around.times[2] - lag, around.times[2], known + lag};
    };
    // What most of many copies come to: nothing they go by went anywhere.
    const bool own = m_ownPoints && !put && space.points == nullptr;
    if (own && around.settled && !fresh && space.toLayer && around.toScene == space.toScene) {
        around.stayed = m_points;
        goOn();
        return;
    }

    // One nothing goes by is as if it were not there: the copies of a child each come by here.
    ParticlePoints now;
    if (space.points == nullptr) {
        now = particlePoints(*m_system, factors, space, std::nullopt, nullptr, {}, &m_points);
    } else {
        for (std::size_t i = 0; i < now.size(); ++i) {
            if (m_points[i]) now[i] = (*space.points)[i];
        }
    }
    if (m_points[kLayerItself]) now[kLayerItself] = translationMatrix(0, 0, 0);
    // Particles that stay in the scene as the layer moves find there the way the points went too. From a layer squashed flat there is no
    // way back, and each point begins anew.
    const bool lost = m_system->worldSpace && (!around.toScene || !space.toLayer);
    if (m_system->worldSpace && !lost && *around.toScene != space.toScene) {
        const PuppetMatrix back = product(*space.toLayer, *around.toScene);
        for (ParticlePoints* points : {&around.given, &around.way[0], &around.way[1], &around.way[2]}) {
            for (auto& point : *points) {
                if (point) point = product(back, *point);
            }
        }
    }
    around.toScene = space.toLayer ? std::optional(space.toScene) : std::nullopt;

    const double by = m_clock > from ? std::clamp((known - from) / (m_clock - from), 0.0, 1.0) : 1;
    for (std::size_t i = 0; i < now.size(); ++i) {
        if (!m_points[i]) continue;
        const std::optional<PuppetMatrix>& before = around.given[i];
        auto& way = around.way;
        around.stayed[i] = now[i] && (first || fresh || before);
        if (first || fresh || lost || !now[i] || !before) {
            for (ParticlePoints& at : way) at[i] = now[i];
        } else if (on) {
            way[0][i] = pointAt(i, around.times[2] - lag);
            way[1][i] = way[2][i];
            way[2][i] = between(*before, *now[i], by);
        }
        around.moves[i] = way[0][i] != way[1][i] || way[1][i] != way[2][i];
    }
    if (first || fresh || lost) around.times.fill(known + lag);
    else goOn();
    around.given = now;
    around.settled = own && around.way[0] == now && around.way[1] == now && around.way[2] == now;
}

ParticleMotion::Along ParticleMotion::along(double time) const
{
    const std::array<double, 3>& times = m_around.front().times;
    const std::size_t after = time < times[1] && times[0] < times[1] ? 0 : 1;
    const double wide = times[after + 1] - times[after];
    return {after, wide > 0 ? std::clamp((time - times[after]) / wide, 0.0, 1.0) : 1};
}

std::optional<PuppetMatrix> ParticleMotion::pointAt(std::size_t point, double time) const
{
    const Around& around = m_around.front();
    if (!around.moves[point]) return around.way[2][point];
    const auto [after, by] = along(time);
    return between(*around.way[after][point], *around.way[after + 1][point], by);
}

std::optional<ParticleVec> ParticleMotion::placeAt(std::size_t point, double time) const
{
    const Around& around = m_around.front();
    if (!around.way[2][point]) return std::nullopt;
    if (!around.moves[point]) return placeOf(*around.way[2][point]);
    const auto [after, by] = along(time);
    const PuppetMatrix &a = *around.way[after][point], &b = *around.way[after + 1][point];
    return ParticleVec{std::lerp(a[12], b[12], by), std::lerp(a[13], b[13], by), std::lerp(a[14], b[14], by)};
}

ParticleVec ParticleMotion::speedAt(std::size_t point, double time, const ParticleVec& off) const
{
    const Around& around = m_around.front();
    const std::size_t after = along(time).after;
    const double wide = around.times[after + 1] - around.times[after];
    if (!around.moves[point] || !(wide > 0)) return {};
    return (applied(*around.way[after + 1][point], off, 1) - applied(*around.way[after][point], off, 1)) * (1 / wide);
}

double ParticleMotion::loud(const ParticleHearing& hearing, ParticleSound Around::* which) const
{
    if (m_around.empty()) return 0;
    const ParticleSound& sound = m_around.front().*which;
    double sum = 0;
    for (std::size_t band = hearing.from; band <= hearing.to; ++band) {
        const double left = sound.left[band], right = sound.right[band];
        sum += hearing.side == ParticleHearing::Side::Left ? left : hearing.side == ParticleHearing::Side::Right ? right : (left + right) / 2;
    }
    const double level = sum / double(hearing.to - hearing.from + 1);
    const double wide = hearing.bounds[1] - hearing.bounds[0];
    const double share = wide > 0 ? eased((level - hearing.bounds[0]) / wide) : double(level >= hearing.bounds[0]);
    // A power of 0 would make silence loud.
    return share > 0 ? std::pow(share, hearing.exponent) : 0;
}

void ParticleMotion::makeRoom(double most, std::size_t looks)
{
    m_unpaid = 0;
    // Half of what is left, so that what comes after still gives something off.
    const double each = double(looks / 2) * double(kForcesALook) / std::max(most, 1.0);
    m_allowed = std::int64_t(each / double(m_forces));
    // Going without is for what one pass comes to alone.
    const double again = m_steps > 0 ? m_again / m_steps : 0;
    if (m_allowed > 1 && again > 0) m_allowed = std::max<std::int64_t>(std::int64_t(each / (double(m_forces) + again)), 1);
    m_steps /= 2;
    m_again /= 2;
    if (!m_hears) return;
    m_loud.clear();
    const auto level = [this](const auto& part) {
        if constexpr (requires { part.hears; }) return part.hears ? loud(*part.hears, &Around::heard) : 1.0;
        else return 1.0;
    };
    for (const ParticleOperator& each : m_system->operators) m_loud.push_back(std::visit(level, each));
}

ParticleMotion::Going ParticleMotion::goingOf(const Particle& particle, const ParticleSpace& space) const
{
    Going out{exact(particle.position), exact(particle.velocity), exact(particle.rotation), exact(particle.turning), {}};
    if (m_system->worldSpace) {
        out.position = applied(*space.toLayer, out.position, 1);
        out.velocity = applied(*space.toLayer, out.velocity, 0);
    }
    return out;
}

namespace {

// How many of `due` steps are taken as one, where only so many may be.
std::int64_t strideOf(std::int64_t due, std::int64_t early)
{
    const auto shared = [](std::int64_t steps, std::int64_t among) { return (steps + among - 1) / among; };
    return early == 0 ? due : std::max(shared(due, kMostSteps), shared(due - 1, early));
}

} // namespace

void ParticleMotion::followAll(double speed, const ParticleSpace& space, std::size_t& looks)
{
    const std::int64_t last = std::int64_t(std::floor(m_clock * kSteps)) + 1;
    std::int64_t next = last + 1;
    for (std::size_t i = 0; i < m_particles.size(); ++i) {
        const bool born = m_stepping[i].to == m_particles[i].born;
        if (m_particles[i].end() > m_stepping[i].to) next = std::min(next, born ? std::int64_t(std::floor(m_particles[i].born * kSteps)) + 1 : m_stepping[i].next);
    }
    // As follow() takes them.
    const std::int64_t due = last - next + 1, early = std::max<std::int64_t>(m_allowed - 1, 0), stride = strideOf(due, early);
    std::vector<ParticleFlock::Member> members;
    while (space.toLayer && next <= last) {
        const double from = double(next - 1) / kSteps;
        members.clear();
        for (std::size_t i = 0; m_allowed > 0 && i < m_particles.size(); ++i) {
            // One born just as the step begins is told of before or after it, by the frame rate: it counts from the next.
            if (m_particles[i].born > from - 1e-9 || !(m_particles[i].end() > from)) continue;
            Particle then = m_particles[i];
            // Already a step on, as for one that is only just given off.
            if (m_stepping[i].next > next && m_stepping[i].to > from) {
                then.position = m_stepping[i].wasPosition;
                then.velocity = m_stepping[i].wasVelocity;
            }
            const Going at = goingOf(then, space);
            members.push_back({at.position, at.velocity, then.seed});
        }
        auto flock = m_flocks.begin();
        for (const ParticleOperator& each : m_system->operators) {
            if (const auto* flocking = std::get_if<ParticleFlocking>(&each)) flock++->gather(members, flocking->reach);
        }
        const std::int64_t to = early == 0 ? last : next + std::max<std::int64_t>(std::min(stride, last - next), 1) - 1;
        for (std::size_t i = 0; i < m_particles.size(); ++i) follow(m_particles[i], m_stepping[i], pastOf(i), speed, space, looks, to);
        next = to + 1;
    }
    for (ParticleFlock& each : m_flocks) each.clear();
    for (std::size_t i = 0; m_telling.deaths && i < m_particles.size(); ++i) {
        if (!(m_particles[i].end() > m_clock)) tellDeath(m_particles[i], m_stepping[i], m_clock, speed, space, looks);
    }
}

void ParticleMotion::follow(Particle& particle, Stepping& stepping, Place* past, double speed, const ParticleSpace& space, std::size_t& looks,
                            std::optional<std::int64_t> flocks)
{
    const std::int64_t last = flocks.value_or(std::int64_t(std::floor(m_clock * kSteps)) + 1);
    if (stepping.to == particle.born) stepping.next = std::int64_t(std::floor(particle.born * kSteps)) + 1;
    // Squashed flat, its layer shows nothing, and there is no way back from the scene. One that dies on the step it is held at takes none after it.
    if (stepping.next > last || !(particle.end() > stepping.to) || !space.toLayer) return;
    Going now = goingOf(particle, space);
    Going before = now;
    // The last one is of the usual length, so what is shown between its ends does not cut a corner; not where only one is allowed.
    const std::int64_t due = last - stepping.next + 1;
    const std::int64_t early = flocks ? 0 : m_allowed == 0 ? 1 : m_allowed - 1;
    const std::int64_t stride = strideOf(due, early);
    while (stepping.next <= last && particle.end() > stepping.to) {
        const std::int64_t taken = early == 0 ? due : std::max<std::int64_t>(std::min(stride, last - stepping.next), 1);
        const double to = double(stepping.next + taken - 1) / kSteps;
        if (to > stepping.to) {
            const bool put = stepping.to == particle.born && fasten(now, particle, speed, space);
            const auto keep = [&](std::int64_t time, double when, const ParticleVec& place, const ParticleVec& moving) {
                const bool away = m_system->worldSpace;
                remember(past, time, particle, away ? applied(space.toScene, place, 1) : place, away ? applied(space.toScene, moving, 0) : moving, when, space, stepping.lap);
            };
            if (put && past != nullptr) keep(std::int64_t(std::floor(particle.born / m_every)), particle.born, now.position, now.velocity);
            before = now;
            stepping.from = stepping.to;
            stepping.to = step(now, particle, stepping.from, to, speed, space);
            // Between its last place and where it is now it was nowhere.
            if (now.jumped) {
                before.position = *now.jumped;
                ++stepping.lap;
            }
            // Each step may multiply them, by a drag that drives on.
            now = {bounded(now.position), bounded(now.velocity), bounded(now.rotation), bounded(now.turning), {}};
            if (m_allowed > 0) {
                m_unpaid += m_forces;
                ++m_steps;
            }
            if (past != nullptr) {
                eachKept(stepping.from, stepping.to, [&](std::int64_t time, double when) {
                    const double along = (when - stepping.from) / (stepping.to - stepping.from);
                    keep(time, when, mix(before.position, now.position, along), mix(before.velocity, now.velocity, along));
                });
            }
        }
        stepping.next += taken;
    }
    looks -= std::min(looks, m_unpaid / kForcesALook);
    m_unpaid %= kForcesALook;
    if (m_system->worldSpace) {
        for (Going* each : {&before, &now}) {
            each->position = applied(space.toScene, each->position, 1);
            each->velocity = applied(space.toScene, each->velocity, 0);
        }
    }
    stepping.wasPosition = kept(before.position);
    stepping.wasVelocity = kept(before.velocity);
    stepping.wasRotation = kept(before.rotation);
    particle.position = kept(now.position);
    particle.velocity = kept(now.velocity);
    particle.rotation = kept(now.rotation);
    particle.turning = kept(now.turning);
}

// A particle held at a distance is born there, and one whose place or speed is given it by a remap with that.
bool ParticleMotion::fasten(Going& at, const Particle& particle, double speed, const ParticleSpace& space) const
{
    bool put = false;
    std::size_t which = 0;
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        if (const auto* remap = std::get_if<ParticleRemap>(&each); remap != nullptr && remap->by == ParticleRemap::By::Set) {
            carry(at, *remap, particle, particle.born, 1, speed, space, which);
            put = true;
        }
        if (const auto* along = std::get_if<ParticleTravel>(&each); along != nullptr && !along->loosely && m_lent.path != nullptr && along->own.term.at(0) >= 1) {
            if (const auto there = pointAt(pointOf(ParticleLoan::Path), particle.born)) {
                at.position = applied(*there, m_lent.path->at(std::lerp(along->start, along->end, double(particle.way))).place, 1);
                put = true;
            }
        }
        const auto* tether = std::get_if<ParticleTether>(&each);
        if (tether == nullptr || tether->strength > 0 || !(tether->term.at(0) >= 1)) continue;
        if (const auto middle = placeAt(tether->point, particle.born)) {
            hold(at.position, at.velocity, at.position, *middle, *middle, tether->distance, particle.seed, nullptr, 1);
        }
    }
    return put;
}

void ParticleMotion::carry(Going& at, const ParticleRemap& remap, const Particle& particle, double time, double times, double speed,
                           const ParticleSpace& space, std::size_t which) const
{
    const double part = particle.part(time - particle.born), works = remap.term.at(part);
    if (!(works > 0)) return;
    ParticleGiven seen{at.position, at.velocity, at.rotation, at.turning, exact(particle.color), particle.alpha, particle.size};
    if (remap.readsLook()) dress(seen, particle, time, space, which - 1);
    std::optional<ParticleVec> value = remapped(remap, seen, part, time, particle.seed ^ mixed(which));
    if (!value) return;
    using enum ParticleRemap::Output;
    const bool moves = remap.output == Velocity || remap.output == Speed;
    if (moves && remap.by != ParticleRemap::By::Multiply && !remap.term.ownSpeed) *value = *value * speed;
    const auto become = [&](double own, double value) { return std::lerp(own, remap.of(own, value, times), works); };
    const auto each = [&](ParticleVec& out) {
        for (std::size_t i = 0; i < 3; ++i) {
            if (remap.gives(i)) out[i] = become(out[i], (*value)[i]);
        }
    };
    switch (remap.output) {
    case Position: return each(at.position);
    case Velocity: return each(at.velocity);
    case Rotation: return each(at.rotation);
    case AngularVelocity: return each(at.turning);
    case Speed:
        if (const double fast = length(at.velocity); fast > 0) at.velocity = at.velocity * (become(fast, (*value)[0]) / fast);
        return;
    case Distance:
        if (const auto point = placeAt(remap.to, time)) {
            const ParticleVec off = at.position - *point;
            if (const double far = length(off); far > 0) at.position = *point + off * (become(far, (*value)[0]) / far);
        }
        return;
    case Size:
    case Opacity:
    case Color:
    case Lifetime: return;
    }
}

double ParticleMotion::travel(Going& at, Particle& particle, const ParticleTravel& travel, double from, double to, double speed, std::uint64_t which) const
{
    using enum ParticleTravel::End;
    constexpr std::size_t kPath = pointOf(ParticleLoan::Path);
    const double seconds = to - from, works = travel.own.term.at(particle.part((from + to) / 2 - particle.born));
    if (m_lent.path == nullptr || !(works > 0) || !(seconds > 0)) return seconds;
    const auto was = pointAt(kPath, from), now = pointAt(kPath, to);
    if (!was || !now) return seconds;
    const PathLine& path = *m_lent.path;
    const ParticleTravel::End then = travel.endOn(path.closed());
    const double length = path.length() * std::abs(travel.end - travel.start);
    // Shares of the way a second.
    double fast = 0;
    if (travel.by == ParticleTravel::By::Life) {
        if (particle.life > 0) fast = travel.laps / particle.life;
    } else {
        Dice dice(particle.seed ^ mixed(which));
        fast = dice.between(travel.speedMin, travel.speedMax) * (travel.own.term.ownSpeed ? 1 : speed);
        fast = travel.by == ParticleTravel::By::Progress ? fast / 100 : length > 0 ? fast / length : 0;
    }
    const bool ends = then == Delete || then == Release;
    const double began = particle.way;
    // Let go before.
    if (ends && (began > 1 || began < 0)) return seconds;
    double went = began + fast * works * seconds;
    double let = 0;
    if (ends && (went > 1 || went < 0)) {
        let = seconds * std::clamp((went - (went > 1 ? 1 : 0)) / (went - began), 0.0, 1.0);
        went = went > 1 ? 1 : 0;
    }
    if (then == Stop) went = std::clamp(went, 0.0, 1.0);
    // Where on its way it is after so much of it, whole laps left out.
    const auto on = [&](double way) {
        if (then == Repeat) return way - std::floor(way);
        if (then != Mirror) return std::clamp(way, 0.0, 1.0);
        const double both = way - 2 * std::floor(way / 2);
        return both <= 1 ? both : 2 - both;
    };
    const auto spot = [&](double share) { return path.at(std::lerp(travel.start, travel.end, share)); };
    const bool laps = then == Repeat && std::floor(went) != std::floor(began);
    const PathLine::Spot ended = spot(on(went));
    if (travel.loosely) {
        ParticleVec way = ended.place - spot(on(began)).place;
        if (laps) way = way + (spot(fast > 0 ? 1 : 0).place - spot(fast > 0 ? 0 : 1).place);
        at.position = at.position + applied(*now, way, 0) * works;
    } else {
        at.position = mix(at.position, applied(*now, ended.place, 1), works);
        // Which way it goes there and how fast; one that is at rest at an end stays so.
        const bool back = then == Mirror && went - 2 * std::floor(went / 2) > 1;
        const bool stands = then == Stop && went == (fast > 0 ? 1 : 0);
        const double units = stands ? 0 : fast * length * (travel.end < travel.start ? -1 : 1) * (back ? -1 : 1);
        at.velocity = mix(at.velocity, applied(*now, ended.along, 0) * units, works);
        if (laps && works >= 1) {
            const ParticleVec entered = applied(*now, spot(fast > 0 ? 0 : 1).place, 1), left = applied(*now, spot(fast > 0 ? 1 : 0).place, 1);
            if (we::length(entered - left) > kMeet) at.jumped = entered;
        }
    }
    // Past its end by a little, by which it is known that it was let go. Of many laps only the last two tell anything.
    if (let > 0) went += went > 0 ? 1 : -1;
    else if (std::abs(went) >= 64) went -= 2 * std::floor(went / 2);
    particle.way = kept(went);
    if (let > 0 && then == Delete) {
        particle.lasts = std::min(particle.lasts, kept(std::max(to - let - particle.born, 0.0)));
        return 0;
    }
    return let;
}

std::optional<PuppetMatrix> ParticleMotion::whereIs(const ParticleWall& wall, double time) const
{
    if (wall.shape == ParticleWall::Shape::Bones) return pointAt(pointOf(ParticleLoan::Bones), time);
    const PuppetMatrix still = translationMatrix(0, 0, 0);
    // Where the layer was then, in the space it has now.
    const PuppetMatrix layer = m_points[kLayerItself] ? *pointAt(kLayerItself, time) : still;
    if (!wall.point) return layer;
    const std::optional<PuppetMatrix> point = pointAt(*wall.point, time);
    if (!point || layer == still) return point ? std::optional(unscaled(*point)) : point;
    const std::optional<PuppetMatrix> back = affineInverse(layer);
    return back ? std::optional(product(layer, unscaled(product(*back, *point)))) : back;
}

double ParticleMotion::edgeOf(const Going& at, const Particle& particle, double time, const ParticleSpace& space, std::size_t operators) const
{
    ParticleGiven seen{at.position, at.velocity, at.rotation, at.turning, exact(particle.color), particle.alpha, particle.size};
    if (space.heritage == nullptr) {
        dress(seen, particle, time, space, operators);
    } else {
        // Its parent as it was a step earlier, as the points are: that is known by then.
        ParticleHeritage then = *space.heritage;
        then.now = then.at(time - 1 / kSteps);
        ParticleSpace there = space;
        there.heritage = &then;
        dress(seen, particle, time, there, operators);
    }
    return std::max(seen.size, 0.0) / 4;
}

double ParticleMotion::roundedBy(const ParticleVec& place, const ParticleVec& way, const ParticleSpace& space) const
{
    const bool away = m_system->worldSpace;
    const ParticleVec held = away ? applied(space.toScene, place, 1) : place, along = away ? steepest(*space.toLayer, way) : way;
    return std::numeric_limits<float>::epsilon() * (std::abs(held[0] * along[0]) + std::abs(held[1] * along[1]) + std::abs(held[2] * along[2]));
}

namespace {


// Of a flat wall, or each of the scene's edges: which way it faces and how far out it is, where its file has it.
template <class Visit> void eachFlat(const ParticleWall& wall, const ParticleSpace& space, Visit&& visit)
{
    if (wall.shape != ParticleWall::Shape::Edges) return visit(wall.normal, wall.distance);
    for (std::size_t axis = 0; axis < 2; ++axis) {
        // What a way in the layer's space leads along that axis of the scene.
        const PuppetMatrix& m = space.toScene;
        const ParticleVec across{m[axis], m[4 + axis], m[8 + axis]};
        const double wide = length(across), size = space.scene.size[axis];
        if (!(wide > 0) || !(size > 0)) continue;
        const ParticleVec way = across * (1 / wide);
        visit(way, -m[12 + axis] / wide);
        visit(way * -1, (m[12 + axis] - size) / wide);
    }
}

// Where the middle line of a capsule comes nearest to a place.
ParticleVec footOf(const BoneCapsule& on, const ParticleVec& place)
{
    const ParticleVec way = on.b - on.a;
    const double wide = dot(way, way);
    return on.a + way * (wide > 0 ? std::clamp(dot(place - on.a, way) / wide, 0.0, 1.0) : 0.0);
}

// Where a place that goes with a capsule is as that has gone from one place to another, turned the shortest way.
ParticleVec carriedBy(const BoneCapsule& from, const BoneCapsule& to, const ParticleVec& place)
{
    const ParticleVec was = from.b - from.a, is = to.b - to.a, off = place - from.a;
    const double wasLong = length(was), isLong = length(is);
    if (!(wasLong > kMiddle) || !(isLong > kMiddle)) return to.a + off;
    const ParticleVec before = was * (1 / wasLong), now = is * (1 / isLong);
    const double along = dot(off, before);
    ParticleVec aside = off - before * along;
    const ParticleVec axis = cross(before, now);
    if (const double sine = length(axis); sine > 1e-12) aside = turnedAbout(axis * (1 / sine), aside, std::atan2(sine, dot(before, now)));
    return to.a + now * (along <= 0 ? along : along < wasLong ? along / wasLong * isLong : isLong + along - wasLong) + aside;
}

// How much of the way `going` it is to where one that is `off` a ball's middle, `far` from it and outside, comes into the ball; nothing where it does not by
// more than `fine`.
std::optional<double> entersBall(const ParticleVec& off, double far, const ParticleVec& going, double radius, double fine)
{
    const double nearer = dot(off, going), wide = dot(going, going);
    if (!(nearer < 0) || !(length(off + going * std::min(-nearer / wide, 1.0)) < radius - fine)) return std::nullopt;
    return std::max((-nearer - std::sqrt(std::max(nearer * nearer - wide * (far * far - radius * radius), 0.0))) / wide, 0.0);
}

// How much of the way from `place` it goes before it comes within `radius` of the capsule's middle line, from outside; nothing where it does not.
std::optional<double> comesTo(const BoneCapsule& on, const ParticleVec& place, const ParticleVec& way, double radius, double fine)
{
    std::optional<double> out;
    const ParticleVec line = on.b - on.a;
    const double wide = length(line);
    const ParticleVec axis = wide > kMiddle ? line * (1 / wide) : ParticleVec{};
    // Of a ball, or with an axis a cylinder without ends.
    const auto enters = [&](const ParticleVec& middle, bool round) {
        const auto across = [&](const ParticleVec& v) { return round ? v : v - axis * dot(v, axis); };
        const ParticleVec off = across(place - middle);
        const std::optional<double> by = entersBall(off, length(off), across(way), radius, fine);
        if (!by) return;
        const double along = dot(place + way * *by - on.a, axis);
        const bool there = !round ? along >= 0 && along <= wide : middle == on.a ? along <= 0 : along >= wide;
        if (*by <= 1 && there && (!out || *by < *out)) out = by;
    };
    if (wide > kMiddle) enters(on.a, false);
    enters(on.a, true);
    if (wide > kMiddle) enters(on.b, true);
    return out;
}

// Which way out of it is the shortest, from `off` its middle line.
ParticleVec outOf(const BoneCapsule& on, const ParticleVec& off, std::uint64_t seed)
{
    if (const double far = length(off); far > kMiddle) return off * (1 / far);
    const ParticleVec aside = cross(on.b - on.a, {0, 0, 1});
    return length(aside) > kMiddle ? normalized(aside) : outward({}, seed);
}

// From how much of `way` to how much of it, back from `place` too, one is within `radius` of the capsule's middle line: that is one stretch.
std::optional<std::array<double, 2>> stretchIn(const BoneCapsule& on, const ParticleVec& place, const ParticleVec& way, double radius)
{
    std::optional<std::array<double, 2>> out;
    if (!(radius > 0)) return out;
    const auto within = [&](const ParticleVec& off, const ParticleVec& going, double least, double most) {
        const double far = dot(going, going), nearer = dot(off, going), root = nearer * nearer - far * (dot(off, off) - radius * radius);
        if (far > 0 && root > 0) {
            least = std::max(least, (-nearer - std::sqrt(root)) / far);
            most = std::min(most, (-nearer + std::sqrt(root)) / far);
        } else if (far > 0 || !(length(off) < radius)) {
            return;
        }
        if (least < most) out = out ? std::array{std::min((*out)[0], least), std::max((*out)[1], most)} : std::array{least, most};
    };
    constexpr double kEver = std::numeric_limits<double>::infinity();
    const ParticleVec line = on.b - on.a, off = place - on.a;
    within(off, way, -kEver, kEver);
    const double wide = length(line);
    if (!(wide > kMiddle)) return out;
    within(place - on.b, way, -kEver, kEver);
    const ParticleVec axis = line * (1 / wide);
    const double along = dot(off, axis), goes = dot(way, axis);
    double least = -kEver, most = kEver;
    if (goes != 0) {
        std::tie(least, most) = std::minmax({-along / goes, (wide - along) / goes});
    } else if (along < 0 || along > wide) {
        return out;
    }
    within(off - axis * along, way - axis * goes, least, most);
    return out;
}

} // namespace

void ParticleMotion::clearOf(Going& at, std::span<const Faced> walls, const Particle& particle, double to, const ParticleSpace& space)
{
    using Shape = ParticleWall::Shape;
    const double slack = 1e-6 * (1 + length(at.position));
    const bool bones = std::ranges::any_of(walls, [](const Faced& faced) { return faced.wall->shape == Shape::Bones; });
    const std::vector<PuppetPoses::Limb>* const limbs = bones ? &m_lent.bones->limbs(sceneAt(to), stepAt(to)) : nullptr;
    const PuppetPoses::When posed = bones ? m_lent.bones->at(sceneAt(to)) : PuppetPoses::When{};
    // How deep one at `place` is in the wall it is deepest in, and the shortest way out of that one.
    const auto deepestAt = [&](const ParticleVec& place) {
        passWalls();
        double deepest = slack;
        ParticleVec out{};
        const auto in = [&](double deep, const ParticleVec& way) {
            if (const double wide = length(way); wide > 0 && deep / wide > deepest) {
                deepest = deep / wide;
                out = way * (1 / wide);
            }
        };
        for (const Faced& faced : walls) {
            const ParticleWall& wall = *faced.wall;
            const ParticleVec is = faced.placed ? applied(faced.back, place, 1) : place;
            if (wall.shape == Shape::Bones) {
                const double edge = faced.edgeAtBones();
                if (!PuppetPoses::mayMeet(posed, posed, is, is, edge)) continue;
                for (const PuppetPoses::Limb& each : *limbs) {
                    const ParticleVec apart = is - each.middle;
                    if (const double reach = each.reach + edge; dot(apart, apart) >= reach * reach) continue;
                    const ParticleVec off = is - footOf(each.capsule, is);
                    if (const double deep = each.capsule.radius + edge - length(off); deep > 0) in(deep, steepest(faced.back, outOf(each.capsule, off, particle.seed)));
                }
            } else if (wall.shape == Shape::Sphere) {
                const ParticleVec middle = faced.placed ? applied(faced.now, wall.origin, 1) : wall.origin, off = place - middle;
                in(wall.radius + faced.edge - length(off), outOf({middle, middle}, off, particle.seed));
            } else if (wall.shape != Shape::Rectangle) {
                eachFlat(wall, space, [&](const ParticleVec& way, double distance) { in(faced.edge + distance - dot(is - wall.origin, way), faced.placed ? steepest(faced.back, way) : way); });
            }
        }
        return std::pair(deepest, out);
    };
    const auto [deepest, out] = deepestAt(at.position);
    if (!(deepest > slack)) return;
    // How far it is along `way` to where none has it, or some way past `most` where that is further. Each has it for one stretch of that; past a rectangle, or into a plane, there is no end to it.
    const auto leaves = [&](const ParticleVec& way, double most) {
        passWalls();
        constexpr double kEver = std::numeric_limits<double>::infinity();
        m_stretches.clear();
        const auto add = [&](double into, double out) {
            if (out > 0 && into < out && into <= most) m_stretches.push_back({into, out});
        };
        for (const Faced& faced : walls) {
            const ParticleWall& wall = *faced.wall;
            const ParticleVec is = faced.placed ? applied(faced.back, at.position, 1) : at.position, goes = faced.placed ? applied(faced.back, way, 0) : way;
            if (wall.shape == Shape::Bones) {
                const double edge = faced.edgeAtBones(), far = dot(goes, goes);
                for (const PuppetPoses::Limb& each : *limbs) {
                    // Past those that way leads by, or away from.
                    const ParticleVec apart = is - each.middle;
                    const double reach = each.reach + edge, beyond = dot(apart, apart) - reach * reach, nearer = dot(apart, goes);
                    if (beyond > 0 && (nearer > 0 || nearer * nearer < far * beyond)) continue;
                    if (const auto stretch = stretchIn(each.capsule, is, goes, each.capsule.radius + edge)) add((*stretch)[0], (*stretch)[1]);
                }
            } else if (wall.shape == Shape::Sphere) {
                const ParticleVec middle = faced.placed ? applied(faced.now, wall.origin, 1) : wall.origin;
                if (const auto stretch = stretchIn({middle, middle}, at.position, way, wall.radius + faced.edge)) add((*stretch)[0], (*stretch)[1]);
            } else {
                eachFlat(wall, space, [&](const ParticleVec& faces, double distance) {
                    const double above = dot(is - wall.origin, faces) - distance, rises = dot(goes, faces);
                    if (wall.shape != Shape::Rectangle) {
                        const double beyond = above - faced.edge;
                        if (rises > 0) add(-kEver, -beyond / rises);
                        else if (rises < 0 || beyond < -slack) add(rises < 0 ? (beyond + slack) / -rises : -kEver, kEver);
                    } else if (rises < 0 && above >= -slack) {
                        const double by = std::max(above, 0.0) / -rises;
                        const ParticleVec spot = is + goes * by - wall.origin;
                        if (std::abs(dot(spot, cross(faces, wall.forward))) <= wall.size[0] / 2 && std::abs(dot(spot, wall.forward)) <= wall.size[1] / 2) add(by, kEver);
                    }
                });
            }
        }
        std::ranges::sort(m_stretches);
        double far = 0;
        for (const auto& [into, out] : m_stretches) {
            if (into > far) break;
            far = std::max(far, out);
        }
        return far;
    };
    // Straight out of the one it is deepest in, where that is about as near as any way out can be; else the nearest of eight ways round, and of the one
    // between that and out of the wall that leads into, as a narrow gap between two may lie between the eight.
    double least = leaves(out, std::numeric_limits<double>::infinity());
    ParticleVec nearest = out;
    const double flat = std::hypot(out[0], out[1]);
    const ParticleVec first = flat > kMiddle ? ParticleVec{out[0] / flat, out[1] / flat, 0} : ParticleVec{1, 0, 0};
    if (!(least <= 2 * deepest)) {
        const auto offer = [&](const ParticleVec& way) {
            if (const double far = leaves(way, least); far < least) {
                least = far;
                nearest = way;
            }
        };
        const ParticleVec between = out + deepestAt(at.position + out * deepest).second;
        if (length(between) > kMiddle) offer(normalized(between));
        for (int i = 0; i < 8 && !(least <= 2 * deepest); ++i) offer(turnedAbout({0, 0, 1}, first, i * std::numbers::pi / 4));
    }
    // Further than the scene is wide is no way out.
    const ParticleVec moved = nearest * least;
    const double wide = std::hypot(space.scene.size[0], space.scene.size[1]);
    if (std::isfinite(least) && (!(wide > 0) || length(applied(space.toScene, moved, 0)) <= wide)) at.position = at.position + moved;
}

double ParticleMotion::meet(Going& at, const Going& began, Particle& particle, double from, double to, const ParticleSpace& space)
{
    using Shape = ParticleWall::Shape;
    using Then = ParticleWall::Then;
    const double seconds = to - from;
    if (m_walls == 0 || !(seconds > 0) || !(particle.end() > from)) return to;
    const double part = particle.part((from + to) / 2 - particle.born);
    std::array<Faced, kMaxParticleSteps> walls;
    std::size_t count = 0, which = 0;
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        const auto* wall = std::get_if<ParticleWall>(&each);
        if (wall == nullptr || !(wall->term.at(part) > 0) || count == walls.size()) continue;
        Faced& faced = walls[count];
        faced.wall = wall;
        faced.placed = faced.moves = false;
        faced.edge = faced.grew = 0;
        const bool bones = wall->shape == Shape::Bones;
        if (bones && (m_lent.bones == nullptr || m_lent.bones->capsules() == 0)) continue;
        if (bones || (wall->shape != Shape::Edges && (wall->point || m_points[kLayerItself]))) {
            const std::optional<PuppetMatrix> was = whereIs(*wall, from), now = whereIs(*wall, to);
            const std::optional<PuppetMatrix> back = now ? affineInverse(*now) : now, wasBack = was && now && *was != *now ? affineInverse(*was) : back;
            if (!was || !back || !wasBack) continue;
            faced.moves = bones || *was != *now;
            faced.placed = faced.moves || *now != translationMatrix(0, 0, 0);
            faced.began = *was;
            faced.beganBack = *wasBack;
            faced.now = *now;
            faced.back = *back;
        }
        if (wall->byEdge) {
            faced.edge = edgeOf(at, particle, to, space, which - 1);
            if (wall->shape == Shape::Rectangle) faced.grew = std::max(faced.edge - edgeOf(began, particle, from, space, which - 1), 0.0);
        }
        ++count;
    }


    struct Hit {
        double when;
        Faced* on;
        // Its edge was past it already.
        bool within;
        // Of the wall, as its file has it; of a sphere, from its middle.
        ParticleVec spot;
        // Where that is as the step ends, and which way it faces then.
        ParticleVec place;
        ParticleVec normal;
        // Less than 0: how far past it the rest of the particle's way would lead.
        double beyond;
        // Which of the capsules round a puppet's bones it is; its spot is that one's then, as the step ends, in their layer's space.
        std::size_t capsule = 0;
    };
    const auto clear = [&] {
        clearOf(at, std::span(walls).first(count), particle, to, space);
        return to;
    };

    // On from `place` at `since`, straight to where `at` is.
    ParticleVec place = began.position;
    double since = from;
    for (int hits = 0;; ++hits) {
        if (hits > 0) passWalls();
        std::optional<Hit> first;
        const auto flat = [&](Faced& faced, const ParticleVec& way, double distance) {
            const ParticleWall& wall = *faced.wall;
            const bool rectangle = wall.shape == Shape::Rectangle;
            const ParticleVec is = (faced.placed ? applied(faced.back, at.position, 1) : at.position) - wall.origin;
            const double low = dot(is, way) - distance;
            if (!(low < faced.edge)) return;
            // Where it began, by where the wall was then.
            std::optional<PuppetMatrix> back;
            if (faced.moves) back = since > from ? affineInverse(whereIs(wall, since).value_or(faced.now)) : faced.beganBack;
            else if (faced.placed) back = faced.back;
            if (faced.placed && !back) return;
            const ParticleVec was = (back ? applied(*back, place, 1) : place) - wall.origin;
            const double high = dot(was, way) - distance;
            const double fine = 1e-12 * (1 + std::abs(distance) + length(wall.origin) + length(was) + length(is));
            double edge = faced.edge;
            if (rectangle) {
                // It keeps what is before it by its middle, wherever its edge is: one that reaches past it is no further out for that, but by what it grew.
                const double slack = 2 * fine + roundedBy(place, back ? steepest(*back, way) : way, space);
                if (high < -slack) return;
                edge = std::min(edge, std::max(high, 0.0) + faced.grew);
            }
            const double above = high - edge, below = low - edge;
            if (!(below < -fine)) return;
            const double by = above > 0 ? above / (above - below) : 0, when = since + (to - since) * by;
            if (first && !(when < first->when)) return;
            ParticleVec spot = mix(was, is, by);
            if (rectangle && (std::abs(dot(spot, cross(way, wall.forward))) > wall.size[0] / 2 || std::abs(dot(spot, wall.forward)) > wall.size[1] / 2)) return;
            spot = spot + wall.origin + way * (edge + distance - dot(spot, way));
            const ParticleVec faces = faced.placed ? steepest(faced.back, way) : way;
            const double wide = length(faces);
            first = Hit{when, &faced, !(above > 0), spot, faced.placed ? applied(faced.now, spot, 1) : spot, faces * (1 / wide), (above > 0 ? below : below - above) / wide};
        };
        const auto middleOf = [&](const Faced& faced, double time) {
            if (!faced.placed) return faced.wall->origin;
            if (!faced.moves || !(time < to)) return applied(faced.now, faced.wall->origin, 1);
            return applied(time > from ? whereIs(*faced.wall, time).value_or(faced.now) : faced.began, faced.wall->origin, 1);
        };
        const auto round = [&](Faced& faced) {
            const double radius = faced.wall->radius + faced.edge;
            const ParticleVec middle = middleOf(faced, to), was = place - middleOf(faced, since), is = at.position - middle, way = is - was;
            const double deep = length(was), fine = 1e-12 * (1 + radius + length(place) + length(at.position));
            double by = 0, reached = deep;
            ParticleVec normal = deep > kMiddle ? was * (1 / deep) : outward(at.velocity, particle.seed);
            if (deep > radius - 2 * fine - roundedBy(place, normal, space)) {
                const std::optional<double> comes = entersBall(was, deep, way, radius, fine);
                if (!comes) return;
                by = *comes;
                normal = normalized(was + way * by);
                reached = radius;
            } else if (!(length(is) < radius - fine)) {
                return;
            }
            const double when = since + (to - since) * by;
            if (first && !(when < first->when)) return;
            first = Hit{when, &faced, !(deep > radius), normal * radius, middle + normal * radius, normal, dot(is, normal) - reached};
        };
        const auto capsules = [&](Faced& faced) {
            const std::optional<PuppetMatrix> back = since > from ? affineInverse(whereIs(*faced.wall, since).value_or(faced.now)) : std::optional(faced.beganBack);
            if (!back) return;
            const ParticleVec was = applied(*back, place, 1), is = applied(faced.back, at.position, 1);
            const double edge = faced.edgeAtBones();
            const PuppetPoses::When then = m_lent.bones->at(sceneAt(since)), last = m_lent.bones->at(sceneAt(to));
            if (!PuppetPoses::mayMeet(then, last, was, is, edge)) return;
            const double fine = 1e-12 * (1 + length(was) + length(is));
            // How far out of place either end may be, whichever way.
            double slack = 2 * fine;
            for (std::size_t axis = 0; axis < 3; ++axis) slack += roundedBy(place, steepest(*back, {double(axis == 0), double(axis == 1), double(axis == 2)}), space);
            const std::vector<PuppetPoses::Limb>& ends = m_lent.bones->limbs(sceneAt(to), stepAt(to));
            // One that came to a wall, or was born, on the way has a moment of its own.
            const bool shared = since == from && from > particle.born && (stepAt(to) - stepAt(from)) % PuppetPoses::kMoments != 0;
            const std::vector<PuppetPoses::Limb>* const begins = shared ? &m_lent.bones->limbs(sceneAt(from), stepAt(from)) : nullptr;
            for (std::size_t i = 0; i < ends.size(); ++i) {
                const PuppetPoses::Limb& limb = ends[i];
                std::optional<PuppetPoses::Limb> own;
                const PuppetPoses::Limb& began = begins != nullptr ? (*begins)[i] : own.emplace(PuppetPoses::capsule(then, i));
                // Past those whose balls, as they go, it stays out of.
                const ParticleVec off = was - began.middle, goes = is - limb.middle - off;
                const double reach = std::max(began.reach, limb.reach) + edge + slack, far = dot(goes, goes);
                const ParticleVec closest = off + goes * (far > 0 ? std::clamp(-dot(off, goes) / far, 0.0, 1.0) : 0.0);
                if (dot(closest, closest) > reach * reach) continue;
                const BoneCapsule& now = limb.capsule;
                const double radius = now.radius + edge;
                // As if the capsule had stood: from where it was to it then.
                const ParticleVec start = carriedBy(began.capsule, now, was), way = is - start, halfway = mix(start, is, 0.5);
                if (!(radius > 0) || length(halfway - footOf(now, halfway)) > radius + length(way) / 2) continue;
                const ParticleVec apart = start - footOf(now, start);
                const double deep = length(apart);
                ParticleVec normal = outOf(now, apart, particle.seed);
                double by = 0, reached = deep;
                const bool within = !(deep > radius - 2 * fine - roundedBy(place, steepest(*back, normal), space));
                if (!within) {
                    const std::optional<double> comes = comesTo(now, start, way, radius, fine);
                    if (!comes) continue;
                    by = *comes;
                    const ParticleVec met = start + way * by;
                    normal = normalized(met - footOf(now, met));
                    reached = radius;
                } else if (!(length(is - footOf(now, is)) < radius - fine)) {
                    continue;
                }
                const double when = since + (to - since) * by;
                if (first && !(when < first->when)) continue;
                const ParticleVec foot = footOf(now, start + way * by), spot = foot + normal * radius, faces = steepest(faced.back, normal);
                const double wide = length(faces);
                first = Hit{when, &faced, within, spot, applied(faced.now, spot, 1), faces * (1 / wide), (dot(is - foot, normal) - reached) / wide, i};
            }
        };
        for (std::size_t i = 0; i < count; ++i) {
            const ParticleWall& wall = *walls[i].wall;
            if (hits >= kMostHits && wall.shape != Shape::Rectangle) continue;
            if (wall.shape == Shape::Sphere) round(walls[i]);
            else if (wall.shape == Shape::Bones) capsules(walls[i]);
            else eachFlat(wall, space, [&](const ParticleVec& way, double distance) { flat(walls[i], way, distance); });
        }
        if (!first || !(first->when < particle.end())) {
            return hits >= kMostHits ? clear() : to;
        }
        if (hits == 2 * kMostHits) {
            at.position = first->place;
            return clear();
        }

        Faced& faced = *first->on;
        const ParticleWall& wall = *faced.wall;
        // Where the spot it came to was.
        const auto spotAt = [&](double time) {
            if (!faced.moves || !(time < to)) return first->place;
            if (wall.shape == Shape::Sphere) return middleOf(faced, time) + first->spot;
            if (wall.shape == Shape::Bones) {
                const PuppetPoses::When then = m_lent.bones->at(sceneAt(time)), last = m_lent.bones->at(sceneAt(to));
                const ParticleVec spot = carriedBy(PuppetPoses::capsule(last, first->capsule), PuppetPoses::capsule(then, first->capsule), first->spot);
                return applied(time > from ? whereIs(wall, time).value_or(faced.now) : faced.began, spot, 1);
            }
            return applied(time > from ? whereIs(wall, time).value_or(faced.now) : faced.began, first->spot, 1);
        };
        const ParticleVec met = spotAt(first->when);
        // One within its edge is put out by the end of the step, not at once: what stands between sees it come.
        if (!first->within) place = met;
        since = first->when;
        faced.grew = 0;
        if (wall.then == Then::Delete) {
            // As it is told of: just as it came there.
            const double share = (since - from) / seconds;
            particle.lasts = std::min(particle.lasts, kept(std::max(since - particle.born, 0.0)));
            at.position = met;
            at.velocity = mix(began.velocity, at.velocity, share);
            at.rotation = mix(began.rotation, at.rotation, share);
            return std::min(to, particle.end());
        }
        if (wall.stopsTurning) at.turning = {};
        if (wall.then == Then::Stop) {
            at.position = first->place;
            at.velocity = {};
            return clear();
        }
        const double bounce = wall.then == Then::Bounce ? wall.bounce : 0;
        const ParticleVec left = at.position - first->place, normal = first->normal;
        at.position = first->place + (left - normal * dot(left, normal)) - normal * (std::min(first->beyond, 0.0) * bounce);
        const ParticleVec speed = faced.moves ? (first->place - spotAt(from)) * (1 / seconds) : ParticleVec{};
        const double into = dot(at.velocity - speed, normal);
        if (into < 0) at.velocity = at.velocity - normal * (into * (1 + bounce));
        if (!(to > since)) return clear();
    }
}

// Half the way as its speed, gravity and drag take it; then at that place what every force adds to its speed; then the other half, and
// what holds it to a point: of second order, and exact where nothing but the movement acts.
double ParticleMotion::step(Going& at, Particle& particle, double from, double to, double speed, const ParticleSpace& space)
{
    Going began = at;
    const float lasts = particle.lasts;
    const double seconds = to - from;
    const double middle = (from + to) / 2;
    const double part = particle.part(middle - particle.born);
    const bool forces = m_allowed > 0;
    const auto lasting = [&](const ParticleTerm& term) { return seconds * term.at(part); };
    const auto pushing = [&](const ParticleTerm& term) { return lasting(term) * (term.ownSpeed ? 1 : speed); };

    const ParticleVec started = at.position;
    const double moves = m_movement != nullptr ? lasting(m_movement->term) : 0;
    ParticleVec gravity{};
    bool plain = true;
    if (m_movement != nullptr) {
        gravity = m_movement->gravity * (m_movement->term.ownSpeed ? 1 : speed);
        if (m_system->worldSpace || m_movement->worldGravity) gravity = applied(*space.toLayer, gravity, 0);
        plain = m_movement->gravityLimit == 0 && !m_movement->onlyMoving;
    }
    const Glide half(moves / 2, m_movement != nullptr ? m_movement->drag : 0);
    const auto drift = [&] {
        if (moves > 0) half.apply(at.position, at.velocity, plain ? gravity : ParticleVec{});
    };
    drift();

    std::uint64_t which = 0;
    auto flock = m_flocks.begin();
    // INFERRED: Wallpaper Engine puts a remap to what the frame before left, each frame. As at 60 frames a second; but once to what this step itself has set.
    std::array<bool, 4> set{};
    const auto remap = [&](const ParticleRemap& remap, double time, bool moving) {
        using enum ParticleRemap::Output;
        const bool moves = remap.output == Velocity || remap.output == Speed;
        if (moves != moving) return;
        bool& given = set[moves ? 0 : remap.output == Rotation ? 1 : remap.output == AngularVelocity ? 2 : 3];
        carry(at, remap, particle, time, given ? 1 : seconds * kSteps, speed, space, which);
        given = given || (remap.by == ParticleRemap::By::Set && remap.term.at(part) >= 1);
    };
    const auto pulled = [&](const ParticleMovement& movement, double lasts) {
        if (plain) return;
        const double was = length(at.velocity);
        if (movement.onlyMoving && was < kAtRest) return;
        at.velocity = at.velocity + gravity * lasts;
        if (movement.gravityLimit <= 0) return;
        // Faster than that by something else it may be; gravity does not add to it.
        const double most = std::max(movement.gravityLimit, was);
        if (const double now = length(at.velocity); now > most) at.velocity = at.velocity * (most / now);
    };
    const Overloaded push{
        [&](const ParticleMovement& movement) { pulled(movement, moves); },
        [&](const ParticleTravel& along) { pulled(along.own, moves); },
        [&](const ParticleTurbulence& turbulence) {
            double strength = pushing(turbulence.term);
            if (turbulence.hears) strength *= m_loud[which - 1];
            if (strength == 0) return;
            Dice dice(particle.seed ^ mixed(which));
            strength *= kForce * dice.between(turbulence.speedMin, turbulence.speedMax);
            const double phase = dice.between(turbulence.phaseMin, turbulence.phaseMax);
            // Time moves it through the depth, so in a flat scene the pattern changes where it is.
            const ParticleVec in{at.position[0] * turbulence.scale, at.position[1] * turbulence.scale,
                                 (at.position[2] + (middle + phase) * turbulence.timeScale) * turbulence.scale};
            const std::uint64_t seed = m_seed + which, wide = std::uint64_t(1) << 32;
            const ParticleVec noise = axisNoise({mixed(seed), mixed(seed + wide), mixed(seed + 2 * wide)}, turbulence.mask, in);
            for (std::size_t axis = 0; axis < 3; ++axis) at.velocity[axis] += noise[axis] * turbulence.mask[axis] * strength;
        },
        [&](const ParticlePull& pull) {
            const auto point = placeAt(pull.underPointer ? kControlPoints : pull.point, middle);
            if (!point) return;
            ParticleVec way = *point + pull.offset - at.position;
            if (pull.underPointer) way[2] = 0;
            const double far = length(way);
            if (pull.deletesWithin > 0 && far < pull.deletesWithin && pull.term.at(part) > 0) {
                particle.life = particle.lasts = kept(std::max(from - particle.born, 0.0));
                return;
            }
            if (!(far < pull.reach) || (pull.fastestFall > 0 && -at.velocity[1] > pull.fastestFall)) return;
            const double nearness = 1 - far / pull.reach;
            const double lasts = pushing(pull.term) * kForce;
            double strength = pull.strength * nearness;
            if (pull.gentle && strength > 0) {
                const double close = std::min(kNear, pull.reach / 2);
                if (far < close) {
                    // A spring just damped enough not to swing past the point.
                    at.velocity = at.velocity * std::exp(-2 * std::sqrt(strength / close / kForce) * (1 - far / close) * lasts);
                    strength *= far / close;
                }
            }
            if (far > 0) at.velocity = at.velocity + way * (strength * lasts / far);
            at.velocity[1] += pull.lift * nearness * lasts;
        },
        [&](const ParticleVortex& vortex) {
            const auto point = pointAt(vortex.point, middle);
            if (!point) return;
            const ParticleVec axis = turned(*point, vortex.axis);
            const ParticleVec off = at.position - placeOf(*point);
            const ParticleVec across = off - axis * dot(off, axis);
            const double aside = length(across);
            if (!(aside > 1e-9)) return;
            const ParticleVec out = across * (1 / aside);
            const double far = vortex.endless ? aside : length(off);
            double turns = 0;
            ParticleVec drawn{};
            if (vortex.hoop) {
                const ParticleVortex::Hoop& hoop = *vortex.hoop;
                // From the circle itself; inside it all is still.
                const double beyond = far - hoop.radius;
                if (beyond < -hoop.width) return;
                turns = between(std::abs(beyond), hoop.width, hoop.width + hoop.reach, vortex.speedInner, vortex.speedOuter);
                if (beyond > hoop.width && beyond < hoop.width + hoop.reach) drawn = off * (-hoop.force / std::max(length(off), 1e-9));
            } else {
                turns = between(far, vortex.inner, vortex.outer, vortex.speedInner, vortex.speedOuter);
            }
            const double lasts = pushing(vortex.term) * kForce * (vortex.hears ? m_loud[which - 1] : 1);
            at.velocity = at.velocity + (cross(out, axis) * turns + drawn) * lasts;
        },
        [&](const ParticleBrake& brake) {
            const auto point = placeAt(brake.point, middle);
            if (!point) return;
            const double slows = between(length(at.position - *point), brake.inner, brake.outer, brake.reductionInner, brake.reductionOuter);
            at.velocity = at.velocity * std::exp(-slows * lasting(brake.term));
        },
        [&](const ParticleCap& cap) {
            // Coming in, the limit comes down from no limit at all.
            const double works = cap.term.at(part);
            const double now = length(at.velocity);
            if (works > 0 && now * works > cap.speed) at.velocity = at.velocity * (cap.speed / works / now);
        },
        [&](const ParticleRemap& each) { remap(each, middle, true); },
        [&](const ParticleCurrent& current) {
            const auto there = m_lent.path != nullptr ? pointAt(pointOf(ParticleLoan::Path), middle) : std::nullopt;
            if (!there) return;
            const PathLine::Spot spot = m_lent.path->nearest(*there, at.position, std::min(current.start, current.end), std::max(current.start, current.end));
            const ParticleVec off = spot.place - at.position;
            const double far = length(off), nearness = current.reach > 0 ? 1 - far / current.reach : 1;
            if (!(nearness > 0)) return;
            const double damped = current.damping * nearness * lasting(current.term);
            at.velocity = at.velocity * std::exp(-damped);
            // Damped as it is driven, so that the length of a step does not show in how fast it goes.
            const double lasts = pushing(current.term) * nearness * (damped > 0 ? -std::expm1(-damped) / damped : 1);
            // However strong, no further in one step than to the path.
            const double drawn = current.draws * lasts / (1 + std::abs(current.draws * lasts) * seconds);
            at.velocity = at.velocity + spot.along * ((current.end < current.start ? -current.along : current.along) * lasts) + off * drawn;
        },
        [&](const ParticleFlocking& flocking) {
            const ParticleFlock::Near near = flock++->near(started, particle.seed, flocking.apart);
            if (near.count > 0) {
                // No further than there in one step, however strong.
                const auto gain = [seconds](double strength, double by) { return seconds > 0 ? -std::expm1(-strength * by * seconds) / seconds : 0; };
                const double drawn = pushing(flocking.term);
                at.velocity = at.velocity + (near.middle - started) * gain(flocking.cohesion, drawn) + near.away * gain(flocking.separation, drawn);
                at.velocity = mix(at.velocity, near.velocity, -std::expm1(-flocking.alignment * lasting(flocking.term)));
            }
            const double fast = length(at.velocity);
            if (flocking.fastest > 0 && fast > flocking.fastest) at.velocity = mix(at.velocity, at.velocity * (flocking.fastest / fast), flocking.term.at(part));
        },
        [](const auto&) {}};
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        if (forces) std::visit(push, each);
    }
    drift();

    const Overloaded settle{
        [&](const ParticleVortex& vortex) {
            if (!(vortex.keeps > 0)) return;
            const auto before = placeAt(vortex.point, from);
            const auto now = pointAt(vortex.point, to);
            if (!before || !now) return;
            const ParticleVec axis = turned(*now, vortex.axis);
            const ParticleVec off = started - *before;
            const double far = vortex.endless ? length(off - axis * dot(off, axis)) : length(off);
            // In its eye there is no circle to keep to.
            if (!(far > kMiddle)) return;
            const double held = 1 - std::pow(1 - vortex.keeps, lasting(vortex.term) * kSteps);
            // Wallpaper Engine sends a particle straight at its next place on the circle, which costs it the more speed the longer the way
            // of a step is: what keeps it from ever faster turns. As much as at 60 frames a second.
            const double slowing = seconds > 0 ? 1 / (seconds * kSteps) : 0;
            hold(at.position, at.velocity, started, *before, placeOf(*now), far, particle.seed, vortex.endless ? &axis : nullptr, held, slowing);
        },
        [&](const ParticleTether& tether) {
            const auto before = placeAt(tether.point, from), now = placeAt(tether.point, to);
            if (!before || !now) return;
            const double works = tether.term.at(part);
            if (tether.strength <= 0) {
                hold(at.position, at.velocity, started, *before, *now, tether.distance, particle.seed, nullptr,
                     works >= 1 ? 1 : 1 - std::exp(-works * seconds * kSteps));
                return;
            }
            at.position = at.position + (*now - *before) * works;
            const ParticleVec off = at.position - *now;
            const double far = length(off);
            // Wallpaper Engine goes, each frame, its strength times the frame's time of the way left. As at 60 frames a second.
            const double drawn = 1 - std::pow(std::max(1 - tether.strength * works / kSteps, 0.0), seconds * kSteps);
            at.position = at.position + (far > kMiddle ? off * ((tether.distance / far - 1) * drawn) : outward(at.velocity, particle.seed) * (tether.distance * drawn));
        },
        [&](const ParticleStretch& stretch) {
            const auto a = placeAt(stretch.from, from), b = placeAt(stretch.to, from), a2 = placeAt(stretch.from, to), b2 = placeAt(stretch.to, to);
            if (!a || !b || !a2 || !b2) return;
            const ParticleVec way = *b - *a, wayNow = *b2 - *a2;
            const double far = length(way), farNow = length(wayNow);
            ParticleVec placed = at.position + (*a2 - *a);
            if (far > 1e-9 && farNow > 1e-9) {
                const ParticleVec along = way * (1 / far), alongNow = wayNow * (1 / farNow);
                const ParticleVec off = at.position - *a;
                const double share = dot(off, along);
                ParticleVec aside = off - along * share;
                const ParticleVec axis = cross(along, alongNow);
                const double sine = length(axis);
                if (sine > 1e-12) {
                    const double angle = std::atan2(sine, dot(along, alongNow));
                    aside = turnedAbout(axis * (1 / sine), aside, angle);
                    at.velocity = turnedAbout(axis * (1 / sine), at.velocity, angle * stretch.term.at(part));
                }
                placed = *a2 + alongNow * (std::clamp(share / far, 0.0, 1.0) * farNow) + aside;
            }
            at.position = mix(at.position, placed, stretch.term.at(part));
        },
        [&](const ParticleTravel& along) {
            const double let = travel(at, particle, along, from, to, speed, which);
            // On from the path's end as it went there.
            if (!(let > 0) || !(let < seconds) || along.loosely) return;
            pulled(along.own, let);
            Glide(let, along.own.drag).apply(at.position, at.velocity, plain ? gravity : ParticleVec{});
        },
        [&](const ParticleTurning& turning) { Glide(lasting(turning.term), turning.drag).apply(at.rotation, at.turning, turning.force); },
        [&](const ParticleInherit& taken) {
            if (space.heritage == nullptr || !space.heritage->lives) return;
            const double works = taken.term.at(part);
            if (taken.what == ParticleInherit::What::Velocity) at.velocity = mix(at.velocity, space.heritage->now.velocity, works);
            if (taken.what == ParticleInherit::What::AngularVelocity) at.turning = mix(at.turning, space.heritage->now.turning, works);
        },
        [&](const ParticleRemap& each) { remap(each, to, false); },
        [](const auto&) {}};
    which = 0;
    for (const ParticleOperator& each : m_system->operators) {
        ++which;
        const bool always = std::holds_alternative<ParticleTurning>(each) || std::holds_alternative<ParticleInherit>(each) || std::holds_alternative<ParticleTravel>(each);
        if (forces || always) std::visit(settle, each);
    }
    if (at.jumped) began.position = *at.jumped;
    // Where its path ended it, it is as it was then.
    if (m_travel != nullptr && particle.lasts != lasts) to = std::min(to, particle.end());
    return forces ? meet(at, began, particle, from, to, space) : to;
}

} // namespace wallpaperx::we
