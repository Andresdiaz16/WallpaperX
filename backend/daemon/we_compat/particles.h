// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A Wallpaper Engine particle system (particles/*.json) as a description to run (particle_motion.h) and draw from: what
// emits its particles, what each is given as it is emitted, what moves and changes it, and what it is drawn as. The files
// are untrusted: every list is bounded and every number clamped, and what this does not know costs the system that part
// alone, listed in `leftOut` or, where the system cannot look right without it, `hidden`.

#include "puppet.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace wallpaperx::we {

// Of one kind in one system: control points, emitters, renderers or children.
inline constexpr std::size_t kMaxParticleModules = 64;
// Initializers, and operators, of one system: each is run for every particle, so these bound what one takes.
inline constexpr std::size_t kMaxParticleSteps = 16;
// Of all the remapped noises of one system's operators, which are worked out for each particle every frame.
inline constexpr int kMaxRemappedNoises = 8;
// Alive at once in one system, whatever its file's maxcount: a draw of quads under 16-bit indices holds no more.
inline constexpr std::uint32_t kMaxLiveParticles = 16384;
// Alive at once in all of a scene's systems, shown or not, which share them (ParticleMotion::count()).
inline constexpr std::uint32_t kMaxSceneParticles = 4 * kMaxLiveParticles;
// Looked at in a frame by all of those drawn to give particles off: each one due, whether it comes to live or not, and the stretches
// of periodic emitters, several to one. A scene seen late looks at as many as live, and at more where they wait for one another's places:
// near kMaxSceneParticles, its last systems may start thin for about a second. Those that are only run have looks of their own, so that they
// take none from what is seen.
inline constexpr std::size_t kMaxSceneLooks = 2 * kMaxSceneParticles;
inline constexpr std::size_t kMaxUnseenLooks = kMaxSceneParticles;
// Of a rope trail, how many places of a particle's way are kept, and pieces between two particles or places a rope is divided into, at
// most. A rope takes a quad a piece: a system as many as kMaxLiveParticles and a scene as many as kMaxSceneParticles, ropes and sprites
// together. How many particles may live is cut to fit, by what each takes undivided (ParticleSystem::quadsEach()); the dividing takes
// what is left.
inline constexpr std::uint32_t kMaxTrailPlaces = 128;
inline constexpr std::uint32_t kMaxRopePieces = 101;
// Copies of the frame drawn so far that all of them may take in one frame, shown or not, for the sprites that show it bent: one for each
// system that does, in the files there are. One with which it would be more is not drawn.
inline constexpr std::size_t kMaxSceneFrameCopies = 32;
// Of what one system, or one layer, leaves out, for a file made to write a great many keys.
inline constexpr std::size_t kMostLeftOut = 16;
// Copies at once of a child that its parent's particles set off, and of all of a scene's such children, which share them as they do
// particles. One past them is not set off, as one past its file's own number is not.
inline constexpr std::size_t kMaxCopies = 1024;
inline constexpr std::size_t kMaxSceneCopies = 4 * kMaxCopies;
// Systems of one layer, children included, and how deep children may nest.
inline constexpr std::size_t kMaxLayerSystems = 64;
inline constexpr std::size_t kMaxParticleDepth = 8;

// Those a system has, numbered from 0.
inline constexpr std::size_t kControlPoints = 8;
// The shortest stretch and rest of a periodic emitter together, in seconds.
inline constexpr double kShortestPeriod = 0.05;
// ParticleEmitter::singly's frames a second.
inline constexpr double kMostSingly = 60;

using ParticleVec = std::array<double, 3>;

// What particles take from other layers of the scene that theirs is connected to: a path layer's line, the picture of an image or a text layer, the
// bones of a puppet (ParticleObject::connected).
enum class ParticleLoan { Path, Picture, Bones };
inline constexpr std::size_t kParticleLoans = 3;

// What a particle has where its system gives it none, in seconds and units (INFERRED).
inline constexpr double kDefaultParticleLife = 1;
inline constexpr double kDefaultParticleSize = 20;
inline constexpr double kDaySeconds = 86400;
// The longest one lives, whatever its file says.
inline constexpr double kLongestParticleLife = kDaySeconds;

