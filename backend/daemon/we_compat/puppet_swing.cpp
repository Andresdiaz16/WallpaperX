// SPDX-License-Identifier: GPL-3.0-or-later

#include "puppet_swing.h"

#include "json_document.h"
#include "particle_math.h"
#include "scene.h"
#include "we_numbers.h"
#include "we_read_object.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <ranges>
#include <tuple>
#include <utility>

namespace wallpaperx::we {

namespace {

using std::numbers::pi;
using Vec = std::array<double, 3>;

// Known by the documentation's samples, whose bones are written out: se re (Spring, Rigid physics), r t (Physics rotation, translation), rs rf ri (its
// stiffness, friction, inertia), ge m gd (gravity, its mass and way), s a tp (Tip size, Tip forward angle, where the editor has the tip), la lamin lamax
// (Limit rotation, in radians); the tip lies at the only child, else kTipSize along the bone's x axis.
//
// Known by the documentation's films of them (cape, sword rope, jelly): stiffness is per second squared for each radian, friction per second; friction
// holds a bone against the still scene, not against its parent; the limits count from where the animation has the bone, stop its turn and not its speed,
// and a whole turn is one too; gravity pulls as a weight does, by kGravity for each of mass; of a rope of kinematics, that wind is in units a second.
//
// INFERRED, by the order of the dialog, by its words, or for want of anything against it:
//   ra* ta* ts tf ti tm, lt ltmax, ik*, and m and rf of a rope are its axes, moves, Max distance, Limit torque, Kinematic chain, Mass and Friction
//   inertia is in hundredths, of a turn or a move of its animated place that a bone does not follow; the films fit from a fifth to the whole
//   a move goes by the formula of a turn, a unit for a radian, and gravity pulls a move as much
//   the third number of the tip's way (a) is out of the plane of the child and the picture, which no sample uses
//   the tip's size does not change gravity; a rope's pull is kUnitsPerMetre times a bone's; how it stretches
//   ropes that share bones: the one from furthest up has them, the others hang from the last of them and do not pull back; an end that is held is
//   held also where another rope goes on from it; no sample has a rope at all
//   when the gusts come, and at the first moment everything hangs at rest
constexpr double kGravity = 12;
constexpr double kWholeInertia = 100;
// Where nothing says how far a tip lies.
constexpr double kTipSize = 100;
// Of a rope's pull: so that a part of kTipSize swings as a bone does.
constexpr double kUnitsPerMetre = 100;
// What a rope's parts bear for each of a node's mass, in units per second squared, stretched to twice their length; and one that is not to stretch.
constexpr double kStretchy = 1e6;
constexpr double kTaut = 1e9;
// The most a rope's weight pulls a part off its length in one step, as a share of that length. With some more than twice that, putting the parts back along
// their new ways goes too far each time, and they flip to and fro for ever; so a heavy rope takes a step in several, but no more than so many.
constexpr double kMostPulled = 0.2;
constexpr int kMostSteps = 8;
// Wind comes in gusts, along a rope one part after another.
constexpr double kGustApart = 0.35;

// What keeps the motion steady whatever a file holds: at most so many swings a step that each is still followed.
constexpr double kMostStiffness = 1e5;
constexpr double kMostFriction = 1e4;
constexpr double kMostMass = 1000;
constexpr double kMostWind = 1e4;
constexpr double kMostStrength = 1000;
// Radians and units a second.
constexpr double kMostTurning = 200;
constexpr double kMostMoving = 1e5;

// Nothing seen moves any more: in units a second, and per second squared.
constexpr double kStillSpeed = 0.3;
constexpr double kStillPace = 3;
// Further apart than this is another place, in units.
constexpr double kSamePlace = 1e-6;
// What changed after everything had come to rest did so over this long before the frame, as no frame was drawn for it earlier.
constexpr double kWakes = 1.0 / 30;
// Layers move in steps, at the pace of their keyframes and scripts: the bones take them to come after, by so long, as a jump would whip them the harder
// the shorter the frame it comes in.
constexpr double kFollows = 1.0 / 30;
// The longest hanging down is looked for, in seconds.
constexpr double kSettles = 10;

using Json = nlohmann::ordered_json;

// One bone's settings. What is not written, or null, is as asked for; so is what is of another kind, which `odd` then says.
class Settings {
public:
    explicit Settings(const Json& json) : m_read(json) {}

    bool on(const char* key, bool otherwise)
    {
        const Json& written = m_read.take(key);
        return written.is_boolean() ? written.get<bool>() : other(written, otherwise);
    }
    double number(const char* key, double least, double most, double otherwise)
    {
        const Json& written = m_read.take(key);
        const double value = written.is_number() ? written.get<double>() : NAN;
        return std::isnan(value) ? other(written, otherwise) : std::clamp(value, least, most);
    }
    Vec three(const char* key, const Vec& otherwise)
    {
        const Json& written = m_read.take(key);
        const auto read = written.is_string() ? numberArray<3>(written.get_ref<const std::string&>()) : std::nullopt;
        return read && std::ranges::all_of(*read, [](double n) { return std::isfinite(n); }) ? *read : other(written, otherwise);
    }
    void known(const char* key) { m_read.used(key); }
    // One of another kind, or one that is not known and asks for something.
    bool odd() const
    {
        bool out = m_odd;
        m_read.eachMember([&out](const std::string& key, const Json& value, bool used) {
            out = out || (!used && asksForSomething(key, value, {}));
            return !out;
        });
        return out;
    }

private:
    template <class T> T other(const Json& written, T otherwise)
    {
        m_odd = m_odd || !written.is_null();
        return otherwise;
    }

    ReadObject m_read;
    bool m_odd = false;
};

// Its way, 1 long; `otherwise` for none.
Vec wayOf(const Vec& v, const Vec& otherwise)
{
    const double most = std::max({std::abs(v[0]), std::abs(v[1]), std::abs(v[2])});
    return most > 0 && std::isfinite(most) ? normalized(v * (1 / most)) : otherwise;
}

bool finite(const PuppetMatrix& m)
{
    return std::ranges::all_of(m, [](double n) { return std::isfinite(n); });
}
bool finite(const Vec& v) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); }

bool near(const PuppetMatrix& a, const PuppetMatrix& b)
{
    return std::ranges::equal(a, b, [](double one, double other) { return std::abs(one - other) <= kSamePlace; });
}

