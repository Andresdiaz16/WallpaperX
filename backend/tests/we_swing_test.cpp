// SPDX-License-Identifier: GPL-3.0-or-later

// The bones of a puppet that swing (backend/daemon/we_compat/puppet_swing.*), hair, clothes and ropes, driven as the renderer drives them and
// graded by where they are. No device.
//
// Every CONTROL here, but where it says otherwise: control_batch.sh 2026-12-30 (T89a), entry we_swing with --phase the function's name, each seen red and restored green.

#include "daemon/we_compat/puppet_swing.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <format>
#include <map>
#include <numbers>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace wallpaperx::we;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::phaseSelected;
using std::numbers::pi;

namespace {

constexpr double kFrame = 1.0 / 60;

using Point = std::array<double, 2>;
double apart(const Point& a, const Point& b) { return std::hypot(a[0] - b[0], a[1] - b[1]); }

void verdict(bool ok, const std::string& what, const std::string& seen)
{
    check(ok, what.c_str());
    if (!ok) std::fprintf(stderr, "  %s\n", seen.c_str());
}

struct Bones {
    std::vector<PuppetBone> all;

    std::size_t add(std::optional<std::size_t> parent, double x, double y, const std::string& settings = "")
    {
        PuppetBone bone;
        bone.parent = parent;
        bone.bind = bone.posed = translationMatrix(x, y, 0);
        bone.unbound = translationMatrix(0, 0, 0);
        if (!settings.empty()) {
            bone.swing = readBoneSettings(settings).swing;
            if (!bone.swing) harnessFailure("bone settings that do not swing: " + settings);
        }
        all.push_back(bone);
        return all.size() - 1;
    }
};
// The end of a rope over `parts` parts, loose there.
std::string ropeEnd(std::size_t parts, double mass, double friction)
{
    return std::format(R"({{"ik": true, "ikcp": true, "ikce": true, "ikd": {}, "m": {}, "rf": {}}})", parts, mass, friction);
}

// One figure and what the renderer gives it each frame.
struct Figure {
    PuppetSwing swing;
    std::vector<PuppetMatrix> local;
    PuppetMatrix layer = translationMatrix(0, 0, 0);
    PuppetSwing::Air air;
    double seconds = 0;