// What a layer may override of its systems (ParticleObject::overrides), and the names its file gives them, in that order; Point
// and PointAngle are those of control point 0, the others' following it. From Color on each is three numbers, and passed over otherwise.
enum class ParticleOverride { Alpha, Size, Lifetime, Speed, Count, Rate, Brightness, Color, Color255, Point, PointAngle = Point + kControlPoints };
inline constexpr std::array<std::string_view, 25> kParticleOverrides{
    "alpha", "size", "lifetime", "speed", "count", "rate", "brightness", "colorn", "color",
    "controlpoint0", "controlpoint1", "controlpoint2", "controlpoint3", "controlpoint4", "controlpoint5", "controlpoint6", "controlpoint7",
    "controlpointangle0", "controlpointangle1", "controlpointangle2", "controlpointangle3", "controlpointangle4", "controlpointangle5",
    "controlpointangle6", "controlpointangle7"};
static_assert(kParticleOverrides.size() == std::size_t(ParticleOverride::PointAngle) + kControlPoints);

// How a part follows the sound: the mean of bands `from` to `to` of 16, taken from 0 to 1 between two bounds and to a power, as the
// install's shaders do it.
struct ParticleHearing {
    // As their switch numbers them.
    enum class Side { Left = 1, Right = 2, Both = 3 };
    Side side = Side::Both;
    std::array<double, 2> bounds{0.8, 1};
    double exponent = 1;
    std::size_t from = 0;
    std::size_t to = 1;
};

// How a system's control point is placed. Offsets and angles are in the system's space, but for one in the scene.
struct ParticlePointRule {
    // With the system, which the layer may move; at the pointer; in the scene, whatever the system's place; or where its parent's
    // point `parent` is, the same numbers taken as they are for ParentRaw.
    enum class Of { System, Pointer, Scene, Parent, ParentRaw };
    Of of = Of::System;
    std::size_t parent = 0;
    ParticleVec angles{};

    bool ofParent() const { return of == Of::Parent || of == Of::ParentRaw; }
    bool operator==(const ParticlePointRule&) const = default;
};

struct ParticleEmitter {
    enum class Shape { Sphere, Box, Path, Picture };
    // Its particles start somewhere between two distances from its origin: in a ball, evenly, pressed flat along the axes it does not
    // spread along; or on each axis by itself. Or on the connected path, or where there is something of the connected picture: `along` and `within` say
    // how then, and of the others only what they give off, when and how fast counts.
    Shape shape = Shape::Sphere;
    // Particles a second.
    double rate = 10;
    // Emitted at once as the system starts, and by a periodic one as each of its periods begins.
    std::uint32_t instantaneous = 0;
    // From the control point it starts from; one of a number there is not stands on the system's own place.
    ParticleVec origin{};
    std::optional<std::size_t> controlPoint;
    // Scales the place axis by axis. A particle starts straight away from the origin, towards where that puts it, at its speed times the largest of
    // these whichever way that is: seen in the clips of the stock spark and fireworks; that the largest counts is INFERRED.
    ParticleVec directions{1, 1, 0};
    // A sphere's are the first of each.
    ParticleVec distanceMin{};
    ParticleVec distanceMax{256, 256, 256};
    // Per axis: only the positive side of it, only the negative, or 0 for both.
    std::array<int, 3> sign{};
    // On a path from `start` to `end`, in shares of its length.
    struct Along {
        bool sequential = false;
        // Particles till one is at the end, both ends among them; and whether they then go back the way they came.
        double count = 32;
        bool backAndForth = false;
        double start = 0;
        double end = 1;
        // By chance: as ParticleInitializer's.
        double exponent = 1;
        // Which way they leave it: on, to the left of that, and out of its plane.
        ParticleVec directions{1, 0, 0};
    };
    Along along;
    struct Within {
        // Its colours multiply what the system gives.
        bool takesColor = true;
        // It is looked at again as it changes, about once a second.
        bool updates = false;
        // Of the speed the place it starts at moves with, between two shares; nothing for none.
        std::optional<std::array<double, 2>> carried;
        ParticleVec offMin{};
        ParticleVec offMax{};
    };
    Within within;
    // Units a second, away from the origin.
    double speedMin = 0;
    double speedMax = 0;
    // Seconds after which it stops; 0 for never.
    double duration = 0;
    // It emits for a while and rests for a while, over and over, each time for as long as it falls between these, no minimum
    // above its maximum.
    struct Periodic {
        double delayMin = 0;
        double delayMax = 0;
        double durationMin = 0;
        double durationMax = 0;
    };
    std::optional<Periodic> periodic;
    // Its rate follows it; what it gives off at once does not.
    std::optional<ParticleHearing> hears;
    // One a frame at most, for which a frame is a 60th of a second (INFERRED), so that the frame rate does not show.
    bool singly = false;