// How far about an axis one way is from another, -pi to pi; 0 where either lies along it.
double turnBetween(std::size_t axis, const Vec& from, const Vec& to)
{
    const std::size_t a = (axis + 1) % 3, b = (axis + 2) % 3;
    return std::atan2(from[a] * to[b] - from[b] * to[a], from[a] * to[a] + from[b] * to[b]);
}

// What a spring and its friction make of a place and a speed over one step, exactly.
struct Flow {
    double placeByPlace, placeBySpeed, speedByPlace, speedBySpeed;

    Flow(double stiffness, double friction, double seconds)
    {
        const double half = friction / 2, bent = half * half - stiffness;
        double level, slope;
        if (std::abs(bent) * seconds * seconds < 1e-10) {
            level = std::exp(-half * seconds);
            slope = level * seconds;
        } else if (bent < 0) {
            const double rate = std::sqrt(-bent), left = std::exp(-half * seconds);
            level = left * std::cos(rate * seconds);
            slope = left * std::sin(rate * seconds) / rate;
        } else {
            const double rate = std::sqrt(bent);
            const double slow = std::exp((rate - half) * seconds), quick = std::exp((-rate - half) * seconds);
            level = (slow + quick) / 2;
            slope = (slow - quick) / (2 * rate);
        }
        placeByPlace = level + half * slope;
        placeBySpeed = slope;
        speedByPlace = -stiffness * slope;
        speedBySpeed = level - half * slope;
    }
    void apply(double& place, double& speed) const
    {
        const double was = place;
        place = placeByPlace * was + placeBySpeed * speed;
        speed = speedByPlace * was + speedBySpeed * speed;
    }
};

// The turns about x, then y, then z that take the axes of `from` to those of `to`, whatever either is scaled by.
Vec turnsBetween(const PuppetMatrix& from, const PuppetMatrix& to)
{
    std::array<Vec, 3> turn{};
    for (std::size_t column = 0; column < 12; column += 4) {
        const Vec was = wayOf({from[column], from[column + 1], from[column + 2]}, {}), is = wayOf({to[column], to[column + 1], to[column + 2]}, {});
        for (std::size_t c = 0; c < 3; ++c) turn[c] = turn[c] + is * was[c];
    }
    return {std::atan2(turn[1][2], turn[2][2]), std::asin(std::clamp(-turn[0][2], -1.0, 1.0)), std::atan2(turn[0][1], turn[0][0])};
}

std::size_t placeIn(const std::vector<std::size_t>& bones, std::size_t bone) { return std::size_t(std::ranges::find(bones, bone) - bones.begin()); }

double gust(double seconds, std::size_t part)
{
    const double t = seconds - kGustApart * double(part);
    return 1 + 0.65 * std::sin(2 * pi * 0.26 * t) + 0.1 * std::sin(2 * pi * 0.6 * t);
}

std::optional<BoneSwing::Motion> motionOf(Settings& read, const char* switchedOn, const char* stiffness, const char* friction, const char* inertia,
                                          std::array<const char*, 3> axes, std::array<bool, 3> usual, bool springs)
{
    BoneSwing::Motion out;
    const bool any = read.on(switchedOn, false);
    const double stiff = read.number(stiffness, 0, kMostStiffness, 0);
    out.stiffness = springs ? stiff : 0;
    out.friction = read.number(friction, 0, kMostFriction, 0);
    out.inertia = read.number(inertia, 0, kWholeInertia, 0) / kWholeInertia;
    for (std::size_t axis = 0; axis < 3; ++axis) out.axes[axis] = read.on(axes[axis], usual[axis]);
    return any && std::ranges::contains(out.axes, true) ? std::optional(out) : std::nullopt;
}

} // namespace

BoneSettings readBoneSettings(std::string_view json)
{
    if (json.empty()) return {};
    // Some twenty numbers: one that is far longer than any is not read.
    const auto written = json.size() <= kMaxScenePartBytes ? parseJsonDocument(json, "a bone's settings") : std::unexpected(std::string());
    if (!written || !written->is_object()) return {.swing = std::nullopt, .leftOut = true};
    Settings read(*written);
    const bool springs = read.on("se", false), rigid = read.on("re", false), chain = read.on("ik", false);
    BoneSwing swing;
    swing.turn = motionOf(read, "r", "rs", "rf", "ri", {"rax", "ray", "raz"}, {false, false, true}, springs);
    swing.move = motionOf(read, "t", "ts", "tf", "ti", {"tax", "tay", "taz"}, {true, true, true}, springs);
    swing.furthest = read.number("tm", 0, kMostKept, kTipSize);
    const double mass = read.number("m", 0, kMostMass, 0);
    const Vec down = wayOf(read.three("gd", {0, -1, 0}), {0, -1, 0});
    if (read.on("ge", false) && mass > 0) swing.pull = BoneSwing::Pull{down, mass};
    swing.forward = wayOf(read.three("a", {1, 0, 0}), {1, 0, 0});
    swing.size = read.number("s", 0, kMostKept, 0);
    const Vec least = read.three("lamin", {-pi, -pi, -pi}), most = read.three("lamax", {pi, pi, pi});
    if (read.on("la", false)) {
        swing.limits.emplace();
        for (std::size_t axis = 0; axis < 3; ++axis) std::tie((*swing.limits)[0][axis], (*swing.limits)[1][axis]) = std::minmax({least[axis], most[axis]});
    }
    const double mostTorque = read.number("ltmax", 0, kMostKept, kMostKept);
    if (read.on("lt", false) && mostTorque < kMostKept) swing.mostTorque = mostTorque;
    read.known("tp");

    const std::size_t depth = std::size_t(read.number("ikd", 0, double(kMaxPuppetBones), 2));
    const bool hangs = read.on("ikg", true), stretches = read.on("ikse", true), free = read.on("ikce", false), rope = read.on("ikcp", false);
    const double friction = read.number("rf", 0, kMostFriction, 0);
    // Of inverse kinematics; what the last is, is not known. INFERRED: these alone ask for nothing, as the limb's last bone has `ik`.
    for (const char* key : {"ikr", "ikrd", "ikrmin", "ikrmax"}) read.known(key);
    const bool usual = read.number("ikcpn", -kMostKept, kMostKept, 1) == 1;
    BoneSettings out{.swing = std::nullopt, .leftOut = read.odd()};
    if (chain) {
        // What a rope does not go by. The dialog leaves a plain turn and limits of a whole one switched on, which ask for nothing more of it.
        const bool springy = swing.turn && (swing.turn->stiffness > 0 || swing.turn->axes[0] || swing.turn->axes[1]);
        constexpr double kRounded = 1e-4;
        const bool limited = swing.limits && ((*swing.limits)[0][2] > -pi + kRounded || (*swing.limits)[1][2] < pi - kRounded);
        out.reaches = !rope;
        out.leftOut = out.leftOut || (rope && (!usual || springy || swing.move || limited || swing.mostTorque));
        swing.turn = swing.move = std::nullopt;
        if (rope) swing.rope = BoneSwing::Rope{depth, stretches && !free, free, hangs ? mass : 0, friction};
    } else {
        // A motion of a kind that none of the three switches says is left out.
        const bool kind = springs || rigid;
        out.reaches = free;
        out.leftOut = out.leftOut || (!kind && (swing.turn || swing.move));
        if (!kind) swing.turn = swing.move = std::nullopt;
    }
    if (swing.turn || swing.move || swing.rope) out.swing = swing;
    return out;
}

