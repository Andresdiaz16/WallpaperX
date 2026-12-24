// SPDX-License-Identifier: GPL-3.0-or-later

// Wallpaper Engine particle systems, read from made-up files (particle_reader.h) and run (particle_motion.h) on the processor
// alone, as the renderer steps them. No device, no scene file; the scene's side is in we_scene_test.cpp.
//
// Every control named here ran through control_batch.sh on 2026-12-21 (T70a) with --phase the phase it stands over, went red
// on the line quoted, and was restored green; T71a ran again on 2026-12-22 those on code the forces rounds touched,
// T73a on 2026-12-23 those on code that the systems set off by particles touched, and T74a the same day those that walls and flocks touched. Unless said, the file broken is backend/daemon/we_compat/particle_motion.cpp.

#include "daemon/we_compat/particle_copies.h"
#include "daemon/we_compat/particle_math.h"
#include "daemon/we_compat/particle_motion.h"
#include "daemon/we_compat/particle_reader.h"
#include "tests/test_phase.h"
#include "tests/test_report.h"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace wallpaperx::we;
using wallpaperx::testing::check;
using wallpaperx::testing::guardedPhase;
using wallpaperx::testing::harnessFailure;
using wallpaperx::testing::phaseSelected;
using Json = nlohmann::ordered_json;

namespace {

constexpr double kAll = std::numeric_limits<double>::infinity();
const ParticleSpace kFlat;

// Not a std::exception, so guardedPhase cannot grade it as the reader's fault.
struct FixtureFault {};

ParticleSystem read(const std::string& text)
{
    const Json json = Json::parse(text, nullptr, false);
    if (json.is_discarded()) {
        harnessFailure("a fixture literal is not valid JSON: " + text.substr(0, 60));
        throw FixtureFault{};
    }
    return readParticleSystem(json);
}

ParticleMotion running(const std::string& text) { return {std::make_shared<const ParticleSystem>(read(text)), 7, 1}; }

void to(ParticleMotion& motion, double seconds, const ParticleFactors& factors = {}, double share = kAll)
{
    std::size_t looks = kMaxSceneLooks;
    motion.advance(seconds, factors, kFlat, share, looks);
}

// Every frame up to `until`, and `until` itself.
void play(ParticleMotion& motion, double from, double until, double rate, const ParticleFactors& factors = {})
{
    for (double frame = std::ceil(from * rate); frame / rate < until; ++frame) to(motion, frame / rate, factors);
    to(motion, until, factors);
}

std::vector<ParticleLook> looks(const ParticleMotion& motion)
{
    std::vector<ParticleLook> out;
    for (std::size_t i = 0; i < motion.alive(); ++i) out.push_back(motion.look(i, kFlat));
    return out;
}

bool near(double a, double b, double within) { return std::abs(a - b) <= within; }

// Why the two are not the same particles in the same order; empty when they are.
// The tolerance: a particle keeps its place, speed and turn as floats, so each frame rounds them once. At the 1,000 units these reach
// that is 6e-5 units a frame at most, and 5 seconds at 144 a second are 720 frames: 0.05 units, a twentieth of a pixel. Size,
// colour and opacity follow from the age alone, which does not add up that way.
std::string differs(const std::vector<ParticleLook>& a, const std::vector<ParticleLook>& b)
{
    if (a.size() != b.size()) return std::format("{} particles against {}", a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (!near(a[i].position[axis], b[i].position[axis], 0.05)) {
                return std::format("particle {} of {} at {} against {} on axis {}", i, a.size(), a[i].position[axis], b[i].position[axis], axis);
            }
            if (!near(a[i].rotation[axis], b[i].rotation[axis], 0.001)) return std::format("particle {} is turned otherwise", i);
        }
        if (!near(a[i].width, b[i].width, 0.001)) return std::format("particle {} is {} wide against {}", i, a[i].width, b[i].width);
        for (std::size_t c = 0; c < 4; ++c) {
            if (!near(a[i].color[c], b[i].color[c], 1e-4)) return std::format("particle {} has colour {} at {} against {}", i, c, a[i].color[c], b[i].color[c]);
        }
    }
    return {};
}

void checkSame(const std::vector<ParticleLook>& a, const std::vector<ParticleLook>& b, const std::string& what)
{
    const std::string why = differs(a, b);
    check(why.empty(), what.c_str());
    if (!why.empty()) std::fprintf(stderr, "  %s\n", why.c_str());
}

// Everything a system can be given, at random. `second` is a second emitter. The rates meet at no moment under 1,000 s, so two
// emitters' particles have one order.
std::string everything(const std::string& second)
{
    return R"({"material": "m", "maxcount": 5000, "emitter": [
        {"name": "sphererandom", "rate": 37.317, "speedmin": 20, "speedmax": 60, "distancemax": 100, "instantaneous": 9})" + second + R"(],
      "initializer": [{"name": "lifetimerandom", "min": 2, "max": 5}, {"name": "sizerandom", "min": 10, "max": 30},
        {"name": "colorrandom", "min": "20 40 60", "max": "250 200 100"}, {"name": "alpharandom", "min": 0.3, "max": 1},
        {"name": "velocityrandom", "min": "-30 0 0", "max": "30 60 0"}, {"name": "rotationrandom"}, {"name": "angularvelocityrandom"}],
      "operator": [{"name": "movement", "gravity": "0 -40 0", "drag": 0.4}, {"name": "angularmovement", "force": "0 0 1", "drag": 0.2},
        {"name": "alphafade", "fadeintime": 0.2, "fadeouttime": 0.7}, {"name": "sizechange", "startvalue": 0.5, "endvalue": 2},
        {"name": "colorchange", "startvalue": "1 1 1", "endvalue": "1 0.5 0"}, {"name": "oscillatealpha"}, {"name": "oscillateposition"}],
      "renderer": [{"name": "sprite"}]})";
}
const std::string kResting = R"(, {"name": "boxrandom", "rate": 23.119, "distancemax": "200 50 0", "flags": 4, "minperiodicdelay": 0.3,
    "maxperiodicdelay": 0.9, "minperiodicduration": 0.5, "maxperiodicduration": 1.5})";

// One particle at its layer's middle, given off at once, of the parts given; it lives `life` seconds.
std::string one(double life, const std::string& initializers, const std::string& operators, const std::string& emitter = "")
{
    return std::format(R"({{"material": "m", "maxcount": 10, "emitter": [{{"name": "sphererandom", "rate": 0, "instantaneous": 1,
        "distancemin": 0, "distancemax": 0{}}}], "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}}{}],
        "operator": [{}], "renderer": [{{"name": "sprite"}}]}})", emitter, life, life, initializers, operators);
}

// ---- phases ---------------------------------------------------------------------------------------

// GOAL (P4.524): a particle's place, turn, size, colour and opacity at a time follow from that time alone: played at 30 or at 144
//       frames a second, first seen at 40 s, or seen again after a gap, a system shows the same particles.
// WHY-THIS-SHAPE: whole systems compared particle by particle; counts alone would pass with each particle born at its frame
//       instead of its own moment. The rate meets no maxcount: where one holds particles back, which ones follows from the history,
//       by design. The 600 s run has no resting emitter: its rests are followed one by one for 60 s only.
// CONTROL: emit() moving a new particle by 0 seconds, not from its own moment (born_at_frame) -> "FAIL: 30 and 144 frames a second
//       show the same particles". emit()'s `begin` half a longest life back (late_short) -> "FAIL: a system first seen at 40 s
//       shows the same particles" and "FAIL: a system seen again after a gap shows the same particles".
// COVERAGE-ASSERT: at least 100 particles are compared each time.
void anyFrameRate()
{
    const double end = 40.0123;
    for (const auto& [until, second] : {std::pair{end, kResting}, std::pair{600.0123, std::string()}}) {
        const std::string text = everything(second);
        ParticleMotion slow = running(text), fast = running(text), late = running(text), gap = running(text);
        play(slow, 0, until, 30);
        play(fast, 0, until, 144);
        to(late, until);
        play(gap, 0, 3.1, 30);
        to(gap, until);
        const auto shown = looks(slow);
        check(shown.size() >= 100, std::format("at least 100 particles are compared at {} s", until).c_str());
        checkSame(shown, looks(fast), "30 and 144 frames a second show the same particles");
        checkSame(shown, looks(late), std::format("a system first seen at {:.0f} s shows the same particles", until));
        checkSame(shown, looks(gap), "a system seen again after a gap shows the same particles");
    }
}

// GOAL (P4.525): a rate of 0 holds every particle where it is, and 1 again goes on from there; and where the rate is raised after
//       a time without frames, the time before the change is lived at the old rate, as where every frame was drawn.
// WHY-THIS-SHAPE: a hidden system is stepped every frame like a shown one, so only a time in which the scene draws no frames leaves
//       one to catch up. The reference is a system at rate 1 at the time the rates add up to, so both wrong alike fails.
// CONTROL: ownTime() leaving the rate out (rate_ignored) -> "FAIL: a rate of 0 holds the particles"; advance() taking the time
//       up to now at the new rate (new_rate_back) -> "FAIL: a rate raised after a time without frames is found as when shown" (T71a).
void held()
{
    const std::string text = everything(kResting);
    ParticleFactors stopped;
    stopped.rate = 0;
    {
        ParticleMotion motion = running(text), plain = running(text);
        play(motion, 0, 5, 30);
        to(motion, 5, stopped);
        const auto before = looks(motion);
        play(motion, 5, 8, 30, stopped);
        check(before.size() >= 100, "at least 100 particles are held");
        checkSame(before, looks(motion), "a rate of 0 holds the particles");
        to(motion, 8);
        checkSame(before, looks(motion), "a rate back at 1 starts from where they were held");
        play(motion, 8, 9, 30);
        to(plain, 6);
        checkSame(looks(plain), looks(motion), "a rate back at 1 carries on");
    }
    for (const auto& [first, then] : {std::pair{0.0, 1.0}, std::pair{1.0, 3.0}}) {
        ParticleMotion shown = running(text), seldom = running(text), plain = running(text);
        std::size_t passedOver = 0;
        for (int frame = 0; frame <= 360; ++frame) {
            const double seconds = frame / 30.0;
            ParticleFactors factors;
            factors.rate = seconds < 2 ? 1 : seconds < 10 ? first : then;
            to(shown, seconds, factors);
            // No frame is drawn between these; the one at 10 s is that of the change.
            if (seconds < 3 || frame == 300 || frame == 360) to(seldom, seconds, factors);
            else ++passedOver;
        }
        check(passedOver == 269, "no frames are drawn for most of the time, before the change and after it");
        to(plain, 2 + 8 * first + 2 * then);
        checkSame(looks(shown), looks(seldom), "a rate raised after a time without frames is found as when shown");
        checkSame(looks(plain), looks(shown), "a rate raised counts from when it is raised");
    }
}

// GOAL (P4.526): what an emitter gives off at once is there in the first frame, all of it; where the layer's opacity is 0 then, it
//       comes when the opacity rises, newly born; and it comes once, whatever the opacity does later.
// CONTROL: burst() not asking whether it was already (burst_again) -> "FAIL: what is given off at once comes once"; not
//       asking whether anything is seen (burst_unseen) -> "FAIL: with the layer at opacity 0 nothing is given off at once".
void atOnce()
{
    const std::string text = R"({"material": "m", "maxcount": 100, "emitter": [{"name": "sphererandom", "rate": 0, "instantaneous": 7,
        "distancemin": 0, "distancemax": 0}], "initializer": [{"name": "lifetimerandom", "min": 2, "max": 2},
        {"name": "velocityrandom", "min": "10 0 0", "max": "10 0 0"}], "operator": [{"name": "movement"}], "renderer": [{"name": "sprite"}]})";
    ParticleFactors unseen;
    unseen.alpha = 0;
    // Its opacity 0 until `from`, and once more for a while after they died.
    for (const double from : {0.0, 3.0}) {
        ParticleMotion motion = running(text);
        std::size_t most = 0, before = 0, after = 0;
        bool born = true;
        for (int frame = 0; frame <= 300; ++frame) {
            const double seconds = frame / 30.0;
            to(motion, seconds, seconds < from || (seconds > from + 3 && seconds < from + 4) ? unseen : ParticleFactors{});
            if (seconds < from) before += motion.alive();
            else if (seconds < from + 1.9) most = std::max(most, motion.alive());
            else if (seconds > from + 2.1) after += motion.alive();
            if (seconds >= from && seconds < from + 1.9) {
                born = born && motion.alive() == 7;
                for (const ParticleLook& look : looks(motion)) born = born && near(look.position[0], 10 * (seconds - from), 0.01);
            }
        }
        check(before == 0, "with the layer at opacity 0 nothing is given off at once");
        check(born && most == 7, from == 0 ? "what is given off at once is there from the first frame, newly born"
                                           : "what is given off at once comes when the layer is first seen, newly born");
        check(after == 0, "what is given off at once comes once");
    }
    ParticleMotion late = running(text);
    to(late, 40);
    to(late, 41);
    check(late.alive() == 0, "a system first seen at 40 s has nothing left of what it gave off at once at its start");
}

// GOAL (P4.527): each plain part of a file does what its name says: one worked example each.
// WHY-THIS-SHAPE: every random range is one value, so each number expected is worked out by hand from the file, not from the code.
// CONTROL: move() without the pull (no_gravity) -> "FAIL: gravity pulls"; without the drag (no_drag) -> "FAIL: drag slows"; without
//       the place's change (no_movement) -> "FAIL: an emitter's speed sends a particle out"; moving where no operator says so
//       (always_moves) -> "FAIL: without a movement operator a particle stays"; not turning (no_turn) -> "FAIL: a particle turns".
//       dress() without the fade in (no_fade_in) or out (no_fade_out) -> "FAIL: alphafade fades in and out"; without the change of size,
//       colour or opacity (no_size_change, no_color_change, no_alpha_change), or the swing of size or place (no_swing_size,
//       no_swing_place) -> the line of each; the size not halved (whole_width) -> "FAIL: a particle has the size, colour and opacity
//       its file gives". emitting() always true (no_rests) -> "FAIL: a periodic emitter rests"; emit() not asking the emitter's
//       duration (no_end) -> "FAIL: an emitter with a duration stops".
void modules()
{
    const auto at = [](const std::string& text, double seconds) {
        ParticleMotion motion = running(text);
        play(motion, 0, seconds, 30);
        const auto all = looks(motion);
        check(all.size() == 1, "a worked example has its one particle");
        return all.empty() ? ParticleLook{} : all[0];
    };
    const std::string thrown = R"(, {"name": "velocityrandom", "min": "10 0 0", "max": "10 0 0"})";
    // 10 * 2, and 100 * 2^2 / 2 down.
    const ParticleLook fell = at(one(4, thrown, R"({"name": "movement", "gravity": "0 -100 0"})"), 2);
    check(near(fell.position[0], 20, 0.01) && near(fell.position[1], -200, 0.01), "gravity pulls");
    // 10 * (1 - e^-(1 * 2)) / 1.
    const ParticleLook slowed = at(one(4, thrown, R"({"name": "movement", "drag": 1})"), 2);
    check(near(slowed.position[0], 8.64665, 0.01), "drag slows");
    const ParticleLook still = at(one(4, thrown, ""), 2);
    check(near(still.position[0], 0, 1e-6), "without a movement operator a particle stays");
    const ParticleLook sent = at(one(4, "", R"({"name": "movement"})", R"(, "speedmin": 30, "speedmax": 30)"), 2);
    check(near(std::hypot(sent.position[0], sent.position[1]), 60, 0.01), "an emitter's speed sends a particle out");

    const ParticleLook given = at(one(4, R"(, {"name": "sizerandom", "min": 40, "max": 40}, {"name": "colorrandom", "min": "255 51 0",
        "max": "255 51 0"}, {"name": "alpharandom", "min": 0.5, "max": 0.5})", ""), 1);
    check(near(given.width, 20, 1e-4) && near(given.color[0], 1, 1e-4) && near(given.color[1], 0.2, 1e-4) && near(given.color[2], 0, 1e-4) &&
              near(given.color[3], 0.5, 1e-4),
          "a particle has the size, colour and opacity its file gives");

    const std::string faded = one(4, "", R"({"name": "alphafade", "fadeintime": 0.25, "fadeouttime": 0.75})");
    check(near(at(faded, 0.5).color[3], 0.5, 1e-3) && near(at(faded, 2).color[3], 1, 1e-3) && near(at(faded, 3.5).color[3], 0.5, 1e-3),
          "alphafade fades in and out");
    const std::string grown = one(4, "", R"({"name": "sizechange", "starttime": 0.25, "endtime": 0.75, "startvalue": 1, "endvalue": 3})");
    check(near(at(grown, 0.5).width, 10, 1e-3) && near(at(grown, 2).width, 20, 1e-3) && near(at(grown, 3.5).width, 30, 1e-3),
          "sizechange changes the size");
    const ParticleLook tinted = at(one(4, "", R"({"name": "colorchange", "startvalue": "1 1 1", "endvalue": "0 0.5 1"})"), 2);
    check(near(tinted.color[0], 0.5, 1e-3) && near(tinted.color[1], 0.75, 1e-3) && near(tinted.color[2], 1, 1e-3), "colorchange changes the colour");
    check(near(at(one(4, "", R"({"name": "alphachange", "startvalue": 1, "endvalue": 0.2})"), 2).color[3], 0.6, 1e-3),
          "alphachange changes the opacity");

    // 1, and 2 a second for 2 seconds, and 1 * 2^2 / 2.
    const ParticleLook turned = at(one(4, R"(, {"name": "rotationrandom", "min": "0 0 1", "max": "0 0 1"},
        {"name": "angularvelocityrandom", "min": "0 0 2", "max": "0 0 2"})", R"({"name": "angularmovement", "force": "0 0 1"})"), 2);
    check(near(turned.rotation[2], 7, 1e-3) && near(turned.rotation[0], 0, 1e-6), "a particle turns");

    // A half turn a second: at its height after half a second, at its depth after one and a half.
    const auto swinging = [](const std::string& rest) {
        return std::format(R"({}, "frequencymin": {}, "frequencymax": {}, "phasemin": 0, "phasemax": 0}})", rest, std::numbers::pi, std::numbers::pi);
    };
    const std::string pulsing = one(4, "", swinging(R"({"name": "oscillatesize", "scalemin": 1, "scalemax": 2)"));
    // Each particle's height is its own, between the two; at rest it is halfway there.
    const double height = at(pulsing, 0.5).width;
    check(height > 11 && height <= 20 && near(at(pulsing, 1.5).width, 10, 0.01) && near(at(pulsing, 1).width, (10 + height) / 2, 0.01), "oscillatesize swings");
    const std::string swaying = one(4, "", swinging(R"({"name": "oscillateposition", "scalemin": 10, "scalemax": 10, "mask": "0 1 0")"));
    check(near(at(swaying, 0.5).position[1], 10, 0.01) && near(at(swaying, 1.5).position[1], -10, 0.01) && near(at(swaying, 0.5).position[0], 0, 1e-6),
          "oscillateposition swings");

    // 100 a second that live a tenth of one.
    const auto alive = [](const std::string& emitter, double seconds) {
        ParticleMotion motion = running(R"({"material": "m", "maxcount": 100, "emitter": [{"name": "boxrandom", "rate": 100)" + emitter +
                                        R"(}], "initializer": [{"name": "lifetimerandom", "min": 0.1, "max": 0.1}], "renderer": [{"name": "sprite"}]})");
        play(motion, 0, seconds, 30);
        return motion.alive();
    };
    const std::string resting = R"(, "flags": 4, "minperiodicduration": 1, "maxperiodicduration": 1, "minperiodicdelay": 1, "maxperiodicdelay": 1)";
    const auto ten = [](std::size_t n) { return n >= 9 && n <= 11; };
    check(ten(alive(resting, 0.505)) && alive(resting, 1.505) == 0 && ten(alive(resting, 2.505)), "a periodic emitter rests");
    check(ten(alive(R"(, "duration": 1)", 0.505)) && alive(R"(, "duration": 1)", 1.505) == 0, "an emitter with a duration stops");
}

// GOAL (P4.527): what a layer sets for its particles (opacity, size, speed, colour, how many, how long) reaches those given off from
//       then on, and those already there keep theirs.
// CONTROL: made(), each factor left out alone: alpha (f_alpha) -> "FAIL: a layer's opacity reaches ..."; size (f_size), speed
//       (f_speed) and colour (f_color) -> the same of theirs; lifetime (f_life) -> "FAIL: a layer's lifetime reaches ..."; emit()
//       without the count (f_count) -> "FAIL: a layer's count reaches ...". lookOf() multiplying alpha by the layer's present one
//       (f_live) -> "FAIL: particles already there keep what they were given".
void overrides()
{
    const std::string text = R"({"material": "m", "maxcount": 1000, "emitter": [{"name": "sphererandom", "rate": 10, "distancemin": 0,
        "distancemax": 0}], "initializer": [{"name": "lifetimerandom", "min": 2, "max": 2}, {"name": "sizerandom", "min": 40, "max": 40},
        {"name": "velocityrandom", "min": "10 0 0", "max": "10 0 0"}], "operator": [{"name": "movement"}], "renderer": [{"name": "sprite"}]})";
    const auto changed = [&](const std::function<void(ParticleFactors&)>& set, double until) {
        ParticleFactors factors;
        set(factors);
        ParticleMotion motion = running(text);
        play(motion, 0, 5.05, 30);
        to(motion, 5.05, factors);
        play(motion, 5.05, until, 30, factors);
        return motion;
    };
    // At 6.05, a second after the change: 10 from before it and 10 from after, oldest first, the newest just born.
    const auto split = [&](const char* what, const std::function<void(ParticleFactors&)>& set, const std::function<bool(const ParticleLook&, double age)>& has) {
        const auto all = looks(changed(set, 6.05));
        std::size_t reached = 0, kept = 0;
        for (std::size_t i = 0; i < all.size(); ++i) {
            const double age = 0.05 + 0.1 * double(all.size() - 1 - i);
            (has(all[i], age) ? reached : kept) += (i >= 10) == has(all[i], age);
        }
        check(all.size() == 20 && reached == 10, std::format("a layer's {} reaches the particles given off from then on", what).c_str());
        check(all.size() == 20 && kept == 10, "particles already there keep what they were given");
        if (all.size() != 20 || reached != 10 || kept != 10) std::fprintf(stderr, "  %s: %zu particles, %zu reached, %zu kept\n", what, all.size(), reached, kept);
    };
    split("opacity", [](ParticleFactors& f) { f.alpha = 0.5; }, [](const ParticleLook& l, double) { return near(l.color[3], 0.5, 1e-4); });
    split("size", [](ParticleFactors& f) { f.size = 2; }, [](const ParticleLook& l, double) { return near(l.width, 40, 1e-3); });
    split("speed", [](ParticleFactors& f) { f.speed = 3; }, [](const ParticleLook& l, double age) { return near(l.position[0], 30 * age, 0.01); });
    split("colour", [](ParticleFactors& f) { f.color = ParticleVec{0, 0.5, 1}; },
          [](const ParticleLook& l, double) { return near(l.color[0], 0, 1e-4) && near(l.color[1], 0.5, 1e-4) && near(l.color[2], 1, 1e-4); });
    const std::size_t more = changed([](ParticleFactors& f) { f.count = 3; }, 12.05).alive();
    check(more == 60, std::format("a layer's count reaches what is given off: 60 live, not {}", more).c_str());
    const std::size_t longer = changed([](ParticleFactors& f) { f.lifetime = 2; }, 12.05).alive();
    check(longer == 40, std::format("a layer's lifetime reaches the particles: 40 live, not {}", longer).c_str());
}

std::string plain(double rate, std::uint32_t atOnce, double most)
{
    return std::format(R"({{"material": "m", "maxcount": {}, "emitter": [{{"name": "boxrandom", "rate": {}, "instantaneous": {}}}],
        "initializer": [{{"name": "lifetimerandom", "min": 1, "max": 1}}], "renderer": [{{"name": "sprite"}}]}})", most, rate, atOnce);
}

// The systems of a scene, stepped as SceneRenderer::stepParticles() does for shown layers.
struct Together {
    std::vector<ParticleMotion> systems;

    void add(const std::string& text) { systems.push_back(running(text)); }
    void frame(double seconds, const ParticleFactors& factors = {})
    {
        std::vector<double> counts;
        for (const ParticleMotion& motion : systems) counts.push_back(motion.count(seconds, factors));
        const double share = evenShare(counts, kMaxSceneParticles);
        std::size_t left = kMaxSceneLooks;
        for (ParticleMotion& motion : systems) motion.advance(seconds, factors, kFlat, share, left);
    }
    std::size_t alive() const
    {
        std::size_t all = 0;
        for (const ParticleMotion& motion : systems) all += motion.alive();
        return all;
    }
};

// GOAL (P4.528): no system ever holds more than its maxcount, nor than 16,384. Where a scene's systems fit in 65,536 each has just
//       what it has alone. Past that the small ones still do, the large ones hold as much as each other, none is empty, and
//       what there is room for is used.
// WHY-THIS-SHAPE: a small system is compared particle by particle with one run alone: a thinned one still has particles, so asking
//       only that would pass. Small ones stand before and after the large, so sharing first come first served fails.
// CONTROL: particles.h places() without the file's maxcount (no_maxcount) -> "FAIL: a system holds no more than its maxcount";
//       without kMaxLiveParticles (no_most) -> "FAIL: a system holds no more than 16384 whatever its maxcount". evenShare() giving an
//       even split always (split_always) -> "FAIL: in a scene that fits no system is thinned"; giving 40 past the limit (share_40) ->
//       "FAIL: past the limit small systems keep all of theirs"; not handing on what the small ones leave (share_small) -> "FAIL: past
//       the limit the room there is is used"; never limiting (no_share) -> "FAIL: a scene holds no more than 65536 particles"; under 1
//       (share_none) -> "FAIL: with more systems than room each still may hold one". advance() giving every eighth cut system half
//       (uneven) -> "FAIL: past the limit the large systems hold as much as each other".
void limits()
{
    ParticleMotion small = running(plain(1000, 0, 20)), burst = running(plain(0, 50, 20)), endless = running(plain(100000, 0, 4e9));
    std::size_t smallMost = 0, burstMost = 0, endlessMost = 0;
    for (int frame = 0; frame <= 90; ++frame) {
        for (const auto& [motion, most] : {std::pair{&small, &smallMost}, std::pair{&burst, &burstMost}, std::pair{&endless, &endlessMost}}) {
            to(*motion, frame / 30.0);
            *most = std::max(*most, motion->alive());
        }
    }
    check(smallMost == 20 && burstMost == 20, std::format("a system holds no more than its maxcount: 20, not {} and {}", smallMost, burstMost).c_str());
    check(endlessMost == 16384, std::format("a system holds no more than 16384 whatever its maxcount, not {}", endlessMost).c_str());

    const std::string resting = R"({"material": "m", "maxcount": 80, "emitter": [{"name": "boxrandom", "rate": 60, "flags": 4, "minperiodicdelay": 0.4,
        "maxperiodicdelay": 0.6, "minperiodicduration": 0.5, "maxperiodicduration": 1}], "initializer": [{"name": "lifetimerandom", "min": 1, "max": 1}],
        "renderer": [{"name": "sprite"}]})";
    const std::vector<std::string> littles = {plain(100, 0, 200), resting, plain(5, 50, 100), plain(3000, 0, 4000)};
    for (const std::size_t larges : {1, 8}) {
        Together scene;
        std::vector<ParticleMotion> alone;
        const auto add = [&](const std::string& text) {
            scene.add(text);
            alone.push_back(running(text));
        };
        add(littles[0]);
        add(littles[1]);
        for (std::size_t i = 0; i < larges; ++i) add(plain(20000, 0, 100000));
        add(littles[2]);
        add(littles[3]);
        const bool fits = larges == 1;
        const char* smallKeep = fits ? "in a scene that fits no system is thinned" : "past the limit small systems keep all of theirs";
        std::size_t compared = 0, wrong = 0, most = 0;
        std::string why;
        for (int frame = 0; frame <= 75; ++frame) {
            scene.frame(frame / 30.0);
            most = std::max(most, scene.alive());
            for (std::size_t i = 0; i < alone.size(); ++i) {
                to(alone[i], frame / 30.0);
                if (!fits && i >= 2 && i < 2 + larges) continue;
                const std::string different = differs(looks(alone[i]), looks(scene.systems[i]));
                ++compared;
                if (!different.empty() && ++wrong == 1) why = std::format("frame {}, system {}: {}", frame, i, different);
            }
        }
        check(wrong == 0, smallKeep);
        if (wrong > 0) std::fprintf(stderr, "  %zu of %zu, first %s\n", wrong, compared, why.c_str());
        check(most <= kMaxSceneParticles, "a scene holds no more than 65536 particles");
        if (fits) continue;
        std::size_t least = kMaxSceneParticles, largest = 0;
        for (std::size_t i = 2; i < 2 + larges; ++i) {
            least = std::min(least, scene.systems[i].alive());
            largest = std::max(largest, scene.systems[i].alive());
        }
        check(least > 0 && double(least) >= 0.98 * double(largest), "past the limit the large systems hold as much as each other");
        check(double(scene.alive()) >= 0.97 * kMaxSceneParticles, "past the limit the room there is is used");
        std::printf("  past the limit: the 8 large ones hold %zu to %zu of 16384 each, the scene %zu\n", least, largest, scene.alive());
    }
    std::vector<double> many(100000, 5.0);
    check(evenShare(many, kMaxSceneParticles) >= 1, "with more systems than room each still may hold one");
}

// `run` in a process of its own, ended by a signal at that many seconds; whether it came to its end.
bool ends(unsigned seconds, const std::function<void()>& run)
{
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child < 0) {
        harnessFailure("could not fork");
        throw FixtureFault{};
    }
    if (child == 0) {
        ::alarm(seconds);
        try {
            run();
        } catch (...) {
            ::_exit(1);
        }
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// GOAL (P4.529): a crafted file cannot stop the frames: one whose emitter is due 8.6e13 particles in a rest of a day, and 64 systems of 64
//       emitters at the most a file and a layer may ask for, end their frames; the first, its layer asking for no more, leaves a calm
//       system after it running.
// WHY-THIS-SHAPE: in a child under an alarm, as an endless frame would hang the test too. The frames take milliseconds and have 20
//       seconds, so no load of the machine reaches the limit; a frame time asserted would be the machine's. The 4096 emitters' particles
//       die nearly at once: ones that live hold the places, and the work is short without any limit; and their frames are a second apart,
//       so that each has a second's particles to look at (T71a: at 30 a second only the first had, which ended in 14 s with no limit, and so did 10 of these).
// CONTROL: emit() not counting what a rest passes over (no_looks) -> "FAIL: a file with a day's rest ends its frames"; giveOne() not
//       counting what it gives off (no_looks_many) -> "FAIL: 4096 emitters at the most they may ask for end their frames"; each by the alarm (T71a). The resting system using up all the looks of
//       every frame (lost_calm) -> "FAIL: a calm system beside it goes on".
void bounded()
{
    const std::string rest = R"({"material": "m", "maxcount": 1, "starttime": 86400, "emitter": [{"name": "sphererandom", "rate": 100000, "flags": 4,
        "minperiodicdelay": 86400, "maxperiodicdelay": 86400}], "initializer": [{"name": "lifetimerandom", "min": 86400, "max": 86400}],
        "renderer": [{"name": "sprite"}]})";
    // What a layer may ask for on top of its file.
    ParticleFactors most;
    most.count = 1e4;
    const bool ended = ends(20, [&] {
        Together scene;
        scene.add(rest);
        for (int frame = 0; frame <= 10; ++frame) scene.frame(frame / 30.0, most);
    });
    check(ended, "a file with a day's rest ends its frames");
    if (ended) {
        Together scene;
        scene.add(rest);
        scene.add(plain(50, 0, 100));
        for (int frame = 0; frame <= 60; ++frame) scene.frame(frame / 30.0);
        check(scene.systems[1].alive() >= 40, "a calm system beside it goes on");
    }
    std::string emitters;
    for (int i = 0; i < 64; ++i) emitters += std::string(i ? ", " : "") + R"({"name": "sphererandom", "rate": 100000, "instantaneous": 16384})";
    const std::string fast = R"({"material": "m", "maxcount": 100000, "emitter": [)" + emitters + R"(], "initializer": [{"name": "lifetimerandom",
        "min": 0, "max": 1, "exponent": 1000}], "renderer": [{"name": "sprite"}]})";
    check(ends(20, [&] {
              Together scene;
              for (int i = 0; i < 64; ++i) scene.add(fast);
              for (int frame = 0; frame <= 50; ++frame) scene.frame(100 + frame, most);
          }),
          "4096 emitters at the most they may ask for end their frames");
}

// GOAL (P4.529): whatever a file's numbers multiply to, everything a particle is drawn with is finite.
// WHY-THIS-SHAPE: sixteen changes of a million each come to 1e96, which only the last step to a float could make infinite; one large
//       number alone fits a float and grades nothing.
// CONTROL: kept() passing its number on as it is (not_kept) -> "FAIL: every number drawn is finite".
// COVERAGE-ASSERT: the particles looked at are counted.
void finite()
{
    std::size_t looked = 0;
    std::string bad;
    for (const char* change : {"sizechange", "alphachange", "colorchange"}) {
        std::string operators = R"({"name": "movement", "gravity": "1e6 -1e6 1e6"}, {"name": "angularmovement", "force": "1e6 1e6 1e6"})";
        for (int i = 0; i < 14; ++i) operators += std::format(R"(, {{"name": "{}", "startvalue": "1e6 1e6 1e6", "endvalue": "1e6 1e6 1e6"}})", change);
        ParticleMotion motion = running(R"({"material": "m", "maxcount": 100, "flags": 1, "emitter": [{"name": "boxrandom", "rate": 1, "distancemax": "1e6 1e6 1e6",
            "speedmin": 1e6, "speedmax": 1e6, "directions": "1e6 1e6 1e6", "origin": "1e6 1e6 1e6"}], "initializer": [{"name": "lifetimerandom",
            "min": 86400, "max": 86400}, {"name": "sizerandom", "min": 1e6, "max": 1e6}], "operator": [)" + operators + R"(], "renderer": [{"name": "sprite"}]})");
        ParticleFactors factors;
        factors.size = factors.speed = 1e4;
        ParticleSpace space;
        for (double& v : space.toScene) v = 1e200;
        space.toLayer = space.toScene;
        for (const double seconds : {0.0, 50.0, 80000.0}) {
            std::size_t left = kMaxSceneLooks;
            motion.advance(seconds, factors, space, kAll, left);
            for (std::size_t i = 0; i < motion.alive(); ++i) {
                const ParticleLook look = motion.look(i, space, 1e4);
                ++looked;
                std::vector<float> all{look.width, look.sheet};
                for (const auto& three : {look.position, look.rotation, look.velocity}) all.insert(all.end(), three.begin(), three.end());
                all.insert(all.end(), look.color.begin(), look.color.end());
                if (bad.empty() && !std::ranges::all_of(all, [](float v) { return std::isfinite(v); })) bad = std::format("{} at {} s", change, seconds);
            }
        }
    }
    check(looked >= 300, "the particles of three crafted files are looked at");
    check(bad.empty(), "every number drawn is finite");
    if (!bad.empty()) std::fprintf(stderr, "  first with %s\n", bad.c_str());
}