    // What it takes from another layer.
    std::optional<ParticleLoan> borrows() const
    {
        if (shape == Shape::Path) return ParticleLoan::Path;
        return shape == Shape::Picture ? std::optional(ParticleLoan::Picture) : std::nullopt;
    }
    // It gives something off at once again as each of its periods begins.
    bool burstsAgain() const { return periodic && instantaneous > 0; }
    // The most it can have alive of particles that live so long, its rate `count` times what the file says; without what it gives off
    // at once, unless it does that again.
    double mostAlive(double life, double count) const;
};

// Ways of placing a particle or sending it off that follow more than chance; points are the system's control points.
// A direction that turns as a smooth noise of time goes, so that those of one moment go the same way, as gusts of wind do.
struct ParticleGust {
    // Of half a turn either way, the share it may turn from `forward` about `normal`.
    double scale = 1;
    double timeScale = 1;
    double offset = 0;
    double speedMin = 100;
    double speedMax = 250;
    // Each particle's own, a head start in seconds; following the sound, the range between them does.
    double phaseMin = 0;
    double phaseMax = 0.1;
    ParticleVec forward{0, 1, 0};
    ParticleVec normal{0, 0, 1};
    std::optional<ParticleHearing> hears;
};
// A share of the speed the point moves at.
struct ParticleCarry {
    std::size_t point = 0;
    double min = 0.1;
    double max = 0.2;
};
// One after another round the point, as far from it as they were: about z clockwise from the top.
struct ParticleRing {
    std::size_t point = 0;
    double count = 32;
    // Shares of the turn.
    std::array<double, 2> bounds{0, 1};
    ParticleVec axis{0, 0, 1};
    // Along the circle the way they are placed, outward, along the axis.
    ParticleVec speedMin{};
    ParticleVec speedMax{};
    bool backAndForth = false;
};
// One after another on the way from one point to the other, as far off it as they were from the point they started at.
struct ParticleLine {
    std::size_t from = 0;
    std::size_t to = 1;
    double count = 32;
    std::array<double, 2> bounds{0, 1};
    bool backAndForth = false;
    // Towards either end: nearer to the line, slower, and smaller by up to `shrink`.
    bool narrows = false;
    bool calms = false;
    double shrink = 0;
    // How far its middle bulges, in its length, and which way.
    double arc = 0;
    ParticleVec bulge{0, 1, 0};
    // From its start each time a periodic emitter starts again.
    bool restarts = false;
};
// Moved off by a noise of place and time.
struct ParticleStray {
    ParticleVec directions{1, 1, 0};
    // As ParticleEmitter::sign.
    std::array<int, 3> sign{};
    double distance = 100;
    int octaves = 3;
    double scale = 0.01;
    double timeScale = 1;
};
using ParticlePlacing = std::variant<std::monostate, ParticleGust, ParticleCarry, ParticleRing, ParticleLine, ParticleStray>;

// When in a particle's life an operator works, and how the layer reaches it: from nothing at `inStart` to all of it at `inEnd`, and
// back to nothing between the other two, in shares of the life.
struct ParticleTerm {
    double inStart = 0;
    double inEnd = 0;
    double outStart = 1;
    double outEnd = 1;
    // The layer's speed does not reach it.
    bool ownSpeed = false;

    bool always() const { return inStart <= 0 && inEnd <= 0 && outStart >= 1; }
    double at(double part) const
    {
        const double in = part >= inEnd ? 1 : part <= inStart ? 0 : (part - inStart) / (inEnd - inStart);
        const double out = part <= outStart ? 1 : part >= outEnd ? 0 : (outEnd - part) / (outEnd - outStart);
        return std::min(in, out);
    }
};

// Takes a value of the particle that set its system off, as that one is seen: once as a particle is emitted, or for as long as that
// one lives, and then as it was last. Nothing in a system no particle set off.
struct ParticleInherit {
    static constexpr bool kForce = false;
    enum class What { Color, Opacity, Size, Velocity, Rotation, AngularVelocity };
    enum class By { Set, Multiply, Add };
    What what = What::Color;
    By by = By::Set;
    ParticleTerm term;

    // What a particle's own value becomes.
    double of(double own, double given) const { return by == By::Set ? given : by == By::Multiply ? own * given : own + given; }
};