SwingPlan swingPlan(std::span<const PuppetBone> bones)
{
    SwingPlan out;
    const auto endOf = [&](std::size_t bone) { return bones[bone].swing && bones[bone].swing->rope ? &*bones[bone].swing->rope : nullptr; };
    // What each end asks for: as many bones as it says, first to last, but none above another end that is held.
    std::vector<std::vector<std::size_t>> asked;
    // Below the first of some rope as it was asked for.
    std::vector<bool> asks(bones.size());
    for (std::size_t end = 0; end < bones.size(); ++end) {
        const BoneSwing::Rope* const how = endOf(end);
        if (how == nullptr) continue;
        std::vector<std::size_t> chain{end};
        std::optional<std::size_t> cut;
        for (std::size_t left = how->bones; left > 0 && bones[chain.back()].parent; --left) {
            chain.push_back(*bones[chain.back()].parent);
            const BoneSwing::Rope* const above = endOf(chain.back());
            if (!cut && above != nullptr && !above->freeEnd && above->bones > 0 && bones[chain.back()].parent) cut = chain.size();
        }
        if (chain.size() < 2) {
            out.leftOut = true;
            continue;
        }
        if (chain.size() > 2 || how->freeEnd) {
            for (std::size_t i = 0; i + 1 < chain.size(); ++i) asks[chain[i]] = true;
        }
        chain.resize(cut.value_or(chain.size()));
        std::ranges::reverse(chain);
        asked.push_back(std::move(chain));
    }
    // From furthest up first, so that whoever has a bone has all that is asked for between that and its own first.
    std::ranges::sort(asked, {}, [&](const std::vector<std::size_t>& chain) {
        return std::tuple(chain.front(), bones.size() - chain.size(), !endOf(chain.back())->freeEnd, chain.back());
    });

    // By place in out.ropes.
    std::vector<std::optional<std::size_t>> owner(bones.size());
    for (std::vector<std::size_t>& chain : asked) {
        const BoneSwing::Rope& how = *endOf(chain.back());
        if (const auto by = owner[chain.back()]) {
            // It swings as part of that rope, by the settings that one's end has.
            const BoneSwing::Rope& theirs = *endOf(out.ropes[*by].bones.back());
            out.leftOut = out.leftOut || how.mass != theirs.mass || how.friction != theirs.friction || how.stretches != theirs.stretches;
            continue;
        }
        const auto own = std::ranges::find_if(chain, [&](std::size_t bone) { return !owner[bone]; });
        const bool hung = own != chain.begin();
        if (hung) chain.erase(chain.begin(), own - 1);
        // Both of its bones stay where the animation has them, as they do without it.
        if (!hung && chain.size() == 2 && !how.freeEnd) continue;
        for (const std::size_t bone : chain) {
            if (!owner[bone]) owner[bone] = out.ropes.size();
        }
        out.ropes.push_back({std::move(chain), hung});
    }
    for (std::size_t bone = 0; bone < bones.size(); ++bone) {
        const bool swings = bones[bone].swing && (bones[bone].swing->turn || bones[bone].swing->move);
        if (swings && !owner[bone]) out.free.push_back(bone);
        // A rope's bones have no spring of their own.
        out.leftOut = out.leftOut || (owner[bone] ? swings : asks[bone]);
    }
    return out;
}

// One of `seconds` that ends `by` of the way from `from`, the drive as it was, to `to`. `settles`: they only look for where they hang.
struct PuppetSwing::Step {
    const Was& from;
    const Drive& to;
    double seconds;
    double by;
    bool settles;

    double now() const { return std::lerp(from.seconds, to.seconds, by); }
    PuppetMatrix local(std::size_t bone) const { return settles ? to.local[bone] : between(from.local[bone], to.local[bone], by); }
};

PuppetSwing::Turned::Turned(const Vec& angles)
{
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (angles[axis] == 0) continue;
        m_cosines[axis] = std::cos(angles[axis]);
        m_sines[axis] = std::sin(angles[axis]);
    }
}

Vec PuppetSwing::Turned::operator()(Vec v) const
{
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (m_sines[axis] == 0 && m_cosines[axis] == 1) continue;
        const std::size_t a = (axis + 1) % 3, b = (axis + 2) % 3;
        const double before = v[a];
        v[a] = m_cosines[axis] * before - m_sines[axis] * v[b];
        v[b] = m_sines[axis] * before + m_cosines[axis] * v[b];
    }
    return v;
}

PuppetMatrix PuppetSwing::Turned::axesOf(PuppetMatrix m) const
{
    for (std::size_t column = 0; column < 12; column += 4) {
        const Vec turned = (*this)({m[column], m[column + 1], m[column + 2]});
        std::ranges::copy(turned, m.begin() + std::ptrdiff_t(column));
    }
    return m;
}