std::string joined(const std::vector<std::string>& parts)
{
    std::string out;
    for (const std::string& part : parts) out += part + ";";
    return out;
}

// GOAL (P4.530): what a file holds that is not known costs it that part alone: the rest is drawn, and each such part is listed once. A
//       key that is off, 0 or empty, and the editor's own "id" and "name", are not listed; one a setting changes is. A system only a
//       renderer not known draws is hidden, saying so; a sprite trail, a rope and a rope trail are drawn, each as that; a 17th operator is left out and said.
// WHY-THIS-SHAPE: the whole list is asserted, so an entry too many, said twice or missing all fail.
// CONTROL: backend/daemon/we_compat/particle_reader.cpp: an unknown operator hiding its system (r_hides) -> "FAIL: a system with
//       parts not known is drawn"; leaveOut() not asking whether it is there already (r_twice), eachUnread() not asking off()
//       (r_off) and not passing over "id" and "name" (r_editor) -> "FAIL: what is not known is listed once ..."; settle() not hiding for
//       the renderer (r_beam, T72a) -> "FAIL: a beam is hidden and said"; a rope not known (r_rope, T72a) -> "FAIL: a rope is drawn as one"; a rope trail read as a
//       rope (r_behind, T72a) -> "FAIL: a rope trail is drawn as one"; a sprite trail not known (r_trail, T71a) -> "FAIL: a sprite trail is drawn as one"; the steps limit left at 64 (r_steps) -> "FAIL: a 17th
//       operator is left out and said".
void unknownParts()
{
    const std::string text = R"({"material": "m", "maxcount": 100, "id": 4, "sparkles": 0, "emitter": [{"id": 9, "name": "sphererandom",
        "rate": {"user": "amount", "value": 10}, "wobble": 3, "wander": false, "drift": "0 0 0", "tag": ""}],
      "initializer": [{"id": 2, "name": "lifetimerandom", "min": 2, "max": 2}, {"id": 3, "name": "glowrandom", "min": 1}],
      "operator": [{"id": 5, "name": "shimmer", "amount": 1}, {"id": 6, "name": "shimmer", "amount": 2}, {"id": 7, "name": "movement", "bounce": 1}],
      "renderer": [{"id": 8, "name": "sprite"}, {"id": 10, "name": "glitter"}]})";
    const ParticleSystem system = read(text);
    ParticleMotion motion = running(text);
    to(motion, 5);
    check(system.shown() && motion.alive() == 20, "a system with parts not known is drawn");
    if (!system.shown()) std::fprintf(stderr, "  hidden: %s\n", system.hidden.c_str());
    const std::string parts = joined(system.leftOut);
    check(parts == "an emitter's changing rate;an emitter's wobble;glowrandom;shimmer;movement's bounce;glitter renderer;",
          ("what is not known is listed once, and nothing that is off or the editor's: " + parts).c_str());

    const auto drawnBy = [](const char* name) {
        return read(std::format(R"({{"material": "m", "maxcount": 9, "emitter": [{{"name": "sphererandom"}}], "renderer": [{{"name": "{}"}}]}})", name));
    };
    const ParticleSystem beam = drawnBy("beam"), rope = drawnBy("rope"), behind = drawnBy("ropetrail"), trail = drawnBy("spritetrail");
    check(!beam.shown() && beam.hidden == "its beam renderer", "a beam is hidden and said");
    const auto roped = [](const ParticleSystem& system) { return system.shown() && system.leftOut.empty() && system.sprites.size() == 1 && system.sprites[0].rope && !system.sprites[0].trail; };
    check(roped(rope) && !rope.sprites[0].rope->trail, "a rope is drawn as one");
    check(roped(behind) && behind.sprites[0].rope->trail, "a rope trail is drawn as one");
    check(trail.shown() && trail.leftOut.empty() && trail.sprites.size() == 1 && trail.sprites[0].trail, "a sprite trail is drawn as one");

    // Each of the 17 doubles the size: the 17th, left out, would come to 2^17.
    std::string doubles;
    for (int i = 0; i < 17; ++i) doubles += std::string(i ? ", " : "") + R"({"name": "sizechange", "startvalue": 2, "endvalue": 2})";
    const std::string many = one(4, "", doubles);
    ParticleMotion doubled = running(many);
    to(doubled, 1);
    const bool sixteen = doubled.alive() == 1 && near(doubled.look(0, kFlat).width, 10 * 65536, 1);
    check(sixteen && joined(read(many).leftOut) == "part of its operator list;", "a 17th operator is left out and said");
}

// GOAL (P4.530): a system's children are drawn with it, theirs too, each where the file puts it; a file among its own children is
//       taken once; and a child nested too deep, past the 64 a layer may have, or not read is said, and takes no other's place.
// CONTROL: backend/daemon/we_compat/particle_reader.cpp place(): what stands above not asked (p_cycle) -> "FAIL: a system that names
//       itself ends"; the child's place without its parent's (p_place) -> "FAIL: children nest, each where the files put it"; a file not
//       read put among the systems (p_takes) -> "FAIL: 64 systems are drawn whatever files are not read"; one nested too deep not
//       said (p_deep) -> "FAIL: a child nested too deep is said"; those past the 64 not said (p_past) -> "FAIL: those past the 64 and
//       those not read are said, within a bound".
void children()
{
    ParticleSystems systems;
    const auto file = [&](const std::string& name, const std::vector<std::string>& below) {
        ParticleSystem system = read(plain(5, 0, 10));
        for (const std::string& child : below) system.children.push_back({child, {.position = {10, 0, 0}, .scale = {2, 2, 2}}});
        systems.emplace(name, std::make_shared<const ParticleSystem>(std::move(system)));
    };
    const auto tell = [](const std::vector<PlacedParticles>& placed) {
        std::string out;
        for (const PlacedParticles& each : placed) out += each.file + (each.system ? std::format("@{};", each.place[12]) : ": " + each.error + ";");
        return out;
    };
    file("a", {"b", "d"});
    file("b", {"c"});
    file("c", {});
    file("d", {});
    // c lies 10 along in b, which lies at 10 at twice the size.
    const std::string nested = tell(placedParticles(systems, "a"));
    check(nested == "a@0;b@10;c@30;d@10;", ("children nest, each where the files put it: " + nested).c_str());

    file("self", {"self", "c"});
    file("one", {"two"});
    file("two", {"one"});
    const std::string own = tell(placedParticles(systems, "self")), round = tell(placedParticles(systems, "one"));
    check(own == "self@0;c@10;" && round == "one@0;two@10;", ("a system that names itself ends: " + own + " " + round).c_str());

    for (int i = 0; i < 12; ++i) file(std::format("n{}", i), {std::format("n{}", i + 1)});
    const auto deep = placedParticles(systems, "n0");
    check(deep.size() == 9 && std::ranges::count_if(deep, [](const auto& p) { return p.system != nullptr; }) == 8 && deep.back().file == "n8" &&
              deep.back().error == "it is nested more than 8 deep",
          ("a child nested too deep is said: " + tell(deep)).c_str());

    std::vector<std::string> below;
    for (int i = 0; i < 80; ++i) {
        below.push_back(std::format("missing{}", i));
        below.push_back(std::format("w{}", i));
        file(below.back(), {});
    }
    file("wide", below);
    const auto wide = placedParticles(systems, "wide");
    const auto drawn = std::ranges::count_if(wide, [](const auto& p) { return p.system != nullptr; });
    check(drawn == 64, std::format("64 systems are drawn whatever files are not read, not {}", drawn).c_str());
    const auto past = std::ranges::count_if(wide, [](const auto& p) { return p.error.contains("past the 64 systems"); });
    const auto unread = std::ranges::count_if(wide, [](const auto& p) { return p.error == "it was not read"; });
    check(past == 1 && unread == 64 && wide.size() == 64 + 1 + 65, std::format("those past the 64 and those not read are said, within a bound: {} {} {}",
                                                                            past, unread, wide.size()).c_str());
}

// GOAL (P4.537): a script's word reaches a system at once. stop() leaves nothing alive in that very frame and none come while
//       stopped; play() after stop() begins anew; pause() keeps the living ones moving with none new; emitParticles(n) gives off
//       n from each emitter while stopped, no more than maxcount; a system that finished by itself begins again on play().
// WHY-THIS-SHAPE: the ParticleRun is given as script_library.js sends it (stop: not playing, one more clear; pause: not playing,
//       same clears; play: playing; emitParticles: asked). Two emitters, so "n from each" differs from "n in all". The restart is
//       told from a carry-on by the farthest particle: after 1 s of play nothing born at 10 units a second is past 10.
// CONTROL: control_batch.sh 2026-12-22 (T70c), --phase scriptRun, each restored green: advance() not clearing on a new clear
//       (sr_noclear) -> "FAIL: stop() leaves nothing alive"; emitting while paused (sr_stopplays) -> "FAIL: pause() gives off nothing
//       new"; not moving while paused (sr_nomove_paused) -> "FAIL: pause() keeps the living particles moving"; giveOff() n in all
//       (sr_asked_once) and past maxcount (sr_asked_nomost) -> their lines; particle_motion.h begunFor() always the scene's time
//       (sr_restart_late) -> "FAIL: play() after stop() begins anew"; anew() ignoring clears (sr_finished_stays) -> "FAIL: a
//       finished system begins again on play()".
void scriptRun()
{
    const std::string text = R"({"material": "m", "maxcount": 100, "emitter": [
        {"name": "sphererandom", "rate": 20, "distancemin": 0, "distancemax": 0},
        {"name": "sphererandom", "rate": 20, "distancemin": 0, "distancemax": 0}],
      "initializer": [{"name": "lifetimerandom", "min": 2, "max": 2}, {"name": "velocityrandom", "min": "10 0 0", "max": "10 0 0"}],
      "operator": [{"name": "movement"}], "renderer": [{"name": "sprite"}]})";
    const auto farthest = [](const ParticleMotion& motion) {
        double most = 0;
        for (const ParticleLook& look : looks(motion)) most = std::max(most, double(look.position[0]));
        return most;
    };
    ParticleFactors stopped, played, paused;
    stopped.run = {false, 1, 0};
    played.run = {true, 1, 0};
    {
        ParticleMotion motion = running(text);
        play(motion, 0, 3, 30);
        if (motion.alive() < 40) return harnessFailure(std::format("the playing system holds only {} before the stop", motion.alive()));
        to(motion, 3, stopped);
        check(motion.alive() == 0, std::format("stop() leaves nothing alive in its own frame, not {}", motion.alive()).c_str());
        std::size_t later = 0;
        for (int frame = 91; frame <= 180; ++frame) {
            to(motion, frame / 30.0, stopped);
            later += motion.alive();
        }
        check(later == 0, std::format("no particle comes while stopped ({} seen)", later).c_str());
        to(motion, 6, played);
        play(motion, 6, 7, 30, played);
        check(motion.alive() > 20 && farthest(motion) <= 10.5,
              std::format("play() after stop() begins anew: {} alive, the farthest at {}", motion.alive(), farthest(motion)).c_str());
        ParticleFactors asked;
        asked.run = {false, 2, 5};
        to(motion, 7.5, asked);
        check(motion.alive() == 10, std::format("emitParticles(5) while stopped gives off 5 from each emitter, not {} in all", motion.alive()).c_str());
        asked.run.asked = 5 + 1000;
        to(motion, 7.6, asked);
        check(motion.alive() == 100, std::format("emitParticles() past maxcount fills it and no more: {} of 100", motion.alive()).c_str());
    }
    {
        ParticleMotion motion = running(text);
        play(motion, 0, 3, 30);
        paused.run = {false, 0, 0};
        // Given at 3 s itself, as a script's word reaches the frame it was said in; a later moment would live the time between playing.
        to(motion, 3, paused);
        const std::size_t before = motion.alive();
        // The youngest is near the emitter at the pause; half a second on, with none new and all moving, none is within 4.5 units.
        const auto nearest = [](const ParticleMotion& m) {
            double least = 1e9;
            for (const ParticleLook& look : looks(m)) least = std::min(least, double(look.position[0]));
            return least;
        };
        const double back = nearest(motion);
        std::size_t grew = 0;
        std::size_t last = before;
        for (int frame = 91; frame <= 105; ++frame) {
            to(motion, frame / 30.0, paused);
            if (motion.alive() > last) ++grew;
            last = motion.alive();
        }
        check(before >= 40 && grew == 0, std::format("pause() gives off nothing new ({} frames grew from {})", grew, before).c_str());
        check(motion.alive() > 20 && back < 1 && nearest(motion) > 4.5,
              std::format("pause() keeps the living particles moving: {} alive, the nearest at {} then {}", motion.alive(), back, nearest(motion)).c_str());
    }
    {
        const std::string brief = R"({"material": "m", "maxcount": 100, "emitter": [{"name": "sphererandom", "rate": 20, "duration": 1,
            "distancemin": 0, "distancemax": 0}], "initializer": [{"name": "lifetimerandom", "min": 0.5, "max": 0.5}],
            "renderer": [{"name": "sprite"}]})";
        ParticleMotion motion = running(brief);
        play(motion, 0, 3, 30);
        if (!motion.finished(3)) return harnessFailure("a system with a 1 s emitter has not finished by 3 s");
        ParticleFactors restart;
        restart.run = {true, 1, 0};
        play(motion, 3, 3.4, 30, restart);
        check(motion.alive() > 0 && !motion.finished(3.4), std::format("a finished system begins again on play(): {} alive", motion.alive()).c_str());
    }
}

// ---- forces, control points, sound (T71a) ----------------------------------------------------------
// Controls named from here on: control_batch.sh 2026-12-22 (T71a), --phase the phase they stand over, each restored green.

// What is round a system at a moment: how far along x its layer stands, the pointer in the scene, and how loud every band is.
struct Round {
    double layer = 0;
    std::optional<ParticleVec> pointer;
    float loud = 0;
};
using RoundAt = std::function<Round(double seconds)>;

// A system and what the renderer would work out round it.
struct Placed {
    std::shared_ptr<const ParticleSystem> system;
    ParticleMotion motion;
    ParticleSpace space;

    explicit Placed(const std::string& text) : system(std::make_shared<const ParticleSystem>(read(text))), motion(system, 7, 1) {}

    // How many looks it took.
    std::size_t to(double seconds, const Round& round)
    {
        space = {translationMatrix(round.layer, 0, 0), translationMatrix(-round.layer, 0, 0)};
        std::optional<ParticleVec> pointer = round.pointer;
        if (pointer) (*pointer)[0] -= round.layer;
        const ParticlePoints points = particlePoints(*system, {}, space, pointer, nullptr, {});
        ParticleSound sound;
        sound.left.fill(round.loud);
        sound.right.fill(round.loud);
        space.points = &points;
        space.sound = &sound;
        std::size_t left = kMaxSceneLooks;
        motion.advance(seconds, {}, space, kAll, left);
        space.points = nullptr;
        space.sound = nullptr;
        return kMaxSceneLooks - left;
    }
    void play(double from, double until, double rate, const RoundAt& round)
    {
        for (double frame = std::ceil(from * rate); frame / rate < until; ++frame) to(frame / rate, round(frame / rate));
        to(until, round(until));
    }
    std::vector<ParticleLook> looks() const
    {
        std::vector<ParticleLook> out;
        for (std::size_t i = 0; i < motion.alive(); ++i) out.push_back(motion.look(i, space));
        return out;
    }
};

// 20 a second within 200 of control point 0, which `points` may place, living 2 to 3 s.
std::string pushed(const std::string& operators, const std::string& top = "")
{
    return R"({"material": "m", "maxcount": 1000, )" + top + R"("emitter": [{"name": "sphererandom", "rate": 20, "distancemin": 20, "distancemax": 200}],
        "initializer": [{"name": "lifetimerandom", "min": 2, "max": 3}, {"name": "velocityrandom"}],
        "operator": [{"name": "movement", "drag": 0.5}, )" + operators + R"(], "renderer": [{"name": "sprite"}]})";
}

// GOAL (P4.545): what a force does to a particle does not depend on the frame rate: with its point still, with its point circling as the
//       pointer does, and where its particles stay in the scene while their layer moves, 30 and 144 frames a second show the same ones.
// WHY-THIS-SHAPE: the tolerance. With all still the frames give a system nothing different, so it is that of differs(): 0.05 units. A
//       point is known at the frames alone and taken to go straight between them: at 30 a second the circle (120 units, 2 radians a second)
//       is cut by 0.07 units and the layer's way by 0.04, which a force may spread; P4-42D measured 0.03 at the median and up to 0.13 for 95
//       in 100. So a median of 0.1 and 0.5 for 95 in 100; with the way lost between frames it was 6 to 72 at the median. A turbulence on a moving
//       layer has more: its noise goes with the layer, whose place it takes once a frame, up to 6.5 units off here at 30 a second; P4-42D
//       gives 1.8 and 2.7 for the stock systems on such a layer, and those are asked of it. The largest is not asked for: one that brushes past a point may leave it on the other side.
// CONTROL: backend/daemon/we_compat/particle_steps.cpp follow() ending a step at the frame (a_frame_steps) -> "FAIL: vortex with all
//       still: 30 and 144 frames ..."; lookAround() taking the point to be known up to now (a_point_now) -> "FAIL: tether with its point
//       circling: ..."; not carrying the points' way into the scene (a_layer_way, a_layer_way_t) -> "FAIL: vortex that keeps its distance with its layer
//       moving: ..." and "FAIL: turbulence with its layer moving: ...".
// COVERAGE-ASSERT: at least 40 particles are compared in each of the 18 cases.
void forcesAnyRate()
{
    const double end = 12.0123;
    const std::string still, pointer = R"("controlpoint": [{"id": 0, "locktopointer": true}], )", stays = R"("flags": 1, )";
    struct Way {
        const char* name;
        std::string top;
        RoundAt round;
        bool exact;
    };
    const Way ways[] = {
        {"with all still", still, [](double) { return Round{}; }, true},
        {"with its point circling", pointer, [](double t) { return Round{.pointer = ParticleVec{120 * std::cos(2 * t), 120 * std::sin(2 * t), 0}}; }, false},
        {"with its layer moving", stays, [](double t) { return Round{.layer = 150 * std::sin(1.3 * t)}; }, false},
    };
    const std::pair<const char*, const char*> forces[] = {
        {"turbulence", R"({"name": "turbulence", "speedmin": 100, "speedmax": 300})"},
        {"pull", R"({"name": "controlpointattract", "scale": 300, "threshold": 500})"},
        {"vortex", R"({"name": "vortex", "speedinner": 400, "speedouter": 100, "distanceinner": 100, "distanceouter": 300})"},
        {"second vortex", R"({"name": "vortex_v2", "speedinner": 400})"},
        {"vortex that keeps its distance", R"({"name": "vortex_v2", "speedinner": 400, "flags": 2})"},
        {"tether", R"({"name": "maintaindistancetocontrolpoint", "distance": 100})"},
    };
    std::size_t cases = 0;
    for (const auto& [force, operators] : forces) {
        for (const Way& way : ways) {
            const std::string text = pushed(operators, way.top);
            Placed slow(text), fast(text);
            slow.play(0, end, 30, way.round);
            fast.play(0, end, 144, way.round);
            const auto a = slow.looks(), b = fast.looks();
            const std::string what = std::format("{} {}", force, way.name);
            check(a.size() >= 40, std::format("{}: at least 40 particles are compared, not {}", what, a.size()).c_str());
            cases += a.size() >= 40;
            const std::string same = what + ": 30 and 144 frames a second show the same particles";
            if (way.exact) {
                checkSame(a, b, same);
                continue;
            }
            std::vector<double> apart;
            for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
                apart.push_back(std::hypot(a[i].position[0] - b[i].position[0], a[i].position[1] - b[i].position[1]));
            }
            std::ranges::sort(apart);
            const double middle = apart.empty() ? 0 : apart[apart.size() / 2], most = apart.empty() ? 0 : apart[apart.size() * 95 / 100];
            const bool looser = std::string_view(force) == "turbulence" && std::string_view(way.name) == "with its layer moving";
            check(a.size() == b.size() && middle <= (looser ? 1.8 : 0.1) && most <= (looser ? 2.7 : 0.5), same.c_str());
            std::printf("  %s: %zu and %zu particles, %.4f apart at the median, 95 in 100 within %.4f\n", what.c_str(), a.size(), b.size(), middle, most);
        }
    }
    check(cases == 18, "6 forces are each compared in 3 ways");
}

// GOAL (P4.546): each force does to one particle what P4-42B measured in Wallpaper Engine's clips: 0.616 of the speed a second a pull or a
//       vortex is written with; a pull less, evenly, up to its distance; a vortex clockwise, the second version as strong at 100 as at 300;
//       one that keeps its particles at their distance does (its speed: keepsDistance()); a tether at 200, going each 60th of a
//       second its strength times that time of the way left (P4-42H); no faster than the cap; turbulence 0.262 of its speed an axis at the root mean square.
// WHY-THIS-SHAPE: the particle starts right of the point, at rest, and is looked at after a moment too short for it to get elsewhere, so
//       each number expected is one product of the file's by those shares. The turbulence is of 1,000 particles far apart, as one's is chance.
// CONTROL: backend/daemon/we_compat/particle_steps.cpp kForce 1 (b_force) -> "FAIL: a pull is as strong as measured"; the pull as
//       strong at any distance (b_even) -> "FAIL: a pull weakens evenly up to its distance"; the vortex's cross product the other way
//       round (b_round) -> "FAIL: a vortex turns clockwise, as strongly as measured"; weaker with the distance (b_wide) -> "FAIL: a vortex is as strong at
//       300 ..."; at one speed (b_outer) -> "FAIL: a vortex has its inner speed ..."; not keeping (b_unkept) -> "FAIL: a vortex keeps the
//       distance ..."; fasten() to twice the distance (b_hold) -> "FAIL: a tether without a strength holds from the start";
//       its strength not divided by the steps (b_tether2, T71b) -> "FAIL: a tether draws in as fast as measured"; to half its distance (b_settle) -> "FAIL: a tether settles
//       ..."; the cap not asked (b_cap) -> "FAIL: a cap holds the speed", or always (b_cap_all) -> "FAIL: a cap leaves slower ones be"; particle_noise.cpp's noise at half its reach (b_noise) -> "FAIL: turbulence pushes as strongly as measured".
void forces()
{
    const auto after = [](const std::string& operators, double from, double seconds, const std::string& initializers = "") {
        const ParticleMotion motion = [&] {
            ParticleMotion made = running(one(10, initializers, R"({"name": "movement"}, )" + operators, std::format(R"(, "origin": "{} 0 0")", from)));
            play(made, 0, seconds, 30);
            return made;
        }();
        check(motion.alive() == 1, "a worked example has its one particle");
        return motion.alive() == 1 ? motion.look(0, kFlat) : ParticleLook{};
    };
    const auto told = [](bool held, const char* what, double a, double b) { check(held, std::format("{} ({:.4f}, {:.4f})", what, a, b).c_str()); };

    // 100 * 0.616 * (1 - 100 / 400) for a tenth of a second, then with 300 and 450 for the 100.
    const std::string pull = R"({"name": "controlpointattract", "flags": 0, "scale": 100, "threshold": 400})";
    const ParticleLook close = after(pull, 100, 0.1), far = after(pull, 300, 0.1), past = after(pull, 450, 0.1);
    told(near(close.velocity[0], -4.62, 0.03) && near(close.velocity[1], 0, 1e-6), "a pull is as strong as measured", close.velocity[0], close.velocity[1]);
    told(near(far.velocity[0], -1.54, 0.01) && past.velocity[0] == 0, "a pull weakens evenly up to its distance", far.velocity[0], past.velocity[0]);

    // 2500 * 0.616 for a 20th of a second, downwards from the right.
    const std::string vortex = R"({"name": "vortex_v2"})";
    const ParticleLook turned = after(vortex, 100, 0.05), wide = after(vortex, 300, 0.05);
    told(near(turned.velocity[1], -77, 0.8), "a vortex turns clockwise, as strongly as measured", turned.velocity[0], turned.velocity[1]);
    told(near(wide.velocity[1], -77, 0.8), "a vortex is as strong at 300 as at 100", wide.velocity[0], wide.velocity[1]);
    // The first version, its two speeds within its two distances and past them: 1000 and 200 * 0.616.
    const std::string first = R"({"name": "vortex", "speedinner": 1000, "speedouter": 200, "distanceinner": 150, "distanceouter": 300})";
    const double inside = after(first, 100, 0.05).velocity[1], outside = after(first, 400, 0.05).velocity[1];
    told(near(inside, -30.8, 0.4) && near(outside, -6.16, 0.1), "a vortex has its inner speed up to one distance and its outer from the other", inside, outside);
    const std::string keeps = R"({"name": "vortex_v2", "flags": 2})";
    const ParticleLook third = after(keeps, 100, 3), fourth = after(keeps, 100, 4);
    const auto away = [](const ParticleLook& look) { return std::hypot(look.position[0], look.position[1]); };
    told(near(away(third), 100, 2) && near(away(fourth), 100, 2), "a vortex keeps the distance where its file says so", away(third), away(fourth));

    const ParticleLook held = after(R"({"name": "maintaindistancetocontrolpoint"})", 100, 0);
    told(near(held.position[0], 200, 0.01), "a tether without a strength holds from the start", held.position[0], held.position[1]);
    const std::string draws = R"({"name": "maintaindistancetocontrolpoint", "variablestrength": 5})";
    const ParticleLook drawn = after(draws, 100, 0.05), settled = after(draws, 100, 2);
    // Three steps of a 60th of a second, each a twelfth of the way left.
    told(near(drawn.position[0], 200 - 100 * std::pow(1 - 5.0 / 60, 3), 0.01), "a tether draws in as fast as measured", drawn.position[0], drawn.position[1]);
    told(near(settled.position[0], 200, 0.01), "a tether settles at its distance", settled.position[0], settled.position[1]);

    const auto thrown = [](int fast) { return std::format(R"(, {{"name": "velocityrandom", "min": "{} 0 0", "max": "{} 0 0"}})", fast, fast); };
    const std::string cap = R"({"name": "capvelocity", "maxspeed": 50})";
    const ParticleLook capped = after(cap, 0, 1, thrown(200)), slow = after(cap, 0, 1, thrown(30));
    // What it goes before its first step has reached it is at most 200 / 60.
    told(near(capped.velocity[0], 50, 0.01) && capped.position[0] > 49 && capped.position[0] < 54, "a cap holds the speed", capped.velocity[0], capped.position[0]);
    told(near(slow.velocity[0], 30, 0.01) && near(slow.position[0], 30, 0.01), "a cap leaves slower ones be", slow.velocity[0], slow.position[0]);

    ParticleMotion crowd = running(R"({"material": "m", "maxcount": 1000, "emitter": [{"name": "boxrandom", "rate": 0, "instantaneous": 1000,
        "distancemax": "3000 3000 0"}], "initializer": [{"name": "lifetimerandom", "min": 10, "max": 10}],
        "operator": [{"name": "movement"}, {"name": "turbulence", "speedmin": 225, "speedmax": 225}], "renderer": [{"name": "sprite"}]})");
    to(crowd, 0);
    to(crowd, 0.1);
    double x = 0, y = 0;
    for (const ParticleLook& look : looks(crowd)) {
        x += double(look.velocity[0]) * look.velocity[0] / 1000;
        y += double(look.velocity[1]) * look.velocity[1] / 1000;
    }
    // 59 a second along each axis; 1,000 throws of it are within a tenth.
    check(crowd.alive() == 1000, "1000 particles are pushed by a turbulence");
    told(near(std::sqrt(x), 5.9, 0.6) && near(std::sqrt(y), 5.9, 0.6), "turbulence pushes as strongly as measured", std::sqrt(x), std::sqrt(y));
}

// GOAL (P4.546): a vortex that keeps its particles at their distance does not turn them ever faster: at 100 units they level off at 970 a
//       second, which the model P4-42B fitted to the clips (hold.py, within 2% of them at 20 frames a second) comes to at 60.
// WHY-THIS-SHAPE: after 3 s and again after 4, so that one still gaining speed as it passes 970 fails.
// CONTROL: control_batch.sh 2026-12-22 (T71b), restored green: backend/daemon/we_compat/particle_steps.cpp hold() taking only the slowed part
//       from the speed, which puts what it lost back (v_back) -> "FAIL: a vortex that keeps the distance levels off ... (2365.3394, 2369.2290)".
void keepsDistance()
{
    Placed kept(one(10, "", R"({"name": "movement"}, {"name": "vortex_v2", "flags": 2})", R"(, "origin": "100 0 0")"));
    const auto speedAt = [&](double from, double until) {
        kept.play(from, until, 30, [](double) { return Round{}; });
        const auto all = kept.looks();
        return all.size() == 1 ? std::hypot(all[0].velocity[0], all[0].velocity[1]) : 0;
    };
    const double third = speedAt(0, 3), fourth = speedAt(3.01, 4);
    check(near(third, 970, 50) && near(fourth, 970, 50),
          std::format("a vortex that keeps the distance levels off at 970 a second ({:.4f}, {:.4f})", third, fourth).c_str());
}

// GOAL (P4.547): a control point locked to the pointer is not there while the pointer is away: nothing starts from it and what acts by
//       it does not act; those alive live on; when the pointer comes back, also after a minute without a frame, its particles start from
//       none; and what another emitter gives off, steadily or at once, is not held back.
// WHY-THIS-SHAPE: the other emitter stands 5,000 units up, so whose each particle is shows in its place. The pointer comes back in the
//       first frame after a minute: frames in between would hide a minute's particles given off at once.
// CONTROL: backend/daemon/we_compat/particle_steps.cpp particlePoints() leaving a missing pointer's point where the file has it (c_stands)
//       -> "FAIL: nothing starts from the pointer before it comes", or elsewhere (c_stands_pull) -> "FAIL: a pull by the pointer does not act ..."; lookAround()'s
//       `stayed` not asking for the time before (c_all_at_once) -> "FAIL: its particles start from none as the pointer comes back";
//       particle_motion.cpp bury() taking those of an emitter whose point is gone (c_dies) -> "FAIL: those alive live on ...";
//       burst() ending at the first emitter without its point (c_holds) -> "FAIL: an emitter that does not use the point gives off its own at once";
//       the pointer's point never there (c_never, c_never_again, c_never_pull, c_never_burst) -> "FAIL: particles start from the pointer",
//       "... they start again ...", "... a pull by the pointer acts while it is there", "... at once at the pointer comes with it";
//       emit() ending as burst() (c_holds_rate) -> "FAIL: an emitter that does not use the point gives off as ever".
void pointer()
{
    const std::string locked = R"("controlpoint": [{"id": 1, "locktopointer": true}], )";
    const std::string text = R"({"material": "m", "maxcount": 1000, )" + locked + R"("emitter": [
        {"name": "sphererandom", "rate": 50, "controlpoint": 1, "distancemax": 5}, {"name": "sphererandom", "rate": 10, "origin": "0 5000 0", "distancemax": 5}],
        "initializer": [{"name": "lifetimerandom", "min": 3, "max": 3}], "operator": [{"name": "movement"}, {"name": "controlpointattract", "controlpoint": 1,
        "scale": 1, "threshold": 10}], "renderer": [{"name": "sprite"}]})";
    const Round away, there{.pointer = ParticleVec{300, 0, 0}};
    Placed trail(text);
    const auto counts = [&] {
        std::pair<int, int> out;
        for (const ParticleLook& look : trail.looks()) ++(look.position[1] > 4000 ? out.second : out.first);
        return out;
    };
    const auto after = [&](double from, double until, const Round& round) {
        trail.play(from, until, 30, [&](double) { return round; });
        return counts();
    };
    const auto within = [](int n, int expected) { return std::abs(n - expected) <= 2; };
    const auto before = after(0, 5.01, away);
    check(before.first == 0, std::format("nothing starts from the pointer before it comes ({})", before.first).c_str());
    const auto here = after(5.02, 10.01, there);
    check(within(here.first, 150), std::format("particles start from the pointer ({} of 150)", here.first).c_str());
    const auto left = after(10.02, 11.01, away);
    check(within(left.first, 100), std::format("those alive live on as the pointer leaves, and none are added ({} of 100)", left.first).c_str());
    const auto gone = after(11.02, 15.01, away);
    check(gone.first == 0, std::format("nothing starts while the pointer is away ({})", gone.first).c_str());
    trail.to(75, there);
    const auto back = counts();
    check(back.first == 0, std::format("its particles start from none as the pointer comes back ({})", back.first).c_str());
    const auto again = after(75.01, 76, there);
    check(within(again.first, 50), std::format("they start again from then on ({} of 50)", again.first).c_str());
    bool others = true;
    for (const auto& each : {before, here, left, gone, back, again}) others = others && within(each.second, 30);
    check(others, "an emitter that does not use the point gives off as ever");

    Placed pulled(R"({"material": "m", "maxcount": 9, )" + locked + R"("emitter": [{"name": "sphererandom", "rate": 0, "instantaneous": 1, "distancemax": 0}],
        "initializer": [{"name": "lifetimerandom", "min": 10, "max": 10}], "operator": [{"name": "movement"},
        {"name": "controlpointattract", "controlpoint": 1, "scale": 500, "threshold": 1000}], "renderer": [{"name": "sprite"}]})");
    pulled.play(0, 1, 30, [&](double) { return away; });
    const auto rest = pulled.looks();
    check(rest.size() == 1 && rest[0].velocity[0] == 0 && rest[0].velocity[1] == 0, "a pull by the pointer does not act while it is away");
    pulled.play(1.01, 1.5, 30, [&](double) { return there; });
    const auto moved = pulled.looks();
    check(moved.size() == 1 && moved[0].velocity[0] > 50, "a pull by the pointer acts while it is there");

    Placed bursts(R"({"material": "m", "maxcount": 100, )" + locked + R"("emitter": [{"name": "sphererandom", "rate": 0, "instantaneous": 7, "controlpoint": 1},
        {"name": "sphererandom", "rate": 0, "instantaneous": 5}], "initializer": [{"name": "lifetimerandom", "min": 100, "max": 100}], "renderer": [{"name": "sprite"}]})");
    bursts.to(0, away);
    check(bursts.motion.alive() == 5, std::format("an emitter that does not use the point gives off its own at once ({} of 5)", bursts.motion.alive()).c_str());
    bursts.play(0.01, 2, 30, [&](double) { return away; });
    bursts.to(2.1, there);
    check(bursts.motion.alive() == 12, std::format("what is given off at once at the pointer comes with it ({} of 12)", bursts.motion.alive()).c_str());
}

