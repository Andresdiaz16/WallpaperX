// SPDX-License-Identifier: GPL-3.0-or-later

#include "particle_copies.h"

#include "particle_math.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <ranges>
#include <utility>

namespace wallpaperx::we {

namespace {

constexpr double kForever = std::numeric_limits<double>::infinity();
// The longest step, in seconds, where the way of what copies follow matters, and how many of them one advance() takes at most.
constexpr double kSlice = 1.0 / 25;
constexpr double kMostSlices = 64;
// What bringing one copy up to date counts for among the looks.
constexpr std::size_t kLooksACopy = 4;
// As far back as something set off is still counted for: one that goes on by itself would go back to the scene's start.
constexpr double kMostReach = 60;
// A child scaled flatter than this lies this flat: there is a way back from it.
constexpr double kFlattest = 1e-3;

std::size_t less(std::size_t looks, std::size_t by) { return looks - std::min(looks, by); }

PuppetMatrix linearOf(Pose pose)
{
    pose.position = {};
    for (double& scale : pose.scale) scale = std::copysign(std::max(std::abs(scale), kFlattest), scale);
    return poseMatrix(pose);
}

} // namespace

class ParticleCopies::Whereabouts {
public:
    // One that is alive, by its place among them, or one that died, by its place in told(); neither where it went without a word, or where there are no
    // looks left to find it with.
    struct Found {
        std::optional<std::size_t> alive;
        std::optional<std::size_t> died;
        bool known = true;
    };

    // `last`: Copy::follows.
    Found find(const ParticleMotion& motion, std::uint64_t id, std::size_t last, std::size_t& looks)
    {
        // As many before it died as before the one looked for last: they die about in the order they came.
        std::size_t i = std::min(last - std::min(last, m_gone), motion.alive());
        for (int tries = 0; tries < kNear && i > 0; ++tries, --i) {
            if (motion.id(i - 1) == id) return at(i - 1, last);
        }
        if (!m_listed) {
            if (looks == 0) return {.known = false};
            m_all.reserve(motion.alive() + motion.told().size());
            for (std::size_t n = 0; n < motion.alive(); ++n) m_all.push_back({motion.id(n), n, false});
            for (std::size_t n = 0; n < motion.told().size(); ++n) {
                if (motion.told()[n].what == ParticleEvent::What::Death) m_all.push_back({motion.told()[n].by, n, true});
            }
            std::ranges::sort(m_all, {}, &One::id);
            looks = less(looks, 1 + m_all.size() / kCountedALook);
            m_listed = true;
        }
        const auto found = std::ranges::lower_bound(m_all, id, {}, &One::id);
        if (found == m_all.end() || found->id != id) return {};
        if (found->died) return {.died = found->at};
        return at(found->at, last);
    }

private:
    static constexpr int kNear = 8;
    struct One {
        std::uint64_t id;
        std::size_t at;
        bool died;
    };

    Found at(std::size_t i, std::size_t last)
    {
        m_gone = last - std::min(last, i + 1);
        return {.alive = i};
    }