PuppetSwing::Air PuppetSwing::airOf(const Vec& gravityDirection, double gravityStrength, bool windOn, const Vec& windDirection, double windStrength)
{
    const auto strong = [](double strength, double most) { return std::isfinite(strength) ? std::clamp(strength, -most, most) : 0.0; };
    return {wayOf(gravityDirection, {}) * (strong(gravityStrength, kMostStrength) * kGravity * kUnitsPerMetre),
            windOn ? wayOf(windDirection, {}) * strong(windStrength, kMostWind) : Vec{}};
}

PuppetSwing::Pulls PuppetSwing::pullsOn(const Rope& rope, const Air& air) const
{
    const BoneSwing::Rope& how = settingsOf(rope);
    if (looseOf(rope) == 0) return {};
    return {air.gravity * how.mass, air.wind * how.friction};
}

PuppetSwing::PuppetSwing(std::vector<PuppetBone> given) : m_bones(std::move(given))
{
    const std::vector<PuppetBone>& bones = m_bones;
    std::vector<Moved>& moved = m_moved;
    moved.resize(bones.size());
    SwingPlan plan = swingPlan(bones);
    for (SwingPlan::Rope& each : plan.ropes) {
        const Rope& rope = m_ropes.emplace_back(Rope{.of = std::move(each)});
        for (std::size_t i = rope.own(); i < rope.of.bones.size(); ++i) {
            moved[rope.of.bones[i]] = {Moved::Kind::Rope, m_ropes.size() - 1};
        }
    }
    for (const std::size_t bone : plan.free) {
        moved[bone] = {Moved::Kind::Free, m_free.size()};
        m_free.push_back({.bone = bone});
    }

    // Each bone's children: how many, the last one's place and how far the furthest is; and how far what hangs from it reaches.
    struct Below {
        std::size_t count = 0;
        Vec last{};
        double furthest = 0;
        double reach = 0;
    };
    std::vector<Below> below(bones.size());
    for (std::size_t bone = bones.size(); bone-- > 0;) {
        Below& own = below[bone];
        const double size = own.furthest > 0 ? own.furthest : kTipSize;
        own.reach = std::max(own.reach, size);
        if (moved[bone].kind == Moved::Kind::Free) {
            const BoneSwing& how = *bones[bone].swing;
            const Vec way = own.count == 1 ? wayOf(own.last, {1, 0, 0}) : Vec{1, 0, 0};
            const Vec side = wayOf(cross({0, 0, 1}, way), {0, 1, 0});
            const Vec forward = way * how.forward[0] + side * how.forward[1] + cross(way, side) * how.forward[2];
            Free& free = m_free[moved[bone].index];
            free.tip = forward * (how.size > 0 ? how.size : size);
            free.reach = own.reach;
        }
        if (!bones[bone].parent) continue;
        // As the figure is put together: a mesh at rest may hold its parts apart.
        const Vec place = placeOf(bones[bone].posed);
        const double far = length(place);
        Below& above = below[*bones[bone].parent];
        above.last = above.count++ == 0 || far > above.furthest ? place : above.last;
        above.furthest = std::max(above.furthest, far);
        above.reach = std::max(above.reach, far + own.reach);
    }

    std::vector<bool> needed(bones.size());
    for (std::size_t bone = bones.size(); bone-- > 0;) {
        needed[bone] = needed[bone] || moved[bone].kind != Moved::Kind::Held;
        if (needed[bone] && bones[bone].parent) needed[*bones[bone].parent] = true;
    }
    for (std::size_t bone = 0; bone < bones.size(); ++bone) {
        if (!needed[bone]) continue;
        const Moved& how = moved[bone];
        if (how.kind == Moved::Kind::Rope && m_ropes[how.index].of.bones[m_ropes[how.index].own()] != bone) continue;
        m_order.push_back({bone, how});
    }
    m_scene.resize(bones.size());
    m_aims.resize(bones.size());
    m_swung.resize(bones.size());
}

bool PuppetSwing::advance(const Drive& drive)
{
    if (!finite(drive.layer) || !std::ranges::all_of(drive.local, [](const PuppetMatrix& m) { return finite(m); })) {
        m_was.reset();
        rest();
        std::ranges::copy(drive.local, m_swung.begin());
        return true;
    }
    const double elapsed = m_was ? drive.seconds - m_was->seconds : 0;
    if (!m_was || elapsed < -kLongestGap) {
        begin(drive);
    } else if (elapsed <= 0) {
        // What a scene that stands is changed to moves them once it goes on: m_was still has how it was before.
        if (m_resting && !still(drive)) m_resting = false;
        place(drive.local);
        return false;
    } else if (elapsed > kLongestGap && !m_resting) {
        settle(drive);
    } else {
        const bool same = still(drive);
        if (same && m_resting) {
            m_was->seconds = drive.seconds;
            place(drive.local);
            return true;
        }
        if (m_resting) {
            m_was->seconds = std::max(m_was->seconds, drive.seconds - kWakes);
            m_resting = false;
        }
        if (m_stepped) {
            m_free = m_stepped->free;
            m_ropes = m_stepped->ropes;
            m_layer = m_stepped->layer;
            m_driven = m_stepped->driven;
        }
        double at = m_stepped ? m_stepped->seconds : m_was->seconds;
        const double span = drive.seconds - m_was->seconds;
        for (; drive.seconds - at > kStep * (1 - 1e-6); at += kStep) step({*m_was, drive, kStep, std::min((at + kStep - m_was->seconds) / span, 1.0), false});
        const double left = drive.seconds - at;
        if (!m_stepped) m_stepped.emplace();
        m_stepped->seconds = at;
        m_stepped->free = m_free;
        m_stepped->ropes = m_ropes;
        m_stepped->layer = m_layer;
        m_stepped->driven = m_driven;
        if (left > kStep * 1e-3) step({*m_was, drive, left, 1, false});
        const bool blows = drive.animated && std::ranges::any_of(m_ropes, [&](const Rope& rope) { return pullsOn(rope, drive.air).gusty != Vec{}; });
        if (same && !blows && m_speed < kStillSpeed && m_pace < kStillPace) rest();
    }
    if (!sound()) begin(drive);
    m_was->seconds = drive.seconds;
    take(drive);
    show(drive.local);
    return true;
}

void PuppetSwing::take(const Drive& drive)
{
    m_was->layer = drive.layer;
    m_was->local.assign(drive.local.begin(), drive.local.end());
    m_was->animated = drive.animated;
    m_was->air = drive.air;
}