std::string bursting(int most, double rate, const std::string& times)
{
    return std::format(R"({{"material": "m", "maxcount": {}, "emitter": [{{"name": "boxrandom", "rate": {}, "instantaneous": 20, "distancemax": "200 50 0",
        "flags": 4, {}}}], "initializer": [{{"name": "lifetimerandom", "min": 1, "max": 3}}, {{"name": "velocityrandom"}}],
        "operator": [{{"name": "movement", "gravity": "0 -40 0"}}, {{"name": "sizechange", "startvalue": 1, "endvalue": 0}}], "renderer": [{{"name": "sprite"}}]}})",
                       most, rate, times);
}

// GOAL (P4.548): what a periodic emitter gives off at once each time is found after a gap, or in a system first seen late, as where it was
//       watched: the same particles in the same places while there is room; and where there is not, as many and as old.
// WHY-THIS-SHAPE: where there is no room, which ones were held back follows from the history, by design, so there the crowd is compared:
//       how many and how far through their lives, their size falling evenly to nothing, summed over 40 moments: one moment is chance.
//       Within a tenth, as in settles(): one brought up to date begins one longest life back with room for all, so its first burst fills it at
//       once and they die together; that leaves it 3 to 7 in 100 fewer (T71a), about one particle of these.
// CONTROL: emit() giving off a period's burst at the end of the time it runs over (d_moment) -> "FAIL: 30 and 144 frames ..."; a gap's
//       periods followed for its last second only (d_followed) -> "FAIL: repeated bursts are found after a gap ..."; its `begin` half a longest life back (d_late) -> "... found late ..."; what is due
//       ending where a burst (d_no_room), or a steady one (d_no_room_rate), finds no room -> "FAIL: in a full system repeated bursts are found late as when watched".
// COVERAGE-ASSERT: at least 30 particles are compared each time, and the full system is full.
void burstsAgain()
{
    const std::string times = R"("minperiodicdelay": 0.3, "maxperiodicdelay": 0.6, "minperiodicduration": 0.2, "maxperiodicduration": 0.5)";
    for (const double until : {20.0123, 100.0123}) {
        const std::string text = bursting(1000, 13.117, times);
        ParticleMotion slow = running(text), fast = running(text), late = running(text), gap = running(text);
        play(slow, 0, until, 30);
        play(fast, 0, until, 144);
        to(late, until);
        play(gap, 0, 3.1, 30);
        to(gap, until);
        const auto shown = looks(slow);
        check(shown.size() >= 30, std::format("at least 30 particles of repeated bursts are compared, not {}", shown.size()).c_str());
        checkSame(shown, looks(fast), "30 and 144 frames a second show the same repeated bursts");
        checkSame(shown, looks(gap), "repeated bursts are found after a gap as when watched");
        checkSame(shown, looks(late), "repeated bursts are found late as when watched");
    }

    // They give off more than they have room for: by bursts alone, each of which fills it, and with steady ones among them.
    for (const auto& [most, rate] : {std::pair{15, 0.0}, std::pair{40, 13.117}}) {
        const std::string full = bursting(most, rate, times);
        ParticleMotion watched = running(full);
        std::array<double, 3> many{}, wide{};
        const auto add = [&](std::size_t which, const ParticleMotion& motion) {
            many[which] += double(motion.alive());
            for (const ParticleLook& look : looks(motion)) wide[which] += look.width;
        };
        double at = 0;
        for (int i = 0; i < 40; ++i) {
            const double next = 20.0123 + 1.37 * i;
            play(watched, at, next, 30);
            at = next + 1e-6;
            add(0, watched);
            ParticleMotion gap = running(full), late = running(full);
            play(gap, 0, 3.1, 30);
            to(gap, next);
            add(1, gap);
            to(late, next);
            add(2, late);
        }
        std::printf("  a full system: %.1f, %.1f and %.1f alive, %.1f, %.1f and %.1f wide together, watched, after a gap and late\n", many[0] / 40, many[1] / 40,
                    many[2] / 40, wide[0] / 40, wide[1] / 40, wide[2] / 40);
        check(many[0] / 40 >= 0.8 * most, "the full system is full");
        const auto alike = [&](std::size_t which) { return near(many[which] / many[0], 1, 0.1) && near(wide[which] / wide[0], 1, 0.1); };
        check(alike(1), "in a full system repeated bursts are found after a gap as when watched");
        check(alike(2), "in a full system repeated bursts are found late as when watched");
    }
}

// GOAL (P4.548): the particles a system starts with are not copies of the steady ones after them: none has the size and the opacity of one.
// CONTROL: burst() numbering its own as the steady ones are (d_copies) -> "FAIL: the first burst's particles are not copies ... (10 are)".
void burstOwn()
{
    ParticleMotion motion = running(R"({"material": "m", "maxcount": 100, "emitter": [{"name": "sphererandom", "rate": 10, "instantaneous": 10}],
        "initializer": [{"name": "lifetimerandom", "min": 100, "max": 100}, {"name": "sizerandom", "min": 10, "max": 1000}, {"name": "alpharandom"}],
        "renderer": [{"name": "sprite"}]})");
    to(motion, 0);
    to(motion, 1.05);
    const auto all = looks(motion);
    check(all.size() == 20, "10 given off at once and 10 steady ones are compared");
    int copies = 0;
    for (std::size_t i = 0; i < std::min<std::size_t>(all.size(), 10); ++i) {
        for (std::size_t j = 10; j < all.size(); ++j) copies += near(all[i].width, all[j].width, 1e-3) && near(all[i].color[3], all[j].color[3], 1e-5);
    }
    check(copies == 0, std::format("the first burst's particles are not copies of the steady ones ({} are)", copies).c_str());
}

const std::string kHears = R"("audioprocessingmode": 3, "audioprocessingbounds": "0 1", "audioprocessingfrequencyend": 15)";

// GOAL (P4.549): an emitter and a force that follow the sound go by the level that held for each stretch of time, at any frame rate; in
//       silence nothing is given off and nothing is pushed.
// WHY-THIS-SHAPE: the levels change at sixths of a second, which are frames of both rates, so both are told the same sound; at other moments
//       the rates themselves would hear different ones. The system starts 7 ms in, so no change falls on the very end of a step, where the
//       last bit of a sum would decide which side it is on.
// CONTROL: particle_motion.cpp emit() going by the sound from now on (e_emits_now) -> "FAIL: an emitter gives off as much as the sound of
//       each stretch says ..."; particle_steps.cpp makeRoom() the same (e_pushes_now) -> "FAIL: a force that hears: 30 and 144 ...";
//       loud() a fifth louder than it is (e_never_silent, e_never_rests) -> "FAIL: nothing is given off in silence" and "FAIL: a force that hears rests in silence";
//       never loud (e_deaf) -> "FAIL: a force that hears pushes with the sound".
void sound()
{
    const std::string start = R"("starttime": 0.007, )";
    const std::string emitter = R"({"material": "m", "maxcount": 1000, )" + start + R"("emitter": [{"name": "sphererandom", "rate": 100.3, )" + kHears +
                                R"(}], "initializer": [{"name": "lifetimerandom", "min": 100, "max": 100}], "renderer": [{"name": "sprite"}]})";
    // At half the level half the rate, so 50 in the second second; 100 in the fourth. The rate is not even, or the last of a stretch would
    // be due on its very end.
    const RoundAt twice = [](double t) { return Round{.loud = t < 1 || (t >= 2 && t < 3) || t >= 4 ? 0.0f : t < 2 ? 0.5f : 1.0f}; };
    std::vector<ParticleLook> ends[2];
    for (const double rate : {30.0, 144.0}) {
        Placed heard(emitter);
        heard.play(0, 0.99, rate, twice);
        check(heard.motion.alive() == 0, std::format("nothing is given off in silence ({})", heard.motion.alive()).c_str());
        heard.play(1, 2.5, rate, twice);
        const std::size_t half = heard.motion.alive();
        heard.play(2.51, 5, rate, twice);
        const std::size_t both = heard.motion.alive();
        check(near(double(half), 50, 1) && near(double(both), 150, 1),
              std::format("an emitter gives off as much as the sound of each stretch says at {} frames a second: 50 and 150, not {} and {}", rate, half, both).c_str());
        ends[rate == 144] = heard.looks();
    }
    checkSame(ends[0], ends[1], "an emitter that hears: 30 and 144 frames a second show the same particles");

    const RoundAt beat = [](double t) { return Round{.loud = float(std::int64_t(std::floor(t * 6 + 1e-6)) % 4) / 3}; };
    for (const char* force : {R"("name": "vortex_v2", "speedinner": 400)", R"("name": "turbulence", "speedmin": 100, "speedmax": 300)"}) {
        const std::string text = pushed(std::format("{{{}, {}}}", force, kHears), start);
        Placed slow(text), fast(text), silent(text);
        slow.play(0, 6.0123, 30, beat);
        fast.play(0, 6.0123, 144, beat);
        silent.play(0, 6.0123, 30, [](double) { return Round{}; });
        check(slow.motion.alive() >= 40, "at least 40 particles that hear are compared");
        checkSame(slow.looks(), fast.looks(), "a force that hears: 30 and 144 frames a second show the same particles");
        check(!differs(slow.looks(), silent.looks()).empty(), "a force that hears pushes with the sound");
    }
    Placed resting(one(10, "", std::format(R"({{"name": "movement"}}, {{"name": "vortex_v2", {}}})", kHears), R"(, "origin": "100 0 0")"));
    resting.play(0, 3, 30, [](double) { return Round{}; });
    const auto rest = resting.looks();
    check(rest.size() == 1 && rest[0].position[0] == 100 && rest[0].velocity[1] == 0, "a force that hears rests in silence");
}

// GOAL (P4.550): a system with forces first seen late, or after a long gap, is not played through: no particle takes more than 128 steps
//       and one; and its crowd is as settled as one watched all along.
// WHY-THIS-SHAPE: steps are counted by what they take of the frame's looks (a turbulence is 3 forces, 4 forces a look), not timed. 100
//       particles that live 100 s are 300,000 steps to play through. The crowd is compared as a whole, as single ones in a turbulence end
//       elsewhere with longer steps: as many alive, how far from the middle and how fast they are at the root mean square within a tenth.
// CONTROL: particle_steps.cpp kMostSteps 100000 (f_replays) -> "FAIL: a system first seen late takes no more than 129 steps a particle", and
//       "... seen after a long gap ..." (f_replays_gap); 1 (f_one_step, f_one_gap) -> "FAIL: a crowd first seen late is as one watched" and
//       "FAIL: a crowd seen after a gap is as one watched"; makeRoom() allowing none (f_unforced) -> "FAIL: a system ... is moved by its forces".
// COVERAGE-ASSERT: at least 50 steps a particle are taken, so that going without forces does not pass; over 200 particles are compared.
void settles()
{
    const std::string turbulence = R"({"name": "turbulence", "speedmin": 200, "speedmax": 400})";
    Placed longLived(R"({"material": "m", "maxcount": 1000, "emitter": [{"name": "sphererandom", "rate": 1}], "initializer": [{"name": "lifetimerandom",
        "min": 100, "max": 100}], "operator": [{"name": "movement", "drag": 1}, )" + turbulence + R"(], "renderer": [{"name": "sprite"}]})");
    for (const auto& [seconds, what] : {std::pair{1000.0, "first seen late"}, std::pair{5000.0, "seen after a long gap"}}) {
        const std::size_t taken = longLived.to(seconds, {});
        const double alive = double(longLived.motion.alive());
        check(near(alive, 100, 1), "100 particles are brought up to date");
        const double steps = alive > 0 ? (double(taken) - alive) * double(kForcesALook) / 3 / alive : 0;
        check(steps <= 129.5, std::format("a system {} takes no more than 129 steps a particle, not {:.0f}", what, steps).c_str());
        check(steps >= 50, std::format("a system {} is moved by its forces ({:.0f} steps)", what, steps).c_str());
    }

    const std::string text = R"({"material": "m", "maxcount": 1000, "emitter": [{"name": "sphererandom", "rate": 50, "distancemax": 100}],
        "initializer": [{"name": "lifetimerandom", "min": 4, "max": 8}], "operator": [{"name": "movement", "drag": 1}, )" + turbulence +
                             R"(, {"name": "controlpointattract", "scale": 200, "threshold": 600}], "renderer": [{"name": "sprite"}]})";
    const double until = 60.0123;
    ParticleMotion watched = running(text), late = running(text), gap = running(text);
    play(watched, 0, until, 30);
    to(late, until);
    play(gap, 0, 3, 30);
    to(gap, until);
    const auto crowd = [](const ParticleMotion& motion) {
        std::array<double, 3> out{double(motion.alive()), 0, 0};
        for (const ParticleLook& look : looks(motion)) {
            out[1] += std::pow(look.position[0], 2) + std::pow(look.position[1], 2);
            out[2] += std::pow(look.velocity[0], 2) + std::pow(look.velocity[1], 2);
        }
        return std::array{out[0], std::sqrt(out[1] / out[0]), std::sqrt(out[2] / out[0])};
    };
    const auto seen = crowd(watched);
    check(seen[0] >= 200, "at least 200 particles are compared as a crowd");
    for (const auto& [motion, what] : {std::pair{&late, "a crowd first seen late is as one watched"}, std::pair{&gap, "a crowd seen after a gap is as one watched"}}) {
        const auto found = crowd(*motion);
        check(found[0] == seen[0] && near(found[1] / seen[1], 1, 0.1) && near(found[2] / seen[2], 1, 0.1), what);
        std::printf("  %s: %.0f and %.0f alive, %.1f and %.1f from the middle, %.1f and %.1f a second\n", what, found[0], seen[0], found[1], seen[1], found[2],
                    seen[2]);
    }
}

// GOAL (P4.551): forces and repeated bursts cannot take a frame: a full system with forces leaves a third of the frame's looks to the
//       others however long the gap; emitters whose duration is long over take next to none after a gap; and 64 systems that burst 20 times a
//       second with 15 turbulences end their frames, though each is a second after the one before.
// WHY-THIS-SHAPE: looks are what the work is counted in. The last case is in a child under an alarm, as in bounded(): what is broken there
//       is that a turn of the loop takes no look, which no count shows.
// CONTROL: particle_steps.cpp makeRoom() without its limit (g_all_looks) -> "FAIL: a full system with forces leaves looks for others";
//       particle_motion.cpp emit() following the periods past an emitter's duration (g_long_over) -> "FAIL: emitters long over take next to
//       nothing"; giveOne() taking no look (g_no_looks) -> "FAIL: 64 systems of repeated bursts and forces end their frames", by the alarm.
void boundedForces()
{
    Placed heavy(R"({"material": "m", "maxcount": 16384, "emitter": [{"name": "sphererandom", "rate": 10000}], "initializer": [{"name": "lifetimerandom",
        "min": 2, "max": 2}], "operator": [{"name": "movement"}, {"name": "vortex"}, {"name": "vortex_v2"}], "renderer": [{"name": "sprite"}]})");
    heavy.play(0, 3, 30, [](double) { return Round{}; });
    const std::size_t taken = heavy.to(4, {});
    check(heavy.motion.alive() == 16384, "the system with forces is full");
    check(taken > 10000 && taken <= kMaxSceneLooks * 2 / 3, std::format("a full system with forces leaves looks for others: it took {} of {}", taken, kMaxSceneLooks).c_str());

    const auto emitters = [](const std::string& rest) {
        std::string out;
        for (int i = 0; i < 64; ++i) {
            out += (i ? ", " : "") + std::string(R"({"name": "sphererandom", "rate": 0, "instantaneous": 16384, "flags": 4, "maxperiodicdelay": 0.001)") + rest + "}";
        }
        return out;
    };
    Placed over(R"({"material": "m", "maxcount": 100, "emitter": [)" + emitters(R"(, "duration": 1)") + R"(], "initializer": [{"name": "lifetimerandom",
        "min": 0.1, "max": 0.1}], "renderer": [{"name": "sprite"}]})");
    over.play(0, 3, 30, [](double) { return Round{}; });
    const std::size_t rest = over.to(5000, {});
    check(rest <= 1000, std::format("emitters long over take next to nothing after a gap: {} looks", rest).c_str());

    std::string turbulences;
    for (int i = 0; i < 15; ++i) turbulences += R"(, {"name": "turbulence"})";
    const std::string storm = R"({"material": "m", "maxcount": 100000, "emitter": [)" + emitters("") + R"(], "initializer": [{"name":
        "lifetimerandom", "min": 0, "max": 1, "exponent": 1000}], "operator": [{"name": "movement"})" + turbulences + R"(], "renderer": [{"name": "sprite"}]})";
    check(ends(20, [&] {
              Together scene;
              for (int i = 0; i < 64; ++i) scene.add(storm);
              for (int frame = 0; frame <= 10; ++frame) scene.frame(frame);
          }),
          "64 systems of repeated bursts and forces end their frames");
}

// GOAL (P4.551): with every force at its largest, and a drag that drives on (-1000) over a gap of most of a day, all a particle is drawn with is finite.
// CONTROL: particle_math.h bounded() passing its number on as it is (h_not_bounded) -> "FAIL: every number drawn with forces is finite".
// COVERAGE-ASSERT: the particles looked at are counted.
void finiteForces()
{
    const std::string forces[] = {
        "", R"(, {"name": "turbulence", "speedmin": 1e6, "speedmax": 1e6, "scale": 1e6, "timescale": 1e6})",
        R"(, {"name": "controlpointattract", "scale": 1e6, "threshold": 1e6, "flags": 0}, {"name": "controlpointattract", "scale": -1e6, "threshold": 1e6})",
        R"(, {"name": "vortex", "speedinner": 1e6, "speedouter": -1e6}, {"name": "vortex_v2", "speedinner": 1e6, "flags": 6, "ringpullforce": 1e6})",
        R"(, {"name": "maintaindistancetocontrolpoint", "distance": 1e6, "variablestrength": 1e6}, {"name": "reducemovementnearcontrolpoint", "reductioninner": 1e6})",
        R"(, {"name": "maintaindistancebetweencontrolpoints"}, {"name": "capvelocity", "maxspeed": 1e6})"};
    std::size_t looked = 0;
    std::string bad;
    for (const std::string& force : forces) {
        Placed driven(R"({"material": "m", "maxcount": 20, "emitter": [{"name": "boxrandom", "rate": 1, "distancemax": "1e6 1e6 1e6", "speedmin": 1e6, "speedmax": 1e6}],
            "initializer": [{"name": "lifetimerandom", "min": 86400, "max": 86400}], "operator": [{"name": "movement", "gravity": "1e6 -1e6 1e6", "drag": -1000},
            {"name": "angularmovement", "force": "1e6 1e6 1e6", "drag": -1000})" + force + R"(], "renderer": [{"name": "sprite"}]})");
        for (const double seconds : {0.0, 1.0, 50.0, 50.5, 80000.0}) {
            driven.to(seconds, {});
            for (const ParticleLook& look : driven.looks()) {
                ++looked;
                for (const auto& three : {look.position, look.rotation, look.velocity}) {
                    if (bad.empty() && !std::ranges::all_of(three, [](float v) { return std::isfinite(v); })) bad = std::format("at {} s with{}", seconds, force);
                }
            }
        }
    }
    check(looked >= 300, std::format("the particles of six driven systems are looked at ({})", looked).c_str());
    check(bad.empty(), "every number drawn with forces is finite");
    if (!bad.empty()) std::fprintf(stderr, "  first %s\n", bad.c_str());
}

// GOAL (P4.552): a file that names a control point there is not costs what it must: the system is hidden, saying so, where that part places
//       its particles, or is a pull that would have carried them away from one another, and drawn without it otherwise; a point whose
//       number does not read is none, not point 0; a rest or a stretch with its least above its most is put in order; and what is off
//       or done as written is not listed.
// WHY-THIS-SHAPE: the pull is read three times, one thing changed each time, so hiding always and hiding never both fail.
// CONTROL: backend/daemon/we_compat/particle_reader.cpp: a missing placing part not hiding (i_bright) -> "FAIL: a system whose placing part
//       names a missing point is hidden"; a missing tether taken to carry nothing (i_tether) -> "FAIL: a system a missing tether ...";
//       hiding what spreads by itself (i_always) -> "FAIL: a missing pull hides nothing that spreads by itself"; settle() not asking for a movement (i_unmoved) -> "FAIL: a missing pull without a
//       movement hides nothing"; never hiding for what is missing (i_never) -> "FAIL: a missing pull hides what it would have carried";
//       point() taking what does not read as the one meant without it (i_first) -> "FAIL: a number that does not read is no point"; the
//       periods as written (i_order) -> "FAIL: periods with their least above their most are put in order"; eachUnread() listing the
//       sound's settings with the sound off (i_silent) and locktopointer not read (i_lock) -> "FAIL: what is off or done is not listed: ...".
//       What is missing not said: by still() (i_unsaid), by placing() (i_unsaid_place), by point() (i_unsaid_point) -> the "... is listed" lines.
void points()
{
    const auto spot = [](const std::string& initializers, const std::string& operators) { return read(one(4, initializers, operators)); };
    const auto lists = [](const ParticleSystem& system, const std::string& part) { return std::ranges::contains(system.leftOut, part); };
    for (const char* name : {"mapsequencearoundcontrolpoint", "mapsequencebetweencontrolpoints"}) {
        const ParticleSystem placed = spot(std::format(R"(, {{"name": "{}", "controlpoint": 9, "controlpointend": 9}})", name), "");
        check(!placed.shown() && placed.hidden == std::format("its {} initializer", name), "a system whose placing part names a missing point is hidden");
        check(lists(placed, std::string(name) + "'s control point"), "the missing point of a placing part is listed");
    }
    const std::string tether = R"({"name": "maintaindistancetocontrolpoint", "controlpoint": 9})";
    check(!spot("", tether).shown() && lists(spot("", tether), "maintaindistancetocontrolpoint's control point"), "a system a missing tether would have placed is hidden and listed");

    const std::string moves = R"({"name": "movement"}, )", pull = R"({"name": "controlpointattract", "scale": 500, "controlpoint": 9})";
    const ParticleSystem carried = spot("", moves + pull), unmoved = spot("", pull), spread = read(R"({"material": "m", "maxcount": 9, "emitter": [{"name": "sphererandom", "distancemax": 200}],
        "operator": [)" + moves + pull + R"(], "renderer": [{"name": "sprite"}]})");
    const std::string part = "controlpointattract's control point";
    check(!carried.shown() && carried.hidden == "the " + part + " that spreads it", "a missing pull hides what it would have carried");
    check(unmoved.shown(), "a missing pull without a movement hides nothing");
    check(spread.shown(), "a missing pull hides nothing that spreads by itself");
    check(lists(carried, part) && lists(unmoved, part) && lists(spread, part), "a missing pull is listed each time");

    const ParticleSystem unread = read(R"({"material": "m", "maxcount": 9, "controlpoint": [{"id": 0, "offset": "10 0 0"}, {"id": "first", "offset": "70 0 0"}],
        "emitter": [{"name": "sphererandom", "controlpoint": "first"}, {"name": "sphererandom"}], "renderer": [{"name": "sprite"}]})");
    check(unread.controlPoints[0][0] == 10 && unread.emitters.size() == 2 && !unread.emitters[0].controlPoint && unread.emitters[1].controlPoint == 0u,
          "a number that does not read is no point");
    check(joined(unread.leftOut) == "an emitter's controlpoint;", ("a point that does not read is listed: " + joined(unread.leftOut)).c_str());

    const ParticleSystem turned = read(R"({"material": "m", "maxcount": 9, "emitter": [{"name": "sphererandom", "flags": 4, "minperiodicdelay": 5,
        "maxperiodicdelay": 1, "minperiodicduration": 3, "maxperiodicduration": 2}], "renderer": [{"name": "sprite"}]})");
    const auto& periodic = turned.emitters.at(0).periodic;
    check(periodic && periodic->delayMin == 1 && periodic->delayMax == 5 && periodic->durationMin == 2 && periodic->durationMax == 3,
          "periods with their least above their most are put in order");

    const ParticleSystem honoured = read(R"({"material": "m", "maxcount": 9, "flags": 5, "controlpoint": [{"id": 1, "flags": 17, "locktopointer": true},
        {"id": 2, "flags": 2, "offset": "1 2 3", "angles": "0 0 1"}, {"id": 3, "wobble": 1}], "emitter": [{"name": "sphererandom", "controlpoint": 1,
        "audioprocessingmode": 0, "audioprocessingbounds": "0.2 0.9", "audioprocessingexponent": 2}, {"name": "sphererandom", "controlpoint": 2, )" + kHears + R"(}],
        "operator": [{"name": "movement", "gravity": "0 -1 0", "flags": 1, "gravityspeedlimit": 100}, {"name": "turbulence", "blendinstart": 0.1, "blendinend": 0.2,
        "audioprocessingmode": 0, "audioprocessingfrequencyend": 9}, {"name": "vortex_v2", "flags": 7, "ringradius": 90, "centerforce": 0.5}],
        "renderer": [{"name": "spritetrail", "length": 0.1, "maxlength": 20, "minlength": 1}]})");
    check(honoured.shown() && honoured.leftOut.empty(), ("what is off or done is not listed: " + joined(honoured.leftOut)).c_str());
}

// ---- ropes and rope trails (T72a) ------------------------------------------------------------------
// Controls named from here on: control_batch.sh 2026-12-22 (T72a), --phase the phase they stand over, each restored green.

// Particles that `renderers` draw, given off as `emitter` says from the layer's middle, living `life` seconds, of sizes that tell them apart.
std::string roped(const std::string& renderers, const std::string& emitter = R"("rate": 20)", double life = 3, const std::string& operators = "",
                  int most = 500, int flags = 0)
{
    return std::format(R"({{"material": "m", "maxcount": {}, "flags": {}, "emitter": [{{"name": "sphererandom", "distancemin": 0, "distancemax": 50, {}}}],
        "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "sizerandom", "min": 10, "max": 1000}},
        {{"name": "velocityrandom", "min": "20 60 0", "max": "80 90 0"}}],
        "operator": [{{"name": "movement", "gravity": "0 -50 0", "drag": 0.3}}{}], "renderer": [{}]}})",
                       most, flags, emitter, life, life, operators, renderers);
}

std::vector<ParticlePast> wayOf(const ParticleMotion& motion, std::size_t i, const ParticleSystem& system, std::size_t sprite = 0, const ParticleSpace& space = kFlat)
{
    std::vector<ParticlePast> out;
    motion.way(i, motion.look(i, space), *system.sprites.at(sprite).rope->trail, space, out);
    return out;
}

// GOAL (P4.562): a rope trail lies where its particle has been, back to the three quarters of its file's length its 4 segments reach, or to
//       where the particle was born; and it is the same at 30 and at 144 frames a second, after a gap and after a late start.
// WHY-THIS-SHAPE: each place is held against a second run of the system asked for the time that place says it is of, so that a way of the
//       right length laid elsewhere fails; the ages alone would not show it. The last place lies between two that are kept, on the straight
//       line there, so it is left out of that. Plain motion and one that goes by steps keep their places in two different ways.
// CONTROL: backend/daemon/we_compat/particle_motion.cpp: rememberWay() keeping where the particle is at the frame, not at the even time
//       (w_frame) -> "FAIL: plain: a trail lies where its particle was"; backend/daemon/we_compat/particle_steps.cpp follow() keeping the
//       step's end (w_step) -> "FAIL: by steps: a trail lies where its particle was"; giveOne() not keeping the way up to the frame
//       (w_late) -> "FAIL: plain: a trail is the same after a late start"; moveAll() keeping one place a frame, where the particle is by then
//       (w_gap) -> "FAIL: plain: a trail is the same at 144 frames a second"; particle_reader.cpp's length not one segment short (w_long) ->
//       "FAIL: plain: a trail reaches back as far as its file says"; way() not taking the places from the scene back to the layer (w_layer) ->
//       "FAIL: a trail that stays in the scene stays as its layer moves".
// COVERAGE-ASSERT: at least 100 places are held against the second run, and 50 ways compared each time.
void ropeWay()
{
    const double end = 12.0123;
    for (const auto& [kind, operators] : {std::pair<std::string, std::string>{"plain", ""}, {"by steps", R"(, {"name": "vortex_v2", "speedinner": 200})"}}) {
        // Its places are 0.275 s apart: 16 and a half steps, so that every other one is kept from within a step.
        const std::string text = roped(R"({"name": "ropetrail", "length": 1.1, "segments": 4})", R"("rate": 20)", 3, operators);
        const ParticleSystem system = read(text);
        ParticleMotion slow = running(text), fast = running(text), gap = running(text), late = running(text);
        play(slow, 0, end, 30);
        play(fast, 0, end, 144);
        play(gap, 0, 2, 30);
        to(gap, end);
        to(late, end);
        std::size_t places = 0, whole = 0, longest = 0;
        double off = 0;
        for (std::size_t i = 0; i < slow.alive(); ++i) {
            const auto way = wayOf(slow, i, system);
            const double reach = std::min(0.825, slow.age(i));
            whole += near(way.back().ago, reach, 1e-6);
            longest += reach == 0.825;
            for (std::size_t n = 1; n + 1 < way.size(); ++n) {
                ParticleMotion then = running(text);
                to(then, end - way[n].ago);
                for (std::size_t j = 0; j < then.alive(); ++j) {
                    if (!near(then.age(j), slow.age(i) - way[n].ago, 1e-6)) continue;
                    const ParticleLook was = then.look(j, kFlat);
                    ++places;
                    off = std::max(off, std::hypot(was.position[0] - way[n].position[0], was.position[1] - way[n].position[1]));
                }
            }
        }
        check(places >= 100, std::format("{}: at least 100 places of trails are held against where the particle was, not {}", kind, places).c_str());
        check(off < 0.5, (kind + ": a trail lies where its particle was").c_str());
        check(whole == slow.alive() && longest > 30 && longest < slow.alive(), (kind + ": a trail reaches back as far as its file says").c_str());
        if (!(off < 0.5) || whole != slow.alive()) std::fprintf(stderr, "  up to %.3f units off; %zu of %zu reach as far\n", off, whole, slow.alive());
        for (const auto& [other, what] : {std::pair<const ParticleMotion*, const char*>{&fast, "at 144 frames a second"}, {&gap, "after a gap"}, {&late, "after a late start"}}) {
            double most = 0;
            std::size_t compared = 0;
            for (std::size_t i = 0; i < slow.alive() && slow.alive() == other->alive(); ++i) {
                const auto a = wayOf(slow, i, system), b = wayOf(*other, i, system);
                if (a.size() != b.size()) {
                    most = std::numeric_limits<double>::infinity();
                    continue;
                }
                ++compared;
                for (std::size_t n = 0; n < a.size(); ++n) {
                    most = std::max(most, std::hypot(a[n].position[0] - b[n].position[0], a[n].position[1] - b[n].position[1]) + std::abs(a[n].ago - b[n].ago));
                }
            }
            // One that goes by steps catches up in no more than 129 of them, longer than when watched (P4.550); P4-43A gives 0.2 units.
            const double bound = kind == "by steps" && other != &fast ? 0.25 : 0.1;
            check(compared >= 50 && most < bound, std::format("{}: a trail is the same {}", kind, what).c_str());
            if (compared < 50 || !(most < bound)) std::fprintf(stderr, "  %zu ways, up to %.4f apart\n", compared, most);
        }
    }

    // One that stays in the scene: its layer goes 100 to the right between two frames, and what lies behind it does not. No place is kept between
    // the two, so the same one comes first in both.
    Placed stays(roped(R"({"name": "ropetrail", "length": 1})", R"("rate": 20)", 3, "", 500, 1));
    stays.play(0, 5.1, 30, [](double) { return Round{}; });
    const std::size_t alive = stays.motion.alive();
    std::vector<std::vector<ParticlePast>> before;
    for (std::size_t i = 0; i < alive; ++i) before.push_back(wayOf(stays.motion, i, *stays.system, 0, stays.space));
    stays.to(5.101, Round{.layer = 100});
    double moved = 0;
    std::size_t compared = 0;
    for (std::size_t i = 0; i < std::min(alive, stays.motion.alive()); ++i) {
        const auto way = wayOf(stays.motion, i, *stays.system, 0, stays.space);
        if (way.size() < 3 || before[i].size() < 3) continue;
        ++compared;
        moved = std::max(moved, std::abs(way[1].position[0] + 100 - before[i][1].position[0]));
    }
    check(compared >= 40 && moved < 0.01, "a trail that stays in the scene stays as its layer moves");
    if (compared < 40 || !(moved < 0.01)) std::fprintf(stderr, "  %zu ways, up to %.4f units off\n", compared, moved);
}