    explicit Figure(const Bones& bones) : swing(bones.all)
    {
        for (const PuppetBone& bone : bones.all) local.push_back(bone.posed);
    }
    PuppetSwing::Drive drive() const { return {.seconds = seconds, .layer = layer, .local = local, .animated = true, .air = air}; }
    void at(double when)
    {
        seconds = when;
        swing.advance(drive());
    }
    // By frames of `frame` until `until`; `each` after every one.
    template <class Each> void run(double until, Each&& each, double frame = kFrame)
    {
        const double from = seconds;
        for (int i = 1; from + i * frame < until + frame / 2; ++i) at(from + i * frame), each();
    }
    void run(double until) { run(until, [] {}); }
    // Its place in the scene: as it swings, or as it is animated.
    PuppetMatrix placed(std::size_t bone, bool animated = false) const
    {
        const PuppetMatrix own = animated ? local[bone] : swing.swung()[bone];
        const auto parent = swing.bones()[bone].parent;
        return product(parent ? placed(*parent, animated) : layer, own);
    }
    Point point(std::size_t bone, bool animated = false) const
    {
        const PuppetMatrix m = placed(bone, animated);
        return {m[12], m[13]};
    }
    // Which way a bone points in the scene, by its x axis.
    double angle(std::size_t bone) const
    {
        const PuppetMatrix m = placed(bone);
        return std::atan2(m[1], m[0]);
    }
    // Until it rests; false where it does not within 30 s.
    bool rests()
    {
        const double latest = seconds + 30;
        while (!swing.resting() && seconds < latest) at(seconds + kFrame);
        return swing.resting();
    }
};

// GOAL (P4.741): hair stays behind when its figure, or the animation of what it hangs from, turns; swings past where it belongs and comes to rest
//       there; clothes that move do the same with their place; under gravity they hang straight down, with a spring between down and their
//       animated place, and never past a limit.
// WHY-THIS-SHAPE: "it moves and then stops" alone would pass for hair that turns with the figure or creeps back without a swing, so behind, past and
//       home are three checks. The strength of gravity is a guess, so the hang under a spring is graded by the balance k * angle = W * cos(angle):
//       two stiffnesses must give the same W, whatever it is.
void hair()
{
    const auto single = [](const std::string& settings) {
        Bones bones;
        const std::size_t root = bones.add({}, 0, 0);
        bones.add(bones.add(root, 0, 0, settings), 80, 0);
        return bones;
    };
    constexpr double kTurn = 0.5;
    // About a swing a second, the next 0.6 as far.
    const std::string turns = R"({"se": true, "r": true, "rs": 40, "rf": 2, "ri": 100})";
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp stepFree() not turning a bone back by its inertia (h_inertia) -> "FAIL: hair of a figure that turns stays behind", "... swings past its place", and both for hair whose parent bone is turned; no spring read by
    //       readBoneSettings() (h_home) -> "FAIL: hair of a figure that turns comes to rest in its place", and the same of the parent bone. Both again 2027-01-01, T93c.
    for (const bool animation : {false, true}) {
        const std::string who = animation ? "hair whose parent bone is turned" : "hair of a figure that turns";
        Figure f(single(turns));
        f.at(0);
        (animation ? f.local[0] : f.layer) = rotationMatrix(2, kTurn);
        f.run(0.1);
        const double behind = f.angle(1);
        verdict(behind < kTurn / 2, who + " stays behind", std::format("a tenth of a second on it has gone {:.3f} of {}", behind, kTurn));
        double furthest = 0;
        f.run(1.2, [&] { furthest = std::max(furthest, f.angle(1)); });
        verdict(furthest > kTurn * 1.2, who + " swings past its place", std::format("at most {:.3f} of {}", furthest, kTurn));
        const bool rests = f.rests();
        verdict(rests && std::abs(f.angle(1) - kTurn) < 0.01, who + " comes to rest in its place", std::format("{} at {:.4f}", rests ? "rests" : "moves", f.angle(1)));
    }
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp stepFree() not moving a bone back by its inertia (h_moved) -> "FAIL: clothes stay behind a figure that moves aside, swing past it and come back". Again 2027-01-01 (T93c).
    {
        Figure f(single(R"({"se": true, "t": true, "ts": 40, "tf": 2, "ti": 100, "tm": 200})"));
        f.at(0);
        f.layer = translationMatrix(50, 0, 0);
        f.run(0.1);
        const double behind = f.point(1)[0];
        double furthest = 0;
        f.run(1.2, [&] { furthest = std::max(furthest, f.point(1)[0]); });
        const bool rests = f.rests();
        verdict(behind < 25 && furthest > 60 && rests && apart(f.point(1), {50, 0}) < 1, "clothes stay behind a figure that moves aside, swing past it and come back",
                std::format("of 50: {:.1f} at first, {:.1f} at most, {} at {:.1f}", behind, furthest, rests ? "rests" : "moves", f.point(1)[0]));
    }
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp stepFree()'s fall() doing nothing (h_weight) -> "FAIL: hair without a spring hangs straight down, also from a turned figure". Again 2027-01-01 (T93c).
    {
        Figure f(single(R"({"se": true, "r": true, "rf": 4, "ge": true, "m": 5})"));
        f.at(0);
        const double first = f.angle(1);
        f.layer = rotationMatrix(2, kTurn);
        const bool rests = f.rests();
        verdict(rests && std::abs(first + pi / 2) < 0.01 && std::abs(f.angle(1) + pi / 2) < 0.01, "hair without a spring hangs straight down, also from a turned figure",
                std::format("{:.4f} at first, {:.4f} once turned", first, f.angle(1)));
    }
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp stepFree()'s fall() pulling as if the tip were where it is animated (h_lean) -> "FAIL: hair hangs where its spring holds its weight" and
    //       "FAIL: hair with a spring hangs between down and its place, the stiffer the higher". Again 2027-01-01 (T93c).
    {
        std::array<double, 2> hangs{}, weight{};
        for (std::size_t i = 0; i < 2; ++i) {
            const double stiffness = i == 0 ? 30 : 120;
            Figure f(single(std::format(R"({{"se": true, "r": true, "rs": {}, "rf": 4, "ge": true, "m": 5}})", stiffness)));
            f.at(0);
            f.rests();
            hangs[i] = f.angle(1);
            weight[i] = -stiffness * hangs[i] / std::cos(hangs[i]);
        }
        const std::string seen = std::format("the soft one at {:.3f}, the stiff one at {:.3f}; pulled by {:.1f} and {:.1f}", hangs[0], hangs[1], weight[0], weight[1]);
        verdict(hangs[0] > -pi / 2 + 0.05 && hangs[0] < hangs[1] - 0.05 && hangs[1] < -0.05, "hair with a spring hangs between down and its place, the stiffer the higher", seen);
        verdict(std::abs(weight[0] / weight[1] - 1) < 0.02, "hair hangs where its spring holds its weight", seen);
    }
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp stepFree() not keeping a turn within its limits (h_limits) -> "FAIL: hair that may turn by 0.3 hangs at that". Again 2027-01-01 (T93c).
    {
        Figure f(single(R"({"se": true, "r": true, "rf": 4, "ge": true, "m": 5, "la": true, "lamin": "0 0 -0.3", "lamax": "0 0 0.3"})"));
        f.at(0);
        double furthest = f.angle(1);
        f.run(2, [&] { furthest = std::min(furthest, f.angle(1)); });
        verdict(std::abs(f.angle(1) + 0.3) < 0.001 && furthest > -0.301, "hair that may turn by 0.3 hangs at that", std::format("at {:.4f}, {:.4f} at most", f.angle(1), furthest));
    }
}

// GOAL (P4.742): a rope swings by the whole of its gravity and calms by the whole of its friction.
// WHY-THIS-SHAPE: small swings of equal weights hanging one below another are known: the slowest way they swing goes by w^2 = l * g / part, l the least root of the Laguerre
//       polynomial of their number, the weight k above the end going L_k(l) as far as the end; one weight is the plain pendulum. The rope is let go from a tilt of 0.1 and its weights are summed by
//       those shares, which leaves that way alone; the end by itself shows the quicker ways too. The time is taken between passes of the middle, as the moment of letting go lies somewhere in a
//       frame. Half the pull makes a swing 1.41 times as long, against a bound of 4 in a hundred; half the friction the next one 1.9 times as far, against a tenth. The steps
//       calm a rope a little of themselves, by w^2 / 2 of a step a second, so it may go a fifth less far. The heavy rope takes a step in several smaller ones.
// CONTROL: backend/daemon/we_compat/puppet_swing.cpp stepRope() going by the mean of the speeds before and after a step, which halves pull and friction as read back (r_half) ->
//       "FAIL: a rope swings as fast as its gravity makes it", "FAIL: a rope calms as fast as its friction makes it", and both of the heavy rope. Again 2027-01-01 (T93c).
void ropeSwing()
{
    struct Case {
        const char* what;
        unsigned parts;
        double part, pull, friction;
    };
    for (const Case& c : {Case{"a rope", 1, 100, 600, 1}, Case{"a heavy rope", 8, 40, 24000, 4}}) {
        // The polynomial falls from 1 at 0 to its first root, which 1.45 / parts lies past, and before the second.
        double least = 0, most = 1.45 / c.parts;
        for (int i = 0; i < 60; ++i) (std::laguerre(c.parts, (least + most) / 2) > 0 ? least : most) = (least + most) / 2;
        const double root = least;

        Bones bones;
        std::vector<std::size_t> weights;
        std::size_t last = bones.add({}, 0, 0);
        for (unsigned i = 1; i <= c.parts; ++i) weights.push_back(last = bones.add(last, 0, -c.part, i == c.parts ? ropeEnd(c.parts, 1, c.friction) : ""));
        Figure f(bones);
        const auto aside = [&] {
            double sum = 0;
            for (unsigned k = 0; k < c.parts; ++k) sum += std::laguerre(k, root) * f.point(weights[c.parts - 1 - k])[0];
            return sum;
        };
        f.air.gravity = {c.pull * std::sin(0.1), -c.pull * std::cos(0.1), 0};
        f.at(0);
        f.run(0.1);
        const double start = aside(), tilt = f.point(last)[0] / (c.part * c.parts);
        f.air.gravity = {0, -c.pull, 0};
        const double swing = 2 * pi / std::sqrt(root * c.pull / c.part - c.friction * c.friction / 4), frame = swing / 500;
        // When it passes the middle, and how far it goes after each.
        std::vector<double> passes, reach;
        double before = start;
        f.run(0.1 + 2.5 * swing, [&] {
            const double x = aside();
            if ((x < 0) != (before < 0)) passes.push_back(f.seconds - frame * x / (x - before)), reach.push_back(0);
            if (!reach.empty()) reach.back() = std::max(reach.back(), std::abs(x));
            before = x;
        }, frame);
        const std::string name = c.what;
        const bool swings = std::abs(tilt - std::sin(0.1)) < 0.005 && passes.size() >= 4;
        verdict(swings, name + " that was held aside swings to and fro", std::format("from {:.3f} of its length aside, past the middle {} times", tilt, passes.size()));
        if (!swings) continue;
        const double took = passes[2] - passes[0], left = reach[2] / reach[0], wanted = std::exp(-c.friction * swing / 2);
        verdict(std::abs(took / swing - 1) < 0.04, name + " swings as fast as its gravity makes it", std::format("a swing takes {:.4f} s, not {:.4f}", took, swing));
        verdict(left / wanted < 1.1 && left / wanted > 0.8, name + " calms as fast as its friction makes it", std::format("the next swing goes {:.3f} as far, not {:.3f}", left, wanted));
        std::printf("we_swing_test: %s: a swing %.4f s of %.4f, the next %.3f of %.3f\n", c.what, took, swing, left, wanted);
    }
}

constexpr std::array<double, 3> kDown{0, -1, 0}, kRight{1, 0, 0}, kLeft{-1, 0, 0};

// GOAL (P4.743): wind blows a rope to its side, now more and now less; without wind it hangs straight down.
// WHY-THIS-SHAPE: when the gusts come is a guess of ours, so only the side and that it varies are graded. The wind drags as hard as the rope weighs: in a steady one
//       its end would hang 0.7 of its length aside, so a quarter on the average is no rounding. The animation lays the rope out flat, so that it hangs is not its pose.
void wind()
{
    constexpr double kLength = 300;
    const auto rope = [] {
        Bones bones;
        std::size_t last = bones.add({}, 0, 0);
        for (int i = 0; i < 4; ++i) last = bones.add(last, kLength / 4, 0, i == 3 ? ropeEnd(4, 1, 4) : "");
        return bones;
    };
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp gust() always 1 (w_even) -> "FAIL: wind to the right comes in gusts", and to the left; pullsOn() without the wind (w_none) -> "FAIL: wind to the left blows a rope there", and to the right.
    for (const auto& [way, name] : {std::pair{kRight, "to the right"}, std::pair{kLeft, "to the left"}}) {
        Figure f(rope());
        f.air = PuppetSwing::airOf(kDown, 1, true, way, 300);
        f.at(0);
        double sum = 0, least = kLength, most = -kLength;
        int seen = 0;
        f.run(20, [&] {
            const double aside = f.point(4)[0] * way[0];
            sum += aside, ++seen, least = std::min(least, aside), most = std::max(most, aside);
        });
        const std::string found = std::format("aside by {:.1f} on the average, {:.1f} to {:.1f}, of {}", sum / seen, least, most, kLength);
        verdict(sum / seen > kLength / 4 && least > -kLength / 20, std::format("wind {} blows a rope there", name), found);
        verdict(most - least > kLength / 10, std::format("wind {} comes in gusts", name), found);
    }
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp airOf() with the wind whatever its switch says (w_switch) -> "FAIL: a rope hangs straight down while the wind is switched off".
    Figure f(rope());
    f.air = PuppetSwing::airOf(kDown, 1, false, kRight, 300);
    f.at(0);
    f.run(5);
    verdict(apart(f.point(4), {0, -kLength}) < kLength / 100, "a rope hangs straight down while the wind is switched off", std::format("its end is at {:.1f}, {:.1f}", f.point(4)[0], f.point(4)[1]));
}

// GOAL (P4.744): of two strands that hang from one bone, both swing and hang, and both stay joined to it.
// WHY-THIS-SHAPE: the bone is one of the first strand, which swings itself: a second strand left out goes on with it as its animation has it, sideways, so its swing is its turn
//       against that bone; one hung from where that bone is animated comes apart from it. Joined is the distance between bones that the skeleton says, in every frame.
// COVERAGE-ASSERT: the frames compared are counted.
void strands()
{
    constexpr double kPart = 50;
    Bones bones;
    const std::size_t root = bones.add({}, 0, 0), fork = bones.add(root, kPart, 0);
    std::array<std::array<std::size_t, 3>, 2> strand{};
    for (std::size_t s = 0; s < 2; ++s) {
        std::size_t last = fork;
        for (std::size_t i = 0; i < 3; ++i) strand[s][i] = last = bones.add(last, s == 0 ? kPart : 0, s == 0 ? 0 : kPart, i == 2 ? ropeEnd(s == 0 ? 4 : 3, 1, 3) : "");
    }
    Figure f(bones);
    f.air = PuppetSwing::airOf(kDown, 1, false, {}, 0);
    f.at(0);
    // How far each strand's first part turns to and fro against the bone it hangs from, and how far any of its bones comes off the one above.
    std::array<std::array<double, 2>, 2> turned{};
    std::array<double, 2> off{};
    for (std::size_t s = 0; s < 2; ++s) turned[s] = {pi, -pi};
    int seen = 0;
    f.layer = translationMatrix(100, 0, 0);
    f.run(3, [&] {
        ++seen;
        for (std::size_t s = 0; s < 2; ++s) {
            const PuppetMatrix& first = f.swing.swung()[strand[s][0]];
            const double turn = std::atan2(first[1], first[0]);
            turned[s] = {std::min(turned[s][0], turn), std::max(turned[s][1], turn)};
            // The fork is one of the first strand's: all below it falling as one would look joined.
            std::size_t above = fork;
            if (s == 0) off[s] = std::max(off[s], std::abs(apart(f.point(fork), f.point(root)) - kPart));
            for (const std::size_t bone : strand[s]) off[s] = std::max(off[s], std::abs(apart(f.point(bone), f.point(above)) - kPart)), above = bone;
        }
    });
    const bool rests = f.rests();
    // CONTROL: backend/daemon/we_compat/puppet_swing.cpp PuppetSwing() leaving out a rope hung from another (s_dropped) -> "FAIL: the second strand swings when the figure moves" and "... hangs down from where the figure is"; stepRope() taking a hung rope to
    //       hang where its first bone is animated (s_apart) -> "FAIL: the second strand stays joined"; leaving out the one that is not hung (s_first) -> "FAIL: the first strand swings when the figure moves" and "... hangs
    //       down ..."; straighten() doing nothing (s_loose) -> "FAIL: the first strand stays joined". Again 2027-01-01 (T93c), all but s_loose.
    for (std::size_t s = 0; s < 2; ++s) {
        const std::string name = s == 0 ? "the first strand" : "the second strand";
        verdict(turned[s][1] - turned[s][0] > 0.1, name + " swings when the figure moves", std::format("turns by {:.3f} to {:.3f}", turned[s][0], turned[s][1]));
        verdict(off[s] < kPart / 50, name + " stays joined", std::format("{:.2f} off at most", off[s]));
        const Point end = f.point(strand[s][2]);
        verdict(rests && apart(end, {100, -4 * kPart}) < 4, name + " hangs down from where the figure is", std::format("{} at {:.1f}, {:.1f}", rests ? "rests" : "moves", end[0], end[1]));
    }
    check(seen >= 170, "enough frames of the strands were compared");
}

// Hair of three bones and a rope of five parts on one figure.
struct Both {
    Bones bones;
    std::size_t hair = 0, rope = 0;