// A value of a particle or of what is round it, led from one range to another through a wave or a noise, and put to a value of the particle: once as
// it is emitted, or for as long as it lives.
struct ParticleRemap {
    // Life: how much of its life is over. Day: of the day. SystemTime: seconds since its system began; Runtime: since the scene did. Between: how far apart
    // the two points are.
    enum class Input { Life, Day, Runtime, SystemTime, Speed, Size, Opacity, Color, Position, Velocity, Rotation, AngularVelocity, Point, Distance, Between };
    // Distance: how far from `to` it is. Lifetime: only as it is emitted.
    enum class Output { Size, Opacity, Color, Position, Velocity, Speed, Rotation, AngularVelocity, Distance, Lifetime };
    enum class By { Set, Multiply, Add, Subtract };
    enum class Wave { None, Sine, Square, Saw, Triangle, Noise, Layered };
    // All keeps three values apart, which to a single one count as their average.
    enum class Part { All, X, Y, Z, Sum, Average, Most, Least };
    Input input = Input::Life;
    Output output = Output::Size;
    By by = By::Multiply;
    Wave wave = Wave::None;
    Part taken = Part::All;
    // All, X, Y or Z.
    Part given = Part::All;
    // The input's control points, and the output's.
    std::array<std::size_t, 2> from{0, 1};
    std::size_t to = 0;
    double inputMin = 0;
    double inputMax = 1;
    // A single value's are the first of each.
    ParticleVec outputMin{};
    ParticleVec outputMax{1, 1, 1};
    double waveScale = 1;
    int octaves = 3;
    // Its input is kept within its range; always so for a Lifetime.
    bool clamps = true;
    // What is put to the value is kept within 0 and 1.
    bool limits = false;
    ParticleTerm term;

    // What is changed is not only what it looks like but where it goes from there.
    bool carries() const { return output != Output::Size && output != Output::Opacity && output != Output::Color && output != Output::Lifetime; }
    bool readsLook() const { return input == Input::Size || input == Input::Opacity || input == Input::Color; }
    bool gives(std::size_t axis) const { return given == Part::All || std::size_t(given) == axis + 1; }
    bool readsPoint() const { return input == Input::Point || input == Input::Distance || input == Input::Between; }
    // How many noises it takes.
    int noises() const { return wave == Wave::Noise ? 1 : wave == Wave::Layered ? octaves : 0; }
    // The least and the most that a Lifetime's gives a particle only just emitted, whatever the input: no value is outside them.
    std::array<double, 2> firstBounds() const;
    // What a particle's own value becomes; `times` over, for one that goes on from what it was.
    double of(double own, double value, double times = 1) const;
};

// By hue, saturation and brightness, each by itself from 0 to 1; `steps`: how many even steps the hues take from the first to the last, both among
// them. 0 for any hue (INFERRED).
struct ParticleHues {
    ParticleVec min{0, 0.5, 0.5};
    ParticleVec max{1, 1, 1};
    double steps = 5;
};
// One of a few, each of its hue, saturation and brightness moved by up to so much either way.
struct ParticlePalette {
    std::array<ParticleVec, 10> colors{};
    std::size_t count = 0;
    ParticleVec noise{};
};
using ParticleColoring = std::variant<std::monostate, ParticleHues, ParticlePalette>;

// What a particle is given as it is emitted: a value between `min` and `max`, as min + (max - min) * r^exponent for an even
// random r. A colour takes one r for its three, the other lists one for each axis.
struct ParticleInitializer {
    enum class Kind { Lifetime, Size, Color, Alpha, Velocity, Rotation, AngularVelocity, Placing, Inherit, Remap };
    Kind kind = Kind::Lifetime;
    // A Lifetime's, Size's and Alpha's are the first of each; a Color's are 0 to 255; rotations are in radians.
    ParticleVec min{};
    ParticleVec max{};
    double exponent = 1;
    // Of a Placing, an Inherit and a Remap, and of a Color that is not between two; they have none of the above.
    ParticlePlacing placing;
    ParticleInherit inherit;
    ParticleRemap remap;
    ParticleColoring coloring;
    // What the layer gives does not reach it.
    bool own = false;
};

// The operators run in the file's order. Times are shares of a particle's life. `kForce`: what it does depends on where a particle is
// or how fast it goes by then and has no closed form, so ParticleMotion goes by steps with it (ParticleSystem::stepped()). Forces are
// speeds gained a second.
struct ParticleMovement {
    static constexpr bool kForce = false;
    ParticleVec gravity{};
    // The share of its speed a particle loses, a second: v' = gravity - drag * v. Less than 0, it gains it.
    double drag = 0;
    // Gravity pulls along the scene's axes, not the layer's; where the particles stay in the scene it does so without this too.
    bool worldGravity = false;
    // How fast gravity makes a particle, at most; 0 for no limit.
    double gravityLimit = 0;
    // Gravity leaves alone what has come to rest.
    bool onlyMoving = false;
    ParticleTerm term;
};
// Goes along the connected path in place of a movement of its own.
struct ParticleTravel {
    static constexpr bool kForce = true;
    // What drives it: units of the path a second; hundredths of the way a second; or so many times the way in its life.
    enum class By { Distance, Progress, Life };
    enum class End { Stop, Repeat, Mirror, Delete, Release };
    By by = By::Distance;
    // Each particle's own, between the two.
    double speedMin = 100;
    double speedMax = 100;
    double laps = 1;
    // Nothing: it stops at the end of an open path and starts again on a closed one.
    std::optional<End> then;
    // In shares of its length, the way going from the first to the second.
    double start = 0;
    double end = 1;
    // It moves as it would without the path too, and is carried along by it.
    bool loosely = false;
    // What it moves by then, and once let go.
    ParticleMovement own;