// GOAL (P4.565): a picture that scrolls along a rope moves with the particles: each keeps its place on the picture, but for whole
//       repeats, from frame to frame, also as emission ends, a burst comes, a script pauses it or asks for more, or the count changes;
//       and a rope at a steady rate shows about one repeat. One that does not scroll moves no faster than its particles grow old.
// WHY-THIS-SHAPE: every living particle's place is held against its own a frame before. How many repeats show is asked too, as a picture
//       that stands at one place for all would leap nowhere. Particles are told apart by their sizes, which are random and kept.
// CONTROL: particle_motion.cpp: onPicture() counting repeats by those alive now (p_alive) -> "FAIL: emission ends: a scrolling picture keeps
//       its place at every particle"; or counting from the newest alive (p_number) -> "FAIL: steady: a scrolling picture ..."; particle_reader.cpp
//       ropeRepeat() always the 500 places there are (p_most) -> "FAIL: a steady rope shows one repeat of a scrolling picture"; alongRope() always counting
//       (p_count) -> "FAIL: a picture that does not scroll moves evenly as particles come and go".
// COVERAGE-ASSERT: at least 5,000 places are compared in each case.
void ropePicture()
{
    using Factors = std::function<ParticleFactors(double)>;
    struct Case {
        const char* name;
        std::string emitter;
        Factors factors;
    };
    const Factors plain = [](double) { return ParticleFactors{}; };
    const std::string steady = R"("rate": 20)";
    const Case cases[] = {
        {"steady", steady, plain},
        {"emission ends", steady + R"(, "duration": 5)", plain},
        {"a burst besides", steady + R"(, "instantaneous": 30)", plain},
        {"a script pauses it", steady, [](double t) { ParticleFactors f; f.run.playing = t < 5; return f; }},
        {"a script asks for more", steady, [](double t) { ParticleFactors f; f.run.asked = std::uint64_t(t * 3); return f; }},
        {"the count changes", steady, [](double t) { ParticleFactors f; f.count = t < 4 ? 1 : t < 6 ? 2 : 0.3; return f; }}};
    for (const Case& each : cases) {
        ParticleMotion motion = running(roped(R"({"name": "rope", "uvscrolling": true})", each.emitter));
        std::vector<std::pair<float, double>> before;
        double leap = 0, shown = 0;
        std::size_t compared = 0;
        for (int frame = 0; frame <= 9 * 60; ++frame) {
            const double seconds = frame / 60.0;
            to(motion, seconds, each.factors(seconds));
            std::vector<std::pair<float, double>> now;
            for (std::size_t i = 0; i < motion.alive(); ++i) now.emplace_back(motion.look(i, kFlat).width, motion.onPicture(i, 1));
            for (const auto& [size, place] : now) {
                const auto was = std::ranges::find(before, size, &std::pair<float, double>::first);
                if (was == before.end()) continue;
                ++compared;
                leap = std::max(leap, std::abs(std::remainder(place - was->second, 1.0)));
            }
            before = std::move(now);
            if (frame == 4 * 60 && motion.alive() > 1) shown = motion.onPicture(0, 1) - motion.onPicture(motion.alive() - 1, 1);
        }
        const std::string name = each.name;
        check(compared >= 5000, (name + ": at least 5000 places on a scrolling picture are compared").c_str());
        check(leap < 1e-6, (name + ": a scrolling picture keeps its place at every particle").c_str());
        if (!(leap < 1e-6)) std::fprintf(stderr, "  leaps by up to %.4f of the picture\n", leap);
        if (name == "steady") {
            check(shown > 0.9 && shown < 1.1, "a steady rope shows one repeat of a scrolling picture");
            if (!(shown > 0.9 && shown < 1.1)) std::fprintf(stderr, "  shows %.3f\n", shown);
        }
    }
    // Not scrolling: a frame is a 180th of a life, and a place moves on by no more than one and a half of that.
    ParticleMotion motion = running(roped(R"({"name": "rope"})"));
    std::vector<std::pair<float, double>> before;
    double step = 0;
    std::size_t compared = 0;
    for (int frame = 4 * 60; frame <= 9 * 60; ++frame) {
        to(motion, frame / 60.0);
        std::vector<std::pair<float, double>> now;
        for (std::size_t i = 0; i < motion.alive(); ++i) now.emplace_back(motion.look(i, kFlat).width, motion.alongRope(i, true));
        for (const auto& [size, place] : now) {
            const auto was = std::ranges::find(before, size, &std::pair<float, double>::first);
            if (was == before.end()) continue;
            ++compared;
            step = std::max(step, std::abs(place - was->second));
        }
        before = std::move(now);
    }
    check(compared >= 5000 && step < 1.5 / 180, "a picture that does not scroll moves evenly as particles come and go");
    if (compared < 5000 || !(step < 1.5 / 180)) std::fprintf(stderr, "  %zu places, by up to %.4f a frame\n", compared, step);
}

// GOAL (P4.566): a trail that fades towards its ends is as visible at one frame as at the next, the shortest one too.
// WHY-THIS-SHAPE: what is seen is its opacity summed along it as it is drawn, straight between its places, over 600 frames at 61 a second,
//       which no kept time falls in with; the number of places alone does not show one whose every place is at a clear end.
// CONTROL: particle_motion.cpp way() laying one that fades by the places kept (f_kept_places) -> "FAIL: a fading trail of 0 s is as visible at
//       every frame", and the other lengths'.
void ropeFades()
{
    for (const double length : {0.0, 0.02, 0.05, 0.2}) {
        const std::string text = roped(std::format(R"({{"name": "ropetrail", "length": {}, "uvscrolling": true, "fadealpha": true}})", length), R"("rate": 0, "instantaneous": 1)", 100);
        const ParticleSystem system = read(text);
        const double reach = system.sprites.at(0).rope->trail->length;
        ParticleMotion motion = running(text);
        double least = std::numeric_limits<double>::infinity(), most = 0;
        for (int frame = 0; frame < 600; ++frame) {
            to(motion, 1 + frame / 61.0);
            const auto way = wayOf(motion, 0, system);
            const auto opacity = [reach](double ago) { return std::sin(std::clamp(ago / reach, 0.0, 1.0) * std::numbers::pi); };
            double seen = 0;
            for (std::size_t n = 0; n + 1 < way.size(); ++n) seen += (opacity(way[n].ago) + opacity(way[n + 1].ago)) / 2 * (way[n + 1].ago - way[n].ago) / reach;
            least = std::min(least, seen);
            most = std::max(most, seen);
        }
        check(least > 0.4 && most - least < 0.01, std::format("a fading trail of {} s is as visible at every frame", length).c_str());
        if (!(least > 0.4 && most - least < 0.01)) std::fprintf(stderr, "  %.3f to %.3f of it is seen\n", least, most);
    }
}

// GOAL (P4.567): gravity pulls particles that stay in the scene down the scene however their layer is turned, by the plain way and by
//       steps; those held in the layer it pulls along the layer's own down.
// WHY-THIS-SHAPE: a quarter turn, so the two directions are square to each other, and where the particle is in the scene is asked. A force
//       that never acts (a cap far off) is what makes a system go by steps.
// CONTROL: backend/daemon/we_compat/particle_motion.cpp fall() turning gravity with the layer (g_plain) -> "FAIL: plain: gravity pulls down the scene
//       ..."; backend/daemon/we_compat/particle_steps.cpp step() leaving it in the layer (g_stepped) -> "FAIL: by steps: gravity pulls down
//       the scene ..."; fall() and step() taking every system's for the scene's (g_held, g_held_steps) -> "FAIL: plain:
//       gravity turns with the layer ..." and "FAIL: by steps: gravity turns with the layer ...".
void sceneGravity()
{
    ParticleSpace turned;
    turned.toScene = rotationMatrix(2, std::numbers::pi / 2);
    turned.toLayer = rotationMatrix(2, -std::numbers::pi / 2);
    const std::string falls = R"({"name": "movement", "gravity": "0 -100 0"})";
    for (const auto& [kind, operators] : {std::pair<std::string, std::string>{"plain", falls}, {"by steps", falls + R"(, {"name": "capvelocity", "maxspeed": 100000})"}}) {
        for (const bool stays : {true, false}) {
            std::string text = one(10, "", operators);
            text.insert(1, std::format(R"("flags": {}, )", int(stays)));
            ParticleMotion motion = running(text);
            for (int frame = 0; frame <= 30; ++frame) {
                std::size_t left = kMaxSceneLooks;
                motion.advance(frame / 30.0, {}, turned, kAll, left);
            }
            if (motion.alive() != 1) {
                check(false, "the falling particle lives");
                continue;
            }
            const auto at = motion.look(0, turned).position;
            const PuppetMatrix& m = turned.toScene;
            const double x = m[0] * at[0] + m[4] * at[1], y = m[1] * at[0] + m[5] * at[1];
            const bool ok = stays ? near(x, 0, 0.1) && near(y, -50, 0.5) : near(x, 50, 0.5) && near(y, 0, 0.1);
            check(ok, (kind + (stays ? ": gravity pulls down the scene what stays in it, however its layer is turned" : ": gravity turns with the layer for what is held in it")).c_str());
            if (!ok) std::fprintf(stderr, "  at %.2f, %.2f in the scene\n", x, y);
        }
    }
}

// GOAL (P4.563, P4.568): whatever a rope's file says, a system holds only as many particles as its trails leave quads for, 16,384 in all, and what
//       that cuts is listed; a trail has no more parts than are counted for it, and every number of it is finite.
// WHY-THIS-SHAPE: the parts laid are held against the count the index buffer is made by, for trails of two spacings in one system: counted
//       at one spacing and laid at another, 1,290 pieces went into a buffer for 600.
// CONTROL: particles.h quadsEach() counting 4 places for every trail (h_spacing) -> "FAIL: a trail has no more parts than
//       are counted for it"; places() without quadsEach() (h_places) -> "FAIL: a system of trails holds no more than its quads";
//       particle_reader.cpp: subdivision not bounded (h_divides) -> "FAIL: a rope is not divided past its limit"; what is cut listed by the 16,384 alone (h_untold) ->
//       "FAIL: the particles a trail leaves no quads for are listed"; an uvscale of 0 let through (h_zero) -> "FAIL: every number of a rope is finite".
// COVERAGE-ASSERT: 400 ways at least are looked at.
void ropeHostile()
{
    const auto file = [](const std::string& renderers, int most, double life) {
        return std::format(R"({{"material": "m", "maxcount": {}, "emitter": [{{"name": "boxrandom", "rate": 1e5, "distancemax": "1e6 1e6 1e6", "speedmin": 1e6,
            "speedmax": 1e6}}], "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "sizerandom", "min": 1e6, "max": 1e6}}],
            "operator": [{{"name": "movement", "gravity": "1e6 1e6 1e6", "drag": -1e6}}, {{"name": "oscillateposition", "scalemax": 1e6}}], "renderer": [{}]}})",
                           most, life, life, renderers);
    };
    const std::string coarse = R"({"name": "ropetrail", "length": 100, "segments": 2, "subdivision": 0})", fine = R"({"name": "ropetrail", "length": 1, "segments": 60, "subdivision": 0})";
    std::string many;
    for (int i = 0; i < 64; ++i) many += std::string(i ? ", " : "") + R"({"name": "ropetrail", "length": 86400, "segments": 1e9, "subdivision": 1e9})";
    const std::string files[] = {
        file(coarse + ", " + fine, 500, 100),
        file(many, 1000000000, 86400),
        file(R"({"name": "ropetrail", "length": -5, "segments": -1, "subdivision": -4, "uvscale": 0, "uvscrolling": true, "fadealpha": true, "fadesize": true})", 1000000000, 0.5),
        file(R"({"name": "ropetrail", "length": 0, "segments": 0, "uvscale": -1, "uvscrolling": true}, {"name": "rope", "uvscale": 0, "uvscrolling": true, "subdivision": 1e300}, {"name": "rope", "uvscale": -7})", 3, 86400),
        file(R"({"name": "ropetrail", "length": "x", "segments": [], "subdivision": {}, "uvscale": "0 0 0"}, {"name": "sprite"})", 1000000000, 1e-9)};
    std::size_t ways = 0;
    bool finite = true, counted = true, held = true, divided = true;
    for (const std::string& text : files) {
        const ParticleSystem system = read(text);
        check(system.shown(), "a crafted rope file is drawn");
        for (const ParticleSprite& sprite : system.sprites) divided = divided && (!sprite.rope || sprite.rope->subdivision < kMaxRopePieces);
        ParticleMotion motion = running(text);
        for (const double seconds : {0.0, 0.02, 50.0, 80000.0, 80000.02}) {
            to(motion, seconds);
            held = held && motion.alive() * system.quadsEach() <= kMaxLiveParticles;
            for (std::size_t i = 0; i < motion.alive(); i += 1 + motion.alive() / 20) {
                for (std::size_t s = 0; s < system.sprites.size(); ++s) {
                    if (!system.sprites[s].rope) continue;
                    if (!system.sprites[s].rope->trail) {
                        finite = finite && std::isfinite(motion.alongRope(i, true)) && std::isfinite(motion.onPicture(i, system.sprites[s].rope->uvScale));
                        continue;
                    }
                    const auto way = wayOf(motion, i, system, s);
                    ++ways;
                    counted = counted && way.size() <= system.quadsEach(*system.sprites[s].rope) + 1;
                    for (const ParticlePast& past : way) {
                        finite = finite && std::isfinite(past.ago) && std::ranges::all_of(past.position, [](double v) { return std::isfinite(v); });
                    }
                }
            }
        }
    }
    check(ways >= 400, std::format("the ways of crafted rope files are looked at, {} of them", ways).c_str());
    check(divided, "a rope is not divided past its limit");
    check(held, "a system of trails holds no more than its quads");
    check(counted, "a trail has no more parts than are counted for it");
    check(finite, "every number of a rope is finite");

    const ParticleSystem past = read(file(coarse + ", " + fine, 500, 100)), fits = read(file(coarse + ", " + fine, 10, 100));
    check(past.places() < 500 && std::ranges::contains(past.leftOut, std::format("more than {} particles at once", past.places())),
          "the particles a trail leaves no quads for are listed");
    check(fits.places() == 10 && fits.leftOut.empty(), "a system of trails that fits lists nothing");
}

// ---- systems set off by particles (T73a) -----------------------------------------------------------
// Controls named from here on: control_batch.sh 2026-12-23 (T73a), --phase the phase they stand over, each restored green. The files broken are in
// backend/daemon/we_compat/.

// A layer's system with its children, stepped as SceneRenderer::stepParticles() does it, all shown at one sprite a particle.
struct Family {
    struct One {
        std::size_t place = 0;
        std::shared_ptr<SceneParticles::Running> running;
        // Of one in copies: which child of `running`; of any other, where its children are among `ones`.
        std::optional<std::size_t> child;
        std::vector<std::size_t> children;
        ParticleFactors factors;
        ParticleSpace space;
    };
    std::vector<PlacedParticles> placed;
    std::vector<One> ones;
    PuppetMatrix layer = translationMatrix(0, 0, 0);
    ParticleLooks left;

    explicit Family(const std::vector<std::pair<std::string, std::string>>& files)
    {
        ParticleSystems systems;
        for (const auto& [name, text] : files) systems.emplace(name, std::make_shared<const ParticleSystem>(read(text)));
        placed = placedParticles(systems, files.front().first);
        std::erase_if(placed, [](const PlacedParticles& each) { return each.system == nullptr; });
        const std::vector<ParticleNeed> need = needOf(placed, seen());
        std::vector<std::size_t> root(placed.size()), made(placed.size());
        std::vector<std::optional<std::size_t>> child(placed.size());
        std::vector<std::vector<ParticleCopies::Child>> children(placed.size());
        for (std::size_t i = 0; i < placed.size(); ++i) {
            const PlacedParticles& each = placed[i];
            root[i] = each.copied ? root[*each.parent] : i;
            if (!each.copied || !need[i].runs) continue;
            child[i] = children[root[i]].size();
            children[root[i]].push_back({each.system, each.child, child[*each.parent]});
        }
        const auto seed = [](std::size_t place) { return 7 * kMaxLayerSystems + place; };
        for (std::size_t i = 0; i < placed.size(); ++i) {
            if (!need[i].runs) continue;
            made[i] = ones.size();
            One one{.place = i, .running = {}, .child = child[i], .children = {}, .factors = {}, .space = {}};
            if (child[i]) {
                one.running = ones[made[root[i]]].running;
                ones[made[root[i]]].children.push_back(ones.size());
            } else {
                ParticleBeginning beginning;
                for (std::optional<std::size_t> at = i; at; at = placed[*at].parent) {
                    if (placed[*at].child.probability < 1) beginning.turns.push_back({seed(*at), placed[*at].child.probability});
                }
                std::shared_ptr<SceneParticles::Running> beside;
                if (placed[i].child.restarts) {
                    beginning.every = placed[*placed[i].parent].system->periodsEvery();
                    beside = ones[made[*placed[i].parent]].running;
                    beside->motion.keepPeriods(placed[i].system->longestLife());
                }
                ParticleCopies copies;
                if (!children[i].empty()) copies = ParticleCopies(placed[i].system, children[i], seed(i), {});
                one.running = std::make_shared<SceneParticles::Running>(SceneParticles::Key{}, ParticleMotion(placed[i].system, seed(i), 1, {}, beginning),
                                                                        std::move(copies), beside);
            }
            ones.push_back(std::move(one));
        }
    }
    std::vector<bool> seen() const
    {
        std::vector<bool> out;
        for (const PlacedParticles& each : placed) out.push_back(each.reached && each.system->shown());
        return out;
    }
    void to(double seconds, const ParticleFactors& factors = {})
    {
        std::vector<double> counts, copyCounts;
        std::vector<std::vector<ParticleCopies::Room>> rooms(ones.size());
        for (std::size_t i = 0; i < ones.size(); ++i) {
            One& one = ones[i];
            if (one.child) continue;
            one.factors = factors;
            counts.push_back(one.running->motion.count(seconds, factors));
            if (one.children.empty()) continue;
            rooms[i] = one.running->copies.wanted(factors);
            for (const ParticleCopies::Room& room : rooms[i]) {
                counts.push_back(room.particles);
                copyCounts.push_back(room.copies);
            }
        }
        const double share = std::max(evenShare(counts, kMaxSceneParticles), 1.0), copies = evenShare(copyCounts, kMaxSceneCopies);
        left = {};
        for (std::size_t i = 0; i < ones.size(); ++i) {
            One& one = ones[i];
            if (one.child) continue;
            const PlacedParticles& at = placed[one.place];
            one.space.toScene = product(layer, at.place);
            one.space.toLayer = affineInverse(one.space.toScene);
            one.space.scene = {{1920, 1080}, seconds, std::fmod(0.25 + seconds / 86400, 1.0)};
            ParticleMotion& motion = one.running->motion;
            if (at.parent && at.child.pointsFrom) {
                const One& above = *std::ranges::find(ones, *at.parent, &One::place);
                pointsAtParticles(*at.system, *at.child.pointsFrom, std::nullopt, motion, &above.running->motion,
                                  product(*one.space.toLayer, above.space.toScene), one.factors);
            }
            if (one.running->parent) one.space.parent = &one.running->parent->motion;
            for (ParticleCopies::Room& room : rooms[i]) room = {std::min(room.particles, share), std::min(room.copies, copies), room.each, true};
            if (rooms[i].empty()) motion.advance(seconds, one.factors, one.space, share, left.drawn);
            else one.running->copies.advance(motion, true, seconds, one.factors, one.space, share, rooms[i], std::nullopt, left);
        }
    }
    void play(double from, double until, double rate, const ParticleFactors& factors = {})
    {
        for (double frame = std::ceil(from * rate); frame / rate < until; ++frame) to(frame / rate, factors);
        to(until, factors);
    }
    // Those of a file, each where it is in the scene, in the order of their sizes, which are random and kept.
    std::vector<ParticleLook> looks(const std::string& file) const
    {
        std::vector<ParticleLook> out;
        const auto add = [&out](const ParticleMotion& motion, const ParticleSpace& space, const PuppetMatrix& toScene, const ParticleVec& origin) {
            for (std::size_t i = 0; i < motion.alive(); ++i) {
                ParticleLook look = motion.look(i, space);
                const PuppetMatrix& m = toScene;
                const ParticleVec at{look.position[0] + origin[0], look.position[1] + origin[1], look.position[2] + origin[2]};
                for (std::size_t c = 0; c < 3; ++c) look.position[c] = float(m[c] * at[0] + m[4 + c] * at[1] + m[8 + c] * at[2] + m[12 + c]);
                out.push_back(look);
            }
        };
        for (const One& one : ones) {
            if (placed[one.place].file != file) continue;
            if (!one.child) {
                add(one.running->motion, one.space, one.space.toScene, {});
                continue;
            }
            const One& first = *std::ranges::find_if(ones, [&](const One& each) { return !each.child && each.running == one.running; });
            const bool stays = placed[one.place].system->worldSpace;
            for (const ParticleCopies::Copy& copy : one.running->copies.of(*one.child)) {
                ParticleSpace space;
                space.heritage = copy.heritage ? &*copy.heritage : nullptr;
                const auto origin = stays ? ParticleVec{} : one.running->copies.originIn(*one.child, copy, first.space).value_or(ParticleVec{});
                add(copy.motion, space, stays ? space.toScene : product(first.space.toScene, one.running->copies.linear(*one.child)), origin);
            }
        }
        std::ranges::sort(out, {}, &ParticleLook::width);
        return out;
    }
    std::size_t alive(const std::string& file) const { return looks(file).size(); }
    std::span<const ParticleCopies::Copy> copies(const std::string& file) const
    {
        for (const One& one : ones) {
            if (one.child && placed[one.place].file == file) return one.running->copies.of(*one.child);
        }
        return {};
    }
    std::vector<double> places(const std::string& file, std::size_t axis = 0) const
    {
        std::vector<double> out;
        for (const ParticleLook& look : looks(file)) out.push_back(look.position[axis]);
        std::ranges::sort(out);
        return out;
    }
};

// Why they are not at these places; empty when they are.
std::string notAt(const std::vector<double>& places, std::vector<double> expected, double within)
{
    std::ranges::sort(expected);
    if (places.size() != expected.size()) return std::format("{} particles, not {}", places.size(), expected.size());
    for (std::size_t i = 0; i < places.size(); ++i) {
        if (!near(places[i], expected[i], within)) return std::format("one at {:.2f}, not {:.2f}", places[i], expected[i]);
    }
    return {};
}
void checkAt(const std::vector<double>& places, const std::vector<double>& expected, double within, const std::string& what)
{
    const std::string why = notAt(places, expected, within);
    check(why.empty(), what.c_str());
    if (!why.empty()) std::fprintf(stderr, "  %s\n", why.c_str());
}
void checkMany(bool ok, const std::string& what, std::size_t a, std::size_t b = 0)
{
    check(ok, what.c_str());
    if (!ok) std::fprintf(stderr, "  %zu, %zu\n", a, b);
}

// From its system's own place, unless `rest` says otherwise.
std::string gives(const std::string& rest) { return R"({"name": "sphererandom", "distancemin": 0, "distancemax": 0, )" + rest + "}"; }
std::string atOnceOnly(int many, const std::string& rest = "") { return gives(std::format(R"("rate": 0, "instantaneous": {}{})", many, rest)); }
const std::string kMoves = R"({"name": "movement"})";
// It goes by steps, for a force that never acts.
const std::string kSteps = kMoves + R"(, {"name": "capvelocity", "maxspeed": 100000})";

struct Made {
    std::string emitters;
    double life = 1;
    std::string initializers;
    std::string operators = kMoves;
    std::string children;
    int flags = 0;
    double most = 1000;

    operator std::string() const
    {
        return std::format(R"({{"material": "m", "maxcount": {}, "flags": {}, "emitter": [{}], "initializer": [{{"name": "lifetimerandom", "min": {}, "max": {}}},
            {{"name": "sizerandom", "min": 10, "max": 1000}}{}], "operator": [{}], "renderer": [{{"name": "sprite"}}], "children": [{}]}})",
                           most, flags, emitters, life, life, initializers, operators, children);
    }
};
std::string childOf(const std::string& file, const std::string& type, const std::string& rest = R"(, "maxcount": 1000)")
{
    return std::format(R"({{"name": "{}", "type": "{}"{}}})", file, type, rest);
}
std::string thrown(double x) { return std::format(R"(, {{"name": "velocityrandom", "min": "{} 0 0", "max": "{} 0 0"}})", x, x); }

// GOAL (P4.570): a child set off at birth begins where and when its parent's particle was born, and one set off at death where and when that died, not
//       at the frame after: at 30 and at 144 frames a second, after a late start and after a gap, for systems that move plainly and by steps.
// WHY-THIS-SHAPE: the parents go 100 units a second and what they set off 300, and each place expected is worked out from the files' numbers, so one
//       that begins a 30th of a second late is 10 units off. Runs compared with one another alone would pass with all of them wrong alike. The rate
//       meets no frame of either.
// CONTROL: particle_copies.cpp setOff() beginning at the frame, at birth (a_birth) and at death (a_death) -> "FAIL: plain at 30 frames a second: what is set off at
//       birth ..." and "... at death ..."; particle_motion.cpp tellDeath() telling where one was at the frame before (a_place) -> "FAIL: plain at 30 ...
//       at death"; its follow() left out alone (a_place_steps) -> "FAIL: by steps at 30 frames ... at death ..."; emit() not going back by the telling's reach (a_reach) -> "FAIL: plain after a
//       late start: ... at death ..." and (a_reach_gap) "... after a gap ...".
// COVERAGE-ASSERT: the numbers expected are 6 at least of each kind.
void setOffTimes()
{
    const double rate = 17.3, life = 0.6137, lasts = 0.4, end = 5.0123;
    std::vector<double> births, deaths;
    for (int k = 1; k / rate <= end; ++k) {
        const double born = end - k / rate, died = born - life;
        if (born < lasts) births.push_back(300 * born);
        if (died >= 0 && died < lasts) deaths.push_back(100 * life + 300 * died);
    }
    check(births.size() >= 6 && deaths.size() >= 6, "at least 6 of each kind are set off");
    for (const auto& [kind, moves] : {std::pair<std::string, std::string>{"plain", kMoves}, {"by steps", kSteps}}) {
        const std::string piece = Made{atOnceOnly(1), lasts, thrown(300), moves};
        const std::vector<std::pair<std::string, std::string>> files = {
            {"top", Made{gives(std::format(R"("rate": {})", rate)), life, thrown(100), moves, childOf("a", "eventspawn") + ", " + childOf("b", "eventdeath")}},
            {"a", piece},
            {"b", piece}};
        Family slow(files), fast(files), late(files), gap(files);
        slow.play(0, end, 30);
        fast.play(0, end, 144);
        late.to(end);
        gap.play(0, 1.1, 30);
        gap.to(end);
        for (const auto& [family, how] : {std::pair<const Family*, const char*>{&slow, "at 30 frames a second"}, {&fast, "at 144 frames a second"}, {&late, "after a late start"}, {&gap, "after a gap"}}) {
            checkAt(family->places("a"), births, 0.3, std::format("{} {}: what is set off at birth begins where and when that was", kind, how));
            checkAt(family->places("b"), deaths, 0.3, std::format("{} {}: what is set off at death begins where and when that was", kind, how));
        }
    }
}

// GOAL (P4.571): a child that follows a particle goes along with it, evenly between frames; when the particle dies it gives off nothing more, and what
//       is there lives out: also at 10 frames a second, after a late start and after a gap.
// WHY-THIS-SHAPE: one follower's particles go with it and one's stay in the scene, so that where it is and which way it came are each seen. Every place
//       expected is worked out from the files. The parent falls as it goes, so that a straight way from one frame to the next, or from a late start, is not the one it went.
// CONTROL: particle_copies.cpp bringUp() leaving the origin where it was (b_stands) -> "FAIL: plain at 30 frames a second: a follower goes along with its particle";
//       never stopping (b_goes_on) -> "... stops giving off as its particle dies, and what is there lives out"; stepTo() taking a copy away as it stops
//       (b_cut) -> the same line; m_byWay never set (b_way) -> "FAIL: plain after a late start: what a follower leaves in the scene bends as the way does".
void followers()
{
    const double fast = 200, falls = 400, parentLives = 1.5137, rate = 50.3, lasts = 0.6;
    const std::string plainly = R"({"name": "movement", "gravity": "0 -400 0"})";
    for (const auto& [kind, moves] : {std::pair<std::string, std::string>{"plain", plainly}, {"by steps", plainly + R"(, {"name": "capvelocity", "maxspeed": 100000})"}}) {
        const std::string smoke = gives(std::format(R"("rate": {})", rate));
        const std::vector<std::pair<std::string, std::string>> files = {
            {"top", Made{atOnceOnly(1), parentLives, thrown(fast), moves, childOf("with", "eventfollow") + ", " + childOf("stays", "eventfollow")}},
            {"with", Made{smoke, lasts}},
            {"stays", Made{.emitters = smoke, .life = lasts, .flags = 1}}};
        for (const auto& [how, frames, from] : {std::tuple{"at 30 frames a second", 30.0, 0.0}, {"at 10 frames a second", 10.0, 0.0},
                                                {"after a late start", 0.0, 0.0}, {"after a gap", 0.0, 0.3}}) {
            for (const double end : {1.0123, 1.8123, 2.2}) {
                Family family(files);
                if (from > 0) family.play(0, from, 30);
                if (frames > 0) family.play(0, end, frames);
                else family.to(end);
                std::vector<double> along, trail, down, trailDown;
                const auto fallen = [&](double age) { return -falls * age * age / 2; };
                for (int k = 1; k / rate <= std::min(end, parentLives); ++k) {
                    if (end - k / rate >= lasts) continue;
                    along.push_back(fast * std::min(end, parentLives));
                    trail.push_back(fast * k / rate);
                    down.push_back(fallen(std::min(end, parentLives)));
                    trailDown.push_back(fallen(k / rate));
                }
                const std::string name = std::format("{} {}: ", kind, how);
                checkAt(family.places("with", 1), down, 0.3, name + "a follower falls as its particle does");
                checkAt(family.places("stays", 1), trailDown, 0.3, name + "what a follower leaves in the scene bends as the way does");
                if (end < parentLives) {
                    check(along.size() == 30, "30 particles of a follower are looked at");
                    checkAt(family.places("with"), along, 0.3, name + "a follower goes along with its particle");
                    checkAt(family.places("stays"), trail, 0.3, name + "what a follower leaves in the scene lies along the way");
                } else {
                    checkAt(family.places("with"), along, 0.3, name + "a follower stops giving off as its particle dies, and what is there lives out");
                    checkAt(family.places("stays"), trail, 0.3, name + "a follower's trail ends where its particle died");
                }
            }
        }
    }
}

// GOAL (P4.572): a set-off child is placed, turned and scaled as its parent's file says, comes as often as its probability, and never in more copies at
//       once than its maxcount, counted for each parent there is.
// WHY-THIS-SHAPE: the number of copies is asked for one parent and for five: with one alone the room for all of them bounds it too, and a lost count for each
//       does not show.
// CONTROL: particle_copies.cpp originFrom() without the offset (c_offset), linearOf() without the angles (c_angles) or the scale (c_scale) -> "FAIL: a child is offset,
//       turned and scaled as its file says"; begin() not asking refuses() (c_always) -> "FAIL: a child of probability 0.5 comes about half the time" and (c_always0) "FAIL: a child of
//       probability 0 never comes"; not counting by parent (c_each) -> "FAIL: each of five parents has no more copies than the child's maxcount"; particle_reader.cpp
//       not reading maxcount (c_most) -> "FAIL: a child is there in no more copies than its maxcount".
void childSettings()
{
    Family put({{"top", Made{atOnceOnly(1, R"(, "origin": "100 0 0")"), 10, "", kMoves,
                             childOf("a", "eventspawn", R"(, "origin": "10 20 0", "angles": "0 0 1.5707963", "scale": "2 2 2")")}},
                {"a", Made{atOnceOnly(1), 10, thrown(30)}}});
    put.play(0, 1, 30);
    // 100 + 10, and 20 + 2 * 30 a second along what was x.
    const std::string x = notAt(put.places("a"), {110}, 0.05), y = notAt(put.places("a", 1), {80}, 0.05);
    check(x.empty() && y.empty(), "a child is offset, turned and scaled as its file says");
    if (!x.empty() || !y.empty()) std::fprintf(stderr, "  x: %s; y: %s\n", x.c_str(), y.c_str());

    for (const double probability : {0.5, 0.0}) {
        Family rolls({{"top", Made{atOnceOnly(400), 10, "", kMoves, childOf("a", "eventspawn", std::format(R"(, "maxcount": 1000, "probability": {})", probability))}},
                      {"a", Made{atOnceOnly(1), 10}}});
        rolls.play(0, 0.2, 30);
        const std::size_t came = rolls.alive("a");
        // 5 standard deviations either way.
        if (probability > 0) checkMany(came >= 150 && came <= 250, "a child of probability 0.5 comes about half the time", came);
        else checkMany(came == 0, "a child of probability 0 never comes", came);
    }

    // At a rate whose particles come to be in no frame, or one copy ends in the very instant another begins.
    Family two({{"top", Made{gives(R"("rate": 19.7)"), 1, "", kMoves, childOf("a", "eventspawn", R"(, "maxcount": 2)")}}, {"a", Made{atOnceOnly(1), 0.8}}});
    std::size_t most = 0;
    for (int frame = 0; frame <= 150; ++frame) {
        two.to(frame / 30.0);
        most = std::max(most, two.alive("a"));
    }
    checkMany(most == 2, "a child is there in no more copies than its maxcount", most);
    Family five({{"top", Made{atOnceOnly(5), 10, "", kMoves, childOf("a", "eventspawn")}},
                 {"a", Made{atOnceOnly(6), 10, "", kMoves, childOf("b", "eventspawn", R"(, "maxcount": 2)")}},
                 {"b", Made{atOnceOnly(1), 10}}});
    five.play(0, 0.5, 30);
    std::size_t right = 0;
    for (const ParticleCopies::Copy& parent : five.copies("a")) right += std::ranges::count(five.copies("b"), parent.number, &ParticleCopies::Copy::of) == 2;
    checkMany(five.copies("a").size() == 5 && right == 5, "each of five parents has no more copies than the child's maxcount", five.copies("a").size(), right);
}