template <class Change> void PuppetSwing::change(std::size_t bone, Change&& of)
{
    const Moved& how = m_moved[bone];
    if (!m_was || how.kind == Moved::Kind::Held) return;
    const auto each = [&](std::vector<Free>& free, std::vector<Rope>& ropes) {
        if (how.kind == Moved::Kind::Free) of(free[how.index]);
        else of(ropes[how.index]);
    };
    each(m_free, m_ropes);
    if (m_stepped) each(m_stepped->free, m_stepped->ropes);
}

PuppetSwing::Yields PuppetSwing::yields(std::size_t bone) const
{
    const Moved& how = m_moved[bone];
    if (how.kind == Moved::Kind::Held) return {};
    if (how.kind == Moved::Kind::Rope) {
        const Rope& rope = m_ropes[how.index];
        const std::size_t at = placeIn(rope.of.bones, bone);
        return {rope.of.bones[rope.own()], at > 0 && at <= looseOf(rope), {}, true};
    }
    const BoneSwing& swing = *m_bones[bone].swing;
    return {bone, swing.move && std::ranges::contains(swing.move->axes, true), swing.turn ? swing.turn->axes : std::array<bool, 3>{}};
}

PuppetMatrix PuppetSwing::sceneOf(std::optional<std::size_t> bone, std::span<const PuppetMatrix> places) const
{
    if (!bone) return m_layer;
    PuppetMatrix out = places[*bone];
    for (auto above = m_bones[*bone].parent; above; above = m_bones[*above].parent) out = product(places[*above], out);
    return product(m_layer, out);
}

std::optional<std::size_t> PuppetSwing::looseAt(const Rope& rope, std::size_t bone) const
{
    const std::size_t at = placeIn(rope.of.bones, bone);
    if (!m_was->animated || rope.place.empty() || at == 0 || at > looseOf(rope)) return std::nullopt;
    return at;
}

void PuppetSwing::hold(std::size_t bone, std::span<const PuppetMatrix> places)
{
    const PuppetMatrix &local = places[bone], scene = sceneOf(bone, places);
    if (!m_was || !finite(scene) || !finite(local)) return;
    const PuppetMatrix& rest = m_was->local[bone];
    const Vec by = placeOf(local) - placeOf(rest), turn = turnsBetween(rest, local);
    const auto to = [this](double& is, double wanted) {
        m_resting = m_resting && std::abs(is - wanted) <= kSamePlace;
        is = wanted;
    };
    change(bone, Overloaded{
        [&](Free& free) {
            const BoneSwing& how = *m_bones[bone].swing;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                if (how.move && how.move->axes[axis]) to(free.move.by[axis], by[axis]);
                if (how.turn && how.turn->axes[axis]) to(free.turn.by[axis], turn[axis]);
            }
            free.turned = Turned(free.turn.by);
        },
        [&](Rope& rope) {
            const auto at = looseAt(rope, bone);
            for (std::size_t axis = 0; at && axis < 3; ++axis) to(rope.place[*at][axis], scene[12 + axis]);
        }});
}

void PuppetSwing::push(std::size_t bone, const Vec& way, const Vec& turn, std::span<const PuppetMatrix> places)
{
    const auto back = affineInverse(sceneOf(m_bones[bone].parent, places));
    const Vec own = back ? applied(*back, way, 0) : Vec{};
    if (!finite(way) || !finite(turn) || !finite(own)) return;
    const auto faster = [this](double& speed, double by) {
        m_resting = m_resting && by == 0;
        speed += by;
    };
    change(bone, Overloaded{
        [&](Free& free) {
            const BoneSwing& how = *m_bones[bone].swing;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                if (how.move && how.move->axes[axis]) faster(free.move.speed[axis], own[axis]);
                if (how.turn && how.turn->axes[axis]) faster(free.turn.speed[axis], turn[axis]);
            }
        },
        [&](Rope& rope) {
            const auto at = looseAt(rope, bone);
            for (std::size_t axis = 0; at && axis < 3; ++axis) faster(rope.speed[*at][axis], way[axis]);
        }});
}

void PuppetSwing::reset(std::span<const std::size_t> bones, const Drive& drive)
{
    if (!m_was || bones.empty()) return;
    const auto isReset = [&](const Placed& each) {
        return each.moved.kind != Moved::Kind::Held && std::ranges::any_of(bones, [&](std::size_t bone) { return m_moved[bone] == each.moved; });
    };
    const bool whole = std::ranges::all_of(m_order, [&](const Placed& each) { return each.moved.kind == Moved::Kind::Held || isReset(each); });
    if (whole) {
        m_resting = m_resting && near(m_layer, drive.layer);
        m_stepped.reset();
        // advance() did not, where it was at that moment already.
        take(drive);
        m_layer = m_driven = drive.layer;
    }
    const auto to = [this](Vec& is, const Vec& wanted) {
        m_resting = m_resting && length(is - wanted) <= kSamePlace;
        is = wanted;
    };
    const std::vector<PuppetMatrix> before = m_scene;
    const auto local = [this](std::size_t bone) -> const PuppetMatrix& { return m_was->local[bone]; };
    // Those elsewhere in the scene by now, parents first: so that each is laid where what it hangs from has come to lie.
    std::vector<bool> changed(m_bones.size());
    for (const Placed& each : m_order) {
        const std::size_t bone = each.bone;
        const auto parent = m_bones[bone].parent;
        const bool rests = isReset(each);
        if (!whole && !rests && !(parent && changed[*parent])) continue;
        const PuppetMatrix& above = parent ? m_scene[*parent] : m_layer;
        changed[bone] = true;
        switch (each.moved.kind) {
        case Moved::Kind::Held:
            // One a script holds in the scene has another place on what it hangs from, now that this lies elsewhere.
            m_was->local[bone] = drive.local[bone];
            m_scene[bone] = product(above, local(bone));
            break;
        case Moved::Kind::Free:
            change(bone, Overloaded{
                [&](Free& free) {
                    for (Off* off : {&free.turn, &free.move}) {
                        if (rests) to(off->by, {}), to(off->speed, {});
                    }
                    if (rests) free.turned = {};
                    free.was = aimOf(free, above, affineInverse(above), local(bone));
                },
                [](Rope&) {}});
            m_scene[bone] = product(above, swungFrom(m_free[each.moved.index], local(bone)));
            break;
        case Moved::Kind::Rope: {
            const Rope& now = m_ropes[each.moved.index];
            aim(now, above, local);
            const std::vector<std::size_t>& parts = now.of.bones;
            const auto back = parent ? affineInverse(before[*parent]) : std::nullopt;
            const PuppetMatrix along = back ? product(above, *back) : PuppetMatrix{};
            const Vec off = now.of.hung ? placeOf(above) - placeOf(m_aims[parts.front()]) : Vec{};
            change(bone, Overloaded{
                [](Free&) {},
                [&](Rope& rope) {
                    // One without places has none that its numbers would bear.
                    for (std::size_t i = 0; i < rope.place.size(); ++i) {
                        const bool held = i + 1 == rope.place.size() && !settingsOf(rope).freeEnd;
                        if (rests || !back) {
                            to(rope.place[i], placeOf(m_aims[parts[i]]) + (held ? Vec{} : off));
                            to(rope.speed[i], {});
                        } else {
                            to(rope.place[i], applied(along, rope.place[i], 1));
                            rope.speed[i] = applied(along, rope.speed[i], 0);
                        }
                    }
                }});
            hang(now, m_was->animated);
            for (std::size_t i = now.own(); i < parts.size(); ++i) changed[parts[i]] = true;
            break;
        }
        }
    }
    show(drive.local);
}