    End endOn(bool closed) const { return then.value_or(closed ? End::Repeat : End::Stop); }
};
struct ParticleTurning {
    static constexpr bool kForce = false;
    ParticleVec force{};
    double drag = 0;
    ParticleTerm term;
};
struct ParticleFade {
    static constexpr bool kForce = false;
    double in = 0.5;
    double out = 0.5;
    ParticleTerm term;
};
// Multiplies by a value going from `from` to `to` between two times.
struct ParticleChange {
    static constexpr bool kForce = false;
    enum class Of { Alpha, Size, Color };
    Of of = Of::Alpha;
    double start = 0;
    double end = 1;
    ParticleVec from{1, 1, 1};
    ParticleVec to{};
    ParticleTerm term;
};
// Alpha and Size: multiplies by a value swinging between the least scale and the particle's own. Position: moves by up to its own scale,
// along `mask`. Each particle's own scale lies as far between the two as its frequency does, so fast ones swing far; frequencies
// and phases are in radians.
struct ParticleSwing {
    static constexpr bool kForce = false;
    enum class Of { Alpha, Size, Position };
    Of of = Of::Alpha;
    double frequencyMin = 0;
    double frequencyMax = 10;
    double scaleMin = 0;
    double scaleMax = 1;
    double phaseMin = 0;
    double phaseMax = 6.283185307179586;
    ParticleVec mask{1, 1, 0};
    // Position: not where the particle has come to rest.
    bool onlyMoving = false;
    ParticleTerm term;
};
// Pushes along each axis by a noise of its own, of its own strength for each particle.
struct ParticleTurbulence {
    static constexpr bool kForce = true;
    // Of the noise, a unit.
    double scale = 0.01;
    // How far through the noise a second passes, in units.
    double timeScale = 20;
    double speedMin = 500;
    double speedMax = 1000;
    // Each particle's own head start, in seconds.
    double phaseMin = 0;
    double phaseMax = 0;
    ParticleVec mask{1, 1, 0};
    std::optional<ParticleHearing> hears;
    ParticleTerm term;
};
// Towards a control point, or away for a strength under 0, the less the further up to `reach`.
struct ParticlePull {
    static constexpr bool kForce = true;
    std::size_t point = 0;
    ParticleVec offset{};
    double strength = 0;
    double reach = 256;
    // Those it pulls come to rest at the point.
    bool gentle = true;
    // From the line under the pointer in place of the point, with a push up near it; what falls faster than `fastestFall`, where
    // that is not 0, is left alone.
    bool underPointer = false;
    double lift = 0;
    double fastestFall = 0;
    // Those nearer than this are gone; 0 for none.
    double deletesWithin = 0;
    ParticleTerm term;
};
// Round an axis through a control point, clockwise about z, at one speed up to `inner` from it and another from `outer` on.
struct ParticleVortex {
    static constexpr bool kForce = true;
    std::size_t point = 0;
    ParticleVec axis{0, 0, 1};
    // INFERRED: the second version pushes evenly up to 450 at least, and the first past 600.
    double inner = 500;
    double outer = 650;
    // Of the first version, about: the only clip of it has a turbulence besides. The second's is 2500.
    double speedInner = 1000;
    double speedOuter = 0;
    // Distances are from the axis, not from the point.
    bool endless = false;
    // Particles keep their distance, as strictly as this; 0 for free ones.
    double keeps = 0;
    // Only about a circle round the point: within `width` of it at the inner speed, and up to `reach` further drawn to it.
    struct Hoop {
        double radius = 256;
        double width = 50;
        double reach = 100;
        double force = 100;
    };
    std::optional<Hoop> hoop;
    std::optional<ParticleHearing> hears;
    ParticleTerm term;
};
// Holds particles at a distance from a control point, which they follow; or for a strength over 0 draws them there at that rate.
struct ParticleTether {
    static constexpr bool kForce = true;
    std::size_t point = 0;
    double distance = 200;
    double strength = 0;
    ParticleTerm term;
};
// Particles move, turn and stretch with the way between two control points, and none is past either end.
struct ParticleStretch {
    static constexpr bool kForce = true;
    std::size_t from = 0;
    std::size_t to = 1;
    ParticleTerm term;
};
// The share of its speed a particle loses a second, up to `inner` from a control point and from `outer` on.
struct ParticleBrake {
    static constexpr bool kForce = true;
    std::size_t point = 0;
    double inner = 0;
    double outer = 256;
    double reductionInner = 100;
    double reductionOuter = 0;
    ParticleTerm term;
};
struct ParticleCap {
    static constexpr bool kForce = true;
    double speed = 1000;
    ParticleTerm term;
};
// Particles fly with those near them: towards their middle, as they do, and away from any too near.
struct ParticleFlocking {
    static constexpr bool kForce = true;
    double reach = 100;
    // INFERRED: a quarter of what is near.
    double apart = 25;
    double separation = 1;
    double cohesion = 1;
    double alignment = 1;
    // 0 for no limit.
    double fastest = 0;
    ParticleTerm term;
};
// Driven along the connected path as by a current, and drawn to it.
struct ParticleCurrent {
    static constexpr bool kForce = true;
    // Units a second a second along it; and toward it, for each unit away.
    double along = 10;
    double draws = 10;
    // The share of its speed a particle loses a second.
    double damping = 0;
    // Less the further from the path up to this; 0 for as much everywhere.
    double reach = 0;
    // In shares of its length; it drives from the first to the second.
    double start = 0;
    double end = 1;
    ParticleTerm term;
};
// Particles do not pass it.
struct ParticleWall {
    static constexpr bool kForce = true;
    // Plane: they stay on the side `normal` points to. Rectangle: from that side alone. Edges: the scene's. Bones: capsules round those of the connected puppet.
    enum class Shape { Plane, Rectangle, Sphere, Edges, Bones };
    enum class Then { Bounce, Slide, Stop, Delete };
    Shape shape = Shape::Plane;
    Then then = Then::Bounce;
    // It is where that control point is, and turned with it, its origin too.
    std::optional<std::size_t> point;
    ParticleVec normal{0, 1, 0};
    // Along the rectangle's depth.
    ParticleVec forward{0, 0, 1};
    ParticleVec origin{};
    double distance = 0;
    double radius = 50;
    // Width and depth.
    std::array<double, 2> size{100, 100};
    // The share of its speed into the wall that a particle leaves it with.
    double bounce = 0.5;
    // By their edge, not their middle.
    bool byEdge = false;
    bool stopsTurning = false;
    ParticleTerm term;
};
using ParticleOperator = std::variant<ParticleMovement, ParticleTurning, ParticleFade, ParticleChange, ParticleSwing, ParticleTurbulence, ParticlePull,
                                      ParticleVortex, ParticleTether, ParticleStretch, ParticleBrake, ParticleCap, ParticleInherit, ParticleRemap,
                                      ParticleFlocking, ParticleWall, ParticleTravel, ParticleCurrent>;
