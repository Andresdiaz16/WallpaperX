// SPDX-License-Identifier: GPL-3.0-or-later

// Wallpaper Engine particle systems, read from made-up files (particle_reader.h) and run (particle_motion.h) on the processor
// alone, as the renderer steps them. No device, no scene file; the scene's side is in we_scene_test.cpp.
//
// Every control named here ran through control_batch.sh on 2026-12-21 (T70a) with --phase the phase it stands over, went red
// on the line quoted, and was restored green; T71a ran again on 2026-12-22 those on code the forces rounds touched,
// and T73a on 2026-12-23 those on code that the systems set off by particles touched. Unless said, the file broken is backend/daemon/we_compat/particle_motion.cpp.

#include "daemon/we_compat/particle_copies.h"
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
//       of each; tellDeath() telling of the frame before (e_when) -> "FAIL: at death at 30 frames a second: a child takes the size of its parent's particle"; lookOf() not following the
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
                                    Phase{"directions", directions}, Phase{"hostileCopies", hostileCopies}}) {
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