void PuppetSwing::begin(const Drive& drive)
{
    const auto reset = [this] {
        for (Free& free : m_free) free.turn = free.move = {}, free.turned = {}, free.was.at = {};
        for (Rope& rope : m_ropes) rope.place.clear(), rope.length.clear();
    };
    reset();
    settle(drive);
    if (sound()) return;
    // Nothing the numbers bear: as the animations have them, until the drive changes.
    reset();
    rest();
}

void PuppetSwing::rest()
{
    m_resting = true;
    m_stepped.reset();
}

void PuppetSwing::settle(const Drive& drive)
{
    m_stepped.reset();
    m_was = Was{drive.seconds, drive.layer, {drive.local.begin(), drive.local.end()}, drive.animated, drive.air};
    for (Free& free : m_free) free.turn.speed = free.move.speed = {};
    for (Rope& rope : m_ropes) std::ranges::fill(rope.speed, Vec{});
    for (int left = int(kSettles / kStep); left > 0; --left) {
        step({*m_was, drive, kStep, 1, true});
        if (!sound() || (m_speed < kStillSpeed && m_pace < kStillPace)) break;
    }
    // The next frame says whether it stays so.
    m_resting = false;
}

void PuppetSwing::step(const Step& step)
{
    m_speed = m_pace = 0;
    if (step.settles) {
        m_layer = m_driven = step.to.layer;
    } else {
        // Exactly what follows something that goes evenly.
        const double left = std::exp(-step.seconds / kFollows);
        for (std::size_t i = 0; i < m_layer.size(); ++i) {
            const double goal = std::lerp(step.from.layer[i], step.to.layer[i], step.by);
            const double behind = (goal - m_driven[i]) * kFollows / step.seconds;
            m_layer[i] = goal - behind + (m_layer[i] - m_driven[i] + behind) * left;
            m_driven[i] = goal;
        }
    }
    for (const Placed& each : m_order) {
        const auto parent = m_bones[each.bone].parent;
        const PuppetMatrix& above = parent ? m_scene[*parent] : m_layer;
        switch (each.moved.kind) {
        case Moved::Kind::Held: m_scene[each.bone] = product(above, step.local(each.bone)); break;
        case Moved::Kind::Free: stepFree(m_free[each.moved.index], step, above); break;
        case Moved::Kind::Rope: stepRope(m_ropes[each.moved.index], step, above); break;
        }
    }
}