inline bool isForce(const ParticleOperator& each)
{
    const auto force = [](const auto& part) {
        if constexpr (requires { part.carries(); }) return part.carries();
        else return part.kForce;
    };
    return std::visit(force, each);
}

// How particles are drawn: each as a sprite, or as a rope through or behind them. How a sprite faces: its right and up, in the layer's
// axes, or the scene's.
struct ParticleSprite {
    ParticleVec right{1, 0, 0};
    ParticleVec up{0, 1, 0};
    bool inScene = false;
    // Drawn along the way it moves in place of that: as long as its speed times `length`, between the other two, in its own
    // length.
    struct Trail {
        double length = 0.05;
        double most = 10;
        double least = 0;
    };
    std::optional<Trail> trail;
    // Not a sprite but a ribbon twice as wide as the particles are given, facing the viewer, or for one that is `turned` as the sprite would.
    struct Rope {
        // Behind each particle along the way it went, as far back as `length` seconds of its system's, by places it was at
        // (ParticleSystem::trailEvery). Nothing: one rope through all of the system's particles in the order they were given off.
        struct Trail {
            double length = 0;
            // Towards both ends, transparent and thin.
            bool fadesAlpha = false;
            bool fadesSize = false;

            bool fades() const { return fadesAlpha || fadesSize; }
        };
        std::optional<Trail> trail;
        // Between one particle or place and the next, on a curve.
        std::uint32_t subdivision = 0;
        // How much of the rope the picture covers, lengthwise.
        double uvScale = 1;
        // The picture's place goes by the particles' ages, so it does not jump as one comes or goes.
        bool uvSmooth = true;
        // The picture moves along with the particles, or stays where a trail was laid, over and over.
        bool uvScrolls = false;
        bool turned = false;
    };
    // Never with `trail`.
    std::optional<Rope> rope;
};