// GOAL (P4.573): what a child takes from its parent's particle (colour, opacity, size, velocity, turn) is what that one had as it set it off; and with the
//       operator it goes on following it, and keeps the last after it died.
// WHY-THIS-SHAPE: every value of the parent's changes over its life, by amounts worked out by hand, so that the value of another moment fails: each is asked at birth,
//       at death, and twice while it is followed.
// CONTROL: particle_motion.cpp made() not taking the colour, opacity, size, velocity or turn (e_color, e_opacity, e_size, e_velocity, e_turn) -> the "takes the ..." line
//       of each; tellDeath() telling of the frame before (e_when) -> "FAIL: at death at 30 frames a second: a child takes the size of its parent's particle"; dress() not following the
//       colour, opacity, size or turn (e_on_color, e_on_opacity, e_on_size, e_on_turn), and particle_steps.cpp step() the velocity (e_on_velocity) -> the "goes on following" lines;
//       particle_copies.cpp bringUp() not asking for the values again (e_once) -> "FAIL: a child goes on following its particle's size"; nor for those it
//       died with (e_last) -> "FAIL: a child keeps what its particle had last, its size".
void inherits()
{
    // Over its life: 40 wide to three times that, opacity 1 to a half, green 0.2 to 0.1, speed 100 * e^-t, turn 1 + 2 t.
    const std::string has = R"(, {"name": "sizerandom", "min": 40, "max": 40}, {"name": "colorrandom", "min": "255 51 0", "max": "255 51 0"},
        {"name": "alpharandom", "min": 1, "max": 1}, {"name": "rotationrandom", "min": "0 0 1", "max": "0 0 1"}, {"name": "angularvelocityrandom", "min": "0 0 2", "max": "0 0 2"})" + thrown(100);
    const std::string changes = R"({"name": "movement", "drag": 1}, {"name": "angularmovement"}, {"name": "sizechange", "startvalue": 1, "endvalue": 3},
        {"name": "alphachange", "startvalue": 1, "endvalue": 0.5}, {"name": "colorchange", "startvalue": "1 1 1", "endvalue": "1 0.5 1"})";
    const std::string inputs[] = {"setcolor", "setopacity", "setsize", "setvelocity", "setrotation"};
    std::string once, on;
    for (const std::string& input : inputs) {
        once += std::format(R"(, {{"name": "inheritinitialvaluefromevent", "input": "{}"}})", input);
        on += std::format(R"(, {{"name": "inheritvaluefromevent", "input": "{}"}})", input);
    }
    const auto grade = [](const Family& family, double part, double age, double fast, const std::string& what) {
        const auto all = family.looks("a");
        check(all.size() == 1, (what + "its one particle is there").c_str());
        if (all.size() != 1) return;
        const ParticleLook& look = all[0];
        const auto one = [&](const char* name, double value, double expected, double within) {
            check(near(value, expected, within), (what + name).c_str());
            if (!near(value, expected, within)) std::fprintf(stderr, "  %.4f, not %.4f\n", value, expected);
        };
        one("colour", look.color[1], 0.2 * (1 - 0.5 * part), 1e-3);
        one("opacity", look.color[3], 1 - 0.5 * part, 1e-3);
        one("size", look.width, 20 * (1 + 2 * part), 0.05);
        one("velocity", look.velocity[0], fast, 0.05 * fast);
        one("turn", look.rotation[2], 1 + 2 * age, 0.01);
    };
    for (const double rate : {30.0, 144.0}) {
        for (const bool death : {false, true}) {
            Family family({{"top", Made{atOnceOnly(1), 0.9877, has, changes, childOf("a", death ? "eventdeath" : "eventspawn")}}, {"a", Made{atOnceOnly(1), 5, once}}});
            family.play(0, 1.5, rate);
            const double age = death ? 0.9877 : 0;
            grade(family, death, age, 100 * std::exp(-age), std::format("at {} at {} frames a second: a child takes from its parent's particle its ", death ? "death" : "birth", rate));
        }
    }
    Family family({{"top", Made{atOnceOnly(1), 2, has, changes, childOf("a", "eventfollow")}}, {"a", Made{atOnceOnly(1), 10, "", kMoves + on}}});
    family.play(0, 0.5, 30);
    grade(family, 0.25, 0.5, 100 * std::exp(-0.5), "a child goes on following its particle's ");
    family.play(0.51, 1.5, 30);
    grade(family, 0.75, 1.5, 100 * std::exp(-1.5), "a second later a child goes on following its particle's ");
    family.play(1.51, 3, 30);
    grade(family, 1, 2, 100 * std::exp(-2), "a child keeps what its particle had last, its ");
}

// GOAL (P4.574): the children of a set-off child appear with it; one that loses its roll brings nothing that runs beside it, among copies and beside the
//       layer's own system alike; and what runs beside a copy that is gone stops.
// CONTROL: particle_copies.cpp setOff() passing over what copies told (g_deep) -> "FAIL: what a set-off child's particle sets off appears where that died"; begin() keeping what
//       lost its roll as one that gives nothing off (g_roll) -> "FAIL: among copies, what lost its roll has nothing beside it"; particle_motion.cpp
//       refused() rolling for each by its own seed (g_roll_own) -> "FAIL: beside the layer's own system, what lost its roll has nothing beside it"; bringUp() going on where the parent is
//       gone (g_gone) -> "FAIL: what runs beside a copy that lost its place stops"; stepTo() taking no copy's place (g_room) -> "FAIL: copies lose their places ..."; begin() not told when the copy beside it stops (g_stops) -> "FAIL: what
//       runs beside a follower stops as that does".
void grandchildren()
{
    Family chain({{"top", Made{atOnceOnly(1), 10, "", kMoves, childOf("a", "eventspawn")}},
                  {"a", Made{atOnceOnly(1), 1, thrown(100), kMoves, childOf("b", "eventdeath")}},
                  {"b", Made{atOnceOnly(4), 1}}});
    chain.play(0, 1.5, 30);
    checkAt(chain.places("b"), {100, 100, 100, 100}, 0.3, "what a set-off child's particle sets off appears where that died");

    const std::string half = R"(, "probability": 0.5)";
    Family rolls({{"top", Made{atOnceOnly(400), 10, "", kMoves, childOf("a", "eventspawn")}},
                  {"a", Made{atOnceOnly(1), 10, "", kMoves, childOf("b", "static", half)}},
                  {"b", Made{atOnceOnly(1), 10, "", kMoves, childOf("c", "static", "")}},
                  {"c", Made{atOnceOnly(1), 10}}});
    rolls.play(0, 0.2, 30);
    checkMany(rolls.alive("b") >= 150 && rolls.alive("b") <= 250 && rolls.alive("c") == rolls.alive("b"), "among copies, what lost its roll has nothing beside it",
              rolls.alive("b"), rolls.alive("c"));
    Family own({{"top", Made{atOnceOnly(1), 10, "", kMoves, childOf("b", "static", half)}},
                {"b", Made{atOnceOnly(1), 10, "", kMoves, childOf("c", "static", "")}},
                {"c", Made{atOnceOnly(1), 10}}});
    std::size_t came = 0, apart = 0;
    for (int i = 0; i < 60; ++i) {
        ParticleFactors factors;
        factors.run.clears = std::uint64_t(i);
        own.to(0.1 * i, factors);
        came += own.alive("b");
        apart += own.alive("b") != own.alive("c");
    }
    checkMany(came >= 12 && came <= 48 && apart == 0, "beside the layer's own system, what lost its roll has nothing beside it", came, apart);

    const std::string steady = Made{gives(R"("rate": 20)"), 0.5};
    Family follows({{"top", Made{atOnceOnly(1), 1, "", kMoves, childOf("a", "eventfollow")}}, {"a", Made{atOnceOnly(1), 10, "", kMoves, childOf("c", "static")}}, {"c", steady}});
    follows.play(0, 0.9, 30);
    const std::size_t while1 = follows.alive("c");
    follows.play(0.91, 2, 30);
    checkMany(while1 >= 9 && while1 <= 11 && follows.alive("c") == 0, "what runs beside a follower stops as that does", while1, follows.alive("c"));

    // The room of the copies that fill it becomes less as the layer has each give off more.
    Family crowd({{"top", Made{atOnceOnly(400), 1, "", kMoves, childOf("b", "eventdeath")}},
                  {"b", Made{gives(R"("rate": 0.2)"), 100, "", kMoves, childOf("c", "static"), 0, 1000}},
                  {"c", Made{gives(R"("rate": 1)"), 0.5}}});
    ParticleFactors few, many;
    few.count = 0.1;
    many.count = 4;
    crowd.play(0, 2, 30, few);
    const std::size_t before = crowd.copies("b").size();
    crowd.play(2.01, 3, 30, many);
    const auto going = [&](const std::string& file) { return std::size_t(std::ranges::count(crowd.copies(file), false, &ParticleCopies::Copy::stopped)); };
    check(before > going("b") && going("b") > 0, "copies lose their places as the room becomes less");
    checkMany(going("c") <= going("b"), "what runs beside a copy that lost its place stops", going("c"), going("b"));
}

// GOAL (P4.575): a child beside the layer's own system pauses, stops, plays and gives off on emitParticles() as any system does, also one with its
//       points at its parent's particles, and differs at each replay; what particles set off before a pause plays on, and stop() clears it.
// WHY-THIS-SHAPE: the kinds are run through one script; a child with points was once a copy, which no script reached.
// CONTROL: particle_motion.cpp advance() emitting while paused (s_paused) -> "FAIL: with points: a child beside its parent gives off nothing new while paused"; its
//       keeping its seed after a clear (s_same) -> "FAIL: plain: a child beside its parent differs at each replay"; giveOff() giving nothing (s_asked) -> "FAIL: plain: ... emitParticles";
//       particle_copies.cpp giving copies the layer's word (s_word) -> "FAIL: a follower goes on as its layer is paused"; stepTo() clearing them at a pause (s_pause_clears) -> "FAIL: what was
//       set off before a pause plays on", or not at a stop (s_kept) -> "FAIL: stop() clears what was set off"; particle_motion.cpp not emitting after a pause (s_resume) and not clearing at a stop
//       (s_noclear) -> "FAIL: plain: ... goes on as the layer plays again" and "... is cleared by stop()".
void besideScripts()
{
    for (const auto& [kind, how] : {std::pair<std::string, std::string>{"plain", ""}, {"with points", R"(, "flags": 1, "controlpointstartindex": 1)"}}) {
        Family family({{"top", Made{atOnceOnly(1), 100, "", kMoves, childOf("a", "static", how)}}, {"a", Made{gives(R"("rate": 20)"), 1}}});
        const std::string name = kind + ": a child beside its parent ";
        family.play(0, 2, 30);
        const std::size_t playing = family.alive("a");
        ParticleFactors said;
        said.run = {false, 0, 0};
        family.play(2, 2.5, 30, said);
        const std::size_t paused = family.alive("a");
        family.play(2.51, 3.1, 30, said);
        checkMany(playing >= 19 && paused >= 9 && paused <= 11 && family.alive("a") == 0, name + "gives off nothing new while paused", paused, family.alive("a"));
        said.run.playing = true;
        family.play(3.11, 3.7, 30, said);
        checkMany(family.alive("a") >= 10 && family.alive("a") <= 13, name + "goes on as the layer plays again", family.alive("a"));
        const auto replay = [&](std::uint64_t clears, double at) {
            said.run = {false, clears, 0};
            family.to(at, said);
            checkMany(family.alive("a") == 0, name + "is cleared by stop()", family.alive("a"));
            said.run.asked = 5;
            family.to(at + 0.1, said);
            checkMany(family.alive("a") == 5, name + "gives off what emitParticles() asks for", family.alive("a"));
            said.run = {true, clears + 1, 0};
            family.play(at + 0.2, at + 0.7, 30, said);
            return family.looks("a");
        };
        const auto first = replay(1, 4), second = replay(3, 6);
        checkMany(first.size() >= 9 && first.size() <= 11 && second.size() >= 9 && !differs(first, second).empty(), name + "differs at each replay", first.size(), second.size());
    }
    Family family({{"top", Made{atOnceOnly(1), 3, "", kMoves, childOf("a", "eventfollow") + ", " + childOf("b", "eventspawn")}},
                   {"a", Made{gives(R"("rate": 20)"), 0.5}},
                   {"b", Made{atOnceOnly(7), 100}}});
    family.play(0, 0.5, 30);
    ParticleFactors said;
    said.run = {false, 0, 0};
    family.play(0.5, 2, 30, said);
    checkMany(family.alive("a") >= 9 && family.alive("a") <= 11, "a follower goes on as its layer is paused", family.alive("a"));
    checkMany(family.alive("b") == 7, "what was set off before a pause plays on", family.alive("b"));
    said.run = {false, 1, 0};
    family.to(2.01, said);
    const std::size_t then = family.alive("a") + family.alive("b");
    family.play(2.02, 2.5, 30, said);
    checkMany(then == 0 && family.alive("a") + family.alive("b") == 0, "stop() clears what was set off", then, family.alive("a") + family.alive("b"));
}

// GOAL (P4.576): a child that begins again with its parent's periods does so as each begins, not at the frame, with several of them after a late
//       start and after a gap; in any deeper place it runs without beginning again, and that is known to the list.
// WHY-THIS-SHAPE: its particles go 100 units a second and live through two periods more, so that their places say when each period's began. A period is
//       1.03 s, whose beginnings fall in no frame of either rate.
// CONTROL: particle_motion.cpp beginnings() at the frame (r_frame) -> "FAIL: at 30 frames a second: a child begins again with each period"; giving only the last (r_last) -> "FAIL:
//       after a gap: ..."; nothing for one first seen (r_late) -> "FAIL: after a late start: ..."; particle_reader.cpp place() supporting it anywhere beside (r_deep) -> "FAIL: a
//       deeper child is not begun again, and is known not to be"; particle_copies.cpp setOff() beginning beside a copy each frame (r_once) -> "FAIL: a deeper child runs once".
void restarts()
{
    const std::string periods = R"(, "flags": 4, "minperiodicduration": 0.53, "maxperiodicduration": 0.53, "minperiodicdelay": 0.5, "maxperiodicdelay": 0.5)";
    const std::string again = R"(, "flags": 2)";
    const std::string parent = Made{gives(R"("rate": 1)" + periods), 1, "", kMoves, childOf("a", "static", again)};
    const std::string piece = Made{atOnceOnly(2), 3.1, thrown(100)};
    const std::vector<std::pair<std::string, std::string>> files = {{"top", parent}, {"a", piece}};
    const double end = 7.1123;
    const std::vector<double> expected = {93.23, 93.23, 196.23, 196.23, 299.23, 299.23};
    Family slow(files), fast(files), late(files), gap(files);
    slow.play(0, end, 30);
    fast.play(0, end, 144);
    late.to(end);
    gap.play(0, 1.3, 30);
    gap.to(end);
    for (const auto& [family, how] : {std::pair<const Family*, const char*>{&slow, "at 30 frames a second"}, {&fast, "at 144 frames a second"}, {&late, "after a late start"}, {&gap, "after a gap"}}) {
        checkAt(family->places("a"), expected, 0.3, std::format("{}: a child begins again with each period", how));
    }
    Family deep({{"over", Made{atOnceOnly(1), 100, "", kMoves, childOf("top", "eventspawn")}}, {"top", parent}, {"a", Made{atOnceOnly(2), 0.4}}});
    deep.to(0);
    deep.to(0.1);
    const std::size_t first = deep.alive("a");
    deep.play(0.11, 1.1, 30);
    const auto placed = std::ranges::find(deep.placed, std::string("a"), &PlacedParticles::file);
    checkMany(first == 2 && deep.alive("a") == 0, "a deeper child runs once", first, deep.alive("a"));
    check(placed != deep.placed.end() && !placed->child.restarts && placed->restartLeftOut, "a deeper child is not begun again, and is known not to be");
}

// GOAL (P4.577): a child's control points from its start index on are where its parent's particles are, as they move, those before it where its file has them; for what
//       a particle set off that one comes first. What goes by a parent whose particles are misplaced is not drawn; by one that lists no emitter it is.
// CONTROL: particle_copies.cpp pointsAtParticles() beginning at point 1 always (n_from) -> "FAIL: from index 2: ..."; not passing over the one that set it off (n_itself) -> "FAIL: a set-off
//       child's second point is at another particle"; that one not first (n_first) -> "FAIL: a set-off child's first point is at the particle that set it off"; keeping the places it had (n_stands) -> "FAIL: a point
//       goes with its parent's particle"; particle_reader.cpp placedParticles() not asking whether it is wrong (n_wrong) -> "FAIL: a child by misplaced particles is not drawn"; the reader taking no
//       emitters listed for unknown ones (n_none) -> "FAIL: a child by a parent that lists no emitter is drawn".
void pointsOfParents()
{
    const auto from = [](int point) { return atOnceOnly(1, std::format(R"(, "controlpoint": {})", point)); };
    const auto at = [](int x) { return atOnceOnly(1, std::format(R"(, "origin": "{} 0 0")", x)); };
    const std::string three = at(100) + ", " + at(200) + ", " + at(300);
    const std::string child = Made{from(1) + ", " + from(2) + ", " + from(3), 10};
    for (const auto& [index, places] : {std::pair<int, std::vector<double>>{1, {100, 200, 300}}, {2, {0, 100, 200}}}) {
        Family beside({{"top", Made{three, 10, "", kMoves, childOf("a", "static", std::format(R"(, "flags": 1, "controlpointstartindex": {})", index))}}, {"a", child}});
        beside.play(0, 0.1, 30);
        checkAt(beside.places("a"), places, 0.01, std::format("from index {}: a child's points are at its parent's particles, in their order", index));
    }
    const std::string led = R"(, "flags": 1, "controlpointstartindex": 1)";
    for (const auto& [point, places, what] : {std::tuple<int, std::vector<double>, const char*>{1, {100, 200, 300}, "a set-off child's first point is at the particle that set it off"},
                                              {2, {100, 100, 200}, "a set-off child's second point is at another particle"}}) {
        Family copies({{"top", Made{three, 10, "", kMoves, childOf("a", "eventspawn", led)}}, {"a", Made{from(point), 10}}});
        copies.play(0, 0.1, 30);
        checkAt(copies.places("a"), places, 0.01, what);
    }
    Family moving({{"top", Made{atOnceOnly(1), 10, thrown(100), kMoves, childOf("a", "static", led)}}, {"a", Made{gives(R"("rate": 50, "controlpoint": 1)"), 0.05}}});
    moving.play(0, 3, 30);
    const auto places = moving.places("a");
    check(places.size() >= 2 && places.front() >= 294.5 && places.back() <= 300.1, "a point goes with its parent's particle");
    if (!places.empty()) std::printf("  %zu from the point of a parent at 300: %.2f to %.2f\n", places.size(), places.front(), places.back());

    const auto reached = [&](const std::string& emitters, const std::string& initializers) {
        const Family family({{"top", Made{emitters, 10, initializers, kMoves, childOf("a", "static", led)}}, {"a", Made{from(1), 10}}});
        return bool(family.placed.at(1).reached);
    };
    check(!reached(R"({"name": "conerandom", "rate": 5})", "") && !reached(three, R"(, {"name": "mapsequencenotknown"})"), "a child by misplaced particles is not drawn");
    check(reached("", "") && reached(three, ""), "a child by a parent that lists no emitter is drawn");
}

// GOAL (P4.578): an emitter's uneven Directions turn the way its particles start without slowing them: each goes its speed times the largest of them,
//       flatter where that is less; even ones multiply the speed as before.
// CONTROL: particle_motion.cpp made() without what it does for uneven ones (z_slow) -> "FAIL: uneven directions do not slow a particle"; taking the way for the whole (z_round) ->
//       "FAIL: uneven directions press the way flat"; its velocity without the directions (z_even) -> "FAIL: even directions multiply the speed".
void directions()
{
    const auto run = [](const std::string& shape, const std::string& directions) {
        ParticleMotion motion = running(Made{std::format(R"({{"name": "{}", "rate": 0, "instantaneous": 1000, "distancemin": "10 10 0", "distancemax": "50 50 0", "speedmin": 100, "speedmax": 100,
            "directions": "{}"}})", shape, directions), 10});
        to(motion, 0);
        double least = 1e9, most = 0, x = 0, y = 0;
        for (const ParticleLook& look : looks(motion)) {
            const double speed = std::hypot(look.velocity[0], look.velocity[1], look.velocity[2]);
            least = std::min(least, speed);
            most = std::max(most, speed);
            x += std::abs(look.velocity[0]);
            y += std::abs(look.velocity[1]);
        }
        check(motion.alive() == 1000, "1000 particles are sent off");
        return std::array{least, most, y / x};
    };
    const auto all = [](const std::array<double, 3>& speeds, double speed) { return near(speeds[0], speed, 0.01) && near(speeds[1], speed, 0.01); };
    for (const char* shape : {"sphererandom", "boxrandom"}) {
        const auto flat = run(shape, "1 0.2 0"), wide = run(shape, "3 1 0"), even = run(shape, "1 1 0"), twice = run(shape, "2 2 0");
        check(all(flat, 100) && all(wide, 300), std::format("{}: uneven directions do not slow a particle", shape).c_str());
        check(flat[2] < 0.5 && wide[2] < 0.8, std::format("{}: uneven directions press the way flat", shape).c_str());
        check(all(even, 100) && all(twice, 200) && even[2] > 0.9 && even[2] < 1.1, std::format("{}: even directions multiply the speed", shape).c_str());
        std::printf("  %s: %.1f to %.1f at 1 0.2 0, %.1f to %.1f at 2 2 0; y is %.2f, %.2f and %.2f of x\n", shape, flat[0], flat[1], twice[0], twice[1], flat[2], wide[2], even[2]);
    }
}

// GOAL (P4.579): systems made to set off as much as they can stay bounded by count, in particles and in copies; what a restart begins is taken from the frame's
//       looks and leaves some to the others; files whose particles set each other off end; and every number worked out is finite.
// WHY-THIS-SHAPE: numbers held and looks left are asserted, no time: an endless frame is ended by the entry's own limit. Late starts and gaps are among the frames, as they bring the most at once.
// CONTROL: particle_copies.cpp begin() and stepTo() without the most copies there may be (x_copies) -> "FAIL: six children of 1 a copy: no more copies than a scene may have"; go() without the share (x_share) -> "FAIL: six children of 16384 a copy: no more
//       particles than a scene may have"; particle_motion.cpp advance() following every period however few looks are left (x_every) -> "FAIL: a gap of one begun again 1280 times a second leaves looks
//       for others"; not taking looks for the periods (x_free) -> "FAIL: ... takes looks for what it begins"; particle_reader.cpp place() not asking what stands above (x_ring) -> "FAIL: files that set each other off end";
//       particle_math.h bounded() passing its number on (x_finite) -> "FAIL: every number of crafted copies is finite".
// COVERAGE-ASSERT: the crowds come within a tenth of both limits, and at least 10,000 numbers are looked at.
void hostileCopies()
{
    const auto sets = [](int next) {
        const std::string file = std::format("n{}", next);
        return childOf(file, "eventspawn", R"(, "maxcount": 4e9)") + ", " + childOf(file + "d", "eventdeath", R"(, "maxcount": 4e9)");
    };
    std::vector<std::pair<std::string, std::string>> crowd = {{"n0", Made{gives(R"("rate": 1e5, "instantaneous": 16384)"), 0.5, "", kMoves, sets(1), 0, 1e9}},
                                                              {"n1", Made{gives(R"("rate": 1000, "instantaneous": 1000)"), 2, "", kMoves, sets(2), 1, 1e9}},
                                                              {"n1d", Made{atOnceOnly(5), 2, "", kMoves, "", 0, 1e9}},
                                                              {"n2", Made{atOnceOnly(5), 2, "", kSteps, "", 0, 1e9}},
                                                              {"n2d", Made{atOnceOnly(5), 2, "", kSteps, "", 0, 1e9}}};
    std::vector<std::pair<std::string, std::string>> deep;
    for (int i = 0; i < 8; ++i) {
        const std::string next = std::format("n{}", i + 1);
        deep.push_back({std::format("n{}", i), Made{gives(R"("rate": 10, "instantaneous": 4)"), 1, "", i % 2 ? kSteps : kMoves,
                                                    i < 7 ? childOf(next, i % 3 == 0 ? "eventdeath" : i % 3 == 1 ? "eventspawn" : "eventfollow", R"(, "maxcount": 4e9)") : "", i % 2, 1e9}});
    }
    using Files = std::vector<std::pair<std::string, std::string>>;
    const auto six = [](int each) {
        std::string below;
        for (int i = 0; i < 6; ++i) below += (i ? ", " : "") + childOf(std::format("d{}", i), i % 2 ? "eventdeath" : "eventspawn", R"(, "maxcount": 4e9)");
        Files out = {{"top", Made{gives(R"("rate": 700, "instantaneous": 700)"), 1, "", kMoves, below, 0, 1e9}}};
        for (int i = 0; i < 6; ++i) out.push_back({std::format("d{}", i), Made{atOnceOnly(each), 2, "", kMoves, "", 0, 1e9}});
        return out;
    };
    std::size_t largest = 0, largestCopies = 0;
    for (const auto& [name, files] : {std::pair<const char*, Files>{"parents and children by the thousand", crowd}, {"eight deep", deep}, {"six children of 1 a copy", six(1)},
                                      {"six children of 16 a copy", six(16)}, {"six children of 16384 a copy", six(16384)}}) {
        std::size_t most = 0, mostCopies = 0, mostOne = 0;
        Family family(files);
        for (int frame = 0; frame < 90; ++frame) {
            family.to(frame < 45 ? 5 + frame / 30.0 : 60 + frame / 30.0);
            std::size_t all = 0, copies = 0;
            for (const Family::One& one : family.ones) {
                if (!one.child) {
                    all += one.running->motion.alive();
                    continue;
                }
                const auto of = one.running->copies.of(*one.child);
                copies += of.size();
                mostOne = std::max(mostOne, of.size());
                for (const ParticleCopies::Copy& copy : of) all += copy.motion.alive();
            }
            most = std::max(most, all);
            mostCopies = std::max(mostCopies, copies);
        }
        std::printf("  %s: %zu particles at most, %zu copies, %zu of one child\n", name, most, mostCopies, mostOne);
        largest = std::max(largest, most);
        largestCopies = std::max(largestCopies, mostCopies);
        check(most <= kMaxSceneParticles, std::format("{}: no more particles than a scene may have", name).c_str());
        check(mostOne <= kMaxCopies && mostCopies <= kMaxSceneCopies, std::format("{}: no more copies than a scene may have", name).c_str());
    }

    checkMany(largest >= 0.9 * kMaxSceneParticles && largestCopies >= 0.9 * kMaxSceneCopies, "the crowds come near both limits", largest, largestCopies);

    std::string emitters;
    for (int i = 0; i < 64; ++i) {
        emitters += (i ? ", " : "") + gives(std::format(R"("rate": 0, "flags": 4, "minperiodicduration": 0.025, "maxperiodicduration": 0.025, "minperiodicdelay": 0.025,
            "maxperiodicdelay": {})", i ? 0.03 : 0.025));
    }
    Family again({{"top", Made{emitters, 1, "", kMoves, childOf("a", "static", R"(, "flags": 2)")}}, {"a", Made{atOnceOnly(16384), 5, "", kMoves, "", 0, 16384}}});
    for (const auto& [seconds, what] : {std::pair{5.0, "a late start"}, {60.0, "a gap"}}) {
        again.to(seconds);
        const std::size_t taken = kMaxSceneLooks - again.left.drawn;
        std::printf("  %s of one begun again 1280 times a second: %zu of %zu looks, %zu alive\n", what, taken, kMaxSceneLooks, again.alive("a"));
        checkMany(again.left.drawn >= kMaxSceneLooks / 8, std::format("{} of one begun again 1280 times a second leaves looks for others", what), again.left.drawn);
        if (seconds > 5) checkMany(taken >= kMaxSceneLooks / 2, std::format("{} of one begun again 1280 times a second takes looks for what it begins", what), taken);
    }

    ParticleSystems ring;
    ring.emplace("a", std::make_shared<const ParticleSystem>(read(Made{atOnceOnly(1), 1, "", kMoves, childOf("b", "eventspawn")})));
    ring.emplace("b", std::make_shared<const ParticleSystem>(read(Made{atOnceOnly(1), 1, "", kMoves, childOf("a", "static")})));
    const auto placed = placedParticles(ring, "a");
    checkMany(placed.size() == 3 && placed[2].system == nullptr && placed[2].error == "its own particles would set it off again", "files that set each other off end, and it is said", placed.size());

    std::size_t looked = 0;
    std::string bad;
    const auto finite = [&](double value, const char* what, double seconds) {
        ++looked;
        if (bad.empty() && !std::isfinite(value)) bad = std::format("{} at {} s", what, seconds);
    };
    std::string takes, on;
    for (const char* what : {"color", "opacity", "size", "velocity", "rotation", "angularvelocity"}) {
        takes += std::format(R"(, {{"name": "inheritinitialvaluefromevent", "input": "multiply{}"}})", what);
        on += std::format(R"(, {{"name": "inheritvaluefromevent", "input": "set{}"}})", what);
    }
    const auto wild = [&](const std::string& children, int flags = 0) {
        return Made{R"({"name": "boxrandom", "rate": 20, "instantaneous": 5, "distancemax": "1e6 1e6 1e6", "speedmin": 1e6, "speedmax": 1e6, "origin": "1e6 1e6 1e6"})", 3,
                    thrown(1e6) + R"(, {"name": "sizerandom", "min": 1e6, "max": 1e6})" + takes, R"({"name": "movement", "gravity": "1e6 1e6 1e6", "drag": -1e6}, {"name": "angularmovement",
                    "force": "1e6 1e6 1e6", "drag": -1e6}, {"name": "sizechange", "startvalue": 1e6, "endvalue": 1e6})" + on, children, flags, 100};
    };
    const std::string far = R"(, "maxcount": 50, "origin": "1e6 1e6 1e6", "scale": "1e6 0 1e-9", "angles": "1e6 1 1")";
    Family driven({{"top", wild(childOf("a", "eventfollow", far) + ", " + childOf("b", "eventdeath", far), 1)},
                   {"a", wild(childOf("c", "eventspawn", far) + ", " + childOf("d", "static", far))}, {"b", wild(childOf("c", "eventdeath", far))}, {"c", wild("")}, {"d", wild("")}});
    ParticleFactors most;
    most.size = most.speed = most.alpha = 1e4;
    for (const double scale : {1.0, 1e305}) {
        for (double& v : driven.layer) v *= scale;
        for (int frame = 0; frame < 40; ++frame) {
            const double seconds = (scale > 1 ? 80000 : 0) + frame / 10.0;
            driven.to(seconds, most);
            for (const char* file : {"a", "b", "c", "d"}) {
                for (const ParticleCopies::Copy& copy : driven.copies(file)) {
                    for (const double v : copy.origin) finite(v, "an origin", seconds);
                    ParticleSpace space;
                    space.heritage = copy.heritage ? &*copy.heritage : nullptr;
                    for (std::size_t i = 0; i < copy.motion.alive(); ++i) {
                        const ParticleLook look = copy.motion.look(i, space, 1e4);
                        finite(look.width, "a size", seconds);
                        for (const auto& each : {look.position, look.rotation, look.velocity}) std::ranges::for_each(each, [&](float v) { finite(v, "a place, turn or speed", seconds); });
                        for (const float v : look.color) finite(v, "a colour", seconds);
                    }
                }
            }
        }
    }
    checkMany(looked >= 10000, "the numbers of crafted copies are looked at", looked);
    check(bad.empty(), "every number of crafted copies is finite");
    if (!bad.empty()) std::fprintf(stderr, "  first %s\n", bad.c_str());
}

// ---- walls and flocks (T74a) ------------------------------------------------------------------------
// Controls named from here on: control_batch.sh 2026-12-23 (T74a), --phase the phase they stand over, each restored green. The file broken is
// backend/daemon/we_compat/particle_steps.cpp unless said.

// A system in a layer that stands, turns or moves in a scene of 1920 by 1080, its control points where `factors` puts them.
struct Walled {
    ParticleMotion motion;
    ParticleSpace space;

    explicit Walled(const std::string& text) : motion(running(text)) {}

    // How many looks it took.
    std::size_t to(double seconds, const PuppetMatrix& layer = translationMatrix(0, 0, 0), const ParticleFactors& factors = {})
    {
        space.toScene = layer;
        space.toLayer = affineInverse(layer);
        space.scene.size = {1920, 1080};
        std::size_t left = kMaxSceneLooks;
        motion.advance(seconds, factors, space, kAll, left);
        return kMaxSceneLooks - left;
    }
    void play(double from, double until, double rate, const PuppetMatrix& layer = translationMatrix(0, 0, 0), const ParticleFactors& factors = {})
    {
        for (double frame = std::ceil(from * rate); frame / rate < until; ++frame) to(frame / rate, layer, factors);
        to(until, layer, factors);
    }
    // In the layer's space.
    std::vector<ParticleLook> looks() const
    {
        std::vector<ParticleLook> out;
        for (std::size_t i = 0; i < motion.alive(); ++i) out.push_back(motion.look(i, space));
        return out;
    }
    // Of its only one; far away where there is not one.
    ParticleLook only() const
    {
        ParticleLook none{};
        none.position = none.velocity = {-1e9f, -1e9f, -1e9f};
        return motion.alive() == 1 ? motion.look(0, space) : none;
    }
};

std::string vec(double x, double y, double z = 0) { return std::format("\"{} {} {}\"", x, y, z); }
std::string wall(const std::string& name, const std::string& then, const std::string& rest, int flags = 0)
{
    return std::format(R"({{"name": "{}", "collisionbehavior": "{}", "flags": {}, "bouncefactor": 0.4, {}}})", name, then, flags, rest);
}
// Level, that high; the rectangle 3000 by 3000 unless told.
std::string quadAt(double y, const std::string& then, int flags = 0, const std::string& size = "3000 3000")
{
    return wall("collisionquad", then, std::format(R"("origin": "0 {} 0", "size": "{}")", y, size), flags);
}
std::string planeAt(double y, const std::string& then, int flags = 0) { return wall("collisionplane", then, std::format(R"("distance": {})", y), flags); }

// One particle, from a place at a speed; `wide` is twice what it is drawn as, so its edge is a quarter of that from its middle.
struct Sent {
    ParticleVec from{};
    ParticleVec speed{};
    std::string operators;
    double gravity = 0;
    double wide = 20;
    int flags = 0;
    std::string points;
    // So many, in a row that wide.
    int many = 1;
    double row = 0;
    std::string initializers;

    operator std::string() const
    {
        const std::string going = vec(speed[0], speed[1], speed[2]);
        return std::format(R"({{"material": "m", "maxcount": {}, "flags": {}, "controlpoint": [{}], "emitter": [{{"name": "boxrandom", "rate": 0, "instantaneous": {}, "origin": {},
            "distancemax": "{} 0 0", "directions": "1 0 0"}}], "initializer": [{{"name": "lifetimerandom", "min": 1000, "max": 1000}}, {{"name": "sizerandom", "min": {}, "max": {}}},
            {{"name": "velocityrandom", "min": {}, "max": {}}}{}], "operator": [{{"name": "movement", "gravity": "0 {} 0"}}, {}], "renderer": [{{"name": "sprite"}}]}})",
                           many, flags, points, many, vec(from[0], from[1], from[2]), row, wide, wide, going, going, initializers, -gravity, operators);
    }
};
const std::string kTwoPoints = R"({"id": 0}, {"id": 1})";

void told(bool held, const std::string& what, double a, double b = 0)
{
    check(held, what.c_str());
    if (!held) std::fprintf(stderr, "  %.4f, %.4f\n", a, b);
}