    explicit Both(double ropeFriction = 3)
    {
        const std::size_t root = bones.add({}, 0, 0);
        std::size_t last = root;
        for (int i = 0; i < 3; ++i) last = bones.add(last, i ? 80 : 0, 0, R"({"se": true, "r": true, "rs": 60, "rf": 4, "ri": 30})");
        hair = bones.add(last, 80, 0);
        last = root;
        for (int i = 0; i < 5; ++i) last = bones.add(last, 0, -50, i == 4 ? ropeEnd(5, 1, ropeFriction) : "");
        rope = last;
    }
};
const PuppetSwing::Air kStill = PuppetSwing::airOf(kDown, 1, false, {}, 0);
const PuppetMatrix kElsewhere = product(translationMatrix(200, 100, 0), rotationMatrix(2, 0.5));

// GOAL (P4.745): hair and ropes that have come to rest ask for no more frames, also under a wind that cannot move them; what moves them again does.
// WHY-THIS-SHAPE: a rope without friction and a figure with hair alone are what wind passes by; the rope with friction beside them shows that this wind does move what it can,
//       and that a new wind wakes a rope as a move does.
// CONTROL: backend/daemon/we_compat/puppet_swing.cpp advance(): `blows` true whenever there is wind (n_blows) -> "FAIL: hair in the wind come to rest" and "FAIL: a rope without friction in the wind come to rest"; still() always true (n_still) -> "FAIL: ... move again when the figure does" and "FAIL: a rope at rest moves again when a wind comes up";
//       rest() leaving them awake (n_never) -> "FAIL: hair and a rope in still air come to rest". n_blows again 2027-01-01, T93c.
void atRest()
{
    Bones hairAlone;
    hairAlone.add(hairAlone.add(hairAlone.add({}, 0, 0), 0, 0, R"({"se": true, "r": true, "rs": 60, "rf": 4, "ri": 30})"), 80, 0);
    struct Case {
        const char* what;
        Bones bones;
        bool blows;
    };
    for (const Case& c : {Case{"hair and a rope in still air", Both().bones, false}, Case{"hair in the wind", hairAlone, true}, Case{"a rope without friction in the wind", Both(0).bones, true}}) {
        Figure f(c.bones);
        f.air = PuppetSwing::airOf(kDown, 1, c.blows, kRight, 300);
        f.at(0);
        verdict(f.rests(), std::string(c.what) + " come to rest", "still moving after 30 s");
        f.layer = kElsewhere;
        f.at(f.seconds + kFrame);
        check(!f.swing.resting(), (std::string(c.what) + " move again when the figure does").c_str());
    }
    Figure f(Both().bones);
    f.air = kStill;
    f.at(0);
    const bool rested = f.rests();
    f.air = PuppetSwing::airOf(kDown, 1, true, kRight, 300);
    bool moves = true;
    f.run(f.seconds + 5, [&] { moves = moves && !f.swing.resting(); });
    check(rested && moves, "a rope at rest moves again when a wind comes up");
}

// GOAL (P4.746): a figure at rest for ten minutes, hidden for half a second and shown elsewhere, goes on as one that had only just come to rest: the time at rest is not run again.
//       Hidden for a minute and moved meanwhile, it shows hanging at rest there.
// WHY-THIS-SHAPE: no clock: what is run again shows in the places, which are compared to a twin without those minutes. It must also be seen to swing, as two figures
//       standing still would be alike too.
// CONTROL: backend/daemon/we_compat/puppet_swing.cpp rest() keeping m_stepped (u_replay) -> "FAIL: a figure at rest for minutes and hidden shortly goes on as one that just came to rest"; backend/daemon/we_compat/puppet_swing.h unseen() doing nothing (u_unseen) -> 
//       "FAIL: a figure hidden for long and moved shows hanging at rest". Both again 2027-01-01, T93c.
// COVERAGE-ASSERT: the frames compared are counted.
void hidden()
{
    const Both both;
    const auto rested = [&](double minutes) {
        Figure f(both.bones);
        f.air = kStill;
        f.at(0);
        f.layer = translationMatrix(30, 0, 0);
        const bool rests = f.rests();
        if (!rests) check(false, "a figure to be hidden comes to rest first");
        // None is asked for while it rests, so few come.
        const double until = f.seconds + minutes * 60;
        while (f.seconds + 10 < until) f.at(f.seconds + 10);
        f.at(f.seconds + kFrame);
        return std::pair(std::move(f), rests);
    };
    const auto shownAfter = [](Figure& f, double seconds) {
        f.swing.unseen();
        f.layer = kElsewhere;
        f.at(f.seconds + seconds);
    };
    auto [longer, first] = rested(10);
    auto [fresh, second] = rested(0);
    auto [away, third] = rested(10);
    if (!first || !second || !third) return;

    shownAfter(longer, 0.5);
    shownAfter(fresh, 0.5);
    double differs = 0;
    int seen = 0;
    const Point hairFrom = longer.point(both.hair), ropeFrom = longer.point(both.rope);
    const double end = fresh.seconds + 2;
    for (int i = 0; fresh.seconds < end; ++i) {
        if (i > 0) longer.at(longer.seconds + kFrame), fresh.at(fresh.seconds + kFrame);
        for (const std::size_t bone : {both.hair, both.rope}) differs = std::max(differs, apart(longer.point(bone), fresh.point(bone))), ++seen;
    }
    verdict(differs < 1 && seen >= 200, "a figure at rest for minutes and hidden shortly goes on as one that just came to rest", std::format("{:.2f} apart at most in {} places", differs, seen));
    longer.rests();
    verdict(apart(hairFrom, longer.point(both.hair)) > 10 && apart(ropeFrom, longer.point(both.rope)) > 10, "a figure hidden shortly and moved is seen to swing",
            std::format("hair {:.1f} and rope {:.1f} from where they come to rest", apart(hairFrom, longer.point(both.hair)), apart(ropeFrom, longer.point(both.rope))));

    shownAfter(away, 60);
    // Of 240 and 250 units: under a hundredth.
    verdict(apart(away.point(both.hair), longer.point(both.hair)) < 2 && apart(away.point(both.rope), longer.point(both.rope)) < 2, "a figure hidden for long and moved shows hanging at rest",
            std::format("hair {:.1f} and rope {:.1f} from where they come to rest", apart(away.point(both.hair), longer.point(both.hair)), apart(away.point(both.rope), longer.point(both.rope))));
}

// GOAL (P4.747): a change made while the scene stands moves hair and ropes once it goes on, and is seen to want a frame.
// WHY-THIS-SHAPE: two checks, as each fails alone: a figure still said to rest gets no frame once the scene goes on, and one that takes the change as how it always was
//       gets them and stands.
// CONTROL: backend/daemon/we_compat/puppet_swing.cpp advance(), the `elapsed <= 0` branch: not waking (p_wake) -> "FAIL: a change while paused asks for a frame once the scene goes on"; hanging them at rest there at once (p_taken) -> "FAIL: a change
//       while paused swings hair and ropes once the scene goes on"; waking whatever is given (p_always) -> "FAIL: a paused figure that nothing changes stays at rest". All three again 2027-01-01, T93c.
void paused()
{
    const Both both;
    Figure f(both.bones);
    f.air = kStill;
    f.at(0);
    if (!f.rests()) return check(false, "a figure to be paused comes to rest first");
    const double stands = f.seconds;
    f.at(stands);
    check(f.swing.resting(), "a paused figure that nothing changes stays at rest");
    f.layer = kElsewhere;
    f.at(stands);
    f.at(stands);
    check(!f.swing.resting(), "a change while paused asks for a frame once the scene goes on");
    std::vector<Point> hair, rope;
    f.run(stands + 1, [&] { hair.push_back(f.point(both.hair)), rope.push_back(f.point(both.rope)); });
    f.rests();
    const auto furthest = [](const std::vector<Point>& seen, const Point& home) {
        double out = 0;
        for (const Point& p : seen) out = std::max(out, apart(p, home));
        return out;
    };
    const double hairs = furthest(hair, f.point(both.hair)), ropes = furthest(rope, f.point(both.rope));
    verdict(hairs > 10 && ropes > 10, "a change while paused swings hair and ropes once the scene goes on", std::format("hair {:.1f} and rope {:.1f} from where they come to rest", hairs, ropes));
}

// GOAL (P4.768): a figure whose layer jumps at a moment that was drawn already, as between two screens, and that is reset then, rests where it came to from there on, as in the first frame after.
// WHY-THIS-SHAPE: only here is the moment the same: a frame of the renderer's that comes with a new time takes the jump in by itself. Without the reset the same jump is seen to throw hair and rope, in the frames after it.
// CONTROL: control_batch.sh 2027-01-01 (T93a), --phase resetAgain, backend/daemon/we_compat/puppet_swing.cpp: reset() not taking the drive (r_again) -> "FAIL: a figure that jumps at a moment drawn already, and is reset, rests ..."; advance() hanging them at rest there at once (r_taken) -> "... is thrown without a reset".
void resetAgain()
{
    const Both both;
    for (const bool resets : {false, true}) {
        Figure f(both.bones);
        f.air = kStill;
        f.at(0);
        if (!f.rests()) return check(false, "a figure to be reset comes to rest first");
        f.layer = translationMatrix(300, 100, 0);
        f.at(f.seconds);
        // The rope's animation has it hanging straight down, as it does at rest.
        const std::array<std::size_t, 2> ends{both.hair, both.rope};
        std::vector<std::size_t> all;
        for (std::size_t bone = 0; bone < both.bones.all.size(); ++bone) all.push_back(bone);
        if (resets) f.swing.reset(all, f.drive());
        std::array<double, 2> off{};
        int seen = 0;
        f.run(f.seconds + 1, [&] {
            ++seen;
            for (std::size_t i = 0; i < 2; ++i) off[i] = std::max(off[i], apart(f.point(ends[i]), f.point(ends[i], true)));
        });
        const std::string found = std::format("hair {:.2f} and rope {:.2f} from their places in {} frames", off[0], off[1], seen);
        if (resets) verdict(off[0] < 1 && off[1] < 2 && seen >= 59, "a figure that jumps at a moment drawn already, and is reset, rests from there on", found);
        else verdict(off[0] > 10 && off[1] > 10, "a figure that jumps at a moment drawn already is thrown without a reset", found);
    }
}

// GOAL (P4.749): hair and ropes are at the same places at the same moments at 15, 60 and 165 pictures a second.
// WHY-THIS-SHAPE: the figure goes evenly between turning points that are frames at all three rates, so each is given the same movement; a sine would differ by how it is sampled.
//       At 165 most frames end between two steps. The bound is a hundredth of a strand, which nobody sees.
// CONTROL: backend/daemon/we_compat/puppet_swing.cpp advance(): the part of a step up to a frame not taken back before the next (f_left) -> "FAIL: hair moves at 165 pictures a second as at 60" and "FAIL: a rope moves at 165 ..."; a whole frame gone in one step (f_whole) ->
//       "FAIL: hair moves at 15 ..." and "FAIL: a rope moves at 15 ...". Both again 2027-01-01, T93c.
// COVERAGE-ASSERT: the moments compared are counted.
void frameRates()
{
    const Both both;
    const auto played = [&](int rate) {
        std::vector<std::array<Point, 2>> out;
        Figure f(both.bones);
        f.air = PuppetSwing::airOf(kDown, 1, true, kRight, 100);
        for (int i = 0; i <= 6 * rate; ++i) {
            const double seconds = double(i) / rate, turns = seconds / 0.4;
            const double by = std::abs(std::remainder(turns, 2.0));
            f.layer = product(translationMatrix(100 * by, 0, 0), rotationMatrix(2, 0.4 * by));
            f.at(seconds);
            if (i % (rate / 15) == 0) out.push_back({f.point(both.hair), f.point(both.rope)});
        }
        return out;
    };
    const auto usual = played(60);
    std::array<double, 2> moved{};
    for (const auto& each : usual) for (std::size_t s = 0; s < 2; ++s) moved[s] = std::max(moved[s], apart(each[s], usual[0][s]));
    check(usual.size() == 91 && moved[0] > 50 && moved[1] > 50, "hair and the rope swing far enough to tell the rates apart");
    for (const int rate : {15, 165}) {
        const auto other = played(rate);
        std::array<double, 2> differs{};
        for (std::size_t i = 0; i < std::min(other.size(), usual.size()); ++i) for (std::size_t s = 0; s < 2; ++s) differs[s] = std::max(differs[s], apart(other[i][s], usual[i][s]));
        check(other.size() == usual.size(), "as many moments are compared at every rate");
        for (std::size_t s = 0; s < 2; ++s) {
            verdict(differs[s] < 2.5, std::format("{} at {} pictures a second as at 60", s == 0 ? "hair moves" : "a rope moves", rate), std::format("{:.2f} apart at most", differs[s]));
        }
    }
}

// GOAL (P4.750): whatever numbers a file and its scene hold, every bone's place is finite; where they are past use, the figure stands exactly as animated.
// WHY-THIS-SHAPE: a fixed seed, so a failure comes again; numbers of every size to either side of what a file's floats and a scene's scales hold. Zeros and the ordinary are among them, as a figure of
//       wild numbers alone falls at the first step.
// CONTROL: backend/daemon/we_compat/puppet_swing.cpp: sound() always true and show() giving a rope's place without asking whether it is finite (x_sound, again 2027-01-01, T93c) -> "FAIL: every bone of a figure of any numbers has a finite place" and 
//       "FAIL: a rope whose numbers are past use stands exactly as animated".
// COVERAGE-ASSERT: the figures that swing and those with ropes are counted.
// Not graded: that the search for where they hang is not made again each frame, which no place shows.
void hostile()
{
    std::mt19937_64 random(20261230);
    const auto part = [&] { return double(random() >> 11) * 0x1p-53; };
    const auto wild = [&](double most) {
        const double kind = part(), sign = part() < 0.5 ? -1 : 1;
        if (kind < 0.1) return 0.0;
        if (kind < 0.6) return sign * 100 * part();
        return sign * std::pow(10, (2 * part() - 1) * most);
    };
    const auto on = [&] { return part() < 0.6 ? "true" : "false"; };
    const auto matrix = [&](double most) {
        PuppetMatrix m = product(translationMatrix(wild(most), wild(most), wild(most)), product(rotationMatrix(2, wild(1)), scalingMatrix(wild(most), wild(most), wild(most))));
        for (double& n : m) if (!std::isfinite(n)) n = 1;
        return m;
    };
    int swing = 0, ropes = 0, figures = 0, lost = 0;
    for (; figures < 300; ++figures) {
        Bones bones;
        const std::size_t count = 2 + random() % 8;
        for (std::size_t i = 0; i < count; ++i) {
            PuppetBone bone;
            if (i > 0) bone.parent = part() < 0.7 ? i - 1 : random() % i;
            bone.bind = bone.posed = matrix(30);
            const std::string three = std::format(R"("{} {} {}")", wild(30), wild(30), wild(30));
            const std::string settings = std::format(R"({{"se": {}, "re": {}, "r": {}, "rax": {}, "raz": {}, "rs": {}, "rf": {}, "ri": {}, "t": {}, "ts": {}, "tf": {}, "ti": {}, "tm": {}, "ge": {}, "m": {}, "gd": {}, "s": {}, "a": {},
                "la": {}, "lamin": {}, "lamax": {}, "lt": {}, "ltmax": {}, "ik": {}, "ikcp": true, "ikce": {}, "ikd": {}}})", on(), on(), on(), on(), on(), wild(30), wild(30), wild(3), on(), wild(30), wild(30), wild(3), wild(30), on(), wild(30),
                                                     three, wild(30), three, on(), three, three, on(), wild(30), part() < 0.3 ? "true" : "false", on(), 1 + random() % 5);
            if (part() < 0.7) bone.swing = readBoneSettings(settings).swing;
            bones.all.push_back(bone);
        }
        Figure f(bones);
        const SwingPlan plan = swingPlan(bones.all);
        swing += plan.swings();
        ropes += !plan.ropes.empty();
        bool finite = true;
        for (int frame = 0; frame < 6; ++frame) {
            f.layer = matrix(figures % 2 == 0 ? 3 : 300);
            f.local[random() % count] = matrix(30);
            f.air = PuppetSwing::airOf({wild(30), wild(30), 0}, wild(30), part() < 0.5, {wild(30), wild(30), wild(30)}, wild(30));
            f.at(f.seconds + (frame % 2 == 0 ? 1.0 / 165 : 0.2));
            for (const PuppetMatrix& m : f.swing.swung()) finite = finite && std::ranges::all_of(m, [](double n) { return std::isfinite(n); });
        }
        lost += !finite;
    }
    verdict(lost == 0, "every bone of a figure of any numbers has a finite place", std::format("not in {} of {} figures", lost, figures));
    check(swing >= 200 && ropes >= 50, "enough of those figures swing, and enough have ropes");
    if (swing < 200 || ropes < 50) std::fprintf(stderr, "  %d swing, %d have ropes\n", swing, ropes);

    Bones bones;
    std::size_t last = bones.add({}, 0, 0);
    for (int i = 0; i < 5; ++i) last = bones.add(last, 1e13, 0, i == 4 ? ropeEnd(5, 1, 3) : "");
    Figure f(bones);
    f.air = kStill;
    int other = 0;
    for (int i = 0; i < 60; ++i) {
        f.local[0] = rotationMatrix(2, 0.3 * std::sin(i * 0.1));
        f.at(i * kFrame);
        other += !std::ranges::equal(f.swing.swung(), f.local);
    }
    verdict(other == 0, "a rope whose numbers are past use stands exactly as animated", std::format("not in {} of 60 frames", other));
}

} // namespace

int main()
{
    wallpaperx::testing::g_testName = "we_swing_test";
    using Phase = std::pair<const char*, void (*)()>;
    for (const auto& [name, run] : {Phase{"hair", hair}, Phase{"ropeSwing", ropeSwing}, Phase{"wind", wind}, Phase{"strands", strands}, Phase{"atRest", atRest},
                                    Phase{"hidden", hidden}, Phase{"paused", paused}, Phase{"resetAgain", resetAgain}, Phase{"frameRates", frameRates}, Phase{"hostile", hostile}}) {
        if (phaseSelected(name)) guardedPhase(name, run);
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in we_swing_test's own fixtures, not in the code under test")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