struct ParticleChild {
    std::string file;
    // In its parent's space; of a copy, from where it is set off, along its parent's axes.
    Pose pose;
    // Beside: runs beside its parent, as its parent does. The others are set off by each of its parent's particles, a copy each: one that goes with
    // the particle and stops giving off as that dies, or one that stays where the particle came to be, or died.
    enum class How { Beside, Follows, AtBirth, AtDeath };
    How how = How::Beside;
    // Of those set off: copies at once. One more is not set off, nor later. 10 is what re-saved copies of stock files write.
    std::uint32_t most = 10;
    // That it is set off, each time.
    double probability = 1;
    // Its control points from this one on are where its parent's particles are, but for those its file places by the pointer, the scene or a
    // point of the parent's (INFERRED: the stock thunderbolt's follower would lose the point it is pulled to).
    std::optional<std::size_t> pointsFrom;
    // Begins anew as each period of its parent's emitters does. As placedParticles() has it: only where that is supported, and there are periods.
    bool restarts = false;
};

struct ParticleSystem {
    // Its key in Scene::materials, which holds that of every one shown().
    std::string material;
    std::uint32_t maxCount = 0;
    // How long it has been running when first shown, in seconds.
    double startTime = 0;
    // Sequence: a sprite sheet plays over the particle's life, `sequenceMultiplier` times. RandomFrame: each particle keeps
    // one of its frames.
    enum class Sheet { Sequence, RandomFrame };
    Sheet sheet = Sheet::Sequence;
    double sequenceMultiplier = 1;
    // Each frame of a sequence is blended into the next.
    bool blendFrames = true;
    // A particle, once emitted, stays where it is in the scene as the layer moves.
    bool worldSpace = false;
    // Seen through a camera with a depth, not flat.
    bool perspective = false;
    std::vector<ParticleEmitter> emitters;
    std::vector<ParticleInitializer> initializers;
    std::vector<ParticleOperator> operators;
    // Each draws every particle.
    std::vector<ParticleSprite> sprites;
    // How many seconds apart the places are that all of its rope trails are laid by: the finest that one of them asks for, as far as
    // kMaxTrailPlaces reach along the longest. 0 without one.
    double trailEvery = 0;
    std::vector<ParticleChild> children;

    // Where the file puts each, and what that is relative to.
    std::array<ParticleVec, kControlPoints> controlPoints{};
    std::array<ParticlePointRule, kControlPoints> pointRules{};
    // What the layer gives that does not reach it.
    struct Ignored {
        bool color = false;
        bool count = false;
        bool lifetime = false;
        bool size = false;
        bool speed = false;
    };
    Ignored ignored;

    // What it is drawn without: parts of its motion by name, "turbulence", and what its file writes that is not known, "a
    // sprite's flags 1".
    std::vector<std::string> leftOut;
    // The same of its list of children, which matters whether or not anything of the system itself does.
    std::vector<std::string> childrenLeftOut;
    // Why it is not drawn at all, a phrase: "its beam renderer"; empty when it is.
    std::string hidden;
    // It has no renderer, or no pass of its material writes colour, by its author's choice.
    bool unseen = false;

