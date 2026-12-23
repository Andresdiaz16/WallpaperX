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
// Alive at once in one system, whatever its file's maxcount: a draw of quads under 16-bit indices holds no more.
inline constexpr std::uint32_t kMaxLiveParticles = 16384;
// Alive at once in all of a scene's systems, shown or not, which share them (ParticleMotion::count()).
inline constexpr std::uint32_t kMaxSceneParticles = 4 * kMaxLiveParticles;
// Looked at in a frame by all of them to give particles off: each one due, whether it comes to live or not, and the stretches
// of periodic emitters, several to one. A scene seen late looks at as many as live, and at more where they wait for one another's places:
// near kMaxSceneParticles, its last systems may start thin for about a second.
inline constexpr std::size_t kMaxSceneLooks = 2 * kMaxSceneParticles;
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

// What a particle has where its system gives it none, in seconds and units (INFERRED).
inline constexpr double kDefaultParticleLife = 1;
inline constexpr double kDefaultParticleSize = 20;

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

    bool operator==(const ParticlePointRule&) const = default;
};

struct ParticleEmitter {
    enum class Shape { Sphere, Box };
    // Its particles start somewhere between two distances from its origin: in a ball, evenly, pressed flat along the axes it does not
    // spread along; or on each axis by itself.
    Shape shape = Shape::Sphere;
    // Particles a second.
    double rate = 5;
    // Emitted at once as the system starts, and by a periodic one as each of its periods begins.
    std::uint32_t instantaneous = 0;
    // From the control point it starts from; one of a number there is not stands on the system's own place.
    ParticleVec origin{};
    std::optional<std::size_t> controlPoint;
    // Scales the place, and the starting speed, axis by axis.
    ParticleVec directions{1, 1, 0};
    // A sphere's are the first of each.
    ParticleVec distanceMin{};
    ParticleVec distanceMax{256, 256, 256};
    // Per axis: only the positive side of it, only the negative, or 0 for both.
    std::array<int, 3> sign{};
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

// What a particle is given as it is emitted: a value between `min` and `max`, as min + (max - min) * r^exponent for an even
// random r. A colour takes one r for its three, the other lists one for each axis.
struct ParticleInitializer {
    enum class Kind { Lifetime, Size, Color, Alpha, Velocity, Rotation, AngularVelocity, Placing };
    Kind kind = Kind::Lifetime;
    // A Lifetime's, Size's and Alpha's are the first of each; a Color's are 0 to 255; rotations are in radians.
    ParticleVec min{};
    ParticleVec max{};
    double exponent = 1;
    // Of a Placing, which has none of the above.
    ParticlePlacing placing;
    // What the layer gives does not reach it.
    bool own = false;
};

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
using ParticleOperator = std::variant<ParticleMovement, ParticleTurning, ParticleFade, ParticleChange, ParticleSwing, ParticleTurbulence,
                                      ParticlePull, ParticleVortex, ParticleTether, ParticleStretch, ParticleBrake, ParticleCap>;
inline bool isForce(const ParticleOperator& each)
{
    return std::visit([](const auto& part) { return part.kForce; }, each);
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
    // In its parent's space.
    Pose pose;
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
    // Those that run beside it from its start, not those its particles set off.
    std::vector<ParticleChild> children;
    // Files of the children its particles set off.
    std::vector<std::string> eventChildren;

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
    // Why it is not drawn at all, a phrase: "its beam renderer"; empty when it is.
    std::string hidden;

    // Whether anything of it is ever drawn; one that holds no particle is not, by its author's choice.
    bool shown() const { return hidden.empty() && maxCount > 0; }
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
    // The longest any particle of it lives.
    double longestLife() const;
    // Something of it follows the sound.
    bool hears() const;
    std::array<bool, kControlPoints> pointsUsed() const;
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
};
// The system of `file`, then each of its children with theirs, in drawing order (INFERRED: a child over its parent). A file among
// its own children is taken once. Past the kMaxLayerSystems there is room for, one entry without a system stands for the rest;
// after them all comes one for each file not read or nested too deep, which takes no system's place, as many at most.
std::vector<PlacedParticles> placedParticles(const ParticleSystems& systems, const std::string& file);

} // namespace wallpaperx::we