// The same forwards and backwards in time, so that what is left of the length of a step is its square: half of what pulls and slows the bone, then
// all that what moves it did, then the other half.
void PuppetSwing::stepFree(Free& free, const Step& step, const PuppetMatrix& above)
{
    const BoneSwing& how = *m_bones[free.bone].swing;
    const PuppetMatrix local = step.local(free.bone);
    const double half = step.seconds / 2;
    // Everything is reckoned in its parent's space; a parent that lies flat has none to bring the scene into.
    const std::optional<PuppetMatrix> back = affineInverse(above);
    Free::Aim now = aimOf(free, above, back, local);
    if (step.settles) free.was = now;
    const Free::Aim& was = free.was;
    const bool held = back && !step.settles;
    // Where something that was at `place` in its parent's space is in that now, had it stayed in the scene.
    const auto stayed = [&](const Vec& place) { return applied(*back, applied(was.above, place, 1), 1); };
    const auto friction = [&](const BoneSwing::Motion& motion, double pulled) {
        return step.settles ? std::max(motion.friction, 2 * std::sqrt(motion.stiffness + pulled)) : motion.friction;
    };
    const auto measure = [&](const Off& before, Off& after, double reach) {
        const Vec speed = (after.by - before.by) * (1 / step.seconds);
        m_speed = std::max(m_speed, length(speed) * reach);
        m_pace = std::max(m_pace, length(after.speed - before.speed) * reach / step.seconds);
    };

    if (how.move) {
        Off& off = free.move;
        const Off before = off;
        const double weight = how.pull ? how.pull->mass * kGravity * half : 0;
        const Flow flow(how.move->stiffness, friction(*how.move, 0), half);
        const auto each = [&](auto&& of) {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                if (how.move->axes[axis]) of(axis);
            }
        };
        each([&](std::size_t axis) {
            off.speed[axis] += was.pull[axis] * weight;
            flow.apply(off.by[axis], off.speed[axis]);
        });
        if (held) {
            const Vec behind = stayed(was.rest + off.by) - now.rest - off.by;
            each([&](std::size_t axis) {
                off.by[axis] += how.move->inertia * behind[axis];
                off.speed[axis] += how.move->friction * behind[axis];
            });
        }
        each([&](std::size_t axis) {
            flow.apply(off.by[axis], off.speed[axis]);
            off.speed[axis] = std::clamp(off.speed[axis] + now.pull[axis] * weight, -kMostMoving, kMostMoving);
        });
        if (const double far = length(off.by); far > how.furthest) {
            const Vec way = off.by * (1 / far);
            off.by = way * how.furthest;
            off.speed = off.speed - way * std::max(dot(off.speed, way), 0.0);
        }
        measure(before, off, 1);
    }
    now.at = now.rest + free.move.by;

    if (how.turn) {
        Off& off = free.turn;
        const Off before = off;
        const double strongest = how.mostTorque.value_or(kMostKept);
        // As strong for a tip of any size.
        const double weight = how.pull ? std::min(how.pull->mass * kGravity, strongest) : 0;
        const double slows = friction(*how.turn, weight);
        const Flow flow(how.turn->stiffness, slows, half);
        const auto each = [&](auto&& of) {
            for (std::size_t axis = 0; axis < 3; ++axis) {
                if (how.turn->axes[axis]) of(axis);
            }
        };
        const auto fall = [&](const Free::Aim& aim) {
            if (weight == 0) return;
            const Vec lean = cross(wayOf(free.turned(aim.tip), {}), wayOf(aim.pull, {}));
            each([&](std::size_t axis) { off.speed[axis] += lean[axis] * weight * half; });
        };
        const auto go = [&](std::size_t axis) {
            const double bends = how.turn->stiffness * std::abs(off.by[axis]);
            if (bends > strongest) Flow(strongest / std::abs(off.by[axis]), slows, half).apply(off.by[axis], off.speed[axis]);
            else flow.apply(off.by[axis], off.speed[axis]);
        };
        fall(was);
        each(go);
        if (held) {
            const Vec stood = applied(*back, applied(was.above, was.tip, 0), 0);
            each([&](std::size_t axis) {
                const double behind = turnBetween(axis, now.tip, stood);
                // No faster than that force could turn it against its friction.
                const double most = how.mostTorque ? strongest / std::max(slows, 1.0) * step.seconds : kMostKept;
                off.by[axis] += std::clamp(how.turn->inertia * behind, -most, most);
                off.speed[axis] += std::clamp(slows * behind, -strongest * step.seconds, strongest * step.seconds);
            });
        }
        each(go);
        free.turned = Turned(off.by);
        fall(now);
        each([&](std::size_t axis) {
            off.speed[axis] = std::clamp(off.speed[axis], -kMostTurning, kMostTurning);
            if (how.limits) {
                const double least = (*how.limits)[0][axis], most = (*how.limits)[1][axis];
                off.by[axis] = std::clamp(off.by[axis], least, most);
            }
        });
        measure(before, off, free.reach);
        if (how.limits) free.turned = Turned(off.by);
        else each([&](std::size_t axis) { off.by[axis] = std::remainder(off.by[axis], 2 * pi); });
    }
    free.was = now;
    m_scene[free.bone] = product(above, swungFrom(free, local));
}

PuppetSwing::Free::Aim PuppetSwing::aimOf(const Free& free, const PuppetMatrix& above, const std::optional<PuppetMatrix>& back, const PuppetMatrix& local) const
{
    const BoneSwing& how = *m_bones[free.bone].swing;
    const Vec rest = placeOf(local);
    return {above, rest, rest + free.move.by, applied(local, free.tip, 0), back && how.pull ? applied(*back, how.pull->direction, 0) : Vec{}};
}

PuppetMatrix PuppetSwing::swungFrom(const Free& free, const PuppetMatrix& local)
{
    PuppetMatrix out = free.turned.axesOf(local);
    for (std::size_t axis = 0; axis < 3; ++axis) out[12 + axis] += free.move.by[axis];
    return out;
}

template <class Local> void PuppetSwing::aim(const Rope& rope, const PuppetMatrix& above, Local&& local)
{
    const std::vector<std::size_t>& bones = rope.of.bones;
    // The rope it hangs from has left there where the animation has the first.
    if (!rope.of.hung) m_aims[bones.front()] = product(above, local(bones.front()));
    for (std::size_t i = 1; i < bones.size(); ++i) m_aims[bones[i]] = product(m_aims[bones[i - 1]], local(bones[i]));
}

void PuppetSwing::hang(const Rope& rope, bool animated)
{
    const std::vector<std::size_t>& bones = rope.of.bones;
    const std::size_t last = bones.size() - 1;
    if (!animated || rope.place.empty()) {
        for (std::size_t i = rope.own(); i <= last; ++i) m_scene[bones[i]] = m_aims[bones[i]];
        return;
    }
    double turn = 0;
    for (std::size_t i = 0; i <= last; ++i) {
        const PuppetMatrix& aim = m_aims[bones[i]];
        if (i < last) turn = turnBetween(2, placeOf(m_aims[bones[i + 1]]) - placeOf(aim), rope.place[i + 1] - rope.place[i]);
        else if (!settingsOf(rope).freeEnd) turn = 0;
        if (i < rope.own()) continue;
        PuppetMatrix& out = m_scene[bones[i]] = Turned({0, 0, turn}).axesOf(aim);
        // What the wind blows towards the eye only shortens it.
        out[12] = rope.place[i][0];
        out[13] = rope.place[i][1];
    }
}