    // Whether anything of it is ever drawn; one that holds no particle is not, by its author's choice.
    bool shown() const { return hidden.empty() && !unseen && maxCount > 0; }
    // Its particles would not be where its file has them, or none of its emitters is known, so what goes by them would not be either.
    bool astray = false;
    // The path a layer connects it to is all that keeps its particles from lying on one another as a bright spot.
    bool needsPath = false;
    // Whether it has particles, drawn or not, which may set off its children.
    bool runs() const { return maxCount > 0 && !emitters.empty() && !astray; }
    // Of those places, how many reach along that one of its trails.
    std::uint32_t trailPlaces(const ParticleSprite::Rope::Trail& trail) const;
    // The most a particle takes to draw but for the dividing of ropes: in that one of its ropes; and in all, which is one for all sprite
    // renderers, and each rope's.
    std::uint32_t quadsEach(const ParticleSprite::Rope& rope) const { return rope.trail ? trailPlaces(*rope.trail) + 1 : 1; }
    std::uint32_t quadsEach() const;
    // How many particles go by for one repeat of a picture that moves along with a rope through them, its uvScale besides: as many as can be alive of
    // emitters that last; else of those that end; else as are given off at once; else as may live. A source of fewer than two is passed over, as no
    // rope comes of it alone. A whole number, 2 at least, and the file's alone, so nothing that changes later moves the picture.
    // `count` and `lifetime`: what the layer is written to multiply those by.
    double ropeRepeat(double count, double lifetime) const;
    // How many may live at once.
    std::uint32_t places() const { return std::min(maxCount, kMaxLiveParticles / quadsEach()); }
    // The longest any particle of it lives; none of its files' numbers makes one outlive it.
    double longestLife() const;
    // The most it gives off within so long, its rate `count` times what the file says.
    double givenIn(double seconds, double count) const;
    // The most of it alive at once, its rate and its lifetimes so many times what the file says.
    double livesAtOnce(double count, double lifetime) const { return std::min<double>(givenIn(longestLife() * lifetime, count), places()); }
    // How long after its emission's start nothing of it is left, its lifetimes multiplied; infinite for one that goes on by itself.
    double lasts(double lifetime) const;
    // The shortest time between two periods, of all its emitters together; 0 without a periodic one.
    double periodsEvery() const;
    // Something of it follows the sound.
    bool hears() const;
    std::array<bool, kControlPoints> pointsUsed() const;
    // What it takes from other layers, by ParticleLoan.
    std::array<bool, kParticleLoans> borrows() const;
    bool followsPointer() const;
    // An operator is a force (isForce()), or the movement or the turning does more than fall and slow: it is followed step by step.
    bool stepped() const;
};

using ParticleSystems = std::map<std::string, std::expected<std::shared_ptr<const ParticleSystem>, std::string>>;

// One system of a layer, itself or a child.
struct PlacedParticles {
    std::string file;
    // Null where the file was not read, or lies past the bounds above, `error` saying why.
    std::shared_ptr<const ParticleSystem> system;
    std::string error;
    // Its place in the layer's space.
    PuppetMatrix place{};
    // The one it is a child of, among these; nothing for the layer's own.
    std::optional<std::size_t> parent;
    // As its parent's file has it; as made for the layer's own.
    ParticleChild child{};
    // It is there in copies (particle_copies.h): particles set it off, or one it is a child of. Its `place` counts for nothing then.
    bool copied = false;
    // How many of those may be there at once by its files, before copiesHeld(); 1 for any other.
    double copies = 1;
    // Whatever sets it off and places it runs, and as its files have it.
    bool reached = true;
    // Not `reached`, as it needs a path that cannot be followed.
    bool strays = false;
    // Its parent's file has it begin again with periods where that is not supported.
    bool restartLeftOut = false;
};
// How long nothing of a system is left after it is first shown, and after it stops giving off, at the latest: with all that runs beside it.
struct ParticleSpan {
    double lasts = 0;
    double lingers = 0;

    void join(const ParticleSpan& other) { *this = {std::max(lasts, other.lasts), std::max(lingers, other.lingers)}; }
};
ParticleSpan spanOf(const ParticleSystem& system, double lifetime);
// Copies of a child there may be at once for each of its parent there is, the parent's count and lifetime as given: the file's own number at most, and no
// more than the parent can set off while one lasts. One that goes on by itself stays (INFERRED).
double copiesEach(const ParticleSystem& parent, const ParticleChild& child, const ParticleSpan& own, double count, double lifetime);
// How many copies of a system there is room for, all together no more particles than one system may have; one at least.
double copiesHeld(const ParticleSystem& system, double count, double lifetime);
// The system of `file`, then each of its children with theirs, in drawing order (INFERRED: a child over its parent). A file among
// its own children is taken once. Past the kMaxLayerSystems there is room for, one entry without a system stands for the rest;
// after them all comes one for each file not read or nested too deep, which takes no system's place, as many at most.
// `pathThere`: false where the layer is, or may be, connected to a path that cannot be followed (lenderOf()).
std::vector<PlacedParticles> placedParticles(const ParticleSystems& systems, const std::string& file, bool pathThere = true);

// What one system of a layer is to what is seen of all of them.
struct ParticleNeed {
    // It is seen, or something seen goes by its particles or its periods.
    bool runs = false;
    // A control point, its own or one a child takes from it, is where its parent's particles are.
    bool led = false;
    // Where its particles are and what they look like follows these: by itself, or by way of the particles that set it off or place it.
    bool pointer = false;
    bool sound = false;
};
// `seen`: which of them are drawn, no one that is not `reached`.
std::vector<ParticleNeed> needOf(const std::vector<PlacedParticles>& placed, const std::vector<bool>& seen);

} // namespace wallpaperx::we