// GOAL (P4.591): a plane, a rectangle, a sphere and the scene's edges each stop a particle: with bounce it comes back at the file's factor of its speed, with slide it
//       goes on along it, with stop it stays, with delete it ends where it hit; a child its death sets off starts there with the look the particle had then.
//       At 300 a second, and at 30,000, 500 a step, which no wall is as thick as.
// WHY-THIS-SHAPE: each wall is met at one place, 100 below, so all numbers expected are worked out by hand. "It does not come past" alone would pass for one that only stops.
// CONTROL: meet() bouncing in full (w_bounce) -> "FAIL: collisionplane at 300 a second: comes back by the file's factor"; stopping where it is to slide (w_slide) -> "... goes on
//       along it"; sliding where it is to stop (w_stop) -> "... stays where it hit"; not deleting (w_delete) -> "... ends there"; a rectangle that lets go what ends the step 50 past it (w_fast_quad) and a
//       sphere that asks only where the step ends (w_fast_ball) -> "FAIL: collisionquad at 30000 ..." and "FAIL: collisionsphere at 30000 ..."; without the second of the scene's axes (w_edges) -> "FAIL:
//       collisionbounds at 300 ..."; the place it hit not kept (w_spot) -> "... its child starts where it hit"; its life made shorter with its end (w_look) -> "... with the look it had".
void wallsStop()
{
    // The scene's lower edge is 100 below its middle.
    const PuppetMatrix layer = translationMatrix(960, 100, 0);
    const std::pair<std::string, std::string> shapes[] = {{"collisionplane", R"("distance": -100)"}, {"collisionquad", R"("origin": "0 -100 0", "size": "3000 3000")"},
                                                           {"collisionsphere", R"("origin": "0 -200 0", "radius": 100)"}, {"collisionbounds", R"("bouncefactor": 0.4)"}};
    for (const auto& [name, where] : shapes) {
        const bool ball = name == "collisionsphere";
        for (const double fast : {300.0, 30000.0}) {
            const std::string at = std::format("{} at {} a second: ", name, fast);
            const double hit = 100 / fast;
            const auto after = [&](const char* then, double aside, double seconds) {
                Walled run(Sent{.speed = {aside, -fast, 0}, .operators = wall(name, then, where)});
                run.play(0, hit + seconds, 30, layer);
                return std::pair(run.motion.alive(), run.only());
            };
            const auto [n1, back] = after("bounce", 0, 0.05);
            told(n1 == 1 && near(back.velocity[1], 0.4 * fast, 0.001 * fast) && near(back.position[1], -100 + 0.4 * fast * 0.05, 0.002 * fast), at + "comes back by the file's factor",
                 back.position[1], back.velocity[1]);
            const auto [n2, along] = after("slide", 60, 0.5);
            // Nothing pulls it, so off a ball it goes straight on, by what of its speed is along it where it hit.
            double when = hit;
            ParticleVec way{60, 0, 0};
            if (ball) {
                const double a = 3600 + fast * fast, b = 200 * fast;
                when = (b - std::sqrt(b * b - a * 30000)) / a;
                const double nx = 60 * when / 100, ny = (200 - fast * when) / 100, into = 60 * nx - fast * ny;
                way = {60 - into * nx, -fast - into * ny, 0};
            }
            const double x = 60 * when + way[0] * (hit + 0.5 - when), y = -fast * when + way[1] * (hit + 0.5 - when);
            told(n2 == 1 && near(along.position[0], x, 0.2) && near(along.position[1], y, 0.2), at + "goes on along it", along.position[0], along.position[1]);
            const auto [n3, stays] = after("stop", ball ? 0 : 60, 0.5);
            told(n3 == 1 && near(stays.position[1], -100, 0.01) && near(stays.position[0], ball ? 0 : 60 * hit, 0.05) && std::hypot(stays.velocity[0], stays.velocity[1]) < 1e-6,
                 at + "stays where it hit", stays.position[0], stays.position[1]);
            const std::size_t gone = after("delete", 0, 0.001).first;
            told(gone == 0, at + "ends there", double(gone));
        }
        // Hit at 2 s of a life of 20, its opacity then a tenth. The rate meets no frame of it.
        const std::string fades = kMoves + R"(, {"name": "alphachange", "startvalue": 0, "endvalue": 1}, )" + wall(name, "delete", where);
        for (const double rate : {30.0, 144.0}) {
            Family family({{"top", Made{atOnceOnly(1), 20, R"(, {"name": "velocityrandom", "min": "0 -49.7 0", "max": "0 -49.7 0"})", fades, childOf("a", "eventdeath")}},
                           {"a", Made{atOnceOnly(1), 100, R"(, {"name": "inheritinitialvaluefromevent", "input": "multiplyopacity"})"}}});
            family.layer = layer;
            family.play(0, 3, rate);
            const auto all = family.looks("a");
            // In the scene, where the wall is at 0.
            told(all.size() == 1 && near(all[0].position[1], 0, 0.01), std::format("{} at {} frames a second: its child starts where it hit", name, rate), double(all.size()),
                 all.empty() ? 0 : all[0].position[1]);
            told(all.size() == 1 && near(all[0].color[3], 100 / 49.7 / 20, 0.002), std::format("{} at {} frames a second: its child starts with the look it had", name, rate),
                 all.empty() ? 0 : all[0].color[3]);
        }
    }
}

// GOAL (P4.592): of 200 particles before a rectangle none falls through it: as it turns under them, as its layer rises under ones that stay in the scene, as they grow to five times
//       their edge on it, in a layer at a 500th of its size far from the scene's corner, and resting on it for two minutes. One that comes from behind passes and lands on it, and
//       one beside its width or its depth falls past.
// WHY-THIS-SHAPE: each is asked in every frame, as one that fell through is far below soon after, but one thrown through and back is not. What it may be under the surface is what it moves in the
//       step the wall is behind by.
// CONTROL: meet() measuring where the step began by the wall's place at its end (r_turn) -> "FAIL: none falls through a rectangle that turns"; particle_motion.cpp's constructor not following the layer
//       (r_layer) -> "... whose layer rises"; judging behind by its edge (r_grow) -> "... as it grows"; without the rounding of the place kept (r_small) -> "... in a very small
//       layer"; without any leeway (r_rest) -> "... resting on it for two minutes"; keeping what comes from behind (r_behind) -> "FAIL: one from behind passes ..."; without its size (r_beside) ->
//       "FAIL: one beside a rectangle falls past it".
// COVERAGE-ASSERT: all 200 live in every frame asked.
void rectangles()
{
    const auto row = [](double gravity, const std::string& operators, double scale = 1) {
        return Sent{.operators = operators, .gravity = gravity, .many = 200, .row = 150 / scale};
    };
    // The most of them under it in any frame, or 1000 where some are gone.
    const auto under = [](const Walled& run, double least, const std::function<double(const ParticleLook&)>& height, std::size_t was) {
        std::size_t n = 0;
        for (const ParticleLook& look : run.looks()) n += height(look) < least;
        return run.motion.alive() == 200 ? std::max(n, was) : std::size_t(1000);
    };
    for (const char* then : {"slide", "bounce", "stop"}) {
        Sent file = row(30, quadAt(-20, then, 1, "3000 100"));
        file.operators.insert(1, R"("controlpoint": 1, )");
        file.points = kTwoPoints;
        Walled run(file);
        std::size_t past = 0;
        for (int frame = 0; frame <= 240; ++frame) {
            const double t = frame / 60.0, angle = 0.3 * std::sin(1.7 * t);
            ParticleFactors factors;
            factors.angles[1] = ParticleVec{0, 0, angle};
            run.to(t, translationMatrix(0, 0, 0), factors);
            // 0.5 radians a second at 150 from the middle for a step and a half.
            past = under(run, -3, [&](const ParticleLook& p) { return -std::sin(angle) * p.position[0] + std::cos(angle) * p.position[1] + 20; }, past);
        }
        checkMany(past == 0, std::format("none falls through a rectangle that turns ({})", then), past);
    }
    const auto level = [](const ParticleLook& p) { return p.position[1] + 20.0; };
    {
        Sent file = row(30, quadAt(-20, "slide", 0, "3000 100"));
        file.flags = 1;
        Walled run(file);
        std::size_t past = 0;
        for (int frame = 0; frame <= 180; ++frame) {
            const double t = frame / 60.0;
            run.to(t, translationMatrix(960, 300 + 120 * std::max(t - 1.5, 0.0), 0));
            past = under(run, -3, level, past);
        }
        checkMany(past == 0, "none falls through a rectangle whose layer rises", past);
    }
    for (const char* then : {"slide", "bounce", "stop"}) {
        const std::string grows = R"({"name": "sizechange", "starttime": 0, "endtime": 0.002, "startvalue": 1, "endvalue": 5}, )";
        Walled run(row(300, grows + quadAt(-20, then, 4)));
        std::size_t past = 0;
        for (int frame = 0; frame <= 240; ++frame) {
            run.to(frame / 60.0);
            past = under(run, 0, level, past);
        }
        checkMany(past == 0, std::format("none falls through a rectangle as it grows ({})", then), past);
    }
    for (const double scale : {0.05, 0.002}) {
        // Leaning, so that its height comes of two places kept each with its own rounding.
        Sent file = row(30, wall("collisionquad", "slide", R"("origin": "0 -20 0", "plane": "0.3 1 0", "size": "1000000 100")"), scale);
        file.from = {0, 50 / scale, 0};
        file.flags = 1;
        Walled run(file);
        const PuppetMatrix layer = poseMatrix({.position = {3000, 3000, 0}, .angles = {}, .scale = {scale, scale, 1}});
        std::size_t past = 0;
        for (int frame = 0; frame <= 300; ++frame) {
            run.to(frame / 60.0, layer);
            // In the scene's units.
            past = under(run, -0.01, [&](const ParticleLook& p) { return (0.3 * p.position[0] + p.position[1] + 20) * scale; }, past);
        }
        checkMany(past == 0, std::format("none falls through a rectangle in a very small layer ({})", scale), past);
    }
    {
        // Level in the scene, along whose axes they fall; its layer is turned.
        const double up = std::cos(0.7), aside = std::sin(0.7);
        Sent file = row(300, wall("collisionquad", "slide", std::format(R"("origin": "0 -150.3 0", "plane": {}, "size": "3000 100")", vec(aside, up))));
        file.flags = 1;
        Walled run(file);
        std::size_t past = 0;
        for (int frame = 0; frame <= 3600; ++frame) {
            run.to(frame / 30.0, poseMatrix({.position = {1234.567, 987.654, 0}, .angles = {0, 0, 0.7}, .scale = {1, 1, 1}}));
            past = under(run, -0.01, [&](const ParticleLook& p) { return aside * p.position[0] + up * (p.position[1] + 150.3); }, past);
        }
        checkMany(past == 0, "none falls through a rectangle resting on it for two minutes", past);
    }
    for (const int flags : {0, 4}) {
        for (const double fast : {60.0, 400.0}) {
            Sent file = row(fast * fast / 200, quadAt(50, "slide", flags));
            file.speed = {0, fast, 0};
            Walled run(file);
            double most = 0, leap = 0, was = 0;
            for (int frame = 0; frame <= 540; ++frame) {
                run.to(frame / 60.0);
                const double high = run.motion.alive() == 200 ? run.motion.look(0, run.space).position[1] : -1e9;
                most = std::max(most, high);
                leap = std::max(leap, high - was);
                was = high;
            }
            // 100 up without the wall, and by its edge it is 5 above it in the end.
            told(near(most, 100, 1) && leap < fast / 60 + 0.1 && was > 49.9 && was < 56, std::format("one from behind passes a rectangle and lands on it ({} at {})", flags ? "edge" : "middle", fast), most, was);
        }
    }
    for (const auto& [from, lands] : {std::pair{ParticleVec{40, 0, 0}, true}, {ParticleVec{0, 0, 40}, true}, {ParticleVec{60, 0, 0}, false}, {ParticleVec{0, 0, 60}, false}}) {
        Walled run(Sent{.from = from, .operators = quadAt(-20, "slide", 0, "100 100"), .gravity = 300});
        run.play(0, 2, 30);
        const double high = run.only().position[1];
        told(lands ? near(high, -20, 0.01) : high < -500, lands ? "one over a rectangle lands on it" : "one beside a rectangle falls past it", high);
    }
}

// GOAL (P4.593): a particle whose edge reaches past a rectangle keeps the height it has and slides the full way along it, with a pull and without, at both frame rates; it is pushed out by what
//       it grew, once; it gets through between two walls nearer than it is wide and out of a corner, along both walls too; and a plane does not push it through a rectangle.
// WHY-THIS-SHAPE: 200 units in 2 s are asked, not that it moves: what was wrong were steps lost, some or all. "Once" is 40 of height for 40 grown.
// CONTROL: meet() keeping a rectangle's particle out by its whole edge (e_width) -> "FAIL: at 30 frames a second it slides ...", (e_narrow) "... gets through between two walls" and
//       (e_corner) "... gets out of a corner"; without what it grew (e_grew) and with twice that (e_twice) -> "... is pushed out once by what it grew"; giving the way up at the second hit (e_hits) -> "... goes along
//       both walls of a corner"; putting it out at once (e_within) -> "... a plane does not push it through a rectangle".
void pastItsEdge()
{
    const std::string left = wall("collisionquad", "slide", R"("plane": "1 0 0", "size": "3000 3000")", 4), above = wall("collisionquad", "slide", R"("origin": "0 10 0", "plane": "0 -1 0",
        "size": "3000 3000")", 4);
    const std::string floor = quadAt(0, "slide", 4), grows = R"({"name": "sizechange", "starttime": 0, "endtime": 0.002, "startvalue": 1, "endvalue": 3}, )";
    for (const double rate : {30.0, 144.0}) {
        const std::string at = std::format("at {} frames a second ", rate);
        const auto after = [&](const Sent& file) {
            Walled run(file);
            run.play(0, 2, rate);
            return run.only().position;
        };
        // Its edge is 20 from its middle, which is 5 above.
        const auto over = [](const std::string& operators, double gravity) { return Sent{.from = {0, 5, 0}, .speed = {100, 0, 0}, .operators = operators, .gravity = gravity, .wide = 80}; };
        for (const char* then : {"slide", "bounce"}) {
            for (const double gravity : {0.0, 100.0}) {
                const auto p = after(over(quadAt(0, then, 4), gravity));
                told(near(p[0], 200, 0.5) && near(p[1], 5, 0.5), at + std::format("it slides the full way along a rectangle ({}, a pull of {})", then, gravity), p[0], p[1]);
            }
        }
        const auto grown = after(over(grows + floor, 100)), twice = after(over(grows + floor + ", " + floor, 100));
        told(near(grown[0], 200, 0.5) && near(grown[1], 45, 0.5) && near(twice[1], 45, 0.5), at + "it is pushed out once by what it grew", grown[1], twice[1]);
        const auto narrow = after(over(floor + ", " + above, 100));
        told(near(narrow[0], 200, 0.5) && narrow[1] >= -0.01 && narrow[1] <= 10.01, at + "it gets through between two walls", narrow[0], narrow[1]);
        Sent corner = over(floor + ", " + left, 100);
        corner.from[0] = 5;
        const auto out = after(corner);
        told(near(out[0], 205, 0.5) && near(out[1], 5, 0.5), at + "it gets out of a corner", out[0], out[1]);
        corner.speed = {-50, 0, 100};
        const auto deep = after(corner);
        told(near(deep[2], 200, 0.5) && near(deep[0], 5, 0.5) && near(deep[1], 5, 0.5), at + "it goes along both walls of a corner", deep[2], deep[0]);
        const auto mixed = after(over(planeAt(0, "slide", 4) + ", " + above, 100));
        told(near(mixed[0], 200, 0.5) && mixed[1] <= 10.01, at + "a plane does not push it through a rectangle", mixed[0], mixed[1]);
    }
}

// GOAL (P4.594): of several walls on a particle's way in one step the one it reaches first acts, in whatever order the file lists them.
// WHY-THIS-SHAPE: at 20,000 a second one step goes past all of them, and the further one deletes, so what the nearer did shows in whether it lives. Both orders are read, or first in the file would pass as
//       first on the way.
// CONTROL: meet() keeping the first it finds, for flat ones (o_flat) -> "FAIL: collisionquad before collisionquad, listed last: the nearer wall acts"; and for spheres (o_ball) -> "FAIL: collisionsphere before ...";
//       deleting at once when one deletes later (o_last) -> "... listed first: ...".
void nearestFirst()
{
    const std::pair<std::string, std::string> nearer[] = {{"collisionquad", quadAt(-100, "stop")}, {"collisionplane", planeAt(-100, "stop")},
                                                           {"collisionsphere", wall("collisionsphere", "stop", R"("origin": "0 -150 0", "radius": 50)")}};
    const std::pair<std::string, std::string> further[] = {{"collisionquad", quadAt(-160, "delete")}, {"collisionplane", planeAt(-160, "delete")},
                                                            {"collisionsphere", wall("collisionsphere", "delete", R"("origin": "0 -220 0", "radius": 60)")}};
    for (const auto& [a, first] : nearer) {
        for (const auto& [b, then] : further) {
            for (const bool last : {false, true}) {
                Walled run(Sent{.speed = {0, -20000, 0}, .operators = last ? then + ", " + first : first + ", " + then});
                run.play(0, 0.5, 30);
                told(run.motion.alive() == 1 && near(run.only().position[1], -100, 0.01), std::format("{} before {}, listed {}: the nearer wall acts", a, b, last ? "last" : "first"),
                     double(run.motion.alive()), run.only().position[1]);
            }
        }
    }
}

// GOAL (P4.595): a plane, a rectangle and a sphere stand where their control point is, turned as it is, their origin too; the same in turned, mirrored and sized layers, and for particles that stay in the
//       scene; the scene's edges stand where the scene's are, however the layer lies. One that rises takes its particles along at its speed, by its point or by its layer.
// WHY-THIS-SHAPE: the place a falling particle stops at is worked out from the point's place and angle. It is asked in the layer's space, where it is the same in every layer, so that one that takes the
//       layer's turn or size for the point's fails in one of them.
// CONTROL: whereIs() without the point's turn (m_turn) -> "FAIL: collisionplane in a plain layer: ..."; taking the point's place in the scene for that in the layer (m_scene, m_scene_mirrored) -> "FAIL:
//       collisionquad in a turned layer: ..." and "FAIL: collisionsphere in a mirrored layer, staying in the scene: ..."; meet() not turning a sphere's origin (m_origin) -> "FAIL: collisionsphere in a plain layer: ..."; taking the scene's axes for the layer's (m_edges) -> "FAIL: the scene's edge is where the scene ends in a turned layer"; a wall's own
//       speed left out (m_carries) -> "FAIL: collisionplane that rises by its point takes its particles along"; particle_motion.cpp's constructor not following the layer (m_layer) -> "... by its layer ...".
void wallsFollow()
{
    const ParticleVec place{10, -60, 0};
    const double angle = 0.5;
    const double c = std::cos(angle), s = std::sin(angle);
    // The surface 20 up from the point along what was its y, and a ball whose middle is 100 along what was its x and whose top is met at x = 0.
    const auto surface = place[1] + (20 + s * (0 - place[0])) / c;
    const double ballX = place[0] + 100 * c, ballY = place[1] + 100 * s, ballTop = ballY + std::sqrt(150 * 150 - ballX * ballX);
    const std::tuple<std::string, std::string, double> shapes[] = {
        {"collisionplane", R"("controlpoint": 1, "distance": 20)", surface},
        {"collisionquad", R"("controlpoint": 1, "origin": "0 20 0", "size": "2000 2000")", surface},
        {"collisionsphere", R"("controlpoint": 1, "origin": "100 0 0", "radius": 150)", ballTop}};
    const std::pair<const char*, PuppetMatrix> layers[] = {{"a plain layer", translationMatrix(0, 0, 0)},
                                                           {"a turned layer", poseMatrix({.position = {960, 540, 0}, .angles = {0, 0, 2.1}, .scale = {1, 1, 1}})},
                                                           {"a mirrored layer", poseMatrix({.position = {960, 540, 0}, .angles = {0, 0, 0.4}, .scale = {-1, 1, 1}})},
                                                           {"a sized layer", poseMatrix({.position = {960, 540, 0}, .angles = {0, 0, 0}, .scale = {3, 0.5, 1}})}};
    ParticleFactors put;
    put.points[1] = place;
    put.angles[1] = ParticleVec{0, 0, angle};
    for (const auto& [name, where, height] : shapes) {
        for (const auto& [kind, layer] : layers) {
            for (const int stays : {0, 1}) {
                Walled run(Sent{.from = {0, 300, 0}, .speed = {0, -700, 0}, .operators = wall(name, "stop", where, 1), .flags = stays, .points = kTwoPoints});
                run.play(0, 2, 30, layer, put);
                const auto p = run.only().position;
                told(near(p[0], 0, 0.05) && near(p[1], height, 0.05), std::format("{} in {}{}: it stands as its control point does", name, kind, stays ? ", staying in the scene" : ""), p[1], height);
            }
        }
        for (const bool byLayer : {false, true}) {
            for (const int stays : {0, 1}) {
                // One in the layer goes with it, as its walls do.
                if (byLayer && !stays) continue;
                // Level, its top at 20 for the plane and the rectangle and at 150 for the ball, whose middle is the point.
                const bool ball = name == "collisionsphere";
                const std::string level = ball ? R"("controlpoint": 1, "radius": 150)" : where;
                const double top = ball ? 150 : 20;
                Walled run(Sent{.from = {0, top + 10, 0}, .operators = wall(name, "slide", level, byLayer ? 0 : 1), .gravity = 300, .flags = stays, .points = kTwoPoints});
                double least = 1e9;
                for (int frame = 0; frame <= 120; ++frame) {
                    const double t = frame / 60.0, up = 120 * t;
                    ParticleFactors rises;
                    if (!byLayer) rises.points[1] = ParticleVec{0, up, 0};
                    run.to(t, translationMatrix(0, byLayer ? up : 0, 0), rises);
                    if (t > 1) least = std::min<double>(least, run.only().position[1] - (byLayer ? 0 : up) - top);
                }
                // Its speed in the scene, and no more than the step and a half the point is behind by below it.
                told(near(run.only().velocity[1], 120, 1) && least > -4 && run.only().position[1] - (byLayer ? 0 : 240) - top < 1,
                     std::format("{} that rises by its {} takes its particles along{}", name, byLayer ? "layer" : "point", stays ? ", staying in the scene" : ""), run.only().velocity[1], least);
            }
        }
    }
    for (const auto& [kind, layer] : layers) {
        if (&layer == &layers[0].second) continue;
        for (const int stays : {0, 1}) {
            Walled run(Sent{.speed = {300, -900, 0}, .operators = wall("collisionbounds", "stop", R"("maxspeed": 0)"), .flags = stays});
            run.play(0, 5, 30, layer);
            const auto p = run.only().position;
            const double x = layer[0] * p[0] + layer[4] * p[1] + layer[12], y = layer[1] * p[0] + layer[5] * p[1] + layer[13];
            const double off = std::min({x, y, 1920 - x, 1080 - y});
            // Straight on the way it was sent.
            told(near(off, 0, 0.05) && near(p[1], -3 * p[0], 0.05) && p[0] > 1, std::format("the scene's edge is where the scene ends in {}{}", kind, stays ? ", staying in the scene" : ""), off, p[0]);
        }
    }
}

// GOAL (P4.596): collisions are the same at 30 and at 144 frames a second for every shape and behaviour, and after a late start and a gap: to 0.05 units while no more steps are due
//       than are taken one by one, and past that for those that slide on, stop at or are deleted by a flat wall.
// WHY-THIS-SHAPE: one that bounces is not asked past 128 steps: P4-45A gives 10 to 170 units for a few there, as its limit. The crowds are compared particle by particle.
// CONTROL: follow() ending a step at the frame (n_frame, n_frame_dead) -> "FAIL: collisionplane bounce: 30 and 144 frames ..." and "FAIL: collisionquad delete: 30 ..."; kMostSteps 8 (n_strides, n_strides_gap) -> "... a late start ..." and "... a gap
//       ..."; a rectangle letting go what ends the step 8 past it (n_long) -> "FAIL: collisionquad slide, 10 s: a late start ..." and (n_long_dead) "FAIL: collisionquad delete, 10 s: a gap ...".
// COVERAGE-ASSERT: at least 30 particles are compared in each of the 20 cases, and of the bouncing ones 5 at least are on their way up.
void wallsAnyRate()
{
    const auto file = [](const std::string& operators, double least, double most, double rate) {
        return std::format(R"({{"material": "m", "maxcount": 1000, "emitter": [{{"name": "sphererandom", "rate": {}, "distancemin": 0, "distancemax": 60, "origin": "0 100 0"}}], "initializer": [
            {{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "sizerandom", "min": 5, "max": 20}}, {{"name": "velocityrandom", "min": "-100 -50 0", "max": "100 50 0"}}],
            "operator": [{{"name": "movement", "gravity": "0 -300 0"}}, {}], "renderer": [{{"name": "sprite"}}]}})", rate, least, most, operators);
    };
    const PuppetMatrix layer = translationMatrix(960, 100, 0);
    const double end = 9.0123;
    const std::pair<std::string, std::string> shapes[] = {{"collisionplane", R"("distance": -40, "plane": "0.2 1 0")"}, {"collisionquad", R"("origin": "0 -50 0", "plane": "0.2 1 0", "size": "4000 4000")"},
                                                           {"collisionsphere", R"("origin": "10 -200 0", "radius": 150)"}, {"collisionbounds", R"("maxspeed": 0)"}};
    std::size_t cases = 0;
    const auto compare = [&](const std::string& name, const std::string& text, double until, bool byGap) {
        Walled slow(text), fast(text), late(text), gap(text);
        slow.play(0, until, 30, layer);
        fast.play(0, until, 144, layer);
        late.to(until, layer);
        gap.play(0, byGap ? 1.0 : until - 1.4, 30, layer);
        gap.to(until, layer);
        const auto shown = slow.looks();
        checkMany(shown.size() >= 30, name + ": at least 30 particles are compared", shown.size());
        cases += shown.size() >= 30;
        checkSame(shown, fast.looks(), name + ": 30 and 144 frames a second show the same particles");
        checkSame(shown, late.looks(), name + ": a late start shows the same particles");
        checkSame(shown, gap.looks(), name + ": a gap leaves the same particles");
        return shown;
    };
    for (const auto& [name, where] : shapes) {
        for (const char* then : {"bounce", "slide", "stop", "delete"}) {
            // They live 2 s at most: 120 steps.
            const auto shown = compare(std::format("{} {}", name, then), file(wall(name, then, where, 4), 1, 2, std::string(then) == "delete" ? 80 : 40), end, false);
            std::size_t rising = 0;
            for (const ParticleLook& look : shown) rising += look.velocity[1] > 0;
            if (std::string(then) == "bounce") checkMany(rising >= 5, std::format("{}: the bouncing ones have hit", name), rising, shown.size());
        }
    }
    for (const char* name : {"collisionplane", "collisionquad"}) {
        for (const char* then : {"slide", "delete"}) {
            // Level, so that one that slides on goes as evenly as before.
            const std::string level = std::string(name) == "collisionplane" ? planeAt(-40, then) : quadAt(-40, then, 0, "1e5 1e5");
            compare(std::format("{} {}, 10 s", name, then), file(level, 10, 10, std::string(then) == "delete" ? 60 : 4), 30.0123, true);
        }
    }
    checkMany(cases == 20, "20 kinds of collisions are compared", cases);
}

// Two emitters' particles, a gap apart along x, the first going at `fast` along it.
std::string pairOf(double gap, double fast, const std::string& flock)
{
    const auto emitter = [](double x, double speed) {
        return std::format(R"({{"name": "sphererandom", "rate": 0, "instantaneous": 1, "distancemin": 0, "distancemax": 0, "origin": "{} 0 0", "directions": "1 0 0", "sign": "1 0 0",
            "speedmin": {}, "speedmax": {}}})", x, speed, speed);
    };
    return std::format(R"({{"material": "m", "maxcount": 10, "emitter": [{}, {}], "initializer": [{{"name": "lifetimerandom", "min": 100, "max": 100}}],
        "operator": [{{"name": "movement"}}, {{"name": "boids", {}}}], "renderer": [{{"name": "sprite"}}]}})", emitter(0, fast), emitter(gap, 0), flock);
}

// GOAL (P4.597): a flock's particles are drawn to those near them, pushed from those too near and take on their speed, each by its own factor, within its own distance of the file's; by a factor of 0 not at all;
//       none is faster than the file's limit; and those born on one point come apart.
// WHY-THIS-SHAPE: two particles have a closed form. Drawn together their gap is d cos(sqrt(2 f) t); pushed apart from within a distance a it goes to a by the same; their difference in speed falls by e^(-2 f t).
//       A whole flock judged by eye or by its size would pass with a wrong factor, or with one part for another.
// CONTROL: step() without the factor of the middle (f_together), of the push (f_apart) or of the speed (f_alike) -> "FAIL: ... by its factor" of each; particle_flock.cpp near() without the reach (f_reach) ->
//       "FAIL: those past the neighbours' distance leave one be"; its `apart` that of the reach (f_near) -> "FAIL: those past the distance to keep are not pushed"; step() without the limit (f_limit) -> "FAIL: the speed limit
//       holds", and with it always (f_limit_always) -> "FAIL: without its flag ..."; near() with no way of its own for those on one place (f_point) -> "FAIL: a flock born on one point comes apart".
void flock()
{
    const auto after = [](double gap, double fast, const std::string& written, double rate) {
        Walled run(pairOf(gap, fast, written));
        run.play(0, 0.5, rate);
        const auto all = run.looks();
        check(all.size() == 2, "both of a flock of two are there");
        return all.size() == 2 ? std::pair(double(all[1].position[0] - all[0].position[0]), std::pair(double(all[0].velocity[0]), double(all[1].velocity[0]))) : std::pair(-1e9, std::pair(-1e9, -1e9));
    };
    const auto written = [](double together, double apart, double alike, const std::string& rest) {
        return std::format(R"("cohesionfactor": {}, "separationfactor": {}, "alignmentfactor": {}, {})", together, apart, alike, rest);
    };
    for (const double rate : {30.0, 144.0}) {
        for (const double f : {0.0, 1.0, 4.0}) {
            // One born as a step begins counts from the next.
            const double acts = 0.5 - 1 / 60.0, turn = std::cos(std::sqrt(2 * f) * acts);
            const double together = after(50, 0, written(f, 0, 0, R"("neighborthreshold": 60)"), rate).first;
            told(near(together, 50 * turn, 1), std::format("a flock keeps together by its factor ({})", f), together, 50 * turn);
            const double apart = after(20, 0, written(0, f, 0, R"("neighborthreshold": 100, "separationthreshold": 40)"), rate).first;
            told(near(apart, 40 - 20 * turn, 1), std::format("a flock keeps its distance by its factor ({})", f), apart, 40 - 20 * turn);
            const auto [first, second] = after(20, 40, written(0, 0, f, R"("neighborthreshold": 100)"), rate).second;
            const double differ = 40 * std::exp(-2 * f * acts);
            told(near(first - second, differ, 1.5) && near(first + second, 40, 0.1), std::format("a flock goes the same way by its factor ({})", f), first - second, differ);
        }
        const auto far = after(70, 40, written(4, 4, 4, R"("neighborthreshold": 45, "separationthreshold": 45)"), rate);
        told(near(far.first, 50, 0.01) && near(far.second.first, 40, 0.01), "those past the neighbours' distance leave one be", far.first, far.second.first);
        const double kept = after(50, 0, written(0, 4, 0, R"("neighborthreshold": 200, "separationthreshold": 45)"), rate).first;
        told(near(kept, 50, 0.01), "those past the distance to keep are not pushed", kept);
        const double held = after(500, 400, written(1, 1, 1, R"("flags": 1, "maxspeed": 50)"), rate).second.first;
        told(near(held, 50, 0.01), "the speed limit holds", held);
        const double free = after(500, 400, written(1, 1, 1, R"("flags": 0, "maxspeed": 50)"), rate).second.first;
        told(near(free, 400, 0.01), "without its flag there is no speed limit", free);
    }
    Walled spring(R"({"material": "m", "maxcount": 100, "emitter": [{"name": "sphererandom", "rate": 10, "distancemin": 0, "distancemax": 0}], "initializer": [{"name": "lifetimerandom", "min": 5, "max": 5}],
        "operator": [{"name": "movement"}, {"name": "boids", "separationthreshold": 20}], "renderer": [{"name": "sprite"}]})");
    spring.play(0, 5, 60);
    std::vector<std::pair<long, long>> places;
    for (const ParticleLook& look : spring.looks()) places.push_back({std::lround(look.position[0] * 10), std::lround(look.position[1] * 10)});
    std::ranges::sort(places);
    const std::size_t all = places.size();
    places.erase(std::ranges::unique(places).begin(), places.end());
    checkMany(all >= 49 && places.size() >= 40, "a flock born on one point comes apart", places.size(), all);
}

// GOAL (P4.598): a flock seen again after a gap, or first seen late, is as full as one watched and as far on its way, also where a wall deletes it as it goes; with a wall no more than the room it has
//       is alive, and none is past the wall.
// WHY-THIS-SHAPE: single ones are not compared: a flock brought up to date is another flock (P4-45A). It has room for fewer than it would give off, so that who died when is what decides how many are there.
//       "As far" is to 15 in 100: those watched were led by ones that died before the others' time, which one brought up to date does not follow; 11 in 100 were seen.
// CONTROL: particle_motion.cpp's constructor not noting that the wall deletes flocks (k_deaths) -> "FAIL: a flock at a wall that deletes, after a late start: ..."; advance() not bringing what it gave off up to date
//       together (k_settle) -> "FAIL: a flock, after a late start: it is as far on its way"; emit()'s `begin` half a longest life back (k_late) -> "FAIL: a flock, after a late start: as many are alive".
void flockAgain()
{
    for (const bool dies : {false, true}) {
        // 30 wide apart they are given off at 50 a second over a wall 200 below, which they meet after 2 s.
        const std::string text = std::format(R"({{"material": "m", "maxcount": {}, "emitter": [{{"name": "sphererandom", "rate": 50, "distancemin": 0, "distancemax": 100}}], "initializer": [
            {{"name": "lifetimerandom", "min": {}, "max": {}}}, {{"name": "velocityrandom", "min": "0 -100 0", "max": "0 -100 0"}}], "operator": [{{"name": "movement"}}, {{"name": "boids"}}{}],
            "renderer": [{{"name": "sprite"}}]}})", dies ? 100 : 1000, dies ? 10 : 4, dies ? 10 : 4, dies ? ", " + planeAt(-200, "delete") : "");
        const double end = 30.0123;
        Walled watched(text), late(text), gap(text);
        watched.play(0, end, 60);
        late.to(end);
        gap.play(0, 3, 60);
        gap.to(end);
        const auto height = [](const Walled& run) {
            double sum = 0;
            for (const ParticleLook& look : run.looks()) sum += look.position[1];
            return run.motion.alive() > 0 ? sum / double(run.motion.alive()) : 1e9;
        };
        const double many = double(watched.motion.alive()), high = height(watched);
        const std::string kind = dies ? "a flock at a wall that deletes" : "a flock";
        told(dies ? many >= 80 && many <= 100 : many == 200, kind + ": it is full as it is watched", many);
        for (const auto& [run, how] : {std::pair{&late, "after a late start"}, {&gap, "after a gap"}}) {
            const double alive = double(run->motion.alive());
            told(dies ? near(alive, many, 10) && alive <= 100 : alive == many, std::format("{}, {}: as many are alive", kind, how), alive, many);
            told(near(height(*run), high, 0.15 * std::abs(high)), std::format("{}, {}: it is as far on its way", kind, how), height(*run), high);
            const auto all = run->looks();
            check(!dies || std::ranges::all_of(all, [](const ParticleLook& look) { return look.position[1] > -200.01; }), (kind + ": none is past the wall").c_str());
            std::printf("  %s, %s: %.0f alive of %.0f, at %.1f of %.1f\n", kind.c_str(), how, alive, many, height(*run), high);
        }
    }
}

