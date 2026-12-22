// SPDX-License-Identifier: GPL-3.0-or-later

// Wallpaper Engine particle systems, read from made-up files (particle_reader.h) and run (particle_motion.h) on the processor
// alone, as the renderer steps them. No device, no scene file; the scene's side is in we_scene_test.cpp.
//
// Every control named here ran through control_batch.sh on 2026-12-21 (T70a) with --phase the phase it stands over, went red
// on the line quoted, and was restored green. Unless said, the file broken is backend/daemon/we_compat/particle_motion.cpp.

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
#include <numbers>
#include <string>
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

// GOAL (P4.525): a rate of 0 holds every particle where it is, and 1 again goes on from there; and a layer whose rate is raised
//       while it is hidden is found, once shown, where one shown all along is: the time before the change is lived at the old rate.
// WHY-THIS-SHAPE: the hidden system is stepped as the renderer does, passed over while canWait(); stepped every frame like the
//       shown one it could not leap. The reference is a system at rate 1 at the time the rates add up to, so both wrong alike fails.
// CONTROL: clockAt() leaving the rate out (rate_ignored) -> "FAIL: a rate of 0 holds the particles"; advance() taking the time
//       up to now at the new rate (new_rate_back) -> "FAIL: a rate raised while hidden is found as when shown"; canWait() not
//       asking whether the values changed (wait_blind) -> the same line.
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
        ParticleMotion shown = running(text), hidden = running(text), plain = running(text);
        std::size_t waited = 0;
        for (int frame = 0; frame <= 360; ++frame) {
            const double seconds = frame / 30.0;
            ParticleFactors factors;
            factors.rate = seconds < 2 ? 1 : seconds < 10 ? first : then;
            to(shown, seconds, factors);
            const bool seen = seconds < 3 || frame == 360;
            if (!seen && hidden.canWait(seconds, factors, kAll)) ++waited;
            else to(hidden, seconds, factors);
        }
        check(waited > 200, "the hidden system waits, as the renderer lets it");
        to(plain, 2 + 8 * first + 2 * then);
        checkSame(looks(shown), looks(hidden), "a rate raised while hidden is found as when shown");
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
//       look() without the fade in (no_fade_in) or out (no_fade_out) -> "FAIL: alphafade fades in and out"; without the change of size,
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
    check(near(at(pulsing, 0.5).width, 20, 0.01) && near(at(pulsing, 1.5).width, 10, 0.01), "oscillatesize swings");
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
//       without the count (f_count) -> "FAIL: a layer's count reaches ...". look() multiplying alpha by the layer's present one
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
// CONTROL: particle_motion.h places() without the file's maxcount (no_maxcount) -> "FAIL: a system holds no more than its maxcount";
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
//       die nearly at once: ones that live hold the places, and the work is short without any limit.
// CONTROL: emit() not counting what it looks at (no_looks) -> "FAIL: a file with a day's rest ends its frames" and "FAIL: 4096
//       emitters at the most they may ask for end their frames", each by the alarm. The resting system using up all the looks of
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
              for (int frame = 0; frame <= 10; ++frame) scene.frame(100 + frame / 30.0, most);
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
//       rope or a trail draws is hidden, saying so; a 17th operator is left out and said.
// WHY-THIS-SHAPE: the whole list is asserted, so an entry too many, said twice or missing all fail.
// CONTROL: backend/daemon/we_compat/particle_reader.cpp: an unknown operator hiding its system (r_hides) -> "FAIL: a system with
//       parts not known is drawn"; leaveOut() not asking whether it is there already (r_twice), eachUnread() not asking off()
//       (r_off) and not passing over "id" and "name" (r_editor) -> "FAIL: what is not known is listed once ..."; settle() not hiding for
//       the renderer (r_rope) -> "FAIL: a rope is hidden and said"; the steps limit left at 64 (r_steps) -> "FAIL: a 17th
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

    for (const auto& [name, what] : {std::pair{"rope", "a rope is hidden and said"}, std::pair{"spritetrail", "a trail is hidden and said"}}) {
        const ParticleSystem drawnBy = read(std::format(R"({{"material": "m", "maxcount": 9, "emitter": [{{"name": "sphererandom"}}], "renderer": [{{"name": "{}"}}]}})", name));
        check(!drawnBy.shown() && drawnBy.hidden == std::format("its {} renderer", name), what);
    }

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

} // namespace

int main()
{
    wallpaperx::testing::g_testName = "we_particles_test";
    using Phase = std::pair<const char*, void (*)()>;
    for (const auto& [name, run] : {Phase{"anyFrameRate", anyFrameRate}, Phase{"held", held}, Phase{"atOnce", atOnce}, Phase{"modules", modules},
                                    Phase{"overrides", overrides}, Phase{"limits", limits}, Phase{"bounded", bounded}, Phase{"finite", finite},
                                    Phase{"unknownParts", unknownParts}, Phase{"children", children}, Phase{"scriptRun", scriptRun}}) {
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