    std::size_t m_gone = 0;
    bool m_listed = false;
    std::vector<One> m_all;
};

void ParticleCopies::setSheetFrames(std::size_t child, std::uint32_t frames)
{
    State& state = m_children[child];
    state.child.frames = frames;
    for (Copy& copy : state.copies) copy.motion.setSheetFrames(frames);
}

ParticleCopies::ParticleCopies(std::shared_ptr<const ParticleSystem> first, std::vector<Child> children, std::uint64_t seed, const ParticleFactors& written)
    : m_first(std::move(first)), m_written(written)
{
    using How = ParticleChild::How;
    bool follows = false, leaves = false;
    m_children.reserve(children.size());
    for (Child& child : children) {
        State& state = m_children.emplace_back();
        State* const parent = child.parent ? &m_children[*child.parent] : nullptr;
        const ParticleSystem& above = parent != nullptr ? *parent->child.system : *m_first;
        const ParticleChild& how = child.how;
        const bool beside = how.how == How::Beside;
        const PuppetMatrix own = linearOf(how.pose);
        state.seed = mixed(seed + m_children.size());
        state.above = parent != nullptr ? parent->linear : translationMatrix(0, 0, 0);
        state.linear = product(state.above, own);
        state.inverse = affineInverse(state.linear);
        state.fromParent = affineInverse(own);
        state.inScene = (parent != nullptr && parent->inScene) || (!beside && above.worldSpace);
        state.moves = how.how == How::Follows || (beside && parent != nullptr && parent->moves);
        if (!beside) {
            state.twice = child.system->worldSpace;
            (parent != nullptr ? parent->twice : m_twice) = above.worldSpace;
        }
        state.inherits = std::ranges::contains(child.system->initializers, ParticleInitializer::Kind::Inherit, &ParticleInitializer::kind) ||
                         std::ranges::any_of(child.system->operators, [](const ParticleOperator& each) { return std::holds_alternative<ParticleInherit>(each); });
        ParticleTelling& telling = parent != nullptr ? parent->telling : m_telling;
        telling.births = telling.births || how.how == How::Follows || how.how == How::AtBirth;
        telling.deaths = telling.deaths || how.how == How::Follows || how.how == How::AtDeath;
        telling.whole = telling.whole || (!beside && state.inherits);
        follows = follows || state.moves;
        leaves = leaves || child.system->worldSpace || state.inherits;
        state.model.emplace(child.system, 0, 1, m_written);
        state.points = state.model->pointsUsed();
        state.child = std::move(child);
    }
    m_byWay = follows && leaves;
    // From the last to the first, so that each has what those beneath it take before its parent has.
    for (State& state : m_children | std::views::reverse) {
        State* const parent = state.child.parent ? &m_children[*state.child.parent] : nullptr;
        state.pointed = state.pointed || state.points[kControlPoints] || std::ranges::contains(state.child.system->borrows(), true);
        for (std::size_t i = 0; i < kControlPoints; ++i) {
            const ParticlePointRule& rule = state.child.system->pointRules[i];
            if (!state.points[i]) continue;
            state.pointed = state.pointed || rule.of == ParticlePointRule::Of::Pointer || rule.ofParent();
            m_byWay = m_byWay || (rule.of == ParticlePointRule::Of::System && i >= state.child.how.pointsFrom.value_or(kControlPoints));
            if (!rule.ofParent()) continue;
            (parent != nullptr ? parent->points : m_pointsTaken)[rule.parent] = true;
            if (parent != nullptr) parent->pointed = true;
        }
    }
}

ParticleFactors ParticleCopies::sized(bool twice, ParticleFactors factors) const
{
    if (twice) factors.size *= std::max(factors.size, 0.0);
    return factors;
}

std::vector<ParticleCopies::Room> ParticleCopies::wanted(const ParticleFactors& factors)
{
    m_after = 0;
    for (State& state : m_children) {
        state.span = spanOf(*state.child.system, takenBy(*state.child.system, factors).lifetime);
        state.after = 0;
    }
    for (State& state : m_children | std::views::reverse) {
        using enum ParticleChild::How;
        const ParticleChild::How how = state.child.how.how;
        if (how == Beside) m_children[*state.child.parent].span.join(state.span);
        const double own = how == Beside ? 0 : how == Follows ? state.span.lingers : state.span.lasts;
        double& above = state.child.parent ? m_children[*state.child.parent].after : m_after;
        above = std::max(above, own + state.after);
        state.telling.reach = std::min(state.after, kMostReach);
    }
    m_telling.reach = std::min(m_after, kMostReach);

    std::vector<Room> out;
    out.reserve(m_children.size());
    // Without what bounds them, for those that come of them.
    std::vector<double> asked;
    for (const State& state : m_children) {
        const ParticleSystem& system = *state.child.system;
        const ParticleSystem& parent = state.child.parent ? *m_children[*state.child.parent].child.system : *m_first;
        const ParticleFactors own = takenBy(system, factors), above = takenBy(parent, factors);
        const double each = copiesEach(parent, state.child.how, state.span, above.count, above.lifetime);
        // What scripts ask for besides is in no file.
        const bool besides = factors.run.asked > 0 && state.child.how.how != ParticleChild::How::Beside;
        asked.push_back((state.child.parent ? asked[*state.child.parent] : 1) * (besides ? std::max<double>(each, state.child.how.most) : each));
        asked.back() = std::min(asked.back(), 1e9);
        const double copies = std::max(std::min(asked.back(), copiesHeld(system, own.count, own.lifetime)), double(state.copies.size()));
        const double one = std::max(system.livesAtOnce(own.count, own.lifetime), 1.0);
        out.push_back({std::min<double>(copies * one, kMaxLiveParticles / system.quadsEach()), copies, one});
    }
    return out;
}

void ParticleCopies::advance(ParticleMotion& first, bool draws, double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share,
                             std::span<const Room> rooms, const std::optional<ParticleVec>& pointer, ParticleLooks& looks)
{
    const bool fresh = !first.begun();
    if (!std::isfinite(seconds) || (!fresh && seconds < first.time())) return;
    first.tell(m_telling);
    // Those that are drawn, and the others.
    std::array<std::size_t, 2> copies{draws, !draws};
    for (std::size_t i = 0; i < m_children.size(); ++i) {
        State& state = m_children[i];
        state.most = std::size_t(std::clamp(std::floor(rooms[i].particles / rooms[i].each + 1e-9), 1.0, std::max(rooms[i].copies, 1.0)));
        const double held = rooms[i].particles / double(state.most);
        state.share = held < rooms[i].each ? std::max(held, 1.0) : kForever;
        state.draws = rooms[i].draws;
        copies[state.draws ? 0 : 1] += state.copies.size();
    }

    const bool cleared = fresh ? factors.run.clears > 0 : factors.run.clears != first.run().clears;
    const ParticleFactors held = fresh ? factors : m_held;
    const double before = first.clock(), now = first.clockAt(seconds, factors);
    const double from = std::max(fresh ? 0 : before, now - m_telling.reach);
    if (const double rate = takenBy(*m_first, held).rate; m_byWay && !cleared && rate > 0 && now > from) {
        const auto affords = [](std::size_t left, std::size_t all) { return all > 0 ? double(left) / double(4 * kLooksACopy * all) : kForever; };
        const double afforded = std::min(affords(looks.drawn, copies[0]), affords(looks.unseen, copies[1]));
        const int parts = int(std::max(std::min({std::ceil((now - from) / kSlice - 1e-6), kMostSlices, afforded}), 1.0));
        for (int part = fresh || from > before ? 0 : 1; part < parts; ++part) {
            const double clock = std::lerp(from, now, double(part) / parts);
            const double ago = (now - clock) / rate;
            ParticleSpace then = space;
            then.scene = space.scene.earlier(ago);
            std::optional<ParticlePoints> points;
            if (!fresh) {
                const double by = std::clamp((clock - before) / (now - before), 0.0, 1.0);
                if (space.toScene != m_wasScene) {
                    then.toScene = between(m_wasScene, space.toScene, by);
                    then.toLayer = affineInverse(then.toScene);
                }
                if (space.points != nullptr && m_wasPoints) {
                    points = *space.points;
                    for (std::size_t i = 0; i < points->size(); ++i) {
                        if ((*points)[i] && (*m_wasPoints)[i]) (*points)[i] = between(*(*m_wasPoints)[i], *(*points)[i], by);
                    }
                    then.points = &*points;
                }
            }
            stepTo(first, draws, seconds - ago, held, then, share, pointer, looks);
        }
    }
    stepTo(first, draws, seconds, factors, space, share, pointer, looks);
    m_held = factors;
    m_wasScene = space.toScene;
    m_wasPoints = space.points != nullptr ? std::optional(*space.points) : std::nullopt;
}

void ParticleCopies::stepTo(ParticleMotion& first, bool draws, double seconds, const ParticleFactors& factors, const ParticleSpace& space, double share,
                            const std::optional<ParticleVec>& pointer, ParticleLooks& frame)
{
    const bool fresh = !first.begun() || factors.run.clears != first.run().clears;
    first.advance(seconds, sized(m_twice, factors), space, share, frame.of(draws));
    m_clock = first.clock();
    m_space = space;
    m_space.scene.rate = first.factors().rate;
    m_pointer = pointer;
    // What the layer's control points are is for its own system alone, and the rate is in the time the copies go by.
    m_factors = factors;
    m_factors.rate = 1;
    m_factors.points = {};
    m_factors.angles = {};
    // Nor is what a script has the layer do.
    m_factors.run = {};
    m_points.reset();
    if (std::ranges::contains(m_pointsTaken, true)) {
        m_points = space.points != nullptr ? *space.points : particlePoints(*m_first, first.factors(), space, pointer, nullptr, {}, &m_pointsTaken);
    }

    for (State& state : m_children) {
        std::size_t& looks = frame.of(state.draws);
        if (fresh) {
            state.copies.clear();
            state.over.clear();
        }
        // What is set off to stay in the scene goes as fast and as far as its own file has it, however large the layer: seen in the clips of the
        // stock fireworks and spark.
        const bool own = state.child.system->worldSpace && state.child.how.how != ParticleChild::How::Beside;
        state.toScene = product(own ? unscaled(space.toScene) : space.toScene, state.linear);
        if (!state.inverse || !space.toLayer) state.toOwn.reset();
        else state.toOwn = own ? affineInverse(state.toScene) : product(*state.inverse, *space.toLayer);
        std::size_t parents = 1;
        if (!state.child.parent) {
            setOff(state, {first, *m_first, nullptr, 0, space.toScene}, looks);
        } else {
            const State& parent = m_children[*state.child.parent];
            parents = parent.copies.size();
            // What runs beside them has begun beside all but the latest, which come last.
            const bool beside = state.child.how.how == ParticleChild::How::Beside;
            std::size_t i = beside ? std::size_t(std::ranges::lower_bound(parent.copies, state.next, {}, &Copy::number) - parent.copies.begin()) : 0;
            for (; i < parents; ++i) {
                if (beside || !parent.copies[i].motion.told().empty()) setOff(state, parentIn(parent, i), looks);
            }
        }
        const bool follows = state.child.how.how == ParticleChild::How::Follows && !state.copies.empty();
        std::vector<Whereabouts> where(follows ? parents : 0);
        for (Copy& copy : state.copies) {
            const std::optional<Parent> parent = parentOf(state, copy, first);
            bringUp(state, copy, parent, follows && parent ? &where[parent->index] : nullptr, looks);
        }
    }

    first.told().clear();
    for (State& state : m_children) {
        std::erase_if(state.copies, [this](const Copy& copy) { return copy.ends <= m_clock && copy.motion.alive() == 0; });
        std::erase_if(state.over, [this](const Over& over) { return over.ends <= m_clock; });
        // Where the room became less, the oldest go.
        if (state.copies.size() > state.most) {
            const auto lasting = [this](const Copy& copy) { return copy.ends > m_clock; };
            std::size_t past = std::size_t(std::ranges::count_if(state.copies, lasting));
            past -= std::min(past, state.most);
            std::erase_if(state.copies, [&](const Copy& copy) { return lasting(copy) && past > 0 && past-- > 0; });
        }
        giveBack(state.copies);
        giveBack(state.over);
        for (Copy& copy : state.copies) copy.motion.told().clear();
    }
}

PuppetMatrix ParticleCopies::toSceneOf(const State& state, const Copy& copy) const
{
    PuppetMatrix out = state.toScene;
    const ParticleVec place = bounded(state.inScene ? copy.origin : applied(m_space.toScene, copy.origin, 1));
    std::ranges::copy(place, out.begin() + 12);
    return out;
}

ParticleCopies::Parent ParticleCopies::parentIn(const State& state, std::size_t index) const
{
    const Copy& copy = state.copies[index];
    return {copy.motion, *state.child.system, &copy, index, toSceneOf(state, copy)};
}

std::optional<ParticleCopies::Parent> ParticleCopies::parentOf(const State& state, const Copy& copy, const ParticleMotion& first) const
{
    if (!state.child.parent) return Parent{first, *m_first, nullptr, 0, m_space.toScene};
    const State& parent = m_children[*state.child.parent];
    const auto found = std::ranges::lower_bound(parent.copies, copy.of, {}, &Copy::number);
    if (found == parent.copies.end() || found->number != copy.of) return std::nullopt;
    return parentIn(parent, std::size_t(found - parent.copies.begin()));
}

void ParticleCopies::setOff(State& state, const Parent& parent, std::size_t& looks)
{
    using What = ParticleEvent::What;
    const ParticleChild& how = state.child.how;
    const std::vector<ParticleEvent>& told = parent.motion.told();
    const double zero = parent.zero(), shown = parent.motion.shown();
    switch (how.how) {
    case ParticleChild::How::Beside:
        // Of a copy, as all of these are.
        if (looks == 0) return;
        begin(state, parent, parent.copy->by, parent.copy->began, parent.copy->stops, nullptr, looks);
        state.next = parent.number() + 1;
        return;
    case ParticleChild::How::Follows:
    case ParticleChild::How::AtBirth:
        for (const ParticleEvent& event : told) {
            if (event.what != What::Birth || event.at < shown) continue;
            begin(state, parent, event.by, zero + event.at, how.how == ParticleChild::How::Follows ? zero + event.ends : kForever, &event.given, looks);
        }
        return;
    case ParticleChild::How::AtDeath: {
        // Told particle after particle, not in the order they died.
        std::vector<const ParticleEvent*> deaths;
        for (const ParticleEvent& event : told) {
            if (event.what == What::Death && event.at >= shown) deaths.push_back(&event);
        }
        std::ranges::sort(deaths, {}, [](const ParticleEvent* event) { return std::pair(event->at, event->by); });
        for (const ParticleEvent* event : deaths) begin(state, parent, event->by, zero + event->at, kForever, &event->given, looks);
        return;
    }
    }
}

void ParticleCopies::begin(State& state, const Parent& parent, std::uint64_t by, double at, double stops, const ParticleGiven* given, std::size_t& looks)
{
    const ParticleChild& how = state.child.how;
    if (looks == 0) return;
    if (refuses(how.probability, state.seed, by)) {
        --looks;
        return;
    }
    std::size_t beside = 0, all = 0;
    const auto count = [&](const auto& each) {
        if (each.began > at || each.ends <= at) return;
        ++all;
        beside += each.of == parent.number();
    };
    std::ranges::for_each(state.copies, count);
    std::ranges::for_each(state.over, count);
    looks = less(looks, 1 + (state.copies.size() + state.over.size()) / kCountedALook);
    if (all >= state.most || (given != nullptr && beside >= how.most)) return;
    const double ends = std::min(at + state.span.lasts, stops + state.span.lingers);
    if (ends <= m_clock - state.telling.reach) return (void)state.over.push_back({parent.number(), at, ends});
    if (state.copies.size() >= 2 * kMaxCopies) return;
    looks = less(looks, kLooksACopy);

    Copy copy{.motion = state.model->another(mixed(state.seed ^ by), state.child.frames), .number = ++m_numbers, .of = parent.number(), .by = by,
              .began = at, .stops = stops, .ends = ends, .wasAt = at, .at = at, .follows = parent.motion.alive(), .heritage = {}, .points = {}};
    copy.was = copy.origin = originFrom(state, parent, given != nullptr ? &given->position : nullptr, at);
    if (state.inherits && given != nullptr) inherit(state, copy, parent, *given, at);
    copy.motion.tell(state.telling);
    // Where its way matters; and where it stops before it is brought up to date, or it would never have given anything off.
    if (state.moves || stops <= m_clock) go(state, copy, parent, at, true, looks);
    state.copies.push_back(std::move(copy));
}

void ParticleCopies::bringUp(State& state, Copy& copy, const std::optional<Parent>& parent, Whereabouts* where, std::size_t& looks)
{
    const bool beside = state.child.how.how == ParticleChild::How::Beside;
    if ((state.moves || beside) && !copy.stopped) {
        ParticleVec origin = copy.origin;
        std::optional<ParticleGiven> given;
        if (!parent) {
            copy.stops = std::min(copy.stops, m_clock);
        } else if (beside) {
            copy.stops = std::min(copy.stops, parent->copy->stops);
            origin = originFrom(state, *parent, nullptr, std::min(copy.stops, m_clock));
        } else if (const Whereabouts::Found found = where->find(parent->motion, copy.by, copy.follows, looks); found.known) {
            if (found.alive) {
                copy.follows = *found.alive + 1;
                given = parent->given(*found.alive, copy.heritage.has_value());
            } else {
                const ParticleEvent* const death = found.died ? &parent->motion.told()[*found.died] : nullptr;
                if (death != nullptr) given = death->given;
                copy.stops = std::min(copy.stops, death != nullptr ? parent->zero() + death->at : m_clock);
            }
            if (given) origin = originFrom(state, *parent, &given->position, std::min(copy.stops, m_clock));
        }
        const double at = std::min(copy.stops, m_clock);
        copy.was = std::exchange(copy.origin, origin);
        copy.wasAt = std::exchange(copy.at, at);
        if (given && copy.heritage) inherit(state, copy, *parent, *given, at);
    }
    if (!copy.stopped && copy.stops <= m_clock) {
        copy.ends = std::min(copy.ends, copy.stops + state.span.lingers);
        copy.stopped = true;
        if (copy.heritage) copy.heritage->lives = false;
        go(state, copy, parent, copy.stops, false, looks);
    }
    go(state, copy, parent, m_clock, !copy.stopped, looks);
}

void ParticleCopies::go(State& state, Copy& copy, const std::optional<Parent>& parent, double clock, bool playing, std::size_t& looks) const
{
    looks = less(looks, kLooksACopy);
    const ParticleSystem& system = *state.child.system;
    ParticleSpace space{.toScene = toSceneOf(state, copy), .toLayer = state.toOwn, .points = nullptr, .sound = m_space.sound,
                        .heritage = copy.heritage ? &*copy.heritage : nullptr, .scene = m_space.scene, .lent = m_space.lent};
    // One that stops before now is brought up to then.
    if (const double rate = space.scene.rate; rate > 0 && clock < m_clock) space.scene = space.scene.earlier((m_clock - clock) / rate);
    if (space.toLayer) {
        const ParticleVec back = bounded(applied(*state.toOwn, placeOf(space.toScene), 0) * -1);
        std::ranges::copy(back, space.toLayer->begin() + 12);
    }
    ParticleFactors factors = sized(state.twice, m_factors);
    factors.run.playing = playing;
    const PuppetMatrix fromParent = parent && space.toLayer ? product(*space.toLayer, parent->toScene) : PuppetMatrix{};
    if (const auto from = state.child.how.pointsFrom; from && space.toLayer) {
        const bool beside = state.child.how.how == ParticleChild::How::Beside;
        pointsAtParticles(system, *from, beside ? std::nullopt : std::optional(copy.by), copy.motion, parent ? &parent->motion : nullptr,
                          parent && parent->system.worldSpace ? *space.toLayer : fromParent, factors);
    }
    if (state.pointed && space.toLayer) {
        const std::optional<ParticleVec> pointer = m_pointer ? std::optional(applied(*space.toLayer, applied(m_space.toScene, *m_pointer, 1), 1)) : std::nullopt;
        const ParticlePoints* above = nullptr;
        if (parent && parent->copy == nullptr) above = m_points ? &*m_points : nullptr;
        else if (parent && !parent->copy->points.empty()) above = &parent->copy->points.front();
        ParticlePoints now = particlePoints(system, factors, space, pointer, above, fromParent, &state.points);
        // Those of a parent that is gone stay where they were.
        for (std::size_t i = 0; above == nullptr && !copy.points.empty() && i < kControlPoints; ++i) {
            if (system.pointRules[i].ofParent()) now[i] = copy.points.front()[i];
        }
        for (std::size_t loan = 0; loan < kParticleLoans; ++loan) {
            const std::size_t i = pointOf(ParticleLoan(loan));
            if (!state.points[i] || m_space.points == nullptr || !(*m_space.points)[i]) continue;
            now[i] = product(*space.toLayer, product(m_space.toScene, *(*m_space.points)[i]));
        }
        copy.points.assign(1, now);
        space.points = &copy.points.front();
    }
    copy.motion.advance(std::max(clock - copy.began, 0.0), factors, space, state.share, looks);
}

ParticleVec ParticleCopies::originFrom(const State& state, const Parent& parent, const ParticleVec* place, double at) const
{
    const ParticleVec offset = state.child.how.pose.position;
    if (place != nullptr && parent.system.worldSpace) return bounded(*place + applied(m_space.toScene, applied(state.above, offset, 0), 0));
    const ParticleVec off = applied(state.above, place != nullptr ? *place + offset : offset, 0);
    if (parent.copy == nullptr) return bounded(off);
    const Copy& from = *parent.copy;
    const double by = from.at > from.wasAt ? std::clamp((at - from.wasAt) / (from.at - from.wasAt), 0.0, 1.0) : 1;
    return bounded(mix(from.was, from.origin, by) + (m_children[*state.child.parent].inScene ? applied(m_space.toScene, off, 0) : off));
}

void ParticleCopies::inherit(const State& state, Copy& copy, const Parent& parent, const ParticleGiven& given, double at) const
{
    ParticleGiven own = given;
    const std::optional<PuppetMatrix>& back = parent.system.worldSpace ? state.toOwn : state.fromParent;
    own.velocity = back ? bounded(applied(*back, given.velocity, 0)) : ParticleVec{};
    const double time = state.child.system->startTime + std::max(at - copy.began, 0.0);
    if (!copy.heritage) copy.heritage = ParticleHeritage{own, own, time, time};
    else copy.heritage = ParticleHeritage{copy.heritage->now, own, copy.heritage->nowAt, time};
}

bool ParticleCopies::goesOn() const
{
    return std::ranges::any_of(m_children, [](const State& state) {
        return std::ranges::any_of(state.copies, [](const Copy& copy) { return copy.motion.goesOn(copy.motion.factors()); });
    });
}

bool ParticleCopies::over(double clock) const
{
    return std::ranges::all_of(m_children, [clock](const State& state) {
        return std::ranges::all_of(state.copies, [&](const Copy& copy) {
            const bool gives = !copy.stopped && !copy.motion.finished(copy.motion.time());
            return (!gives && copy.motion.alive() == 0) || copy.ends + state.after <= clock;
        });
    });
}

std::optional<ParticleVec> ParticleCopies::originIn(std::size_t child, const Copy& copy, const ParticleSpace& space) const
{
    const State& state = m_children[child];
    if (!state.inverse || (state.inScene && !space.toLayer)) return std::nullopt;
    return bounded(applied(*state.inverse, state.inScene ? applied(*space.toLayer, copy.origin, 1) : copy.origin, 0));
}

void pointsAtParticles(const ParticleSystem& system, std::size_t from, std::optional<std::uint64_t> itself, const ParticleMotion& motion,
                       const ParticleMotion* other, const PuppetMatrix& toOwn, ParticleFactors& factors)
{
    const bool held = motion.begun() && motion.run().clears == factors.run.clears;
    std::size_t i = 0;
    for (std::size_t point = from; point < kControlPoints; ++point) {
        std::optional<ParticleVec> place;
        if (itself && point == from) {
            place = ParticleVec{};
        } else if (other != nullptr) {
            while (i < other->alive() && itself == other->id(i)) ++i;
            if (i < other->alive()) place = applied(toOwn, other->given(i++, nullptr, false).position, 1);
        }
        if (system.pointRules[point].of != ParticlePointRule::Of::System) continue;
        if (!place && held) place = motion.factors().points[point];
        if (place) factors.points[point] = place;
    }
}

bool SceneParticles::Running::goesOn(const ParticleFactors& factors) const
{
    return motion.goesOn(factors, parent && parent->motion.periodsToCome(factors)) || (factors.rate > 0 && copies.goesOn());
}

bool SceneParticles::Running::finished(double seconds) const
{
    const double rate = motion.factors().rate;
    // Whether something is over: by the last frame, or so long before `seconds` that all that came of it since is over too.
    const auto was = [&](double after, const auto& over) { return over(motion.time()) || (rate > 0 && std::isfinite(after) && over(seconds - after / rate)); };
    if (!key.draws && copies.empty()) return motion.begun();
    const bool again = parent && !was(motion.lasts(), [&](double by) { return parent->motion.periodsOver(by); });
    // One that begins again sets nothing off.
    if (copies.empty()) return motion.finished(seconds, again);
    return was(copies.after(), [&](double by) { return motion.finished(by); }) && copies.over(motion.clockAt(seconds, motion.factors()));
}

} // namespace wallpaperx::we