// GOAL (P4.599): the speed velocityrandom gives is turned as the control point its emitter stands on is, once: by the file's angle and by the layer's, also where the layer's speed does not reach it; not by
//       another point's angle.
// CONTROL: particle_motion.cpp made() not turning it (t_not) -> "FAIL: velocityrandom turns with its emitter's point (the file's angle)"; twice (t_twice) -> the same line; by the first point there is, whichever the emitter
//       stands on (t_other) -> "FAIL: velocityrandom does not turn with another point".
void velocityTurns()
{
    const auto file = [](int point, const std::string& angles, const std::string& rest) {
        return std::format(R"({{"material": "m", "maxcount": 1, "controlpoint": [{{"id": 0}}, {{"id": 1{}}}], "emitter": [{{"name": "sphererandom", "rate": 0, "instantaneous": 1, "distancemin": 0,
            "distancemax": 0, "controlpoint": {}}}], "initializer": [{{"name": "lifetimerandom", "min": 9, "max": 9}}, {{"name": "velocityrandom", "min": "100 0 0", "max": "100 0 0"{}}}],
            "operator": [{{"name": "movement"}}], "renderer": [{{"name": "sprite"}}]}})", angles, point, rest);
    };
    const std::string half = R"(, "angles": "0 0 0.5235988")";
    const auto goes = [](const std::string& text, const ParticleFactors& factors) {
        ParticleMotion motion = running(text);
        play(motion, 0, 1, 30, factors);
        return motion.alive() == 1 ? motion.look(0, kFlat).position : std::array<float, 3>{-1e9f, -1e9f, 0};
    };
    ParticleFactors layers;
    layers.angles[1] = ParticleVec{0, 0, 0.5235988};
    // 30 degrees.
    const auto led = [](const std::array<float, 3>& p) { return near(p[0], 86.603, 0.01) && near(p[1], 50, 0.01); };
    const auto one = goes(file(1, half, ""), {}), two = goes(file(1, "", ""), layers), own = goes(file(1, half, R"(, "disabledinstanceoverrides": true)"), {}), other = goes(file(0, half, ""), {});
    told(led(one), "velocityrandom turns with its emitter's point (the file's angle)", one[0], one[1]);
    told(led(two), "velocityrandom turns with its emitter's point (the layer's angle)", two[0], two[1]);
    told(led(own), "velocityrandom turns with its emitter's point (a speed of its own)", own[0], own[1]);
    told(near(other[0], 100, 0.01) && near(other[1], 0, 0.01), "velocityrandom does not turn with another point", other[0], other[1]);
}

// GOAL (P4.600): 16,384 particles in one flock, all within one another's reach, on one place or spread, look at no more than 64 others each, and at an even part of those there; with as many walls as a system may
//       have a particle is followed through no more than 8 hits in a step; and a full flock and a full system of 15 walls each leave a third of the frame's looks to the others.
// WHY-THIS-SHAPE: others looked at and looks taken are counted, no time. The particles that meet walls are shut in a box a tenth as wide as what they go in a step, by bounces that lose nothing, so without its limit a step would
//       have hundreds of hits.
// CONTROL: particle_flock.cpp near() looking at all of them (h_all) -> "FAIL: ... no more than 64 others are looked at"; at half as many (h_few), or at none past 60 of the 90 they are spread over (h_uneven) -> "FAIL: ... an even part ..."; meet() without its limit of
//       hits (h_hits) -> "FAIL: a particle is followed through no more than 8 hits in a step"; makeRoom() allowing any number (h_room, h_room_walls) -> "FAIL: a full flock leaves looks for others" and "FAIL: a full system of
//       walls ...".
// COVERAGE-ASSERT: at least 4 hits a step are counted, so the box is one.
void hostileWalls()
{
    std::vector<ParticleFlock::Member> members;
    for (const double wide : {0.0, 90.0}) {
        members.clear();
        for (std::uint64_t i = 0; i < 16384; ++i) members.push_back({{std::fmod(double(i) * 0.618034, 1) * wide, std::fmod(double(i) * 0.7548777, 1) * wide, 0}, {double(i % 2), 0, 0}, i * 7919});
        ParticleFlock crowd;
        crowd.gather(members, 200);
        std::size_t most = 0, least = 1000;
        double left = 0;
        for (std::size_t i = 0; i < members.size(); i += 16) {
            const auto near = crowd.near(members[i].position, members[i].id, 10);
            most = std::max(most, near.count);
            least = std::min(least, near.count);
            left += near.middle[0] / 1024;
        }
        const std::string kind = wide > 0 ? "a crowd spread out" : "a crowd on one place";
        checkMany(most <= ParticleFlock::kMostNear, kind + ": no more than 64 others are looked at", most);
        checkMany(least >= 40 && near(left, wide / 2, 5), kind + ": an even part of those there is looked at", least, std::size_t(left));
    }

    std::string box;
    for (int i = 0; i < 15; ++i) {
        const char* const ways[] = {"1 0 0", "-1 0 0", "0 1 0", "0 -1 0"};
        const ParticleVec at[] = {{-5, 0, 0}, {5, 0, 0}, {0, -5, 0}, {0, 5, 0}};
        const std::size_t side = std::size_t(i % 4);
        box += std::format(R"(, {{"name": "collisionquad", "plane": "{}", "origin": {}, "size": "3000 3000", "collisionbehavior": "bounce", "bouncefactor": 1}})", ways[side],
                           vec(at[side][0], at[side][1], at[side][2]));
    }
    const auto file = [](int many, const std::string& operators) {
        return std::format(R"({{"material": "m", "maxcount": 16384, "emitter": [{{"name": "sphererandom", "rate": 0, "instantaneous": {}, "distancemin": 0, "distancemax": 4, "directions": "1 1 0", "speedmin": 6000,
            "speedmax": 6000}}], "initializer": [{{"name": "lifetimerandom", "min": 100, "max": 100}}], "operator": [{{"name": "movement"}}{}], "renderer": [{{"name": "sprite"}}]}})", many, operators);
    };
    Walled shut(file(1000, box));
    shut.to(0);
    shut.to(1 / 60.0);
    // A step of each: its 15 walls once, and again for each hit; four to one look.
    const std::size_t taken = shut.to(2 / 60.0);
    const double hits = double(taken) * double(kForcesALook) / 1000 / 15 - 1;
    told(shut.motion.alive() == 1000 && hits <= 9, "a particle is followed through no more than 8 hits in a step", hits, double(shut.motion.alive()));
    told(hits >= 4, "a box as small as a step is hit often", hits);
    std::printf("  a box as small as a step: %.1f hits a particle\n", hits);

    // Met one after another, not over and over.
    std::string floors;
    for (int i = 0; i < 15; ++i) floors += ", " + planeAt(-1000 * i, "slide");
    for (const auto& [name, operators] : {std::pair<const char*, std::string>{"a full flock", R"(, {"name": "boids"})"}, {"a full system of walls", floors}}) {
        Walled full(file(16384, operators));
        full.to(0);
        std::size_t most = 0;
        for (const double seconds : {0.0167, 0.05, 1.0, 1.0167, 60.0, 60.0167}) most = std::max(most, full.to(seconds));
        checkMany(full.motion.alive() == 16384, std::string(name) + " is full", full.motion.alive());
        checkMany(most <= kMaxSceneLooks * 2 / 3, std::string(name) + " leaves looks for others", most, kMaxSceneLooks);
        std::printf("  %s: %zu of %zu looks at most\n", name, most, kMaxSceneLooks);
    }
}

// GOAL (P4.600): whatever numbers a file, its layer or a control point gives a wall or a flock, all a particle is drawn with is finite.
// CONTROL: particle_math.h bounded() passing its number on as it is (h_finite) -> "FAIL: every number drawn with walls and flocks is finite".
// COVERAGE-ASSERT: the particles looked at are counted, and each of the shapes and behaviours runs.
void finiteWalls()
{
    std::size_t looked = 0, runs = 0;
    std::string bad;
    const std::string numbers[] = {"1e6", "-1e6", "1e-30", "0", R"("nan")", "[]", "1e300"};
    const auto drive = [&](const std::string& operators, double gravity, double scale) {
        Walled run(std::format(R"({{"material": "m", "maxcount": 60, "flags": 1, "controlpoint": [{}], "emitter": [{{"name": "boxrandom", "rate": 20, "distancemax": "1000 1000 1000", "speedmin": 1e6,
            "speedmax": 1e6}}], "initializer": [{{"name": "lifetimerandom", "min": 3, "max": 3}}, {{"name": "sizerandom", "min": 1e6, "max": 1e6}}],
            "operator": [{{"name": "movement", "gravity": "{} {} 0", "drag": -1000}}, {}], "renderer": [{{"name": "sprite"}}]}})", kTwoPoints, gravity, -gravity, operators));
        ++runs;
        for (const double seconds : {0.0, 0.5, 0.52, 2.0, 30.0, 80000.0}) {
            ParticleFactors factors;
            factors.points[1] = ParticleVec{1e6 * std::sin(seconds), -1e6, 0};
            factors.angles[1] = ParticleVec{0, seconds, seconds * 1e5};
            run.to(seconds, poseMatrix({.position = {1e6 * seconds, 0, 0}, .angles = {0, 0, seconds}, .scale = {scale, scale, scale}}), factors);
            for (const ParticleLook& look : run.looks()) {
                ++looked;
                for (const auto& three : {look.position, look.rotation, look.velocity}) {
                    if (bad.empty() && !std::ranges::all_of(three, [](float v) { return std::isfinite(v); })) bad = std::format("at {} s with {}", seconds, operators);
                }
                if (bad.empty() && !std::isfinite(look.width)) bad = std::format("its size at {} s with {}", seconds, operators);
            }
        }
    };
    for (const std::string& n : numbers) {
        for (const char* name : {"collisionplane", "collisionquad", "collisionsphere", "collisionbounds"}) {
            for (const char* then : {"bounce", "slide", "stop", "delete"}) {
                drive(std::format(R"({{"name": "{}", "collisionbehavior": "{}", "flags": 13, "controlpoint": 1, "bouncefactor": {}, "distance": {}, "radius": {}, "origin": "1e6 0 -1e6", "plane": "1e-300 1e6 0",
                    "forward": "0 1 0", "size": "1e6 0"}})", name, then, n, n, n), 1e6, 1);
            }
        }
        drive(std::format(R"({{"name": "boids", "neighborthreshold": {}, "separationthreshold": {}, "separationfactor": {}, "cohesionfactor": {}, "alignmentfactor": {}, "maxspeed": {}, "flags": 0}})", n, n, n, n, n, n),
              1e6, 1e-9);
    }
    drive(wall("collisionquad", "bounce", R"("size": "1e6 1e6", "controlpoint": 1)", 5) + R"(, {"name": "boids", "neighborthreshold": 1e6})", 1e6, 1e150);
    checkMany(looked >= 5000 && runs == 120, "the particles of 120 crafted systems are looked at", looked, runs);
    check(bad.empty(), "every number drawn with walls and flocks is finite");
    if (!bad.empty()) std::fprintf(stderr, "  first %s\n", bad.c_str());
}

// ---- colours and linked values (T74b) ----------------------------------------------------------------
// Controls named from here on: control_batch.sh 2026-12-23 (T74b), --phase the phase they stand over, each restored green. The file broken is
// backend/daemon/we_compat/particle_motion.cpp unless said.

// Hue, saturation and brightness, 0 to 1.
std::array<double, 3> huesOf(const ParticleVec& color)
{
    const double r = color[0], g = color[1], b = color[2], most = std::max({r, g, b}), wide = most - std::min({r, g, b});
    if (wide <= 0) return {0, 0, most};
    const double sixths = most == r ? (g - b) / wide : most == g ? 2 + (b - r) / wide : 4 + (r - g) / wide;
    return {std::fmod(sixths / 6 + 1, 1.0), wide / most, most};
}

// A system in a layer that stands, in a scene that has run as long as its time says; or since `runtime`, where that is held.
struct Timed {
    ParticleMotion motion;
    std::optional<double> runtime;
    double day = 0.25;
    ParticleSpace space;

    explicit Timed(const std::string& text, std::optional<double> runtime = {}, double day = 0.25) : motion(running(text)), runtime(runtime), day(day) {}

    std::size_t to(double seconds, const ParticleFactors& factors = {})
    {
        const double over = day + (runtime ? 0 : seconds / 86400);
        space.scene = {{1920, 1080}, runtime.value_or(seconds), over - std::floor(over)};
        std::size_t left = kMaxSceneLooks;
        motion.advance(seconds, factors, space, kAll, left);
        return kMaxSceneLooks - left;
    }
    void play(double from, double until, double rate, const ParticleFactors& factors = {})
    {
        for (double frame = std::ceil(from * rate); frame / rate < until; ++frame) to(frame / rate, factors);
        to(until, factors);
    }
    std::vector<ParticleLook> looks() const
    {
        std::vector<ParticleLook> out;
        for (std::size_t i = 0; i < motion.alive(); ++i) out.push_back(motion.look(i, space));
        return out;
    }
    ParticleGiven given(std::size_t i = 0) const { return motion.given(i, nullptr, true); }
};

// Particles 40 wide, white and opaque, one at once unless said; its lists each begin with a comma.
struct Linked {
    std::string initializers;
    std::string operators;
    double life = 4;
    std::string emitter = R"("rate": 0, "instantaneous": 1)";
    int most = 1000;
    std::string rest;
    std::string renderer = R"({"name": "sprite"})";

    operator std::string() const
    {
        return std::format(R"({{"material": "m", "maxcount": {}, "emitter": [{{"name": "sphererandom", "distancemin": 0, "distancemax": 0, {}}}], "initializer": [{{"name": "lifetimerandom",
            "min": {}, "max": {}}}, {{"name": "sizerandom", "min": 40, "max": 40}}{}], "operator": [{{"name": "movement"}}{}], "renderer": [{}]{}}})",
                           most, emitter, life, life, initializers, operators, renderer, rest);
    }
};
std::string remap(bool once, const std::string& body) { return std::format(R"(, {{"name": "{}"{}}})", once ? "remapinitialvalue" : "remapvalue", body); }

// GOAL (P4.601): the colours hsvcolorrandom gives lie within the file's hues, saturations and brightnesses, reach both ends of each, and take only as many hues as it says;
//       those of colorlist are its own, each of them given, or as far off as its noises say, past red to the other side too. A layer's colour takes the place of both, unless
//       overrides are disabled for it; a child that inherits one has its parent's particle's.
// WHY-THIS-SHAPE: hue, saturation and brightness are worked back out of 2,000 colours here, and both ends are asked for: "within" alone passes for one colour.
// CONTROL: coloredBy() going from 0 to the hue's end (c_hue), or taking saturation's range for the brightness (c_value) -> "FAIL: hsvcolorrandom: ... within the file's ranges"; passing
//       over the steps (c_steps) -> "FAIL: huesteps gives that many hues"; never the last of a list (c_last) -> "FAIL: colorlist gives each of its colours"; the noise one way alone (c_noise) -> "FAIL: colorlist's noises ...";
//       particle_reader.cpp settle() not asking whose a colour is (c_own) -> "FAIL: hsvcolorrandom: a layer's colour does not reach ..."; made() taking no layer's colour (c_layer) -> "FAIL: hsvcolorrandom: a layer's
//       colour takes its place"; not taking the parent's (c_child) -> "FAIL: hsvcolorrandom: a child that inherits the colour has it".
void colors()
{
    const auto of = [](const std::string& initializer, const ParticleFactors& factors = {}) {
        Timed run(Linked{.initializers = ", " + initializer, .emitter = R"("rate": 0, "instantaneous": 2000)", .most = 2000});
        run.to(0, factors);
        std::vector<ParticleVec> out;
        for (std::size_t i = 0; i < run.motion.alive(); ++i) out.push_back(run.given(i).color);
        checkMany(out.size() == 2000, "2000 coloured particles are there", out.size());
        return out;
    };
    // Every one within, and both ends of each range nearly reached.
    const auto within = [](const std::vector<ParticleVec>& colors, const ParticleVec& least, const ParticleVec& most, double shift, const std::string& what) {
        ParticleVec low{9, 9, 9}, high{-9, -9, -9};
        for (const ParticleVec& color : colors) {
            auto hues = huesOf(color);
            hues[0] = std::fmod(hues[0] + shift, 1.0);
            for (std::size_t i = 0; i < 3; ++i) {
                low[i] = std::min(low[i], hues[i]);
                high[i] = std::max(high[i], hues[i]);
            }
        }
        bool held = true;
        for (std::size_t i = 0; i < 3; ++i) {
            const double slack = 0.02 * (most[i] - least[i]) + 1e-5;
            held = held && low[i] >= least[i] - 1e-5 && low[i] <= least[i] + slack && high[i] <= most[i] + 1e-5 && high[i] >= most[i] - slack;
        }
        check(held, what.c_str());
        for (std::size_t i = 0; !held && i < 3; ++i) std::fprintf(stderr, "  %.4f to %.4f, not %.4f to %.4f\n", low[i], high[i], least[i], most[i]);
    };
    const std::string hsv = R"({"name": "hsvcolorrandom", "huemin": 0.2, "huemax": 0.45, "saturationmin": 0.3, "saturationmax": 0.6, "valuemin": 0.7, "valuemax": 0.9)";
    within(of(hsv + "}"), {0.2, 0.3, 0.7}, {0.45, 0.6, 0.9}, 0, "hsvcolorrandom: colours lie within the file's ranges and reach their ends");
    // Up to 1, which is red again.
    within(of(R"({"name": "hsvcolorrandom", "huemin": 0.9, "huemax": 1, "saturationmin": 1, "valuemin": 1})"), {0.4, 1, 1}, {0.5, 1, 1}, 0.5, "hsvcolorrandom: hues reach round to red");
    std::array<int, 4> quarters{};
    bool only = true;
    for (const ParticleVec& color : of(R"({"name": "hsvcolorrandom", "huesteps": 4})")) {
        const double hue = huesOf(color)[0] * 4, nearest = std::round(hue);
        only = only && near(hue, nearest, 1e-4);
        ++quarters[std::size_t(nearest) % 4];
    }
    told(only && std::ranges::min(quarters) >= 400, "huesteps gives that many hues", std::ranges::min(quarters));

    const std::vector<ParticleVec> listed = {{1, 0, 0}, {0, 0.5, 0}, {0.25, 0, 1}};
    const std::string list = R"({"name": "colorlist", "colors": ["1 0 0", "0 0.5 0", "0.25 0 1"])";
    std::array<std::size_t, 4> times{};
    for (const ParticleVec& color : of(list + "}")) {
        const auto which = std::ranges::find_if(listed, [&](const ParticleVec& each) { return near(each[0], color[0], 1e-6) && near(each[1], color[1], 1e-6) && near(each[2], color[2], 1e-6); });
        ++times[std::size_t(which - listed.begin())];
    }
    checkMany(times[3] == 0, "colorlist gives none but its colours", times[3]);
    checkMany(std::min({times[0], times[1], times[2]}) >= 500, "colorlist gives each of its colours", times[0], times[2]);
    // A hue of 0.02, saturation and brightness of a half.
    within(of(R"({"name": "colorlist", "colors": ["0.5 0.28 0.25"], "huenoise": 0.1, "saturationnoise": 0.2, "valuenoise": 0.3})"), {0.42, 0.3, 0.2}, {0.62, 0.7, 0.8}, 0.5,
           "colorlist's noises move a colour as far as they say, past red too");

    ParticleFactors blue;
    blue.color = ParticleVec{0, 0.25, 1};
    for (const auto& [name, text] : {std::pair<std::string, std::string>{"hsvcolorrandom", hsv}, {"colorlist", list}}) {
        const auto painted = [&](const std::string& rest) {
            return std::ranges::count_if(of(text + rest, blue), [](const ParticleVec& c) { return near(c[0], 0, 1e-6) && near(c[1], 0.25, 1e-6) && near(c[2], 1, 1e-6); });
        };
        told(painted("}") == 2000, name + ": a layer's colour takes its place", 0);
        told(painted(R"(, "disabledinstanceoverrides": true})") == 0, name + ": a layer's colour does not reach one with overrides disabled", 0);

        Family family({{"top", Made{atOnceOnly(20), 5, ", " + text + "}", kMoves, childOf("a", "eventspawn")}},
                       {"a", Made{atOnceOnly(1), 5, R"(, {"name": "inheritinitialvaluefromevent", "input": "setcolor"})"}}});
        family.to(0);
        const auto shown = [&](const char* file) {
            std::vector<std::array<float, 4>> out;
            for (const ParticleLook& look : family.looks(file)) out.push_back(look.color);
            std::ranges::sort(out);
            return out;
        };
        const auto parents = shown("top"), children = shown("a");
        bool same = parents.size() == 20 && children.size() == 20 && parents.front() != parents.back();
        for (std::size_t i = 0; same && i < 20; ++i) {
            for (std::size_t c = 0; c < 3; ++c) same = same && near(parents[i][c], children[i][c], 1e-5);
        }
        told(same, name + ": a child that inherits the colour has it", double(parents.size()), double(children.size()));
    }
}

// Why one is not what is wanted; empty when it is.
std::string unlike(const ParticleGiven& got, const ParticleGiven& want)
{
    const auto three = [](const char* what, const ParticleVec& a, const ParticleVec& b) {
        for (std::size_t i = 0; i < 3; ++i) {
            if (!near(a[i], b[i], 1e-4 * (1 + std::abs(b[i])))) return std::format("its {} {:.4f} {:.4f} {:.4f}, not {:.4f} {:.4f} {:.4f}", what, a[0], a[1], a[2], b[0], b[1], b[2]);
        }
        return std::string();
    };
    if (!near(got.size, want.size, 1e-3)) return std::format("its size {:.4f}, not {:.4f}", got.size, want.size);
    if (!near(got.alpha, want.alpha, 1e-5)) return std::format("its opacity {:.4f}, not {:.4f}", got.alpha, want.alpha);
    for (const auto& [what, a, b] : {std::tuple{"place", got.position, want.position}, {"velocity", got.velocity, want.velocity}, {"rotation", got.rotation, want.rotation},
                                     {"angular velocity", got.turning, want.turning}, {"colour", got.color, want.color}}) {
        if (const std::string why = three(what, a, b); !why.empty()) return why;
    }
    return {};
}

// GOAL (P4.602): remapvalue and remapinitialvalue do what the documentation says: each input is what it is called; each output is changed, and nothing else; assign, multiply, add and
//       subtract; the waves, a sine whole at a scale of 2; ranges, one that runs backwards and one of no width too; the two flags; which component is taken and which is given.
// WHY-THIS-SHAPE: every number is worked out by hand from the file, and all of a particle is compared, not only what is meant to change. Each row runs as the initializer and as the operator,
//       which have two ways to put a value. The particle for the system's time is born half a second after the system, so its age is told from it.
// CONTROL: one break a kind. remapped() taking the particle's age for the system's time (l_system) -> "FAIL: remapvalue: input particlesystemtime", no speed (l_speed) -> "... input speed"; carry() turning for the angular velocity
//       (particle_steps.cpp, l_turn) -> "FAIL: remapvalue: output angularvelocity"; remapFirst() the same (l_first) -> "FAIL: remapinitialvalue: output angularvelocity"; ParticleRemap::of() adding to subtract
//       (l_subtract) -> "... operation subtract"; waved() whole at 1 (l_sine) -> "... wave sine", its square upside down (l_square), its saw not beginning again (l_saw), its triangle upside down (l_triangle) -> "... wave square", "saw" and "triangle"; remapped() not turning a range round (l_back) -> "... range 6 to 2", one of no width always 0 (l_flat) -> "... of no width, reached"; never keeping
//       to the range (l_clamp) or always (l_clamps) -> "... kept in its range" and "... not kept", nor the output to 0 and 1 (l_limit) -> "... limited to 0 and 1"; the sum for the average (l_average) -> "... component average"; ParticleRemap::gives() true for all
//       (particles.h, l_given) -> "... output component y"; a noise not of each particle (l_noise) -> "FAIL: remapvalue: simplexnoise ...", the layers of fbm left out (l_layers) -> "... fbmnoise is not ..."; its term not asked (l_term) -> "... comes in over the first half of the life".
void linkedValues()
{
    std::size_t rows = 0;
    // At 1 s of a life of 4. Control point 1 is 40 up, 2 is 30 to the right; the scene has run for `runtime` s, of a day that is 0.3 over.
    const std::string points = R"(, "controlpoint": [{"id": 1, "offset": "0 40 0"}, {"id": 2, "offset": "30 0 0"}])";
    struct Has {
        std::string initializers;
        std::string emitter;
        std::string operators;
    };
    const auto shown = [&](bool once, const std::string& body, const Has& has, double runtime) -> std::optional<ParticleGiven> {
        Timed run(Linked{.initializers = has.initializers + (once ? remap(true, body) : ""), .operators = has.operators + (once ? "" : remap(false, body)),
                         .emitter = has.emitter.empty() ? R"("rate": 0, "instantaneous": 1)" : has.emitter, .most = 1, .rest = points},
                  runtime, 0.3);
        run.play(0, 1, 30);
        if (run.motion.alive() != 1) return std::nullopt;
        return run.given();
    };
    const auto row = [&](bool once, const std::string& what, const std::string& body, const std::function<void(ParticleGiven&)>& changes, const Has& has = {}, double runtime = 5) {
        // The same without the remap, as it should be changed.
        ParticleGiven want = shown(once, R"(, "output": "size", "operation": "add", "outputrangemax": 0)", has, runtime).value_or(ParticleGiven{});
        changes(want);
        const auto got = shown(once, body, has, runtime);
        const std::string why = got ? unlike(*got, want) : "it is not there";
        check(why.empty(), std::format("{}: {}", once ? "remapinitialvalue" : "remapvalue", what).c_str());
        if (!why.empty()) std::fprintf(stderr, "  %s\n", why.c_str());
        ++rows;
    };
    const auto size = [](double value) { return [value](ParticleGiven& given) { given.size = value; }; };
    const std::string byRuntime = R"(, "input": "runtime", "inputrangemax": 10)", assigns = R"(, "operation": "assign")";
    const std::string at = R"("rate": 0, "instantaneous": 1, "origin": "30 60 -15")", aside = R"("rate": 0, "instantaneous": 1, "origin": "30 0 0")";
    for (const bool once : {false, true}) {
        // Inputs. How far through its range each is, for the operator and for the initializer.
        struct In {
            const char* word;
            std::string rest;
            double always;
            double first;
            Has has;
        };
        const std::string hundred = R"(, "inputrangemax": 100)";
        for (const In& each : std::initializer_list<In>{
                 {"lifetime", "", 0.25, 0, {}},
                 {"timeofday", "", 0.3, 0.3, {}},
                 {"runtime", R"(, "inputrangemax": 10)", 0.5, 0.5, {}},
                 {"particlesystemtime", R"(, "inputrangemax": 2)", 0.5, 0.25, {"", R"("rate": 2)", ""}},
                 {"speed", hundred, 0.5, 0.5, {R"(, {"name": "velocityrandom", "min": "30 40 0", "max": "30 40 0"})", "", ""}},
                 {"size", hundred, 0.4, 0.4, {}},
                 {"opacity", "", 0.35, 0.35, {R"(, {"name": "alpharandom", "min": 0.35, "max": 0.35})", "", ""}},
                 {"color", R"(, "inputcomponent": "x")", 0.2, 0.2, {R"(, {"name": "colorrandom", "min": "51 102 230", "max": "51 102 230"})", "", ""}},
                 {"position", hundred + R"(, "inputcomponent": "y")", 0.6, 0.6, {"", at, ""}},
                 {"velocity", hundred + R"(, "inputcomponent": "x")", 0.3, 0.3, {R"(, {"name": "velocityrandom", "min": "30 40 0", "max": "30 40 0"})", "", ""}},
                 {"rotation", R"(, "inputrangemax": 2, "inputcomponent": "z")", 0.5, 0.5, {R"(, {"name": "rotationrandom", "min": "0 0 1", "max": "0 0 1"})", "", ""}},
                 {"angularvelocity", R"(, "inputrangemax": 4, "inputcomponent": "z")", 0.25, 0.25, {R"(, {"name": "angularvelocityrandom", "min": "0 0 1", "max": "0 0 1"})", "", ""}},
                 {"controlpoint", hundred + R"(, "inputcomponent": "y", "inputcontrolpoint0": 1)", 0.4, 0.4, {}},
                 {"distancetocontrolpoint", hundred + R"(, "inputcontrolpoint0": 1)", 0.5, 0.5, {"", aside, ""}},
                 {"distancebetweencontrolpoints", hundred + R"(, "inputcontrolpoint0": 1, "inputcontrolpoint1": 2)", 0.5, 0.5, {}}}) {
            row(once, std::string("input ") + each.word, std::format(R"(, "input": "{}"{}{}, "outputrangemin": 100, "outputrangemax": 300)", each.word, each.rest, assigns),
                size(100 + 200 * (once ? each.first : each.always)), each.has);
        }

        // Outputs, each led to half of its range by an opacity of a half, which no moment within a step changes.
        struct Out {
            const char* word;
            std::string range;
            std::function<void(ParticleGiven&)> changes;
            Has has;
        };
        const std::string wide = R"("100 40 -20")", half = R"(, {"name": "alpharandom", "min": 0.5, "max": 0.5})";
        const Has plain{half, "", ""}, goes{half + R"(, {"name": "velocityrandom", "min": "60 80 0", "max": "60 80 0"})", "", ""};
        for (const Out& each : std::initializer_list<Out>{
                 {"size", "60", size(30), plain},
                 {"opacity", "0.6", [](ParticleGiven& g) { g.alpha = 0.3; }, plain},
                 {"color", R"("1 0.5 0.2")", [](ParticleGiven& g) { g.color = {0.5, 0.25, 0.1}; }, plain},
                 {"position", wide, [](ParticleGiven& g) { g.position = {50, 20, -10}; }, plain},
                 {"velocity", wide, [](ParticleGiven& g) { g.velocity = {50, 20, -10}, g.position = {50, 20, -10}; }, goes},
                 // As fast as half of it, the way it went.
                 {"speed", "100", [](ParticleGiven& g) { g.velocity = {30, 40, 0}, g.position = {30, 40, 0}; }, goes},
                 {"rotation", R"("0 0 3")", [](ParticleGiven& g) { g.rotation = {0, 0, 1.5}; }, plain},
                 {"angularvelocity", R"("0 0 3")", [](ParticleGiven& g) { g.turning = {0, 0, 1.5}; }, plain},
                 // From 50 off the point to 100, the same way.
                 {"distancetocontrolpoint", R"(200, "outputcontrolpoint": 1)", [](ParticleGiven& g) { g.position = {60, -40, 0}; }, {half, aside, ""}}}) {
            row(once, std::string("output ") + each.word, std::format(R"(, "input": "opacity"{}, "output": "{}", "outputrangemin": 0, "outputrangemax": {})", assigns, each.word, each.range), each.changes, each.has);
        }

        for (const auto& [word, value] : {std::pair{"assign", 1.5}, {"multiply", 60.0}, {"add", 41.5}, {"subtract", 38.5}}) {
            row(once, std::string("operation ") + word, std::format(R"({}, "operation": "{}", "outputrangemax": 3)", byRuntime, word), size(value));
        }

        struct Wave {
            const char* word;
            double scale;
            // Of its input's range, and what that gives.
            double through;
            double value;
        };
        for (const Wave& each : std::initializer_list<Wave>{{"none", 3, 0.3, 0.3}, {"sine", 1, 0.5, 1}, {"sine", 2, 0.25, 1}, {"sine", 2, 0.75, -1}, {"square", 1, 0.25, 1}, {"square", 1, 0.75, 0},
                                                            {"saw", 1, 0.3, 0.3}, {"saw", 2, 0.7, 0.4}, {"triangle", 1, 0.25, 0.5}, {"triangle", 1, 0.5, 1}, {"triangle", 1, 0.75, 0.5}, {"triangle", 2, 0.5, 0}}) {
            row(once, std::format("wave {}, a scale of {}, at {}", each.word, each.scale, each.through),
                std::format(R"({}{}, "transformfunction": "{}", "transforminputscale": {}, "outputrangemin": 200, "outputrangemax": 300)", byRuntime, assigns, each.word, each.scale), size(200 + 100 * each.value), {},
                10 * each.through);
        }

        const std::string hundreds = R"(, "outputrangemin": 200, "outputrangemax": 300)";
        const auto ranged = [&](const char* what, double least, double most, const std::string& rest, double runtime, double value) {
            row(once, what, std::format(R"(, "input": "runtime", "inputrangemin": {}, "inputrangemax": {}{}{})", least, most, assigns, rest), size(value), {}, runtime);
        };
        ranged("range 2 to 6", 2, 6, hundreds, 5, 275);
        ranged("range 6 to 2", 6, 2, hundreds, 5, 225);
        ranged("range of no width, reached", 5, 5, hundreds, 5, 300);
        ranged("range of no width, not reached", 5, 5, hundreds, 4, 200);
        ranged("past its range, kept in its range", 2, 6, hundreds, 8, 300);
        ranged("before its range, kept in its range", 2, 6, hundreds + R"(, "flags": 1)", 1, 200);
        ranged("past its range, not kept", 2, 6, hundreds + R"(, "flags": 0)", 8, 350);
        ranged("before its range, not kept", 2, 6, hundreds + R"(, "flags": 0)", 1, 175);
        ranged("its output limited to 0 and 1, from above", 2, 6, R"(, "outputrangemax": 4, "flags": 3)", 5, 1);
        ranged("its output limited to 0 and 1, not from between", 2, 6, R"(, "outputrangemax": 1, "flags": 3)", 5, 0.75);
        ranged("its output not limited to 0 and 1", 2, 6, R"(, "outputrangemax": 4, "flags": 1)", 5, 3);
        row(once, "what a file leaves out", "", size(once ? 0 : 10));

        // Components: x a tenth, y two and z six tenths of the range.
        const Has placed{"", R"("rate": 0, "instantaneous": 1, "origin": "10 20 60")", ""};
        const std::string byPlace = R"(, "input": "position", "inputrangemax": 100)" + assigns;
        for (const auto& [word, value] : {std::pair{"x", 10.0}, {"y", 20.0}, {"z", 60.0}, {"sum", 90.0}, {"average", 30.0}, {"max", 60.0}, {"min", 10.0}, {"all", 30.0}}) {
            row(once, std::string("component ") + word, std::format(R"({}, "inputcomponent": "{}", "outputrangemax": 100)", byPlace, word), size(value), placed);
        }
        const auto tints = [](double r, double g, double b) { return [=](ParticleGiven& given) { given.color = {r, g, b}; }; };
        const std::string colors = R"(, "output": "color")";
        row(once, "all components to all", byPlace + colors, tints(0.1, 0.2, 0.6), placed);
        row(once, "one component to all", byPlace + colors + R"(, "inputcomponent": "z")", tints(0.6, 0.6, 0.6), placed);
        row(once, "output component x", byPlace + colors + R"(, "inputcomponent": "average", "outputcomponent": "x")", tints(0.3, 1, 1), placed);
        row(once, "output component y", byPlace + colors + R"(, "inputcomponent": "average", "outputcomponent": "y")", tints(1, 0.3, 1), placed);
        row(once, "output component z", byPlace + colors + R"(, "inputcomponent": "average", "outputcomponent": "z")", tints(1, 1, 0.3), placed);
    }
    row(false, "it comes in over the first half of the life", byRuntime + assigns + R"(, "outputrangemax": 0, "blendinend": 0.5)", size(20));
    checkMany(rows == 131, "131 rows of linked values are compared", rows);

    // Noises: no number of them is the documentation's, so what is asked is that they are noises.
    for (const bool once : {false, true}) {
        const std::string name = once ? "remapinitialvalue: " : "remapvalue: ";
        const auto sizes = [&](const std::string& wave, double runtime) {
            const std::string body = byRuntime + assigns + std::format(R"(, "transformfunction": {}, "outputrangemin": 100, "outputrangemax": 200)", wave);
            Timed run(Linked{.initializers = once ? remap(true, body) : "", .operators = once ? "" : remap(false, body), .emitter = R"("rate": 0, "instantaneous": 500)"}, runtime);
            run.to(0);
            std::vector<double> out;
            for (std::size_t i = 0; i < run.motion.alive(); ++i) out.push_back(run.given(i).size);
            return out;
        };
        const auto apart = [](const std::vector<double>& a, const std::vector<double>& b) {
            double most = a.size() == b.size() ? 0 : 1e9;
            for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) most = std::max(most, std::abs(a[i] - b[i]));
            return most;
        };
        const auto simplex = sizes(R"("simplexnoise")", 5), next = sizes(R"("simplexnoise")", 5.01), on = sizes(R"("simplexnoise")", 9);
        const auto [low, high] = std::ranges::minmax(simplex);
        told(simplex.size() == 500 && low >= 100 && high <= 200 && high - low > 50, name + "simplexnoise is each particle's own, within its range", low, high);
        told(apart(simplex, next) < 2 && apart(simplex, on) > 20, name + "simplexnoise goes smoothly with its input", apart(simplex, next), apart(simplex, on));
        const auto layered = sizes(R"("fbmnoise")", 5), one = sizes(R"("fbmnoise", "transformoctaves": 1)", 5), eight = sizes(R"("fbmnoise", "transformoctaves": 8)", 5);
        told(apart(layered, one) > 5 && apart(layered, eight) > 1, name + "fbmnoise is not the same with other octaves", apart(layered, one), apart(layered, eight));
    }
}

