// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A puppet's mesh (.mdl, docs/phase4/spec_models.md): the triangles drawn in place of a layer's plain picture, the skeleton
// that bends them, the skeleton's animations and the points other layers are pinned to. The bytes are untrusted: every count
// is bounded, and a file that does not read is refused with a reason.

#include "bone_swing.h"
#include "playback.h"
#include "we_unmet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaperx::we {

inline constexpr std::size_t kMaxPuppetBytes = 16u << 20;
// Each bone is a mat4x3 among its shader's parameters, 64 bytes; this many leave room in the 16 KiB every device takes.
inline constexpr std::size_t kMaxPuppetBones = 128;
inline constexpr std::size_t kMaxPuppetAnimations = 64;
inline constexpr std::size_t kMaxPuppetAttachments = 256;

// Column-major, as the file and GLSL hold a mat4.
using PuppetMatrix = std::array<double, 16>;

struct PuppetVertex {
    // In the layer's units from its middle, x right and y up.
    std::array<float, 3> position{};
    // Over the picture, 0 to 1 across and down.
    std::array<float, 2> texCoord{};
    std::array<std::uint32_t, 4> bones{};
    // At least one is more than 0.
    std::array<float, 4> weights{1, 0, 0, 0};
};

// Where something lies in its parent's space: angles in radians about x, y and z.
struct Pose {
    std::array<double, 3> position{};
    std::array<double, 3> angles{};
    std::array<double, 3> scale{1, 1, 1};
};
// A bone as one keyframe places it.
using BonePose = Pose;

struct PuppetBone {
    // An earlier bone; nothing for a root.
    std::optional<std::size_t> parent;
    // Its place in its parent's space as the mesh lies at rest, which the picture is drawn for.
    PuppetMatrix bind{};
    // Where it stands before any animation moves it: where the file gives one, the place the figure is put together in;
    // otherwise `bind`.
    PuppetMatrix posed{};
    // The inverse of its place at rest in the mesh's space, its parents' with its own, which bending the mesh takes.
    PuppetMatrix unbound{};
    // Nothing for one that only its animations move.
    std::optional<BoneSwing> swing;
    // What scripts ask for it by; mostly empty.
    std::string name;
    bool operator==(const PuppetBone&) const = default;
};

struct PuppetAnimation {
    // What the scene's "animationlayers" name it by.
    std::uint32_t id = 0;
    std::string name;
    // Loop or Single.
    PlayMode mode = PlayMode::Loop;
    // kMinAnimationFps to kMaxAnimationFps.
    double fps = 0;
    // The last frame: there are frames + 1, each with a pose for every bone, keys[frame * bones + bone].
    std::uint32_t frames = 0;
    std::vector<BonePose> keys;
    // The bones it moves, in order; the others it leaves to the animations beside it, whatever its keys say of them ("Select Animation Bones").
    std::vector<std::size_t> moves;
};

// A place other layers may be pinned to, in its bone's space.
struct PuppetAttachment {
    std::string name;
    std::size_t bone = 0;
    PuppetMatrix place{};
};

struct Puppet {
    std::vector<PuppetVertex> vertices;
    // A list of triangles into `vertices`.
    std::vector<std::uint16_t> indices;
    // Empty for a mesh drawn as it lies, and then so are the rest.
    std::vector<PuppetBone> bones;
    std::vector<PuppetAnimation> animations;
    std::vector<PuppetAttachment> attachments;
    // What it holds that is not drawn, in a few words each: "morph shapes".
    std::vector<std::string> leftOut;
    // The rest of what it asks for and is not done, without a place.
    UnmetList unmet;

    const PuppetAnimation* animation(std::uint32_t id) const;
    const PuppetAttachment* attachment(std::string_view name) const;
};

// Refuses a skeleton with a bone whose place at rest has no inverse (affineInverse()).
std::expected<Puppet, std::string> readPuppet(std::string_view mdl);

// Column-major, as GLSL holds a mat4: `a` applied after `b`.
PuppetMatrix product(const PuppetMatrix& a, const PuppetMatrix& b);
PuppetMatrix translationMatrix(double x, double y, double z);
PuppetMatrix scalingMatrix(double x, double y, double z);
// About axis 0 (x), 1 (y) or 2 (z), counter-clockwise looking down the axis.
PuppetMatrix rotationMatrix(int axis, double radians);
// Scaled, turned about x, then y, then z, and moved.
PuppetMatrix poseMatrix(const Pose& pose);

// Of a matrix whose last row is 0, 0, 0, 1; nothing where its upper 3x3 has none, or it is past the double range.
std::optional<PuppetMatrix> affineInverse(const PuppetMatrix& m);

} // namespace wallpaperx::we
