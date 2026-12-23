// SPDX-License-Identifier: GPL-3.0-or-later

// The part of ParticleMotion that follows a system step by step, where a force depends on where a particle is: the points it goes by,
// the sound it hears, and one step. particle_motion.h says what for.

#include "particle_math.h"
#include "particle_motion.h"

#include <cmath>
#include <numbers>
#include <utility>

namespace wallpaperx::we {

namespace {

// Steps a second of the system's time. Each is of second order; at this many the stock systems' fastest swirls are within a pixel or
// so of what far finer steps give.
constexpr double kSteps = 60;
// Those a particle takes to be brought up to date after a gap, or where it was born long before the system is first seen, are longer
// where there would be more than this many: it is then as settled, and not to the pixel where it would have been.
constexpr std::int64_t kMostSteps = 128;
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

ParticleVec ParticleMotion::speedAt(std::size_t point, double time) const
{
    const Around& around = m_around.front();
    const std::size_t after = along(time).after;
    const double wide = around.times[after + 1] - around.times[after];
    if (!around.moves[point] || !(wide > 0)) return {};
    return (placeOf(*around.way[after + 1][point]) - placeOf(*around.way[after][point])) * (1 / wide);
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
    const double each = std::max(most, 1.0) * double(m_forces);
    // Half of what is left, so that what comes after still gives something off.
    m_allowed = std::int64_t(double(looks / 2) * double(kForcesALook) / each);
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
    Going out{exact(particle.position), exact(particle.velocity), exact(particle.rotation), exact(particle.turning)};
    if (m_system->worldSpace) {
        out.position = applied(*space.toLayer, out.position, 1);
        out.velocity = applied(*space.toLayer, out.velocity, 0);
    }
    return out;
}

void ParticleMotion::follow(Particle& particle, Stepping& stepping, Place* past, double speed, const ParticleSpace& space, std::size_t& looks)
{
    const std::int64_t last = std::int64_t(std::floor(m_clock * kSteps)) + 1;
    if (stepping.to == particle.born) stepping.next = std::int64_t(std::floor(particle.born * kSteps)) + 1;
    // Squashed flat, its layer shows nothing, and there is no way back from the scene. One that dies on the step it is held at takes none after it.
    if (stepping.next > last || !(particle.end() > stepping.to) || !space.toLayer) return;
    Going now = goingOf(particle, space);
    Going before = now;
    // The last one is of the usual length, so what is shown between its ends does not cut a corner; not where only one is allowed.
    const std::int64_t due = last - stepping.next + 1;
    const std::int64_t early = m_allowed == 0 ? 1 : m_allowed - 1;
    const auto shared = [](std::int64_t steps, std::int64_t among) { return (steps + among - 1) / among; };
    const std::int64_t stride = early == 0 ? due : std::max(shared(due, kMostSteps), shared(due - 1, early));
    while (stepping.next <= last && particle.end() > stepping.to) {
        const std::int64_t taken = early == 0 ? due : std::max<std::int64_t>(std::min(stride, last - stepping.next), 1);
        const double to = double(stepping.next + taken - 1) / kSteps;
        if (to > stepping.to) {
            if (stepping.to == particle.born) fasten(now, particle);
            before = now;
            stepping.from = stepping.to;
            step(now, particle, stepping.from, to, speed, space);
            // Each step may multiply them, by a drag that drives on.
            now = {bounded(now.position), bounded(now.velocity), bounded(now.rotation), bounded(now.turning)};
            stepping.to = to;
            if (m_allowed > 0) m_unpaid += m_forces;
            if (past != nullptr) {
                eachKept(stepping.from, to, [&](std::int64_t time, double when) {
                    const double along = (when - stepping.from) / (to - stepping.from);
                    ParticleVec place = mix(before.position, now.position, along), moving = mix(before.velocity, now.velocity, along);
                    if (m_system->worldSpace) {
                        place = applied(space.toScene, place, 1);
                        moving = applied(space.toScene, moving, 0);
                    }
                    remember(past, time, particle, place, moving, when, space);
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

// A particle held at a distance is born there.
void ParticleMotion::fasten(Going& at, const Particle& particle) const
{
    for (const ParticleOperator& each : m_system->operators) {
        const auto* tether = std::get_if<ParticleTether>(&each);
        if (tether == nullptr || tether->strength > 0 || !(tether->term.at(0) >= 1)) continue;
        if (const auto middle = placeAt(tether->point, particle.born)) {
            hold(at.position, at.velocity, at.position, *middle, *middle, tether->distance, particle.seed, nullptr, 1);
        }
    }
}

// Half the way as its speed, gravity and drag take it; then at that place what every force adds to its speed; then the other half, and
// what holds it to a point: of second order, and exact where nothing but the movement acts.
void ParticleMotion::step(Going& at, Particle& particle, double from, double to, double speed, const ParticleSpace& space) const
{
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
    const Overloaded push{
        [&](const ParticleMovement& movement) {
            if (plain) return;
            const double was = length(at.velocity);
            if (movement.onlyMoving && was < kAtRest) return;
            at.velocity = at.velocity + gravity * moves;
            if (movement.gravityLimit <= 0) return;
            // Faster than that by something else it may be; gravity does not add to it.
            const double most = std::max(movement.gravityLimit, was);
            if (const double now = length(at.velocity); now > most) at.velocity = at.velocity * (most / now);
        },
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
                particle.life = kept(std::max(from - particle.born, 0.0));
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
        [&](const ParticleTurning& turning) { Glide(lasting(turning.term), turning.drag).apply(at.rotation, at.turning, turning.force); },
        [&](const ParticleInherit& taken) {
            if (space.heritage == nullptr || !space.heritage->lives) return;
            const double works = taken.term.at(part);
            if (taken.what == ParticleInherit::What::Velocity) at.velocity = mix(at.velocity, space.heritage->now.velocity, works);
            if (taken.what == ParticleInherit::What::AngularVelocity) at.turning = mix(at.turning, space.heritage->now.turning, works);
        },
        [](const auto&) {}};
    for (const ParticleOperator& each : m_system->operators) {
        if (forces || std::holds_alternative<ParticleTurning>(each) || std::holds_alternative<ParticleInherit>(each)) std::visit(settle, each);
    }
}

} // namespace wallpaperx::we