// GOAL (P4.603): linked values are the same at 30 and at 144 frames a second, after a late start and after a gap. One that goes by the scene's running time is as that was at that moment, 0 before the scene
//       started, also in what particles set off meanwhile; one that goes by the time of day goes on past midnight.
// WHY-THIS-SHAPE: the runs are compared particle by particle, and what a particle was given at its birth is worked out from its age, so all of them wrong alike fails too. What is
//       multiplied over and over through a sine or a triangle is past the limits P4-45A states, and is not here.
// CONTROL: remapped() taking the scene's present time for the particle's (m_late) -> "FAIL: runtime at 30 frames ..."; letting it go below 0 (m_before) -> "FAIL: runtime ... before the scene started"; the present day
//       (m_day) -> "FAIL: the time of day ..."; past midnight without going back to 0 (m_midnight) -> "... at a late start, after 7 s ..."; the clock for the particle's moment (m_frame, m_start) -> "FAIL: place by the system's time: ..."; particle_steps.cpp step() putting
//       half as much of an addition (m_often) -> "FAIL: added over and over at 30 frames ..."; particle_copies.cpp advance() not going back with the scene (m_copies, m_copies_late, m_copies_day) -> "FAIL: set off, after a gap: ..." and "...
//       late start"; go() telling copies no scene (m_none) -> "FAIL: set off, at 30 ...".
void linkedAnyRate()
{
    const std::string noise = R"(, "transformfunction": "fbmnoise", "transforminputscale": 3)", set = R"(, "operation": "assign")";
    const std::pair<const char*, std::string> kinds[] = {
        {"size by the life, a sine", remap(false, R"(, "transformfunction": "sine", "transforminputscale": 3, "outputrangemin": 0.5)")},
        {"opacity by the running time, noise", remap(false, R"(, "input": "runtime", "output": "opacity")" + noise)},
        {"colour by the place", remap(false, R"(, "input": "position", "inputrangemin": -50, "inputrangemax": 50, "output": "color")")},
        {"speed by the life", remap(false, R"(, "output": "speed", "outputrangemin": 100, "outputrangemax": 20)" + set)},
        {"place by the system's time", remap(false, R"(, "input": "particlesystemtime", "inputrangemax": 10, "output": "position", "outputcomponent": "y", "outputrangemax": 300)" + set)},
        {"velocity by the running time, added", remap(false, R"(, "input": "runtime", "inputrangemax": 10, "output": "velocity", "operation": "add", "outputrangemin": "-1 0 0", "outputrangemax": "1 2 0")")},
        {"distance by the life", remap(false, R"(, "output": "distancetocontrolpoint", "outputrangemin": 20, "outputrangemax": 200)" + set)},
        {"rotation by the life", remap(false, R"(, "output": "rotation", "outputcomponent": "z", "outputrangemax": 6)" + set)},
        {"life by the running time", remap(true, R"(, "input": "runtime", "inputrangemax": 9, "output": "lifetime", "outputrangemin": 0.6, "outputrangemax": 1.9)" + set)}};
    const double end = 9.0123;
    for (const auto& [name, text] : kinds) {
        const bool once = text.find("remapinitialvalue") != std::string::npos;
        const std::string file = Linked{.initializers = R"(, {"name": "velocityrandom", "min": "-60 -60 0", "max": "60 60 0"})" + (once ? text : std::string()), .operators = once ? std::string() : text,
                                        .life = 1.9, .emitter = R"("rate": 37.317, "distancemax": 30)"};
        Timed slow(file), fast(file), late(file), gap(file);
        slow.play(0, end, 30);
        fast.play(0, end, 144);
        late.to(end);
        gap.play(0, 3, 30);
        gap.to(end);
        const auto all = slow.looks();
        checkMany(all.size() >= 50, std::string(name) + ": at least 50 particles are compared", all.size());
        checkSame(all, fast.looks(), std::string(name) + ": 30 and 144 frames a second show the same particles");
        checkSame(all, late.looks(), std::string(name) + ": a late start shows the same particles");
        checkSame(all, gap.looks(), std::string(name) + ": a gap leaves the same particles");
    }
    for (const double rate : {30.0, 144.0}) {
        // One unit further 60 times a second, and a fiftieth slower.
        Timed run(Linked{.operators = remap(false, R"(, "input": "runtime", "output": "position", "outputcomponent": "y", "operation": "add", "outputrangemin": 1)") +
                                      remap(false, R"(, "input": "runtime", "output": "velocity", "outputrangemin": "0.98 1 1")"),
                         .emitter = R"("rate": 0, "instantaneous": 1)"});
        run.play(0, 1, rate);
        const double high = run.motion.alive() == 1 ? run.given().position[1] : -1e9;
        told(near(high, 60, 0.05), std::format("added over and over at {} frames a second it is as much as at 60", rate), high);
    }

    // Its system had run for 3 s as the scene started. Size and opacity as it was born: 10 a second, and a hundredth, both past 1.
    const std::string born = Linked{.initializers = remap(true, R"(, "input": "runtime", "inputrangemax": 100, "outputrangemin": 10, "outputrangemax": 1010, "flags": 0)" + set) +
                                                    remap(true, R"(, "input": "timeofday", "inputrangemin": 0, "inputrangemax": 1, "output": "opacity", "outputrangemax": 86400)" + set),
                                    .life = 4, .emitter = R"("rate": 13.317)", .rest = R"(, "starttime": 3)"};
    // Midnight comes 5 s after the start.
    const double before = 1 - 5 / 86400.0;
    for (const auto& [how, until] : {std::pair{"30 frames a second", 2.0}, {"30 frames a second", 7.0}, {"144 frames a second", 7.0}, {"a late start", 2.0}, {"a late start", 7.0}, {"a gap", 7.0}}) {
        Timed run(born, {}, before);
        const std::string way = how;
        if (way.starts_with("30")) run.play(0, until, 30);
        else if (way.starts_with("144")) run.play(0, until, 144);
        else if (way == "a gap") run.play(0, 1, 30);
        run.to(until);
        std::size_t early = 0, others = 0;
        double worst = 0, worstEarly = 0, worstDay = 0;
        for (std::size_t i = 0; i < run.motion.alive(); ++i) {
            const double when = until - run.motion.age(i), day = std::fmod(86400 - 5 + when, 86400.0);
            const ParticleGiven given = run.given(i);
            (when < 0 ? early : others) += 1;
            double& off = when < 0 ? worstEarly : worst;
            off = std::max(off, std::abs(given.size - (10 + 10 * std::max(when, 0.0))));
            worstDay = std::max(worstDay, std::abs(given.alpha - day));
        }
        told(others >= 20 && worst < 0.001, std::format("runtime at {}, after {} s: as it was at each one's birth", how, until), worst, double(others));
        if (until < 4) told(early >= 20 && worstEarly < 0.001, std::format("runtime at {}: 0 for those born before the scene started", how), worstEarly, double(early));
        // A float of 86,400 is within 0.004.
        told(worstDay < 0.01, std::format("the time of day at {}, after {} s: as it was at each one's birth, past midnight too", how, until), worstDay);
    }

    // Set off four a second, each as wide as the time it was, and as opaque as the day.
    const std::string child = Made{atOnceOnly(1), 3, remap(true, R"(, "input": "runtime", "inputrangemax": 100, "outputrangemax": 1000)" + set) +
                                                         remap(true, R"(, "input": "timeofday", "inputrangemin": 0.25, "inputrangemax": 0.2511574074074074, "output": "opacity")" + set)};
    // A second child follows its particle and leaves its own in the scene, for which time without frames is gone through in slices.
    const std::string trails = Made{gives(R"("rate": 4)"), 3, remap(true, R"(, "input": "runtime", "inputrangemax": 100, "outputrangemax": 1000)" + set), "", "", 1};
    std::vector<double> watched;
    for (const char* how : {"at 30 frames a second", "at 144 frames a second", "after a late start", "after a gap"}) {
        Family family({{"top", Made{gives(R"("rate": 4)"), 1, "", kMoves, childOf("a", "eventspawn") + ", " + childOf("b", "eventfollow")}}, {"a", child}, {"b", trails}});
        const std::string way = how;
        const double until = 11.1;
        if (way.starts_with("at")) family.play(0, until, way.starts_with("at 30") ? 30 : 144);
        else if (way == "after a gap") family.play(0, 2, 30);
        family.to(until);
        std::vector<double> wide, opaque;
        for (const ParticleLook& look : family.looks("a")) {
            wide.push_back(look.width);
            opaque.push_back(look.color[3] * 100);
        }
        std::ranges::sort(opaque);
        std::vector<double> times;
        for (double when = 8.25; when < until; when += 0.25) times.push_back(when);
        std::vector<double> half = times;
        for (double& each : half) each *= 5;
        checkAt(wide, half, 0.01, std::string("set off, ") + how + ": each goes by the running time it began at");
        checkAt(opaque, times, 0.01, std::string("set off, ") + how + ": each goes by the time of day it began at");
        std::vector<double> left;
        for (const ParticleLook& look : family.looks("b")) left.push_back(look.width);
        std::ranges::sort(left);
        if (watched.empty()) watched = left;
        checkMany(left.size() >= 20, std::string("left behind, ") + how + ": at least 20 are compared", left.size());
        // Given off at a frame or at a slice of 1/25 s, so up to that much apart, at 5 a second.
        checkAt(left, watched, 0.21, std::string("left behind, ") + how + ": each goes by the running time it began at");
    }
}

// GOAL (P4.604): a linked lifetime is as long as its file says, for one remap or several in a row, its output limited, a wave that goes below 0, an input past its range, and a control point that is not
//       there; and longestLife() is no less. What particles with such lives set off, bursts of them, is there as before after a time without frames.
// WHY-THIS-SHAPE: longestLife() cuts every life, so to compare lives with it alone always passes: a bound too low shows as a life too short. 400 chains of made-up remaps are held against
//       a second calculation, here, from what the documentation says; those worked out by hand are the ones reviews found wrong.
// CONTROL: firstBounds() (particle_reader.cpp) not going below 0 for a sine (v_sine) -> "FAIL: life: a sine below 0"; longestLife() counting a chain by its first alone (v_chain) -> "FAIL: life: two in a row"; limiting to a half (v_limit) ->
//       "FAIL: life: an output limited to 0 and 1"; taking no wave to reach its ends (v_many) -> "FAIL: life: 400 made-up chains ..."; taking a remap by a point for one that runs (v_point) -> "FAIL: life: a point that is not there"; its remapped() keeping no input in its range where the flag is off (v_clamp) ->
//       "FAIL: life: an input past its range"; longestLife() half as long (v_longest) -> "FAIL: bursts of linked lives ...".
// COVERAGE-ASSERT: at least 200 of the chains have a life to compare.
void linkedLives()
{
    // Of the first, as it is told of; 0 for one that is never there. Its opacity `alpha`, 40 wide, after 7 s of the scene.
    const auto lifeOf = [](const std::string& text, bool pointer = false) {
        ParticleMotion motion = running(text);
        ParticleTelling telling;
        telling.births = true;
        motion.tell(telling);
        ParticleSpace space;
        space.scene.runtime = 7;
        const ParticlePoints points = particlePoints(read(text), {}, space, pointer ? std::optional(ParticleVec{30, 0, 0}) : std::nullopt, nullptr, {});
        space.points = &points;
        std::size_t left = kMaxSceneLooks;
        motion.advance(0, {}, space, kAll, left);
        const double life = motion.told().empty() ? 0 : motion.told().front().ends - motion.told().front().at;
        if (read(text).longestLife() < life - 1e-4 * (1 + life)) check(false, "life: none is longer than longestLife()");
        return life;
    };
    const auto file = [](double life, double alpha, const std::string& remaps, const std::string& rest = "") {
        return std::string(Linked{.initializers = std::format(R"(, {{"name": "alpharandom", "min": {}, "max": {}}})", alpha, alpha) + remaps, .life = life, .rest = rest});
    };
    const auto living = [](const std::string& rest) { return remap(true, R"(, "output": "lifetime")" + rest); };
    const std::string set = R"(, "operation": "assign")", byAlpha = R"(, "input": "opacity")";
    const std::string far = living(R"(, "input": "distancetocontrolpoint", "inputcontrolpoint0": 1, "inputrangemax": 60, "outputrangemin": 1, "outputrangemax": 3)" + set);
    const std::string away = R"(, "controlpoint": [{"id": 1, "flags": 1}])";
    const auto is = [](double life, double want, const char* what) { told(near(life, want, 1e-4), std::string("life: ") + what, life, want); };
    is(lifeOf(file(4, 1, living(byAlpha + R"(, "outputrangemax": 8, "flags": 3)"))), 4, "an output limited to 0 and 1");
    is(lifeOf(file(4, 0.75, living(byAlpha + set + R"(, "transformfunction": "sine", "transforminputscale": 2, "outputrangemin": 3, "outputrangemax": 1)"))), 5, "a sine below 0");
    is(lifeOf(file(0.1, 1, living(byAlpha + R"(, "outputrangemin": 1, "outputrangemax": 10)") + living(byAlpha + R"(, "outputrangemin": 1, "outputrangemax": 5)"))), 5, "two in a row");
    is(lifeOf(file(4, 0, living(byAlpha + set + R"(, "inputrangemin": 0.5, "outputrangemin": 1, "outputrangemax": 2, "flags": 0)"))), 1, "an input past its range");
    is(lifeOf(file(5, 1, far, away)), 5, "a point that is not there");
    is(lifeOf(file(5, 1, far, away), true), 2, "a point that is there");

    Dice dice(20261223);
    const auto pick = [&](double least, double most) { return std::round(dice.between(least, most) * 100) / 100; };
    std::size_t compared = 0, wrong = 0;
    for (int n = 0; n < 400; ++n) {
        const double alpha = pick(0, 1), base = pick(0, 6);
        double life = base;
        std::string remaps;
        for (std::uint64_t i = 0, chain = 1 + dice.bits() % 3; i < chain; ++i) {
            const std::pair<const char*, double> inputs[] = {{"opacity", alpha}, {"size", 40}, {"runtime", 7}, {"lifetime", 0}, {"particlesystemtime", 0}};
            const char* const operations[] = {"assign", "multiply", "add", "subtract"};
            const char* const waves[] = {"none", "sine", "square", "saw", "triangle"};
            const auto [input, value] = inputs[dice.bits() % 5];
            const std::size_t by = dice.bits() % 4, wave = dice.bits() % 5;
            const double most = value > 1 ? 50 : 1, from = pick(-most, most), to = dice.bits() % 8 == 0 ? from : pick(-most, most), least = pick(-3, 6), last = pick(-3, 6), scale = pick(-2, 3);
            const bool limits = dice.bits() % 4 == 0;
            remaps += living(std::format(R"(, "input": "{}", "operation": "{}", "transformfunction": "{}", "transforminputscale": {}, "inputrangemin": {}, "inputrangemax": {}, "outputrangemin": {}, "outputrangemax": {},
                "flags": {})", input, operations[by], waves[wave], scale, from, to, least, last, (limits ? 2 : 0) + int(dice.bits() % 2)));
            const double through = from == to ? double(value >= to) : std::clamp((value - from) / (to - from), 0.0, 1.0);
            const double turns = through * scale, share = turns - std::floor(turns);
            const double at = wave == 0 ? through : wave == 1 ? std::sin(turns * std::numbers::pi) : wave == 2 ? double(share < 0.5) : wave == 3 ? share : share < 0.5 ? 2 * share : 2 - 2 * share;
            double given = least + (last - least) * at;
            if (limits) given = std::clamp(given, 0.0, 1.0);
            life = std::max(by == 0 ? given : by == 1 ? life * given : by == 2 ? life + given : life - given, 0.0);
        }
        const double got = lifeOf(file(base, alpha, remaps));
        compared += life > 0.1;
        if (near(got, life, 1e-4 * (1 + life))) continue;
        if (wrong++ == 0) std::fprintf(stderr, "  %.5f s, not %.5f: %s\n", got, life, remaps.c_str());
    }
    checkMany(compared >= 200, "at least 200 chains have a life to compare", compared);
    checkMany(wrong == 0, "life: 400 made-up chains are as long as their files say", wrong);

    // Of 2 s, linked to an opacity of 1 and written as 0.5: a burst of 50 every quarter of a second. The rate meets no frame.
    const std::string burst = Made{atOnceOnly(50), 0.5, living(byAlpha + set + R"(, "outputrangemin": 1, "outputrangemax": 2)")};
    for (const char* how : {"watched", "after a gap", "after a late start"}) {
        for (const char* type : {"eventspawn", "eventdeath"}) {
            Family family({{"top", Made{gives(R"("rate": 4)"), 0.5, "", kMoves, childOf("a", type)}}, {"a", burst}});
            const std::string way = how;
            if (way == "watched") family.play(0, 60.1, 30);
            else if (way == "after a gap") family.play(0, 2, 30);
            family.to(60.1);
            // Eight births, or deaths, in the last 2 s.
            checkMany(family.alive("a") == 400, std::format("bursts of linked lives, {}, {}: 8 of them live", type, how), family.alive("a"));
        }
    }
}

// GOAL (P4.605): as a layer's size and opacity change, the particles already there keep those they were given with, in what a remap puts in place of their own, adds or multiplies too, as they do without
//       one, and new ones have the new. The rope trail of a particle that a remap places begins there, not where it was given off.
// CONTROL: dress() taking the layer's present size and opacity (k_size, k_alpha) -> "FAIL: assign: ... keeps its size" and "FAIL: add: ... its opacity"; not taking any (k_none) -> "FAIL: assign: a new one ..."; counting it twice as a remap multiplies (k_twice) -> "FAIL: multiply: ... keeps its size"; without a remap (k_live) -> "FAIL: no remap: ... keeps its size"; particle_steps.cpp follow() not
//       keeping where it was put (k_trail) -> "FAIL: a trail of a placed particle begins where it is put".
void linkedKeeps()
{
    const std::string constant = R"(, "input": "runtime", "inputrangemax": 1000000, "outputrangemin": {0}, "outputrangemax": {0})";
    for (const auto& [operation, own, given] : {std::tuple{"", 1.0, 0.0}, {"assign", 0.0, 1.0}, {"add", 1.0, 1.0}, {"multiply", 1.5, 0.0}}) {
        const std::string by = operation;
        const auto remaps = [&](const char* output, double value) {
            return by.empty() ? "" : remap(false, std::format(R"(, "input": "runtime", "inputrangemax": 1000000, "outputrangemin": {0}, "outputrangemax": {0}, "output": "{1}", "operation": "{2}")", value, output, by));
        };
        Timed run(Linked{.initializers = R"(, {"name": "alpharandom", "min": 0.2, "max": 0.2})", .operators = remaps("size", by == "multiply" ? 1.5 : 30) + remaps("opacity", by == "multiply" ? 1.5 : 0.3),
                         .life = 100, .emitter = R"("rate": 1)"});
        ParticleFactors large, small;
        large.size = 2;
        large.alpha = 0.5;
        small.size = 0.25;
        run.play(0, 1.5, 30, large);
        run.play(1.51, 2.5, 30, small);
        const bool there = run.motion.alive() == 2;
        const std::string name = by.empty() ? "no remap: " : by + ": ";
        checkMany(there, name + "one from before the change and one from after it", run.motion.alive());
        if (!there) continue;
        const ParticleGiven before = run.given(0), after = run.given(1);
        const double size = 40 * own + 30 * given, alpha = 0.2 * own + 0.3 * given;
        told(near(before.size, 2 * size, 0.01), name + "one that is there keeps its size", before.size, 2 * size);
        told(near(before.alpha, 0.5 * alpha, 1e-4), name + "one that is there keeps its opacity", before.alpha, 0.5 * alpha);
        told(near(after.size, 0.25 * size, 0.01) && near(after.alpha, alpha, 1e-4), name + "a new one has the layer's present size and opacity", after.size, after.alpha);
    }

    const std::string trail = roped(R"({"name": "ropetrail", "length": 2, "segments": 8})", R"("rate": 10)", 3,
                                    remap(false, R"(, "output": "position", "operation": "assign", "outputrangemin": "900 0 0", "outputrangemax": "1000 0 0")"));
    const ParticleSystem system = read(trail);
    for (const double rate : {30.0, 144.0}) {
        Timed run(trail);
        run.play(0, 2, rate);
        std::size_t laid = 0;
        double least = 1e9;
        for (std::size_t i = 0; i < run.motion.alive(); ++i) {
            const auto way = wayOf(run.motion, i, system);
            laid += way.size();
            for (const ParticlePast& each : way) least = std::min(least, each.position[0]);
        }
        told(laid >= 60 && least > 899.9, std::format("a trail of a placed particle begins where it is put, at {} frames a second", rate), least, double(laid));
    }
}

// GOAL (P4.606): one remap refused for its noise, past the 8 a system may have, is listed and leaves all others working, before and after it; oscillatesize without bounds swings between 0.8 and 1.2 of the size;
//       whatever numbers a file gives its remaps, what they cost is bounded by count and all a particle is drawn with is finite.
// WHY-THIS-SHAPE: what is refused stands between two that are not and one that has no noise, as charging for it cost those after it. Noises and looks are counted, no time.
// CONTROL: particle_reader.cpp remapped() charging for what it refuses (n_charge) -> "FAIL: ... leaves the others working"; refusing none (n_none) -> "FAIL: no system has more than 8 noises ..."; bounds of 0 and 1 (n_swing) ->
//       "FAIL: oscillatesize without bounds ..."; particle_math.h bounded() passing its number on as it is (n_finite) -> "FAIL: every number drawn with linked values is finite"; particle_steps.cpp makeRoom() allowing any number
//       (n_room) -> "FAIL: a full system of remaps leaves looks for others".
// COVERAGE-ASSERT: the particles looked at are counted.
void linkedRefused()
{
    const auto constant = [](const std::string& output, double value, const std::string& wave = "") {
        return remap(false, std::format(R"(, "input": "runtime", "output": "{0}", "operation": "assign", "outputrangemin": {1}, "outputrangemax": {1}{2})", output, value, wave));
    };
    const std::string five = R"(, "transformfunction": "fbmnoise", "transformoctaves": 5)", one = R"(, "transformfunction": "simplexnoise")";
    const std::string file = Linked{.operators = constant("opacity", 0.5, five) + constant("size", 7, five) + constant("color", 0.25, one) + constant("rotation", 2)};
    const ParticleSystem system = read(file);
    check(joined(system.leftOut) == "the noise of another remapvalue;", "a remap refused for its noise is listed, and alone");
    if (joined(system.leftOut) != "the noise of another remapvalue;") std::fprintf(stderr, "  %s\n", joined(system.leftOut).c_str());
    Timed run(file);
    run.play(0, 1, 30);
    const ParticleGiven given = run.motion.alive() == 1 ? run.given() : ParticleGiven{};
    told(near(given.size, 40, 1e-3) && near(given.alpha, 0.5, 1e-5) && near(given.color[1], 0.25, 1e-5) && near(given.rotation[0], 2, 1e-5), "a remap refused for its noise leaves the others working", given.alpha,
         given.rotation[0]);

    Timed swings(Linked{.operators = R"(, {"name": "oscillatesize"})", .life = 100, .emitter = R"("rate": 0, "instantaneous": 300)"});
    double least = 1e9, most = 0;
    for (int frame = 0; frame < 150; ++frame) {
        swings.to(frame / 30.0);
        for (std::size_t i = 0; i < swings.motion.alive(); ++i) {
            const double share = swings.given(i).size / 40;
            least = std::min(least, share);
            most = std::max(most, share);
        }
    }
    told(least >= 0.7999 && least < 0.81 && most <= 1.2001 && most > 1.19, "oscillatesize without bounds swings between 0.8 and 1.2", least, most);

    std::string layers, carries;
    for (int i = 0; i < 16; ++i) {
        layers += remap(false, R"(, "transformfunction": "fbmnoise", "transformoctaves": 3)");
        carries += remap(false, i % 2 == 0 ? R"(, "output": "speed", "transformfunction": "sine")" : R"(, "output": "position", "operation": "add")");
    }
    int noises = 0;
    for (const ParticleOperator& each : read(Linked{.operators = layers}).operators) {
        if (const auto* remap = std::get_if<ParticleRemap>(&each)) noises += remap->noises();
    }
    checkMany(noises > 0 && noises <= 8, "no system has more than 8 noises in its linked values", std::size_t(noises));
    Timed full(Linked{.operators = carries, .life = 1000, .emitter = R"("rate": 0, "instantaneous": 16384, "speedmin": 10, "speedmax": 10, "distancemax": 100)", .most = 16384});
    full.to(0);
    std::size_t looked = 0;
    for (const double seconds : {0.0167, 0.05, 1.0, 1.0167, 60.0, 60.0167}) looked = std::max(looked, full.to(seconds));
    checkMany(full.motion.alive() == 16384 && looked >= 16384, "a full system of remaps is followed", full.motion.alive(), looked);
    checkMany(looked <= kMaxSceneLooks * 2 / 3, "a full system of remaps leaves looks for others", looked, kMaxSceneLooks);

    std::size_t seen = 0, runs = 0;
    std::string bad;
    const char* const outputs[] = {"size", "opacity", "color", "position", "velocity", "speed", "rotation", "angularvelocity", "distancetocontrolpoint", "lifetime"};
    const char* const inputs[] = {"runtime", "position", "velocity", "speed", "size", "distancebetweencontrolpoints"};
    const char* const waves[] = {"none", "sine", "saw", "simplexnoise"};
    for (const char* n : {"1e6", "-1e6", "1e-30", "0", R"("nan")", "[]", "1e300"}) {
        for (std::size_t out = 0; out < 10; ++out) {
            for (const char* operation : {"assign", "multiply", "add"}) {
                const std::string body = std::format(R"(, "input": "{}", "inputcontrolpoint0": 1, "output": "{}", "outputcontrolpoint": 1, "operation": "{}", "transformfunction": "{}", "transforminputscale": {}, "inputrangemin": 0,
                    "inputrangemax": {}, "outputrangemin": -1e6, "outputrangemax": {}, "flags": 0)", inputs[runs % 6], outputs[out], operation, waves[runs % 4], n, n, n);
                Timed hostile(Linked{.initializers = R"(, {"name": "velocityrandom", "min": "-1e6 -1e6 0", "max": "1e6 1e6 0"})" + remap(true, body) + remap(true, body), .operators = remap(false, body) + remap(false, body) + remap(false, body),
                                     .life = 3, .emitter = R"("rate": 20)", .most = 60});
                ++runs;
                for (const double seconds : {0.0, 0.5, 0.52, 2.0, 30.0, 80000.0}) {
                    ParticleFactors factors;
                    factors.points[1] = ParticleVec{1e6 * std::sin(seconds), -1e6, 0};
                    factors.size = factors.alpha = factors.speed = 1e4;
                    hostile.to(seconds, factors);
                    for (const ParticleLook& look : hostile.looks()) {
                        ++seen;
                        bool finite = std::isfinite(look.width);
                        for (const auto& three : {look.position, look.rotation, look.velocity}) finite = finite && std::ranges::all_of(three, [](float v) { return std::isfinite(v); });
                        finite = finite && std::ranges::all_of(look.color, [](float v) { return std::isfinite(v); });
                        if (bad.empty() && !finite) bad = std::format("at {} s with {}", seconds, body);
                    }
                }
            }
        }
    }
    checkMany(seen >= 10000 && runs == 210, "the particles of 210 crafted systems are looked at", seen, runs);
    check(bad.empty(), "every number drawn with linked values is finite");
    if (!bad.empty()) std::fprintf(stderr, "  first %s\n", bad.c_str());
}

} // namespace

int main()
{
    wallpaperx::testing::g_testName = "we_particles_test";
    using Phase = std::pair<const char*, void (*)()>;
    for (const auto& [name, run] : {Phase{"anyFrameRate", anyFrameRate}, Phase{"held", held}, Phase{"atOnce", atOnce}, Phase{"modules", modules},
                                    Phase{"overrides", overrides}, Phase{"limits", limits}, Phase{"bounded", bounded}, Phase{"finite", finite},
                                    Phase{"unknownParts", unknownParts}, Phase{"children", children}, Phase{"scriptRun", scriptRun},
                                    Phase{"forcesAnyRate", forcesAnyRate}, Phase{"forces", forces}, Phase{"keepsDistance", keepsDistance}, Phase{"pointer", pointer},
                                    Phase{"burstsAgain", burstsAgain}, Phase{"burstOwn", burstOwn}, Phase{"sound", sound}, Phase{"settles", settles},
                                    Phase{"boundedForces", boundedForces}, Phase{"finiteForces", finiteForces}, Phase{"points", points},
                                    Phase{"ropeWay", ropeWay}, Phase{"ropePicture", ropePicture}, Phase{"ropeFades", ropeFades}, Phase{"sceneGravity", sceneGravity},
                                    Phase{"ropeHostile", ropeHostile}, Phase{"setOffTimes", setOffTimes}, Phase{"followers", followers},
                                    Phase{"childSettings", childSettings}, Phase{"inherits", inherits}, Phase{"grandchildren", grandchildren},
                                    Phase{"besideScripts", besideScripts}, Phase{"restarts", restarts}, Phase{"pointsOfParents", pointsOfParents},
                                    Phase{"directions", directions}, Phase{"hostileCopies", hostileCopies},
                                    Phase{"wallsStop", wallsStop}, Phase{"rectangles", rectangles}, Phase{"pastItsEdge", pastItsEdge}, Phase{"nearestFirst", nearestFirst},
                                    Phase{"wallsFollow", wallsFollow}, Phase{"wallsAnyRate", wallsAnyRate}, Phase{"flock", flock}, Phase{"flockAgain", flockAgain},
                                    Phase{"velocityTurns", velocityTurns}, Phase{"hostileWalls", hostileWalls}, Phase{"finiteWalls", finiteWalls},
                                    Phase{"colors", colors}, Phase{"linkedValues", linkedValues}, Phase{"linkedAnyRate", linkedAnyRate},
                                    Phase{"linkedLives", linkedLives}, Phase{"linkedKeeps", linkedKeeps}, Phase{"linkedRefused", linkedRefused}}) {
        if (!phaseSelected(name)) continue;
        try {
            guardedPhase(name, run);
        } catch (const FixtureFault&) {
        }
    }
    const bool failed = wallpaperx::testing::reportCheckFailures();
    if (wallpaperx::testing::reportHarnessFaults("in we_particles_test's own fixtures, not in the code under test")) return 1;
    if (failed) return 1;
    return wallpaperx::testing::reportNotVerifiedOrPassed();
}
