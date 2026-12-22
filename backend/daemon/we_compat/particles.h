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
// Looked at in a frame by all of them to give particles off: each one due, whether it comes to live or not, and each stretch of
// a periodic emitter. A scene seen late looks at as many as live, and at more where they wait for one another's places:
// near kMaxSceneParticles, its last systems may start thin for about a second.
inline constexpr std::size_t kMaxSceneLooks = 2 * kMaxSceneParticles;
// Systems of one layer, children included, and how deep children may nest.
inline constexpr std::size_t kMaxLayerSystems = 64;
inline constexpr std::size_t kMaxParticleDepth = 8;

// Those a system has, numbered from 0.
inline constexpr std::size_t kControlPoints = 8;

using ParticleVec = std::array<double, 3>;

// What a particle has where its system gives it none, in seconds and units (INFERRED).
inline constexpr double kDefaultParticleLife = 1;
inline constexpr double kDefaultParticleSize = 20;

// What a layer may override of its systems (ParticleObject::overrides), and the names its file gives them, in that order; Point
// is that of control point 0, the others' following it.
enum class ParticleOverride { Alpha, Size, Lifetime, Speed, Count, Rate, Brightness, Color, Color255, Point };
inline constexpr std::array<std::string_view, 17> kParticleOverrides{
    "alpha", "size", "lifetime", "speed", "count", "rate", "brightness", "colorn", "color",
    "controlpoint0", "controlpoint1", "controlpoint2", "controlpoint3", "controlpoint4", "controlpoint5", "controlpoint6", "controlpoint7"};
static_assert(kParticleOverrides.size() == std::size_t(ParticleOverride::Point) + kControlPoints);
// Before a control point's number, how the layer turns it, which nothing here goes by.
inline constexpr std::string_view kPointAngle = "controlpointangle";

struct ParticleEmitter {
    enum class Shape { Sphere, Box };
    // Its particles start somewhere between two distances from its origin: any way from it, or on each axis by itself.
    Shape shape = Shape::Sphere;
    // Particles a second.
    double rate = 5;
    // Emitted at once as the system starts.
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
    // It emits for a while and rests for a while, over and over, each time for as long as it falls between these.
    struct Periodic {
        double delayMin = 0;
        double delayMax = 0;
        double durationMin = 0;
        double durationMax = 0;
    };
    std::optional<Periodic> periodic;
};

// What a particle is given as it is emitted: a value between `min` and `max`, as min + (max - min) * r^exponent for an even
// random r. A colour takes one r for its three, the other lists one for each axis.
struct ParticleInitializer {
    enum class Kind { Lifetime, Size, Color, Alpha, Velocity, Rotation, AngularVelocity };
    Kind kind = Kind::Lifetime;
    // A Lifetime's, Size's and Alpha's are the first of each; a Color's are 0 to 255; rotations are in radians.
    ParticleVec min{};
    ParticleVec max{};
    double exponent = 1;
};

// The operators run in the file's order. Times are shares of a particle's life.
struct ParticleMovement {
    ParticleVec gravity{};
    // The share of its speed a particle loses, a second: v' = gravity - drag * v.
    double drag = 0;
    // Gravity pulls along the scene's axes, not the layer's.
    bool worldGravity = false;
};
struct ParticleTurning {
    ParticleVec force{};
    double drag = 0;
};
struct ParticleFade {
    double in = 0.5;
    double out = 0.5;
};
// Multiplies by a value going from `from` to `to` between two times.
struct ParticleChange {
    enum class Of { Alpha, Size, Color };
    Of of = Of::Alpha;
    double start = 0;
    double end = 1;
    ParticleVec from{1, 1, 1};
    ParticleVec to{};
};
// Alpha and Size: multiplies by a value swinging between the two scales. Position: moves by up to a scale between them, along
// `mask`. Frequencies and phases are drawn for each particle, in radians.
struct ParticleSwing {
    enum class Of { Alpha, Size, Position };
    Of of = Of::Alpha;
    double frequencyMin = 0;
    double frequencyMax = 10;
    double scaleMin = 0;
    double scaleMax = 1;
    double phaseMin = 0;
    double phaseMax = 6.283185307179586;
    ParticleVec mask{1, 1, 0};
};
using ParticleOperator = std::variant<ParticleMovement, ParticleTurning, ParticleFade, ParticleChange, ParticleSwing>;

// How a sprite faces: its right and up, in the layer's axes.
struct ParticleSprite {
    ParticleVec right{1, 0, 0};
    ParticleVec up{0, 1, 0};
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
    // Those that run beside it from its start, not those its particles set off.
    std::vector<ParticleChild> children;
    // Files of the children its particles set off.
    std::vector<std::string> eventChildren;

    // Where the file puts each.
    std::array<ParticleVec, kControlPoints> controlPoints{};

    // What it is drawn without: parts of its motion by name, "turbulence", and what its file writes that is not known, "a
    // sprite's flags 1".
    std::vector<std::string> leftOut;
    // Why it is not drawn at all, a phrase: "its rope renderer"; empty when it is.
    std::string hidden;

    // Whether anything of it is ever drawn; one that holds no particle is not, by its author's choice.
    bool shown() const { return hidden.empty() && maxCount > 0; }
    // An emitter starts from that control point.
    bool startsFrom(std::size_t point) const { return std::ranges::contains(emitters, point, &ParticleEmitter::controlPoint); }
    // The longest any particle of it lives.
    double longestLife() const;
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
};
// The system of `file`, then each of its children with theirs, in drawing order (INFERRED: a child over its parent). A file among
// its own children is taken once. Past the kMaxLayerSystems there is room for, one entry without a system stands for the rest;
// after them all comes one for each file not read or nested too deep, which takes no system's place, as many at most.
std::vector<PlacedParticles> placedParticles(const ParticleSystems& systems, const std::string& file);

} // namespace wallpaperx::we