void PuppetSwing::stepRope(Rope& rope, const Step& step, const PuppetMatrix& above)
{
    const BoneSwing::Rope& how = settingsOf(rope);
    const std::vector<std::size_t>& bones = rope.of.bones;
    const std::size_t last = bones.size() - 1, loose = looseOf(rope);
    aim(rope, above, [&step](std::size_t bone) { return step.local(bone); });
    rope.length.resize(last);
    double all = 0;
    for (std::size_t i = 1; i <= last; ++i) {
        rope.length[i - 1] = length(placeOf(m_aims[bones[i]]) - placeOf(m_aims[bones[i - 1]]));
        all += rope.length[i - 1];
    }
    if (rope.place.empty() || !step.to.animated) {
        rope.place.resize(last + 1);
        rope.speed.assign(last + 1, Vec{});
        for (std::size_t i = 0; i <= last; ++i) rope.place[i] = placeOf(m_aims[bones[i]]);
    }
    if (!step.to.animated) {
        hang(rope, false);
        return;
    }
    const Pulls pulls = pullsOn(rope, step.to.air);
    // As a hanging chain comes to rest the soonest; and one that nothing pulls does too.
    const double calms = std::max(2.4 * std::sqrt(length(pulls.steady + pulls.gusty) / std::max(all, 1.0)), 1.0);
    double pulled = 0;
    for (std::size_t i = 0; i < last; ++i) pulled = std::max(pulled, double(last - i) / rope.length[i]);
    pulled *= length(pulls.steady + pulls.gusty) * step.seconds * step.seconds;
    const int steps = pulled > 0 ? int(std::clamp(std::ceil(std::sqrt(pulled / kMostPulled)), 1.0, double(kMostSteps))) : 1;
    const double seconds = step.seconds / steps;
    const Glide glide(seconds, step.settles ? calms : how.friction);
    const Vec first = rope.place.front(), end = rope.place.back();
    const Vec firstTo = placeOf(rope.of.hung ? above : m_aims[bones.front()]), endTo = placeOf(m_aims[bones.back()]);
    m_pulled.assign(loose + 1, pulls.steady);
    if (pulls.gusty != Vec{}) {
        for (std::size_t i = 1; i <= loose; ++i) m_pulled[i] = pulls.steady + pulls.gusty * gust(step.now(), i);
    }
    for (int n = 1; n <= steps; ++n) {
        rope.before = rope.place;
        for (std::size_t i = 1; i <= loose; ++i) {
            // By the speed at the end of the step, as it is read back below from how far each went.
            rope.place[i] = rope.before[i] + (rope.speed[i] * glide.left + m_pulled[i] * glide.span) * seconds;
        }
        rope.place.front() = mix(first, firstTo, double(n) / steps);
        if (!how.freeEnd) rope.place.back() = mix(end, endTo, double(n) / steps);
        // Taken in several, each is short enough for once.
        straighten(rope, 1 / ((how.stretches ? kStretchy : kTaut) * seconds * seconds), !how.freeEnd, steps > 1 ? 1 : 3);
        for (std::size_t i = 1; i <= loose; ++i) {
            Vec now = (rope.place[i] - rope.before[i]) * (1 / seconds);
            if (const double fast = length(now); fast > kMostMoving) now = now * (kMostMoving / fast);
            m_speed = std::max(m_speed, length(now));
            m_pace = std::max(m_pace, length(now - rope.speed[i]) / seconds);
            rope.speed[i] = now;
        }
    }
    hang(rope, true);
}

// All parts at once: each pulls only on the next, so the pulls that give every part its length are three diagonals to solve for. `times`: along the
// ways as the time before left them.
void PuppetSwing::straighten(Rope& rope, double give, bool endHeld, int times)
{
    const std::size_t parts = rope.length.size();
    const auto loose = [&](std::size_t i) { return i == 0 || (endHeld && i == parts) ? 0.0 : 1.0; };
    rope.ways.resize(parts);
    rope.rows.assign(parts, {});
    for (int time = 0; time < times; ++time) {
        for (std::size_t i = 0; i < parts; ++i) rope.ways[i] = wayOf(rope.place[i + 1] - rope.place[i], {0, -1, 0});
        for (std::size_t i = 0; i < parts; ++i) {
            const double far = dot(rope.ways[i], rope.place[i + 1] - rope.place[i]);
            const double yields = give * rope.length[i];
            const double left = i > 0 ? -loose(i) * dot(rope.ways[i - 1], rope.ways[i]) : 0;
            Row& row = rope.rows[i];
            const Row above = i > 0 ? rope.rows[i - 1] : Row{};
            const double diagonal = std::max(loose(i) + loose(i + 1) + yields - left * above.beside, 1e-9);
            const double wants = -(far - rope.length[i]) - yields * row.pull - left * above.asked;
            const double right = i + 1 < parts ? -loose(i + 1) * dot(rope.ways[i], rope.ways[i + 1]) : 0;
            row.beside = right / diagonal;
            row.asked = wants / diagonal;
        }
        double after = 0;
        for (std::size_t i = parts; i-- > 0;) {
            const double pull = rope.rows[i].asked - rope.rows[i].beside * after;
            after = pull;
            rope.rows[i].pull += pull;
            rope.place[i + 1] = rope.place[i + 1] + rope.ways[i] * (loose(i + 1) * pull);
            rope.place[i] = rope.place[i] - rope.ways[i] * (loose(i) * pull);
        }
    }
}

void PuppetSwing::place(std::span<const PuppetMatrix> local)
{
    for (std::size_t bone = 0; bone < local.size(); ++bone) {
        if (!m_was->animated || m_moved[bone].kind != Moved::Kind::Rope) m_swung[bone] = local[bone];
    }
    for (const Free& free : m_free) m_swung[free.bone] = swungFrom(free, local[free.bone]);
}

void PuppetSwing::show(std::span<const PuppetMatrix> local)
{
    place(local);
    if (!m_was->animated) return;
    for (const Rope& rope : m_ropes) {
        for (std::size_t i = rope.own(); i < rope.of.bones.size(); ++i) {
            const std::size_t bone = rope.of.bones[i];
            const auto above = m_bones[bone].parent;
            const auto back = rope.place.empty() ? std::nullopt : affineInverse(above ? m_scene[*above] : m_layer);
            if (back) m_swung[bone] = product(*back, m_scene[bone]);
            if (!back || !finite(m_swung[bone])) m_swung[bone] = local[bone];
        }
    }
}

bool PuppetSwing::still(const Drive& drive) const
{
    const Was& was = *m_was;
    return near(was.layer, drive.layer) && near(m_layer, drive.layer) && std::ranges::equal(was.local, drive.local, near) &&
           (m_ropes.empty() || (was.animated == drive.animated && was.air == drive.air));
}

bool PuppetSwing::sound() const
{
    return std::ranges::all_of(m_free, [](const Free& f) { return finite(f.turn.by) && finite(f.turn.speed) && finite(f.move.by) && finite(f.move.speed) && finite(f.was.at); }) &&
           std::ranges::all_of(m_ropes, [](const Rope& rope) {
               // Past this a rope's parts are lost in the rounding of where they are, or do not pull any more, and it would not come back from there.
               const auto kept = [](double n) { return std::abs(n) <= kMostKept; };
               return std::ranges::all_of(rope.length, kept) && std::ranges::all_of(rope.place, [&](const Vec& v) { return std::ranges::all_of(v, kept); });
           });
}

double SceneSwings::time() const
{
    double latest = 0;
    for (const auto& [layer, each] : puppets) latest = std::max(latest, each->time());
    return latest;
}

} // namespace wallpaperx::we
