// SPDX-License-Identifier: GPL-3.0-or-later

#include "scene_renderer.h"

#include "styled_text_shader.h"
#include "text_picture.h"

#include "daemon/log_escape.h"
#include "daemon/we_compat/particle_bones.h"
#include "daemon/we_compat/particle_math.h"
#include "daemon/we_compat/particle_picture.h"
#include "daemon/we_compat/scene_values.h"
#include "daemon/we_compat/shader_settings.h"
#include "daemon/we_compat/unmet_said.h"

#include "renderers/cover_crop.h"
#include "vulkan/gpu_fault.h"
#include "vulkan/image_barrier.h"
#include "vulkan/offscreen.h"
#include "vulkan/shader_module.h"
#include "vulkan/staging_guard.h"

#include <algorithm>
#include <bit>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <numbers>
#include <ranges>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <variant>


namespace wallpaperx::we {

namespace {

constexpr const char* kComponent = "SceneRenderer";
constexpr VkImageLayout kSampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkImageLayout kAttachment = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr const char* kFrameTarget = "_rt_FullFrameBuffer";
// Of shaders/still.vert and shaders/still.frag, which askStill() draws with.
constexpr std::uint32_t kStillVertex[] = {
#include "still.vert.inc"
};
constexpr std::uint32_t kStillFragment[] = {
#include "still.frag.inc"
};
// Of shaders/gathered.vert and shaders/gathered.frag, which Builder::gathered() draws with.
constexpr std::uint32_t kGatheredVertex[] = {
#include "gathered.vert.inc"
};
constexpr std::uint32_t kGatheredFragment[] = {
#include "gathered.frag.inc"
};

constexpr std::uint32_t kSlots = shader_layout::kTextureSlots;

// The vertex inputs every quad and mesh supplies, by the names shaders bind them by. A quad, and a mesh without a skeleton,
// hangs wholly from bone 0, which only a puppet's draw has.
struct Vertex {
    float position[3];
    float texCoord[2];
    float color[4] = {1, 1, 1, 1};
    float normal[3] = {0, 0, 1};
    float tangent[4] = {1, 0, 0, 1};
    std::uint32_t blendIndices[4] = {};
    float blendWeights[4] = {1, 0, 0, 0};
};
struct Input {
    const char* name;
    std::uint32_t offset;
    std::uint8_t components;
    GlslType::Base base = GlslType::Base::Float;
    // Only a puppet's skinned draw has bones to give it meaning.
    bool skinning = false;
};
constexpr Input kInputs[] = {
    {"a_Position", offsetof(Vertex, position), 3},
    {"a_TexCoord", offsetof(Vertex, texCoord), 2},
    {"a_Color", offsetof(Vertex, color), 4},
    {"a_Normal", offsetof(Vertex, normal), 3, GlslType::Base::Float, true},
    {"a_Tangent4", offsetof(Vertex, tangent), 4, GlslType::Base::Float, true},
    {"a_BlendIndices", offsetof(Vertex, blendIndices), 4, GlslType::Base::UInt, true},
    {"a_BlendWeights", offsetof(Vertex, blendWeights), 4, GlslType::Base::Float, true},
};
constexpr std::uint32_t kQuadVertices = 4;
// A corner of a particle's quad, as the install's genericparticle.vert takes it where it is given no geometry shader.
struct ParticleVertex {
    float position[3];
    // The corner, 0 to 1 across and down; the turn about z; and the width.
    float texCoord[4];
    float color[4];
    // The velocity, and the place in the sprite sheet.
    float velocityLifetime[4];
    // The turns about x and y.
    float rotation[2];
};
constexpr Input kParticleInputs[] = {
    {"a_Position", offsetof(ParticleVertex, position), 3},
    {"a_TexCoordVec4", offsetof(ParticleVertex, texCoord), 4},
    {"a_Color", offsetof(ParticleVertex, color), 4},
    {"a_TexCoordVec4C1", offsetof(ParticleVertex, velocityLifetime), 4},
    {"a_TexCoordC2", offsetof(ParticleVertex, rotation), 2},
};
// A corner of a rope's piece, for the install's genericropeparticle.vert where it is given no geometry shader. That puts a corner at
// `start` + across x `size` x 2 x `u` - 1, so it is handed each one where it belongs, all but without a size of its own.
struct RopeVertex {
    float start[3];
    float size;
    // `toward`, less `start`, is what `across` comes from. Its fourth and the last of `before`: 1 less that is the place lengthwise.
    float toward[3];
    float length;
    float before[3];
    float along;
    float u;
    float color[4];
};
static_assert(sizeof(RopeVertex) == sizeof(ParticleVertex));
constexpr Input kRopeInputs[] = {
    {"a_PositionVec4", offsetof(RopeVertex, start), 4},
    {"a_TexCoordVec4", offsetof(RopeVertex, toward), 4},
    {"a_TexCoordVec4C1", offsetof(RopeVertex, before), 4},
    {"a_TexCoordVec3C2", offsetof(RopeVertex, toward), 3},
    // Its second, how far along the piece, stays 0: a corner is always at its start.
    {"a_TexCoordC3", offsetof(RopeVertex, u), 1},
    {"a_Color", offsetof(RopeVertex, color), 4},
};
// Every quad's two triangles, from its first vertex: the start of the index buffer.
constexpr std::array<std::uint16_t, 6> kQuadIndices{0, 1, 2, 2, 1, 3};
// By SceneRenderer::Vertices.
constexpr std::array<std::span<const Input>, 3> kInputsOf{kInputs, kParticleInputs, kRopeInputs};
// The compile switches a puppet's skinned draw is given, as the install's image shaders test them.
constexpr std::string_view kSkinning = "SKINNING";
constexpr std::string_view kBoneCount = "BONECOUNT";
// Those a sprite sheet's particles are given: the velocity and place in the sheet are among the vertex inputs, a frame is blended
// into the next, and the sheet fills only part of its texture.
constexpr std::string_view kThickFormat = "THICKFORMAT";
constexpr std::string_view kSheetBlend = "SPRITESHEETBLEND";
constexpr std::string_view kSheetPadded = "SPRITESHEETBLENDNPOT";
// That of particles drawn along the way they move.
constexpr std::string_view kTrail = "TRAILRENDERER";
// That of particles that bend what is behind them.
constexpr std::string_view kRefract = "REFRACT";

// The shader particles are drawn with, and the one ropes are where a material names that.
constexpr std::string_view kSpriteShader = "genericparticle";
constexpr std::string_view kRopeShader = "genericropeparticle";

// How many a framing holds room for with this many to draw: a quarter more, as their number wavers from frame to frame.
std::uint32_t particleRoomFor(std::uint32_t quads) { return std::min(std::max(quads + quads / 4, 64u), kMaxSceneParticles); }
// What the buffer for this many takes, a place for each of the frames that may be in flight.
std::uint64_t particleBytes(std::uint32_t room)
{
    return std::uint64_t(room) * kQuadVertices * sizeof(ParticleVertex) * SceneRenderer::kUniformSlots;
}
// Which way of a space's leads the way `v`, of length 1, leads outside it, as `inverse` goes in; of length 1 too.
ParticleVec wayThrough(const PuppetMatrix& inverse, const ParticleVec& v)
{
    const ParticleVec out = applied(inverse, v, 0);
    return length(out) > 0 ? normalized(out) : v;
}
// Whether sprites that face so show their backs for how `space`, which they are drawn in, is mirrored or turned as a whole. Which way that
// is never has them culled, only a turn of their own (INFERRED: a layer is placed to be seen); a negative z scale leaves flat ones as they are.
bool turnedOver(const PuppetMatrix& space, const ParticleSprite& facing)
{
    const auto out = [&space](const ParticleVec& v) { return applied(space, v, 0); };
    // Within that space these are turned to the eye already, so that only a mirroring shows, along any axis.
    if (facing.trail) return dot(cross(out({1, 0, 0}), out({0, 1, 0})), out({0, 0, 1})) < 0;
    if (facing.inScene) return false;
    const auto away = [](const ParticleVec& right, const ParticleVec& up) { return cross(right, up)[2] < 0; };
    return away(out(facing.right), out(facing.up)) != away(facing.right, facing.up);
}

// INFERRED: how near the camera, in shares of its distance from the scene's plane, a particle begins to fade, as the install's
// geometry shader has particles do before a plane it is given (g_ParticleNearFadePlane).
constexpr double kNearFade = 0.2;
double nearFade(const PuppetMatrix& space, const ParticleVec& at, double cameraDistance)
{
    const double left = 1 - applied(space, at, 1)[2] / cameraDistance;
    return left > 0 ? eased(left / kNearFade) : 0;
}
// How far a rope's curve reaches on past a point, of the way from the one before it to the one after, as the install's geometry shader has it.
constexpr double kRopeBend = 0.15;
// Nearer than this, in the layer's units, one point of a rope is the same as the next, which gives it no direction.
constexpr double kRopeApart = 1e-4;
// A part of a rope is not divided finer than into pieces this long, in shares of the canvas's height: on a screen that is about two pixels.
constexpr double kRopeFinest = 1.0 / 500;

// Asked of draws in order: whether the frame is copied before one that reads it, or shows the copy made for that number (Draw::sharedCopy).
struct FrameCopies {
    std::uint32_t last = 0;
    bool before(bool reads, std::uint32_t number)
    {
        if (!reads) return false;
        const std::uint32_t held = std::exchange(last, number);
        return number == 0 || number != held;
    }
};

// Column-major, as GLSL holds a mat4.
using Mat4 = std::array<double, 16>;

Mat4 identity() { return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; }

Mat4 operator*(const Mat4& a, const Mat4& b) { return product(a, b); }

// A matrix built only from translations, rotations and scalings, carrying its inverse: each part's is
// known, and a product's is the parts' inverses in reverse order. Nothing for a scaling by zero, which
// has none; the shaders that read an inverse get zeros then.
struct Transform {
    Mat4 matrix = identity();
    std::optional<Mat4> inverse = identity();
};

Transform operator*(const Transform& a, const Transform& b)
{
    std::optional<Mat4> inverse;
    if (a.inverse && b.inverse) inverse = *b.inverse * *a.inverse;
    return {a.matrix * b.matrix, inverse};
}

Transform translation(double x, double y, double z) { return {translationMatrix(x, y, z), translationMatrix(-x, -y, -z)}; }

Transform scaling(double x, double y, double z)
{
    Transform out{scalingMatrix(x, y, z), std::nullopt};
    const double rx = 1 / x, ry = 1 / y, rz = 1 / z;
    if (std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz)) out.inverse = scalingMatrix(rx, ry, rz);
    return out;
}

Transform rotation(int axis, double radians) { return {rotationMatrix(axis, radians), rotationMatrix(axis, -radians)}; }

Transform affine(const Mat4& m) { return {m, we::affineInverse(m)}; }

// The right and up of what faces so, in the space it is drawn in.
std::pair<ParticleVec, ParticleVec> facingIn(const ParticleSprite& facing, const Transform& space)
{
    if (!facing.inScene || !space.inverse) return {facing.right, facing.up};
    return {wayThrough(*space.inverse, facing.right), wayThrough(*space.inverse, facing.up)};
}

// Which way out of a rope's face the shader is told is away from the eye, in the scene, of particles drawn in `space`.
ParticleVec forwardOf(const ParticleSprite& facing, const Transform& space)
{
    // Into the scene, which is what the eye looks along.
    if (!facing.rope->turned) return {0, 0, -1};
    const auto [right, up] = facingIn(facing, space);
    return cross(up, right);
}

// The scene as a camera `distance` before its plane, over (x, y), sees it: on the plane nothing moves, nearer things are larger.
Mat4 seenFrom(double x, double y, double distance)
{
    Mat4 m = identity();
    m[8] = -x / distance;
    m[9] = -y / distance;
    m[11] = -1 / distance;
    return m;
}

// The pose of a bone placed by `place`, a rest matrix the user's puppets give only turns about z, scalings and moves.
BonePose poseOf(const PuppetMatrix& place)
{
    const auto& m = place;
    const double flip = m[0] * m[5] - m[1] * m[4] < 0 ? -1 : 1;
    return {.position = {m[12], m[13], m[14]},
            .angles = {0, 0, std::atan2(m[1], m[0])},
            .scale = {std::hypot(m[0], m[1]), flip * std::hypot(m[4], m[5]), std::hypot(m[8], m[9], m[10])}};
}

// A layer further than this from the scene's plane is not drawn. INFERRED: the reference says a 2D scene does not use
// its camera's farz, yet "Steam Summer Sale 2023" hides its player by moving it to z 6000; no item places
// anything past 90 to be seen.
constexpr double kFarthest = 5000;

// What one uniform is given: at most a mat4's numbers, held in place.
struct Values {
    std::array<double, 16> numbers{};
    std::size_t count = 0;

    Values() = default;
    Values(std::initializer_list<double> from) : Values(std::span<const double>(from.begin(), from.size())) {}
    Values(std::span<const double> from) : count(std::min(from.size(), numbers.size()))
    {
        std::copy_n(from.begin(), count, numbers.begin());
    }
    // A view into this object, so of a named one only.
    std::span<const double> span() const& { return {numbers.data(), count}; }
    std::span<const double> span() const&& = delete;
};

Values inverseColumns(const Transform& t) { return t.inverse ? Values(*t.inverse) : Values(Mat4{}); }

// The inverse transpose of the upper 3x3, column-major. The matrix is affine, so its inverse's upper
// 3x3 is the upper 3x3's inverse.
Values normalMatrix(const Transform& t)
{
    Values out;
    out.count = 9;
    if (!t.inverse) return out;
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) out.numbers[c * 3 + r] = (*t.inverse)[r * 4 + c];
    }
    return out;
}

// What the player gives a program's parameter, decided once from its name.
enum class Role : std::uint8_t {
    // The pass's constant for it, else the shader's default.
    Material,
    Mvp,
    MvpInverse,
    // An effect pass's own position onto the target: where the layer it works on lies there.
    EffectMvp,
    EffectMvpInverse,
    Model,
    ModelInverse,
    ViewProjection,
    ViewProjectionInverse,
    NormalModel,
    // INFERRED from the stock shaders, which take the pointer through its inverse to the layer's own picture: where the layer an
    // effect works on lies on the target, both as -1..1 with y up.
    TextureProjection,
    TextureProjectionInverse,
    FrameRotation,
    FrameTranslation,
    Resolution,
    TexelSize,
    // INFERRED from the stock blend and skew shaders: how far the resolutions they are given are
    // reduced. Always 1, as every resolution given is in the layer's own units.
    ReductionScale,
    Screen,
    // INFERRED from the install's shaders, which flip y to reach texture space: the pointer in fractions of what the
    // canvas is drawn on, y down; the same in the frame before; and the camera parallax so, at rest in the middle.
    Pointer,
    PointerLast,
    // Measured in Wallpaper Engine with the left button: z is 1 in the first frame of a press only, x and y as long as it is
    // held, w never. INFERRED: x and y are alike in every other case too.
    PointerState,
    Parallax,
    Time,
    // How long after the frame before this one is, in seconds, but never more than kLongestFrame.
    FrameTime,
    // g_AudioSpectrum16Left and the like: the sound's levels (soundBands()).
    Sound,
    Color4,
    Color,
    Alpha,
    Brightness,
    // A puppet's skinning transforms, one mat4x3 a bone.
    Bones,
    // Of a particle system: which way its sprites face, and the frames of its sheet, as the install's common_particles.h reads
    // them.
    FacingRight,
    FacingUp,
    FacingForward,
    SheetFrames,
    // Of a particle drawn along its way: how long it is for its speed, at most and at least. Where it is seen from, and which ways are
    // right and up there.
    TrailLengths,
    Eye,
    ViewRight,
    ViewUp,
    // Of a text with an outline, a blur or a shadow (styled_text_shader.h).
    TextOutline,
    TextShadow,
    TextReaches,
    TextPlace,
    TextShadowPlace,
    TextBoxPlace,
    TextBoxColor,
};

// Whether the player gives the role's parameters only to a pass over particles. No default: a new role fails -Werror=switch until
// it is here.
constexpr bool onlyForParticles(Role role)
{
    switch (role) {
    case Role::FacingRight:
    case Role::FacingUp:
    case Role::FacingForward:
    case Role::SheetFrames:
    case Role::TrailLengths:
    case Role::Eye:
    case Role::ViewRight:
    case Role::ViewUp:
        return true;
    case Role::Material:
    case Role::Mvp:
    case Role::MvpInverse:
    case Role::EffectMvp:
    case Role::EffectMvpInverse:
    case Role::Model:
    case Role::ModelInverse:
    case Role::ViewProjection:
    case Role::ViewProjectionInverse:
    case Role::TextureProjection:
    case Role::TextureProjectionInverse:
    case Role::NormalModel:
    case Role::FrameRotation:
    case Role::FrameTranslation:
    case Role::Resolution:
    case Role::TexelSize:
    case Role::ReductionScale:
    case Role::Screen:
    case Role::Pointer:
    case Role::PointerLast:
    case Role::PointerState:
    case Role::Parallax:
    case Role::Time:
    case Role::FrameTime:
    case Role::Sound:
    case Role::Color4:
    case Role::Color:
    case Role::Alpha:
    case Role::Brightness:
    case Role::TextOutline:
    case Role::TextShadow:
    case Role::TextReaches:
    case Role::TextPlace:
    case Role::TextShadowPlace:
    case Role::TextBoxPlace:
    case Role::TextBoxColor:
    case Role::Bones:
        return false;
    }
    return false;
}

// Whether a pass without particles is given what is written for such a parameter; any other of them is left at nothing there.
constexpr bool keepsWritten(Role role) { return role == Role::Eye || role == Role::ViewRight || role == Role::ViewUp; }

// The SPIR-V specification's numbers.
namespace spv {
enum : std::uint32_t {
    OpLine = 8, OpExtInst = 12, OpTypePointer = 32, OpConstant = 43, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61, OpStore = 62,
    OpCopyMemory = 63, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpDecorate = 71, OpMemberDecorate = 72, OpVectorShuffle = 79,
    OpCompositeExtract = 81, OpCompositeInsert = 82, OpCopyObject = 83, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImageSampleDrefImplicitLod = 89, OpImageSampleDrefExplicitLod = 90, OpImageFetch = 95, OpImageGather = 96, OpImageDrefGather = 97,
    OpLoopMerge = 246, OpLabel = 248, OpBranchConditional = 250, OpSwitch = 251, OpReturnValue = 254,
    Block = 2, Location = 30, Binding = 33, Offset = 35,
    Input = 1, Uniform = 2, Output = 3,
};
} // namespace spv

// Calls visit(operation, its words) for each instruction; false where the words are not as expected.
template <class Visit> bool eachInstruction(const std::vector<std::uint32_t>& words, Visit&& visit)
{
    if (words.size() < 5) return false;
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16;
        if (count == 0 || at + count > words.size()) return false;
        visit(words[at] & 0xffff, std::span(words.data() + at, count));
        at += count;
    }
    return true;
}

// Whether the instruction's word there is a number, not an id, which it could be taken for.
bool isLiteral(std::uint32_t op, std::size_t word)
{
    using namespace spv;
    switch (op) {
    case OpLine:
    case OpLoopMerge:
        return true;
    case OpExtInst:
        return word == 4;
    case OpVariable:
        return word == 3;
    case OpLoad:
    case OpCompositeExtract:
    case OpBranchConditional:
        return word > 3;
    case OpVectorShuffle:
    case OpCompositeInsert:
        return word > 4;
    case OpCopyMemory:
        return word > 2;
    case OpSwitch:
        return word > 2 && word % 2 == 1;
    case OpImageSampleImplicitLod:
    case OpImageSampleExplicitLod:
    case OpImageFetch:
        return word == 5;
    case OpImageSampleDrefImplicitLod:
    case OpImageSampleDrefExplicitLod:
    case OpImageGather:
    case OpImageDrefGather:
        return word == 6;
    default:
        return false;
    }
}

struct ProgramReads {
    std::vector<bool> parameters;
    // By slot, the pictures it samples.
    std::array<bool, kSlots> textures{};
    // Of the parameters the vertex stage alone reads, each and the id it is reached by there.
    std::vector<std::pair<std::size_t, std::uint32_t>> byVertexOnly;
    // Those of them that show in nothing (reachesPicture()), once Builder::showsInNothing() was asked.
    std::optional<std::set<std::size_t>> unseen;
    // The words were as expected.
    bool sure = true;
};
// Which of the program's parameters either stage reads, as its SPIR-V has it: one declared and read only where a switch is off,
// as g_Time in the stock pulse and shake effects while they follow the sound, is not. Where the words are not as expected: every
// parameter, no picture, and not `sure`.
ProgramReads readsOf(const we::Program& program)
{
    using namespace spv;
    ProgramReads out{std::vector<bool>(program.parameters.size(), false)};
    std::vector<bool>& read = out.parameters;
    std::map<std::uint32_t, std::size_t> byOffset;
    for (std::size_t i = 0; i < program.parameters.size(); ++i) byOffset.emplace(program.parameters[i].offset, i);
    const auto all = [&] { return ProgramReads{std::vector<bool>(program.parameters.size(), true), {}, {}, {}, false}; };
    for (const std::vector<std::uint32_t>* words : {&program.vertex, &program.fragment}) {
        std::set<std::uint32_t> blocks;
        std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>> offsets;
        std::map<std::uint32_t, std::uint32_t> uniformPointers;
        std::map<std::uint32_t, std::uint32_t> variables;
        std::map<std::uint32_t, std::uint32_t> constants;
        std::map<std::uint32_t, std::uint32_t> bindings;
        struct Use {
            std::uint32_t base;
            std::optional<std::uint32_t> member;
            std::uint32_t result = 0;
        };
        std::vector<Use> uses;
        const bool whole = eachInstruction(*words, [&](std::uint32_t op, std::span<const std::uint32_t> w) {
            const std::size_t count = w.size();
            if (op == OpDecorate && count >= 3 && w[2] == Block) blocks.insert(w[1]);
            if (op == OpDecorate && count >= 4 && w[2] == Binding) bindings[w[1]] = w[3];
            if (op == OpMemberDecorate && count >= 5 && w[3] == Offset) offsets[w[1]][w[2]] = w[4];
            if (op == OpTypePointer && count >= 4 && w[2] == Uniform) uniformPointers[w[1]] = w[3];
            if (op == OpVariable && count >= 4 && w[3] == Uniform) variables[w[2]] = w[1];
            if (op == OpConstant && count >= 4) constants[w[2]] = w[3];
            if ((op == OpAccessChain || op == OpInBoundsAccessChain) && count >= 4) {
                uses.push_back({w[3], count >= 5 ? std::optional(w[4]) : std::nullopt, w[2]});
            }
            if ((op == OpLoad || op == OpCopyObject) && count >= 4) uses.push_back({w[3], std::nullopt});
            if (op == OpCopyMemory && count >= 3) uses.push_back({w[2], std::nullopt});
            if (op == OpFunctionCall) {
                for (std::size_t i = 4; i < count; ++i) uses.push_back({w[i], std::nullopt});
            }
        });
        if (!whole) return all();
        for (const Use& use : uses) {
            const auto variable = variables.find(use.base);
            if (variable == variables.end()) {
                const auto bound = bindings.find(use.base);
                if (bound == bindings.end()) continue;
                for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                    out.textures[slot] = out.textures[slot] || bound->second == shader_layout::textureBinding(slot);
                }
                continue;
            }
            const auto pointee = uniformPointers.find(variable->second);
            if (pointee == uniformPointers.end() || !blocks.contains(pointee->second)) continue;
            const auto index = use.member ? constants.find(*use.member) : constants.end();
            if (index == constants.end()) return all();
            const auto& members = offsets[pointee->second];
            const auto offset = members.find(index->second);
            if (offset == members.end()) return all();
            const auto parameter = byOffset.find(offset->second);
            if (parameter == byOffset.end()) return all();
            read[parameter->second] = true;
            if (words == &program.vertex) out.byVertexOnly.emplace_back(parameter->second, use.result);
            else std::erase_if(out.byVertexOnly, [&](const auto& each) { return each.first == parameter->second; });
        }
    }
    return out;
}

// Whether what the vertex stage reads by the id `from` goes on to where its vertices lie or to anything the fragment stage reads:
// the stock image shaders work out for every layer which way it is seen from, and only a lit one uses it. True where that is not
// plain from the words.
bool reachesPicture(const we::Program& program, std::uint32_t from)
{
    using namespace spv;
    // Whether one of the ids from that word on is among `ids`.
    const auto names = [](std::uint32_t op, std::span<const std::uint32_t> w, std::size_t first, const std::set<std::uint32_t>& ids) {
        for (std::size_t i = first; i < w.size(); ++i) {
            if (!isLiteral(op, i) && ids.contains(w[i])) return true;
        }
        return false;
    };
    std::map<std::uint32_t, std::uint32_t> locations, base;
    std::set<std::uint32_t> outputs, carries{from};
    const bool whole = eachInstruction(program.vertex, [&](std::uint32_t op, std::span<const std::uint32_t> w) {
        if (op == OpDecorate && w.size() >= 4 && w[2] == Location) locations[w[1]] = w[3];
        if (op == OpVariable && w.size() >= 4 && w[3] == Output) outputs.insert(w[2]);
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && w.size() >= 4) base[w[2]] = base.contains(w[3]) ? base[w[3]] : w[3];
    });
    bool unclear = !whole;
    // Again while it spreads, as a loop may carry it back.
    for (std::size_t before = 0; before != carries.size() && !unclear;) {
        before = carries.size();
        bool body = false;
        (void)eachInstruction(program.vertex, [&](std::uint32_t op, std::span<const std::uint32_t> w) {
            body = body || op == OpLabel;
            if (!body) return;
            const auto carried = [&](std::size_t first) { return names(op, w, first, carries); };
            if (op == OpStore && w.size() >= 3) {
                if (carries.contains(w[2])) carries.insert(base.contains(w[1]) ? base[w[1]] : w[1]);
            } else if (op == OpFunctionCall || op == OpCopyMemory || op == OpBranchConditional || op == OpSwitch || op == OpReturnValue) {
                unclear = unclear || carried(1);
            } else if (w.size() >= 4 && carried(3)) {
                carries.insert(w[2]);
            }
        });
    }
    if (unclear) return true;
    std::set<std::uint32_t> reached;
    for (const std::uint32_t output : outputs) {
        if (!carries.contains(output)) continue;
        const auto location = locations.find(output);
        if (location == locations.end()) return true;
        reached.insert(location->second);
    }
    std::set<std::uint32_t> taken;
    bool read = false;
    const bool all = eachInstruction(program.fragment, [&](std::uint32_t op, std::span<const std::uint32_t> w) {
        if (op == OpDecorate && w.size() >= 4 && w[2] == Location && reached.contains(w[3])) taken.insert(w[1]);
        // Its own outputs are numbered from 0 as well.
        if (op == OpVariable && w.size() >= 4 && w[3] != spv::Input) taken.erase(w[2]);
        if (op == OpLoad || op == OpAccessChain || op == OpInBoundsAccessChain || op == OpFunctionCall || op == OpCopyMemory) {
            read = read || names(op, w, 1, taken);
        }
    });
    return read || !all;
}

// "g_AudioSpectrum32Right" is 32 bands of the right's; true for the right.
std::optional<std::pair<std::size_t, bool>> soundBands(std::string_view name)
{
    constexpr std::string_view prefix = "g_AudioSpectrum";
    if (!name.starts_with(prefix)) return std::nullopt;
    name.remove_prefix(prefix.size());
    for (const std::size_t count : {16, 32, 64}) {
        const std::string digits = std::to_string(count);
        if (!name.starts_with(digits)) continue;
        const std::string_view side = name.substr(digits.size());
        if (side == "Left" || side == "Right") return std::pair{count, side == "Right"};
    }
    return std::nullopt;
}

// "g_Texture3Resolution" is slot 3's.
std::optional<std::uint32_t> resolutionSlot(std::string_view name)
{
    constexpr std::string_view prefix = "g_Texture";
    constexpr std::string_view suffix = "Resolution";
    if (!name.starts_with(prefix) || !name.ends_with(suffix) || name.size() <= prefix.size() + suffix.size()) return std::nullopt;
    const std::string_view digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    std::uint32_t slot = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') return std::nullopt;
        slot = slot * 10 + std::uint32_t(c - '0');
        if (slot >= kSlots) return std::nullopt;
    }
    return slot;
}

Role roleOf(std::string_view name)
{
    if (name == "g_ModelViewProjectionMatrix") return Role::Mvp;
    if (name == "g_ModelViewProjectionMatrixInverse") return Role::MvpInverse;
    if (name == "g_EffectModelViewProjectionMatrix") return Role::EffectMvp;
    if (name == "g_EffectModelViewProjectionMatrixInverse") return Role::EffectMvpInverse;
    if (name == "g_ModelMatrix" || name == "g_AltModelMatrix") return Role::Model;
    if (name == "g_ModelMatrixInverse") return Role::ModelInverse;
    if (name == "g_ViewProjectionMatrix" || name == "g_AltViewProjectionMatrix") return Role::ViewProjection;
    if (name == "g_ViewProjectionMatrixInverse") return Role::ViewProjectionInverse;
    if (name == "g_EffectTextureProjectionMatrix") return Role::TextureProjection;
    if (name == "g_EffectTextureProjectionMatrixInverse") return Role::TextureProjectionInverse;
    if (name == "g_NormalModelMatrix" || name == "g_AltNormalModelMatrix") return Role::NormalModel;
    if (name == "g_Texture0Rotation") return Role::FrameRotation;
    if (name == "g_Texture0Translation") return Role::FrameTranslation;
    if (resolutionSlot(name)) return Role::Resolution;
    if (name == "g_TexelSize") return Role::TexelSize;
    if (name == "g_TextureReductionScale") return Role::ReductionScale;
    if (name == "g_Screen") return Role::Screen;
    if (name == "g_PointerPosition") return Role::Pointer;
    if (name == "g_PointerPositionLast") return Role::PointerLast;
    if (name == "g_PointerState") return Role::PointerState;
    if (name == "g_ParallaxPosition") return Role::Parallax;
    if (name == "g_Time") return Role::Time;
    if (name == "g_Frametime") return Role::FrameTime;
    if (name == "g_Bones") return Role::Bones;
    if (name == "g_OrientationRight") return Role::FacingRight;
    if (name == "g_OrientationUp") return Role::FacingUp;
    if (name == "g_OrientationForward") return Role::FacingForward;
    if (name == "g_RenderVar0") return Role::TrailLengths;
    if (name == "g_RenderVar1") return Role::SheetFrames;
    if (name == "g_EyePosition") return Role::Eye;
    if (name == "g_ViewRight") return Role::ViewRight;
    if (name == "g_ViewUp") return Role::ViewUp;
    if (name == "g_TextOutlineColor") return Role::TextOutline;
    if (name == "g_TextShadowColor") return Role::TextShadow;
    if (name == "g_TextLook") return Role::TextReaches;
    if (name == "g_TextPlace") return Role::TextPlace;
    if (name == "g_TextShadowPlace") return Role::TextShadowPlace;
    if (name == "g_TextBoxPlace") return Role::TextBoxPlace;
    if (name == "g_TextBoxColor") return Role::TextBoxColor;
    if (soundBands(name)) return Role::Sound;
    switch (layersOwn(name)) {
    case LayersOwn::None: break;
    case LayersOwn::Color4: return Role::Color4;
    case LayersOwn::Color: return Role::Color;
    case LayersOwn::Alpha: return Role::Alpha;
    case LayersOwn::Brightness: return Role::Brightness;
    }
    return Role::Material;
}

// The built-in shader whose only use of g_Time is to scroll its texture by these parameters, so that
// with all of them 0 its picture does not move. Only a program read wholly from the install is taken
// for it, and only one that has some of them; any other that declares g_Time is taken to move.
constexpr std::string_view kScrollShader = "genericimage";
constexpr std::string_view kScrollParameters[] = {"g_ScrollX", "g_ScrollY", "g_Scroll2X", "g_Scroll2Y"};

// The part of a sprite-sheet frame, as fractions of its width and of its height, that lies inside its
// picture; nothing when none does. A frame turned other than by quarter turns is not cut.
struct FramePart {
    double u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    bool whole() const { return u0 == 0 && v0 == 0 && u1 == 1 && v1 == 1; }
};

// The s in 0..1 with base + s * step within 0..limit.
std::optional<std::pair<double, double>> within(double base, double step, double limit)
{
    if (step == 0) return base >= 0 && base <= limit ? std::optional(std::pair{0.0, 1.0}) : std::nullopt;
    const double a = (0 - base) / step;
    const double b = (limit - base) / step;
    const double low = std::max(0.0, std::min(a, b));
    const double high = std::min(1.0, std::max(a, b));
    if (!(low < high)) return std::nullopt;
    return std::pair{low, high};
}

std::optional<FramePart> framePart(const TextureFrame& frame, const HeldLevel& picture)
{
    std::optional<std::pair<double, double>> u, v;
    if (frame.uy == 0 && frame.vx == 0) {
        u = within(frame.x, frame.ux, picture.width);
        v = within(frame.y, frame.vy, picture.height);
    } else if (frame.ux == 0 && frame.vy == 0) {
        v = within(frame.x, frame.vx, picture.width);
        u = within(frame.y, frame.uy, picture.height);
    } else {
        return FramePart{};
    }
    if (!u || !v) return std::nullopt;
    return FramePart{u->first, v->first, u->second, v->second};
}

VkFormat vkFormat(TextureFormat format)
{
    switch (format) {
    case TextureFormat::Rgba8:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case TextureFormat::Rg8:
        return VK_FORMAT_R8G8_UNORM;
    case TextureFormat::R8:
        return VK_FORMAT_R8_UNORM;
    case TextureFormat::Bc1:
        return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case TextureFormat::Bc2:
        return VK_FORMAT_BC2_UNORM_BLOCK;
    case TextureFormat::Bc3:
        return VK_FORMAT_BC3_UNORM_BLOCK;
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

VkFormat heldFormat(const TextureShape& shape) { return shape.copied ? VK_FORMAT_BC7_UNORM_BLOCK : vkFormat(shape.format); }

std::string shown(std::string_view name) { return sanitizeForLog(name, 256); }

// `call` names the image in the error, as "SceneRenderer: vkCreateImageView (...)".
VkImageView createImageView(VkDevice device, VkImage image, VkFormat format, std::uint32_t levels, const char* call,
                            VkComponentMapping components = {})
{
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.components = components;
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (const VkResult result = vkCreateImageView(device, &info, nullptr, &view); result != VK_SUCCESS) throwVkFailure(call, result);
    return view;
}

// An effect canvas, but for its extent.
VkImageCreateInfo canvasImageInfo()
{
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = OffscreenTargetManager::kFormat;
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return info;
}

// A picture only ever copied to and sampled.
VkImageCreateInfo sampledImageInfo(VkFormat format, std::uint32_t width, std::uint32_t height, std::uint32_t levels)
{
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = levels;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return info;
}

// Every level of a new image, one of `copies` each, from `staging`; left ready to sample.
void recordLevelCopies(VkCommandBuffer cmd, VkBuffer staging, VkImage image, const std::vector<VkBufferImageCopy>& copies)
{
    const auto levels = std::uint32_t(copies.size());
    VkImageMemoryBarrier barrier = imageLayoutBarrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                                                      VK_ACCESS_TRANSFER_WRITE_BIT);
    barrier.subresourceRange.levelCount = levels;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    vkCmdCopyBufferToImage(cmd, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, copies.data());
    barrier = imageLayoutBarrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier.subresourceRange.levelCount = levels;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &barrier);
}

// Steps canvases grow by, and text pictures are drawn at: a sixteenth of a doubling (4.4%), rounded up so
// neither is short of what it covers. Coarse enough that a zoom dragged in Free mode remakes the
// canvases now and then, not on every move.
constexpr int kScaleSteps = 16;
constexpr std::int16_t kLeastScale = -16 * kScaleSteps;
// Past any layer's own size: what canvases are made at without a target to size them by.
constexpr std::int16_t kMostScale = 16 * kScaleSteps;
// Steps canvases grow past what the views need (19%), so a zoom dragged in remakes them every fifth
// step rather than every one. A layer's own size and the budget's room still bound them (canvasSizes()).
constexpr int kGrowHeadroom = 4;
// A canvas's shorter side is made no shorter than this, unless the layer's own is.
constexpr double kLeastCanvasSide = 64;

std::int16_t scaleStep(double pixelsPerUnit)
{
    if (!(pixelsPerUnit > 0)) return kLeastScale;
    const double step = std::ceil(kScaleSteps * std::log2(pixelsPerUnit) - 1e-6);
    return std::int16_t(std::clamp(step, double(kLeastScale), double(kMostScale)));
}

double pixelsPerUnit(std::int16_t step) { return std::exp2(double(step) / kScaleSteps); }

// kLeastScale and kMostScale as pixels per unit.
constexpr double kLeastPerUnit = 1.0 / 65536;
constexpr double kMostPerUnit = 65536;

using Scale = SceneRenderer::Scale;

// View::canvasScale for the scene canvas placed as `region` says.
Scale canvasScaleOf(const Region& region)
{
    const auto bounded = [](double perUnit) { return perUnit > 0 ? std::clamp(perUnit, kLeastPerUnit, kMostPerUnit) : kLeastPerUnit; };
    return {bounded((region.target.x1 - region.target.x0) / (region.exact.x1 - region.exact.x0)),
            bounded((region.target.y1 - region.target.y0) / (region.exact.y1 - region.exact.y0))};
}

template <class T> std::array<T, 2> largerScale(std::array<T, 2> a, std::array<T, 2> b)
{
    return {std::max(a[0], b[0]), std::max(a[1], b[1])};
}

// Why a scene cannot be drawn laid out as `placement`; nothing when it can.
const char* placementRefusal(const Placement& placement)
{
    if (placement.mode == PositionMode::Tile) return "SceneRenderer: a scene cannot be tiled";
    if (!placementAllowed(placement)) return "SceneRenderer: a zoom or offset outside what Free mode allows";
    return nullptr;
}

// Where one unit along a layer's x axis (0, 1) and y axis (2, 3) lands on the scene canvas.
using Axes = std::array<double, 4>;

// It leaves a picture as it is.
bool plainLook(const Vec3& color, double brightness, double alpha)
{
    return alpha == 1 && std::ranges::all_of(color, [&](double channel) { return channel * brightness == 1; });
}

// Canvas pixels per layer unit for a w x h layer whose units land as `axes` say (nothing: they may
// move, so at its own size), on targets with `x` and `y` pixels per scene unit across and down. One
// figure for both sides, so a canvas pixel stays square; never above `most`, which is at least 1.
double layerScale(const std::optional<Axes>& axes, double x, double y, std::uint32_t w, std::uint32_t h, double most = 1)
{
    if (!axes) return std::min(std::max({x, y, 1.0}), most);
    const Axes& a = *axes;
    const double along = std::max(std::hypot(x * a[0], y * a[1]), std::hypot(x * a[2], y * a[3]));
    const double least = std::min(1.0, kLeastCanvasSide / std::min(w, h));
    return along >= least ? std::min(along, most) : least;
}

std::uint32_t scaledSide(std::uint32_t side, double scale)
{
    return std::uint32_t(std::max(std::lround(side * scale), 1l));
}

// What the user's setting or the system is to fill `slot` with, null for neither.
template <class Kind> const Kind* userTextureAt(const std::vector<UserTexture>& textures, std::uint32_t slot)
{
    return slot < textures.size() ? std::get_if<Kind>(&textures[slot]) : nullptr;
}

// Only the ratio counts.
ChosenShape shapeOf(double width, double height)
{
    const double longest = std::max(std::abs(width), std::abs(height));
    if (!(longest > 0) || !std::isfinite(longest)) return {};
    const auto side = [longest](double length) { return std::uint32_t(std::max(1L, std::lround(std::abs(length) / longest * 65536))); };
    return {side(width), side(height)};
}
// Of a sprite sheet, a frame's.
ChosenShape shapeOf(const we::Texture& texture)
{
    if (!texture.frames) return shapeOf(texture.pictureWidth, texture.pictureHeight);
    const TextureFrame& first = texture.frames->frames.front();
    return shapeOf(std::hypot(first.ux, first.uy), std::hypot(first.vx, first.vy));
}

std::optional<std::size_t> albumAt(const std::vector<UserTexture>& textures, std::uint32_t slot)
{
    return slot < textures.size() ? albumPictureOf(textures[slot]) : std::nullopt;
}

// What every solid layer has for a picture. In place of an album picture that is not there it is none of the author's.
constexpr std::string_view kPlainWhite = "util/white";

// The texture the layer puts in `slot`: its own, else the pass's.
std::optional<std::string> slotTexture(const ImageObject& image, const MaterialPass& pass, std::uint32_t slot)
{
    if (image.instance && slot < image.instance->textures.size() && image.instance->textures[slot]) {
        return image.instance->textures[slot];
    }
    if (slot < pass.textures.size() && pass.textures[slot]) return pass.textures[slot];
    return std::nullopt;
}

std::string mebibytes(std::uint64_t bytes) { return std::format("{:.1f} MiB", double(bytes) / (1 << 20)); }

// A layer's corners in its own units, before scale and rotation: which point of it sits on its origin.
struct Corners {
    double x0, y0, x1, y1;
    bool operator==(const Corners&) const = default;
};
Corners corners(Alignment alignment, double w, double h)
{
    const auto [x0, y0] = cornerOf(alignment, {w, h});
    return {x0, y0, x0 + w, y0 + h};
}

Corners corners(const TextBox& box) { return {box.x0, box.y0, box.x1, box.y1}; }

// What a text layer's effects work over: all it draws, to whole units, with a clear one around. Not its
// picture's rectangle, whose edges move with the size the picture is drawn at.
Corners effectRect(const TextLayout& layout, const TextLook& look)
{
    const TextBox all = layout.covered(look);
    return {std::floor(all.x0) - 1, std::floor(all.y0) - 1, std::ceil(all.x1) + 1, std::ceil(all.y1) + 1};
}

Corners around(const Corners& a, const Corners& b) { return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)}; }

// That with room for a look that moves, its shadow going any way.
Corners roomyRect(const TextLayout& layout, TextLook look)
{
    if (!look.moves) return effectRect(layout, look);
    look.outline = roomFor(look.reach());
    look.blur = 0;
    if (!look.shadow) return effectRect(layout, look);
    const Vec2& off = look.shadow->offset;
    const double x = roomFor(std::abs(off[0])), y = roomFor(std::abs(off[1]));
    look.shadow = {0, {x, y}};
    const Corners there = effectRect(layout, look);
    look.shadow->offset = {-x, -y};
    return around(there, effectRect(layout, look));
}

// The canvas a layer's picture is drawn into for its effects: its own size, each side within what the
// device holds.
std::array<std::uint32_t, 2> canvasSize(const Corners& rect, std::uint32_t maxSide)
{
    const auto side = [&](double length) { return std::uint32_t(std::clamp(std::lround(length), 1l, long(maxSide))); };
    return {side(rect.x1 - rect.x0), side(rect.y1 - rect.y0)};
}

std::array<std::uint32_t, 2> dividedSize(std::array<std::uint32_t, 2> size, std::uint32_t divisor)
{
    return {std::max(size[0] / divisor, 1u), std::max(size[1] / divisor, 1u)};
}

// How large an effect's target is over a layer of that size, as EffectTarget says; `fit` 0 for none.
struct TargetSize {
    std::uint32_t divisor = 1;
    std::uint32_t fit = 0;

    std::array<std::uint32_t, 2> over(std::array<std::uint32_t, 2> layer) const
    {
        const auto size = dividedSize(layer, divisor);
        const std::uint32_t longest = std::max(size[0], size[1]);
        if (fit == 0 || longest <= fit) return size;
        const auto side = [&](std::uint32_t length) { return std::max(std::uint32_t(std::lround(double(length) * fit / longest)), 1u); };
        return {side(size[0]), side(size[1])};
    }
};

// How large a canvas is made for a layer of `layer` size, in its units, drawn at `scale`. A kept one is always as `sizing`
// says: its picture builds up over frames, and resampling it at each change of scale would blur it. So is one made to fit
// a size, which is not the layer's anyway, and which a kept one may be drawn from.
// One under half the layer's size is too, but never larger than the layer's own pictures are made. More of their pixels lie
// under one of its own than one read averages, and its shader reaches the rest by steps in the layer's units: with fewer
// pixels each would cover more, and the steps would skip some.
std::array<std::uint32_t, 2> canvasExtent(std::array<std::uint32_t, 2> layer, const TargetSize& sizing, bool kept, double scale)
{
    const std::array<std::uint32_t, 2> nominal = sizing.over(layer);
    if (kept || sizing.fit != 0) return nominal;
    if (sizing.divisor <= 2) return {scaledSide(nominal[0], scale), scaledSide(nominal[1], scale)};
    return {std::min(nominal[0], scaledSide(layer[0], scale)), std::min(nominal[1], scaledSide(layer[1], scale))};
}

// x left..right and y bottom..top, y up, onto Vulkan's clip space, whose y runs down. Depth is
// flattened to 0.5, so it has no inverse, unless it is to be left as it is.
Transform orthographic(double left, double right, double bottom, double top, bool flat = true)
{
    return translation(-(right + left) / (right - left), (top + bottom) / (top - bottom), flat ? 0.5 : 0) *
           scaling(2 / (right - left), -2 / (top - bottom), flat ? 0 : 1);
}

// The layer's rectangle onto a whole canvas, its top on the canvas's first row.
Transform ontoCanvas(const Corners& c) { return orthographic(c.x0, c.x1, c.y0, c.y1); }

// A canvas's clip space back onto the layer's rectangle, at depth 0.
Transform fromCanvas(const Corners& c)
{
    return translation((c.x0 + c.x1) / 2, (c.y0 + c.y1) / 2, 0) * scaling((c.x1 - c.x0) / 2, -(c.y1 - c.y0) / 2, 1);
}

// The shader that lays a layer's effects' result into the scene, with the layer's blend mode, from
// the install like every image layer's.
constexpr std::string_view kComposeShader = "genericimage2";
// A text layer's words, and the box behind them: the same shader, its switch VERSION giving it the
// colour, brightness and opacity as g_Color4. The picture reads as white of the words' coverage, so
// every blend mode an image layer has works on text.
const MaterialPass kTextPass{.shader = std::string(kComposeShader), .blending = Blending::Translucent, .combos = {{"VERSION", 2}}};
// The words of one that has, or may come to have, an outline, a blur or a shadow; and on the layer's own canvas, without and with the box.
const MaterialPass kStyledTextPass{.shader = kStyledTextShader, .blending = Blending::Translucent};
const MaterialPass kStyledTextOnCanvas{.shader = kStyledTextShader, .blending = Blending::Translucent, .combos = {{"ONCANVAS", 1}}};
const MaterialPass kStyledTextOnBox{.shader = kStyledTextShader, .blending = Blending::Normal, .combos = {{"ONCANVAS", 1}}};
// An effect's bind naming what the layer looked like when the effect began.
constexpr std::string_view kPrevious = "previous";
constexpr std::string_view kTargetPrefix = "_rt_";
// Followed by a layer's id, an underscore and "a" or "b": that layer's two pictures.
constexpr std::string_view kLayerPicturePrefix = "_rt_imageLayerComposite_";
// How many layers may read one another's picture in a row where each stands before the one it reads, which are planned one inside the other.
constexpr std::size_t kMostPictureDepth = 32;
// How many times a scene's passes may read another layer's, as budget() may try each of them alone.
constexpr std::size_t kMostPictureReads = 256;
// Why an effect that reads another layer's picture is left out of a scene that builds.
constexpr std::string_view kNoMemoryForPicture = "it reads the picture of another layer, which there is no graphics memory for";
constexpr std::string_view kMadeTooOften = "it reads the picture of another layer, which would have to be made again too many times for one frame";
constexpr std::string_view kKeepsTooMuch = "it reads the picture of another layer, which would have to be kept from one frame to the next too many times";
constexpr std::string_view kSourceLeftOut = "it reads the picture of another layer, which is left out itself";

// The layer whose picture `name` is; nothing for any other name. INFERRED: seen from another layer both are its finished picture.
std::optional<std::int64_t> layerNamed(std::string_view name)
{
    if (!name.starts_with(kLayerPicturePrefix) || !(name.ends_with("_a") || name.ends_with("_b"))) return std::nullopt;
    name.remove_prefix(kLayerPicturePrefix.size());
    name.remove_suffix(std::min<std::size_t>(name.size(), 2));
    std::int64_t id = 0;
    const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), id);
    return error == std::errc() && end == name.data() + name.size() ? std::optional(id) : std::nullopt;
}

// The glow's own pictures, by the names its built-in materials read them by, each the frame copy's
// size divided by `divisor`. INFERRED (spec_assets.md 4.5, from the names each material reads): the
// materials but the last draw one each, in this order, and _rt_Bloom is what the horizontal blur
// leaves at the eighth size it reads; the last draws onto the frame.
struct GlowTarget {
    std::string_view name;
    std::uint32_t divisor;
};
constexpr GlowTarget kGlowTargets[] = {{"_rt_4FrameBuffer", 4}, {"_rt_8FrameBuffer", 8}, {"_rt_Bloom", 8}};
constexpr std::size_t kGlowPictures = std::size(kGlowTargets);
static_assert(kGlowMaterials.size() == kGlowPictures + 1);

std::array<std::uint32_t, 2> glowSize(std::uint32_t frameWidth, std::uint32_t frameHeight, std::size_t picture)
{
    return dividedSize({frameWidth, frameHeight}, kGlowTargets[picture].divisor);
}

bool holds(const Conditions& conditions, const std::map<std::string, std::int64_t>& combos)
{
    if (conditions.empty()) return true;
    return std::ranges::any_of(conditions, [&](const std::map<std::string, std::int64_t>& wanted) {
        return std::ranges::all_of(wanted, [&](const auto& combo) {
            const auto set = combos.find(combo.first);
            return (set == combos.end() ? 0 : set->second) == combo.second;
        });
    });
}

// When each frame of a timed table of several frames ends, from the table's start; empty for any other texture. An untimed
// table is a particle sheet's, which particles step through themselves; an image layer has nothing to time it by.
std::vector<double> frameEndsOf(const we::Texture& texture)
{
    std::vector<double> out;
    if (!texture.frames || !texture.frames->timed() || texture.frames->frames.size() < 2) return out;
    double end = 0;
    for (const TextureFrame& frame : texture.frames->frames) out.push_back(end += frame.seconds);
    return out;
}

} // namespace

// The frame of a timed table shown at a time, and how long it still is; nothing for one that stands. Empty ends are of what shows its first throughout.
struct SheetShowing {
    std::size_t frame = 0;
    std::optional<double> left;
};
// `run`: a script's word on it, null for none. script_library.js's TextureAnimation finds the frame in the same way.
static SheetShowing sheetShowing(const std::vector<double>& frameEnds, double seconds, const ScriptRun* run)
{
    if (frameEnds.empty()) return {};
    const Playback playback = run != nullptr ? run->playback : Playback{};
    const Playhead head = playhead(sheetTrack(frameEnds.back()), playback, seconds, kSheetTiming);
    const auto next = std::ranges::upper_bound(frameEnds, head.place);
    const std::size_t frame = std::min(std::size_t(next - frameEnds.begin()), frameEnds.size() - 1);
    if (!head.moving) return {frame, std::nullopt};
    const double left = playback.rate > 0 ? frameEnds[frame] - head.place : head.place - (frame > 0 ? frameEnds[frame - 1] : 0);
    return {frame, left / std::abs(playback.rate)};
}

struct SceneRenderer::Uploaded {
    std::string name;
    TextureShape shape;
    std::vector<AllocatedImage> images;
    std::vector<VkImageView> views;
    VkSampler sampler = VK_NULL_HANDLE;
    // Per image: level 0 as stored and as held, for the resolution shaders read.
    std::vector<HeldLevel> stored;
    std::uint32_t pictureWidth = 1;
    std::uint32_t pictureHeight = 1;
    std::optional<TextureFrames> frames;
    // frameEndsOf(): empty for what shows its first frame throughout.
    std::vector<double> frameEnds;
    // What draws into its one image; null for a picture.
    std::unique_ptr<SceneVideo> video;

    SheetShowing showing(double seconds, const ScriptRun* run) const { return sheetShowing(frameEnds, seconds, run); }
    // When the frame shown at `seconds` gives way to the next.
    std::optional<double> nextFrame(double seconds, const ScriptRun* run) const
    {
        const std::optional<double> left = showing(seconds, run).left;
        return left ? sceneMoment(seconds + std::max(*left, 1e-6)) : std::nullopt;
    }
};

// Made by pipelineFor() alone; a draw holds a copy, so what it must set is what the pipeline was made with.
struct SceneRenderer::Pipeline {
    Blend blend{};
    Attachment attachment{};
    Vertices vertices{};
    // Its front face is then dynamic.
    bool cullsBack = false;
    VkPipeline handle = VK_NULL_HANDLE;
};

struct SceneRenderer::Compiled {
    we::Program program;
    // Per parameter of the program.
    std::vector<Role> roles;
    ProgramReads reads;
    bool readsTime = false;
    bool readsSound = false;
    bool readsPointer = false;
    bool readsPointerLast = false;
    bool readsPointerState = false;
    bool readsFrameTime = false;
    bool readsParallax = false;
    // It scales texture coordinates to slot 0's picture within its texture itself: it is a sprite-sheet
    // program with g_Texture0Rotation. The built-in shaders declare that always and apply it only
    // as sprite sheets, so having it is not enough.
    bool placesPicture = false;
    // The parameters whose all being 0 leaves g_Time without effect; nothing when it always has one.
    std::optional<std::vector<std::uint32_t>> timeFactors;
    std::vector<Pipeline> pipelines;

    bool followsPointer() const { return readsPointer || readsPointerLast || readsPointerState; }
};

// Whether something is on; and whether scripts may turn it on by themselves while they run.
struct SceneRenderer::Switch {
    Resolved<bool> on;
    bool byScripts = false;
};

// A scene object a drawn layer is, or descends from.
struct SceneRenderer::Node {
    Resolved<Vec3> origin;
    Resolved<Vec3> scale;
    Resolved<Vec3> angles;
    Switch visible;
    // How far the camera parallax shifts it, one without a parent; one with moves with that.
    Resolved<Vec2> depth;
    // An earlier node.
    std::optional<std::size_t> parent;
    // TextObject::anchor; nothing for one that never keeps to a side of the screen.
    std::optional<Resolved<std::string>> anchor;
    // Its skeleton, in m_puppets; and the point of its parent's it is pinned to, by its place in the parent puppet's attachments.
    std::optional<std::size_t> puppet;
    std::optional<std::size_t> pin;
    // Its place in Scene::objects, where scripts are told of that point.
    std::optional<std::size_t> told;
    // The nearest layer above it that what descends from it is drawn into, in m_effectLayers.
    std::optional<std::size_t> group;
    // As pose() left it: its transform with its ancestors'; how far of it the camera parallax and the sides of the screen moved them all, which is
    // no place in the scene but how it is seen; and of that the latter, by its own anchor or else the nearest of theirs.
    Transform world;
    Vec2 shift{};
    Vec2 kept{};
    // As showNodes() left it: whether its ancestors are all visible, or the layer it is drawn into is made; whether it is too; how far from the scene's plane it lies (its
    // ancestors' turns and scales not counted); whether it is drawn, being visible and near enough itself; and whether it or
    // one that descends from it is, so that where it stands matters.
    mutable bool above = true;
    mutable bool visibleHere = true;
    mutable double z = 0;
    mutable bool shown = true;
    mutable bool carries = true;
};

// A layer's skeleton, posed by its animation layers at the scene's time: what its draws are bent by, and what the layers
// pinned to it hang from.
struct SceneRenderer::PuppetLayer {
    struct Played {
        const PuppetAnimation* animation = nullptr;
        Track track;
        Resolved<bool> visible;
        // Multiplies the playback's own where it is not written plainly (playbackOf(const AnimationLayer&)).
        Resolved<double> rate;
        Resolved<double> blend;
        bool additive = false;
        // As the scene has it play; and a script's word on it, null for none.
        Playback made;
        const ScriptRun* run = nullptr;

        // The most loops a turn is looked for in; and how near whole frames counts as whole, which takes in the rounding of
        // a length written as a fraction and stays far below a frame.
        static constexpr int kMaxTurnLoops = 1000;
        static constexpr double kTurnSlack = 1e-9;
        // A rate its keyframes alone give, which the time decides: the playhead has moved by its sum over the time since
        // the playback's start, whenever and however often the scene is drawn.
        struct Swept {
            // A time and the sum from the scene's start to it: the last asked for, so that a frame sums only since; and the
            // playback's start, which a script may move.
            std::pair<double, double> to{0, 0};
            std::pair<double, double> start{0, 0};
            // How long the keyframes' values take to come round again, so that the sum over one turn stands for every
            // whole one. Nothing for a length that comes round only after more than kMaxTurnLoops loops.
            std::optional<double> turn;
            // The sum over one turn, and the SettingValues::changes() it was taken at.
            std::optional<std::pair<std::uint64_t, double>> turnSum;
        };
        // Any other rate changes only when a setting or a script changes it: what pose() last took up, the playback said,
        // the factor the field gave it then, and how it plays from there.
        struct Taken {
            std::optional<Playback> said;
            double by = 1;
            Playback going;
        };
        mutable std::variant<Taken, Swept> follows;
        static std::variant<Taken, Swept> followsOf(const Resolved<double>& rate)
        {
            const Source& source = rate.field().source;
            if (rate.scripted() || !(std::holds_alternative<Animation>(source) || std::holds_alternative<BoundAndAnimated>(source))) return Taken{};
            const Animation& keys = *animationOf(source);
            Swept out;
            // Unscripted, it plays from the start at rate 1, so Stepped its nth frame is at fmod(n, period): the values
            // come round after the fewest loops that are whole frames.
            const double period = trackOf(keys).period();
            if (keys.mode == PlayMode::Single || keys.startPaused || !(keys.fps > 0) || !(period > 0)) return out;
            // A turn under one frame is none: sum() would divide by it.
            for (int loops = 1; loops <= kMaxTurnLoops; ++loops) {
                const double frames = loops * period;
                const double whole = std::round(frames);
                const double turn = whole / keys.fps;
                if (whole < 1 || !std::isfinite(turn) || std::abs(frames - whole) > kTurnSlack) continue;
                out.turn = turn;
                break;
            }
            return out;
        }

        // How it plays, and the time to read that playback at.
        struct Course {
            Playback playback;
            double seconds = 0;
        };

        // The factor the rate field gives the playback.
        double by(const Moment& at) const
        {
            return fixed(rate.field()) ? 1 : std::clamp(valueAt(rate, at), -kMaxPlaybackRate, kMaxPlaybackRate);
        }
        // Swept: the playback said, read at its start plus the rate's sum since. Otherwise as last taken up, from where it
        // stood when the field's factor last changed, unless a script or the scene's start had it play otherwise since.
        Course course(const Moment& at) const
        {
            const Playback& said = this->said();
            if (auto* swept = std::get_if<Swept>(&follows))
                return {said, said.at + sum(*swept, at.settings, at.seconds, swept->to) - sum(*swept, at.settings, said.at, swept->start)};
            const Taken& taken = std::get<Taken>(follows);
            const double factor = by(at);
            const auto scaled = [&](Playback playback) {
                playback.rate = std::clamp(playback.rate * factor, -kMaxPlaybackRate, kMaxPlaybackRate);
                return Course{playback, at.seconds};
            };
            if (!taken.said || *taken.said != said || at.seconds < taken.going.at) return scaled(said);
            if (factor == taken.by || !taken.going.playing) return {taken.going, at.seconds};
            return scaled({true, playhead(track, taken.going, at.seconds, kPuppetTiming).place, at.seconds, said.rate});
        }
        // What pose() does with how it plays at `at`.
        Course take(const Moment& at)
        {
            const Course out = course(at);
            if (auto* taken = std::get_if<Taken>(&follows)) *taken = {said(), by(at), out.playback};
            return out;
        }
        const Playback& said() const { return run != nullptr ? run->playback : made; }
        // Where it stands at `at`. Moving only while its rate is not 0 then; the rate field's own keyframes wake it.
        Playhead head(const Moment& at) const
        {
            static_assert(kPuppetTiming == KeyframeTiming::Continuous, "a swept playhead's next step is not in the scene's time");
            const Course now = course(at);
            Playhead out = playhead(track, now.playback, now.seconds, kPuppetTiming);
            out.moving = out.moving && by(at) != 0;
            out.next = at.seconds;
            return out;
        }

        // The factor summed over the scene's time from `from` to `to`, a step at a time: Stepped keyframes hold between
        // their frames, so the sum does not depend on where it is split.
        double sweep(const SettingValues& settings, double from, double to) const
        {
            static_assert(kKeyframeTiming == KeyframeTiming::Stepped, "a sweep steps by nextChange(), which Continuous puts at the time asked for");
            double total = 0;
            for (double at = from; at < to;) {
                const Moment moment{settings, at};
                const auto change = we::nextChange(rate, moment);
                const double until = change && change->seconds > at ? std::min(change->seconds, to) : to;
                total += by(moment) * (until - at);
                at = until;
            }
            return total;
        }
        // From the scene's start to `seconds`, going on from `kept`'s, which it then holds.
        double sum(Swept& s, const SettingValues& settings, double seconds, std::pair<double, double>& kept) const
        {
            if (seconds <= 0) return 0;
            if (seconds < kept.first) kept = {0, 0};
            // With the settings as they are now, which a live change may have moved since the last jump.
            if (s.turn && seconds - kept.first > *s.turn) {
                if (!s.turnSum || s.turnSum->first != settings.changes()) s.turnSum = {settings.changes(), sweep(settings, 0, *s.turn)};
                const double turns = std::floor(seconds / *s.turn);
                kept = {turns * *s.turn, turns * s.turnSum->second};
            }
            kept = {seconds, kept.second + sweep(settings, kept.first, seconds)};
            return kept.second;
        }
    };
    std::shared_ptr<const Puppet> puppet;
    std::vector<Played> played;
    // Where the mesh's middle lies in its layer's units.
    std::array<double, 2> middle{};
    // Of each bone: its pose before any animation (PuppetBone::posed); and as pose() left them, its pose, its place, and
    // that against its place at rest (PuppetBone::unbound) moved out to `middle`, which the shader bends the mesh, laid
    // down in its own space, by.
    std::vector<BonePose> rest;
    std::vector<BonePose> pose;
    std::vector<Mat4> world;
    std::vector<Mat4> skin;
    // Null where none of its bones swings, and where no script asks for any. With either, its places as posed, which `world` is that much off; and
    // whether an animation layer has it.
    std::shared_ptr<PuppetSwing> swing;
    ScriptBones* scripted = nullptr;
    // Its layer's place in Scene::objects.
    std::size_t object = 0;
    std::vector<Mat4> local;
    bool animated = false;
    // Some draw bends its mesh by it.
    bool drawn = false;
    // As showNodes() left it: one of those draws, or a layer pinned to it, is shown.
    mutable bool seen = false;
    // Particles are pinned to it, or under a layer that is: they go on where its bones are, shown or not.
    bool carriesParticles = false;
    // Where they take its picture or its bones themselves.
    std::optional<PuppetPoses> poses;

    // Where that attachment lies on its layer, its bone as posed now.
    Mat4 pinned(std::size_t attachment) const
    {
        const PuppetAttachment& point = puppet->attachments[attachment];
        return translationMatrix(middle[0], middle[1], 0) * world[point.bone] * point.place;
    }
};

// Those one draw takes of what is left to draw: which, as stepParticles() left them; then how many of them fillParticles() wrote for the
// frame being recorded, and the first one's first corner in the buffer.
struct SceneRenderer::ParticleQuads {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t drawn = 0;
    std::uint32_t firstVertex = 0;
};
// What one rope renderer draws, in the space its particles are drawn in.
struct SceneRenderer::ParticleRope {
    ParticleSprite sprite;
    struct Point {
        ParticleVec position;
        // The particle's size, which a rope is twice as wide as.
        double width;
        std::array<float, 4> color;
        // Where it is on the picture, lengthwise.
        double along;
        // Of the part from it to the next point; 0 at the last of a ribbon.
        std::uint32_t pieces;
    };
    // Ribbon after ribbon.
    std::vector<Point> points;
    // Between points, over all ribbons; and pieces besides, were each part divided as it is to be.
    double parts = 0;
    double further = 0;
    ParticleQuads quads;

    void clear()
    {
        points.clear();
        parts = further = 0;
        quads = {};
    }
};
// One system of a particle layer.
struct SceneRenderer::ParticleLayer {
    // The layer's "instanceoverride", which its children take too (INFERRED); nothing for what it does not set.
    struct Values {
        std::array<std::optional<Resolved<Constant>>, kParticleOverrides.size()> given;
        // Those of ParticleObject::unset, which count once a script gives them a value.
        std::bitset<kParticleOverrides.size()> unset;
        // What its scripts have it do; null for none.
        const ScriptParticles* run = nullptr;

        Numbers read(ParticleOverride which, const Moment& at) const
        {
            const auto& value = given[std::size_t(which)];
            if (!value || (unset[std::size_t(which)] && value->given() == nullptr)) return {};
            return valueAt(*value, at);
        }
        double one(ParticleOverride which, const Moment& at) const
        {
            const Numbers read = this->read(which, at);
            return read.count > 0 ? read.values[0] : 1;
        }
        // The count and the lifetime as the file has them.
        ParticleFactors written() const
        {
            const auto first = [this](ParticleOverride which) {
                const auto& value = given[std::size_t(which)];
                return value && !unset[std::size_t(which)] && !value->field().value.empty() ? value->field().value.front() : 1;
            };
            ParticleFactors out;
            out.count = first(ParticleOverride::Count);
            out.lifetime = first(ParticleOverride::Lifetime);
            return out;
        }
        ParticleFactors at(const Moment& at) const
        {
            using enum ParticleOverride;
            ParticleFactors out{one(Alpha, at), one(Size, at), one(Lifetime, at), one(Speed, at), one(Count, at), one(Rate, at), {}, {}, {}, {}};
            // 0 to 1, or as older scenes write it, 0 to 255.
            Numbers read = this->read(Color, at);
            const bool shares = read.count > 0;
            if (!shares) read = this->read(Color255, at);
            if (read.count == 3) {
                const double whole = shares ? 1 : 255;
                out.color = {read.values[0] / whole, read.values[1] / whole, read.values[2] / whole};
            }
            for (std::size_t i = 0; i < kControlPoints; ++i) {
                const Numbers point = this->read(ParticleOverride(std::size_t(Point) + i), at);
                if (point.count == 3) out.points[i] = {point.values[0], point.values[1], point.values[2]};
                const Numbers angle = this->read(ParticleOverride(std::size_t(PointAngle) + i), at);
                if (angle.count == 3) out.angles[i] = {angle.values[0], angle.values[1], angle.values[2]};
            }
            if (run != nullptr) out.run = run->run;
            return out;
        }
    };
    std::size_t node = 0;
    // Shared with the renderer before this one where that ran it; and in m_particles while this is the scene's latest.
    std::shared_ptr<SceneParticles::Running> running;
    // Of a system that particles set off: which of the running one's copies it is all of (ParticleCopies). Its space, factors and points are not used then.
    std::optional<std::size_t> child;
    // Of any other: the layers of those, in their order, in m_particleLayers. One of them stays in the scene, or it does itself.
    std::vector<std::size_t> children;
    // Of any other whose control points, or a child's by way of them, are where its parent's particles are: which that is, in m_particleLayers, and from
    // which of its points on.
    std::optional<std::size_t> parent;
    std::optional<std::size_t> pointsFrom;
    bool leaves = false;
    // One that is only there for what it sets off is not.
    bool draws = true;
    std::shared_ptr<const ParticleSystem> system;
    // Its place in the layer's space.
    Transform place;
    Values values;
    // Where m_particleOwners holds what it is given, as others' control points go by that.
    std::optional<std::size_t> owner;
    // Where it has control points that are not simply its own: those of the systems it is a child of, from the layer's own down to
    // its parent, and then of itself.
    struct Pointed {
        std::shared_ptr<const ParticleSystem> system;
        Transform place;
        // Of one whose points are placed by more than its file, the layer's own or ParticleLayer::pointsFrom, in m_particleOwners.
        std::optional<std::size_t> owner;
    };
    std::vector<Pointed> pointed;
    // What is drawn of it follows these (ParticleNeed); never for one that is not drawn.
    bool followsPointer = false;
    bool hears = false;
    ParticlePoints points;
    // By ParticleLoan, what it and what it sets off take from other layers, in m_lenders.
    std::array<std::optional<std::size_t>, kParticleLoans> lent{};
    // As stepParticles() left them: what it is given, its space against the scene's, that of the space its particles are drawn in as the
    // camera parallax has it, and what it draws.
    ParticleFactors factors;
    ParticleSpace space;
    Transform seen;
    // They are drawn in the scene's own space: they stay there, so its layer's scale and turn are not theirs.
    bool inScene = false;
    ParticleQuads sprites;
    // Of its rope renderers, in order.
    std::vector<ParticleRope> ropes;
    // Of the sprite sheet it is drawn with here, for putToUse().
    std::uint32_t frames = 1;

    const ParticleQuads& quads(const std::optional<std::size_t>& rope) const { return rope ? ropes[*rope].quads : sprites; }
    std::size_t alive() const
    {
        if (!child) return running->motion.alive();
        std::size_t all = 0;
        for (const ParticleCopies::Copy& copy : running->copies.of(*child)) all += copy.motion.alive();
        return all;
    }
    bool goesOn(const Moment& at) const { return running->goesOn(values.at(at)); }
    // Calls `each` for the system, or for each of its copies: with its motion, the space its particles are looked at in, and where in the space they are drawn
    // in that has its origin.
    template <class Each> void eachMotion(Each&& each) const
    {
        const ParticleSpace own = inScene ? ParticleSpace{} : space;
        if (!child) return each(running->motion, own, ParticleVec{});
        for (const ParticleCopies::Copy& copy : running->copies.of(*child)) {
            ParticleSpace there;
            there.heritage = copy.heritage ? &*copy.heritage : nullptr;
            const std::optional<ParticleVec> origin = inScene ? std::optional(ParticleVec{}) : running->copies.originIn(*child, copy, space);
            if (origin) each(copy.motion, there, *origin);
        }
    }
};
// What a system is given whose control points others go by, and that places them by more than its file: `now` as stepParticles() left it. The layer's own
// has `values`, as it may not be run itself.
struct SceneRenderer::ParticleOwner {
    std::optional<ParticleLayer::Values> values;
    ParticleFactors now;
};

// A text layer's picture.
struct SceneRenderer::TextImage : TextPictureShape {
    AllocatedImage image;
    VkImageView view = VK_NULL_HANDLE;
    // What it was drawn at, View::canvasScale's units: what its view needs, or less where there was no
    // room. Kept with no image too, for the next words to start from.
    std::int16_t step = 0;
    // Its pixels until a frame sends them to the image; none once one has.
    AllocatedBuffer staging;
};

// An album picture as held on the GPU; `of` null for none.
struct SceneRenderer::AlbumImage {
    std::shared_ptr<const MediaPicture> of;
    AllocatedImage image;
    VkImageView view = VK_NULL_HANDLE;
    // Its levels until a frame sends them to the image; none once one has.
    AllocatedBuffer staging;
};

struct SceneRenderer::TextLayer {
    std::size_t node = 0;
    // The scene's, for notDrawn().
    std::int64_t object = 0;
    Resolved<std::string> fontName;
    Resolved<std::string> words;
    Resolved<std::string> horizontal;
    Resolved<std::string> vertical;
    Resolved<double> pointSize;
    Resolved<Vec2> padding;
    Resolved<bool> limitWidth;
    Resolved<double> maxWidth;
    Resolved<bool> limitRows;
    Resolved<double> maxRows;
    Resolved<bool> ellipsis;
    Resolved<bool> filled;
    Resolved<Vec3> backgroundColor;
    Resolved<double> backgroundBrightness;
    Resolved<Vec2> spacing;
    Resolved<bool> outline;
    Resolved<double> outlineWidth;
    Resolved<Vec3> outlineColor;
    Resolved<bool> blur;
    Resolved<double> blurRadius;
    Resolved<bool> shadow;
    Resolved<double> shadowRadius;
    Resolved<Vec3> shadowColor;
    Resolved<Vec2> shadowOffset;
    Resolved<double> shadowOpacity;
    // It has an outline, a blur or a shadow, or may come to have one: else it is drawn without, whatever its values.
    bool styled = false;
    // Drawn by the shader for those: one that is styled, and one on a canvas with its box, which only that shader lays under
    // words that are partly clear.
    bool ownShader = false;
    // TextLook::moves, of any it has: keyframes or a script change how far it reaches, or where its shadow lies.
    bool lookMoves = false;
    // `area` stands still while that does. Not of one another layer reads, which shows all of it as large as itself.
    bool areaStands = false;
    // A script writes its words: which of the scripts' fields they are, where the scripts are run; and whether it
    // takes them from the music playing.
    bool scripted = false;
    std::optional<std::size_t> writer;
    bool fromMedia = false;

    // What `layout` was laid out from: the font is TextFonts' number.
    std::size_t font = 0;
    std::string laidWords;
    TextStyle laidStyle;
    TextLayout layout;
    // Of `layout`; no image while that is empty.
    TextImage picture;
    // As lookAt() gives it, and what `picture` and `area` have room for: how the words are painted.
    TextLook look;
    // What the layer's effects work over, as areaFor() gave it: its canvases are of this size, and drawn into by it.
    Corners area{};
    // As showNodes() left it: its picture is drawn, on the layer itself or into what another reads.
    mutable bool seen = false;

    // Where a setting gives no usable name, or no edge, the one written stands.
    std::string_view fontNameAt(const Moment& at) const
    {
        const std::string_view given = valueAt(fontName, at);
        return usableName(given) ? given : std::string_view(fontName.field().value);
    }
    TextStyle styleAt(const Moment& at) const
    {
        const auto edge = [&](const Resolved<std::string>& field, auto read) {
            const auto given = read(valueAt(field, at));
            return given ? *given : read(field.field().value).value_or(TextObject::Edge::Center);
        };
        TextStyle style;
        style.horizontal = edge(horizontal, TextObject::horizontalEdge);
        style.vertical = edge(vertical, TextObject::verticalEdge);
        style.pointSize = valueAt(pointSize, at);
        style.padding = valueAt(padding, at);
        if (valueAt(limitWidth, at)) style.maxWidth = valueAt(maxWidth, at);
        if (valueAt(limitRows, at)) style.maxRows = valueAt(maxRows, at);
        style.ellipsis = valueAt(ellipsis, at);
        style.spacing = valueAt(spacing, at);
        return style;
    }
    TextLook lookAt(const Moment& at) const
    {
        TextLook out;
        if (!styled) return out;
        const bool outlined = valueAt(outline, at), blurred = valueAt(blur, at), shadowed = valueAt(shadow, at);
        if (outlined) out.outline = valueAt(outlineWidth, at);
        if (blurred) out.blur = valueAt(blurRadius, at);
        if (shadowed) out.shadow = {valueAt(shadowRadius, at), valueAt(shadowOffset, at)};
        out.moves = lookMoves && (outlined || blurred || shadowed);
        return out.bounded();
    }
    // For `laid` and `worn`: with room while it moves, and no smaller than the one before while the words stand.
    Corners areaFor(const TextLayout& laid, const TextLook& worn, bool anew) const
    {
        const Corners now = effectRect(laid, worn);
        if (!areaStands) return now;
        if (anew) return roomyRect(laid, worn);
        return around(area, now) == area ? area : around(area, roomyRect(laid, worn));
    }
    // What `worn` is painted with over letters of `own` colour, which without an outline is the outline's too.
    TextColors colorsOf(const TextLook& worn, const Vec3& own, const Moment& at) const
    {
        TextColors out{own, worn.outline > 0 ? valueAt(outlineColor, at) : own, {}};
        if (!worn.shadow) return out;
        const Vec3 cast = valueAt(shadowColor, at);
        out.shadow = {cast[0], cast[1], cast[2], std::max(valueAt(shadowOpacity, at), 0.0)};
        return out;
    }
    Vec3 boxColor(const Moment& at) const { return valueAt(backgroundColor, at) * valueAt(backgroundBrightness, at); }
    // What its canvas holds where nothing of it lies, its letters being of `own` colour: that of what is outermost, wholly clear,
    // so that an effect mixing across the edge leaves no dark rim. With a shadow the words' draw covers it all, and tells which is.
    std::array<double, 4> clearColor(const Vec3& own, const Moment& at) const
    {
        if (boxShown(at)) {
            const Vec3 box = boxColor(at);
            return {box[0], box[1], box[2], 0};
        }
        if (layout.empty()) return {};
        const Vec3 outermost = colorsOf(look, own, at).outline;
        return {outermost[0], outermost[1], outermost[2], 0};
    }
    // The box behind the words shows, with or without any.
    bool boxShown(const Moment& at) const
    {
        return valueAt(filled, at) && layout.box.x1 > layout.box.x0 && layout.box.y1 > layout.box.y0;
    }
};

// What the picture of a text that particles are given off by is made from, as its values have it.
struct SceneRenderer::LentText {
    std::string_view fontName;
    std::string_view words;
    TextStyle style;
    TextLook look;
    // Of words on a box, or with an outline or a shadow: the picture has their colours already.
    struct Paint {
        TextColors words;
        std::optional<ParticleVec> box;
        bool operator==(const Paint&) const = default;
    };
    std::optional<Paint> painted;

    bool operator==(const LentText&) const = default;
};

struct SceneRenderer::Lender {
    std::int64_t object = 0;
    // Its picture is looked at again as it changes.
    bool updates = false;
    std::size_t node = 0;
    std::optional<PathLine> path;
    // Of a sprite sheet that is looked at again, those of its frames (cellsOfFrame()); the one taken now.
    std::vector<ParticlePicture> pictures;
    std::size_t shown = 0;
    std::vector<double> frameEnds;
    const ScriptRun* sheetRun = nullptr;
    // The layer's own.
    Resolved<Vec3> color;
    Resolved<double> brightness;
    // Of a text layer; how many cells its picture may have; what that is made from; and the second of the scene it was last looked at in, whether or not that
    // made one.
    std::optional<TextLayer> text;
    std::size_t mostCells = kMostCells;
    struct Made {
        std::string fontName;
        std::string words;
        TextStyle style;
        TextLook look;
        std::optional<LentText::Paint> painted;

        bool operator==(const LentText& other) const { return LentText{fontName, words, style, look, painted} == other; }
    };
    std::optional<Made> made;
    // Of the text's `layout`, kept while its colours or its look may change without its words.
    std::optional<TextPicture> drawn;
    std::optional<double> looked;
    // As PicturePlan's; of a text as it was last made.
    bool thinned = false;
    bool skips = false;
    // A layer shown gives off particles by its picture (showNodes()).
    mutable bool seen = false;

    // One that gives off particles and is not to change stays as it is.
    bool stands() const { return !updates && !pictures.empty() && !pictures.front().empty(); }
};

// A text whose box the scripts go by: hidden ones, which nothing draws, too.
struct SceneRenderer::BoxedText {
    // In Scene::objects.
    std::size_t place = 0;
    // Laid out for its box alone.
    TextLayer text;
    bool told = false;
};

// What refreshTexts() is to do with one text layer.
struct SceneRenderer::TextPlan {
    // Set when its values ask another layout than the one its picture shows.
    struct Anew {
        std::size_t font = 0;
        std::string words;
        TextStyle style;
        TextLayout layout;
    };
    std::optional<Anew> anew;
    const TextLayout* layout = nullptr;
    TextLook look;
    Corners area{};
    // Its picture is of another layout, or made for a look that reaches less far.
    bool outdated = false;
    // It is of one that reached farther, and stood still since: made again it takes less. And whether it is to be made again for
    // its room alone, at the step it has.
    bool wide = false;
    bool trimmed = false;
    bool shown = false;
    // Its picture's memory and step as they are, the step its view needs, and the one to have.
    std::uint64_t held = 0;
    std::int16_t had = 0;
    std::int16_t need = 0;
    std::int16_t step = 0;

    bool redrawn() const { return outdated || trimmed || step != had; }
};

struct SceneRenderer::Draw {
    struct Slot {
        // Texture: m_textures[index[0]], 0 the placeholder. Frame: the frame drawn so far. Canvas:
        // m_canvases[index[p]], p the parity the draw is recorded with. Glow: the view's glow picture
        // index[0], of kGlowTargets. Text: the picture of m_texts[index[0]]. Album: m_albums' index[0].
        enum class Kind : std::uint8_t { Texture, Frame, Canvas, Glow, Text, Album };
        Kind kind = Kind::Texture;
        std::array<std::size_t, 2> index{};
        // A kept canvas as the effect's steps this frame have left it, not as before them.
        bool stepped = false;
    };
    // Which part of a layer with effects it is; Plain for every draw of a layer without them, and for
    // one with them the layer's own draws, used while none of its effects is shown. Glow: a pass of the
    // scene-wide glow, of no layer.
    enum class Part : std::uint8_t { Plain, Picture, Effect, Compose, Glow };
    // Where its a_Position lands. Scene: through the node's transform and the canvas's placement onto
    // the target. Layer: the layer's rectangle onto its whole canvas. Clip: as written, the quad
    // covering what it draws into.
    enum class Space : std::uint8_t { Scene, Layer, Clip };
    Compiled* compiled = nullptr;
    Pipeline pipeline;
    std::size_t node = 0;
    Part part = Part::Plain;
    Space space = Space::Scene;
    // m_effectLayers' entry for every draw of a layer with effects, and the effect of an Effect draw.
    std::optional<std::size_t> layer;
    std::size_t effect = 0;
    // The one of m_effectLayers whose canvas stands for the target here, while that is made (landing()); nothing for the target.
    std::optional<std::size_t> surface;
    // How many it may land on, which each have their own copy of what is behind it: 1 where it reads none.
    std::uint32_t landings = 1;
    // `pipeline`, but on a canvas that is not as solid as the target it also says how far it covers that.
    Pipeline covering;
    // The layer's rectangle in its own units, before its transform. A full-screen layer's is the canvas;
    // a text layer's follows its words (TextLayer::area) and is not held here.
    Corners rect{0, 0, 1, 1};
    // Of a text layer: m_texts' entry, whose draws have the Clip quad whatever their space; `behind`
    // is the one filling the box behind the words.
    std::optional<std::size_t> text;
    bool behind = false;
    // A full-screen layer's draws place it on the target as it is, not through a node.
    bool fullScreen = false;
    // An Effect draw's canvas, by parity.
    std::array<std::size_t, 2> target{};
    // Effect and Compose draws have one descriptor set per parity: which of the layer's two pictures
    // is the one being drawn on. One reading a kept canvas has those twice over, by the picture its
    // effect's kept canvases are drawn into (EffectLayer::Applied::drawnInto).
    bool parities = false;
    bool readsKept = false;
    // Its quad, or a puppet's mesh; a sprite sheet with a frame reaching past its picture has a quad per frame instead,
    // each cut to the part inside. Its triangles, in m_indices, counting from `firstVertex`.
    std::uint32_t firstVertex = 0;
    bool quadPerFrame = false;
    std::uint32_t firstIndex = 0;
    std::uint32_t indexCount = std::uint32_t(kQuadIndices.size());
    // The skeleton bending its mesh, in m_puppets; nothing for one drawn as it lies.
    std::optional<std::size_t> puppet;
    // Of a particle system, in m_particleLayers: as many quads as it has alive, from the framing's particles, facing so.
    std::optional<std::size_t> particles;
    ParticleSprite facing;
    std::optional<std::size_t> rope;
    // A pass that shows album pictures is a draw for each of those being there or not, as what stands in for one is a texture of
    // another format, a sprite sheet or a canvas; this is the one drawn while of `ofAlbums` just `albums` are, a bit each.
    std::uint8_t ofAlbums = 0;
    std::uint8_t albums = 0;
    bool readsFrame = false;
    // Which copy of the frame drawn so far it reads, if it does: those in a row with the same number share theirs, which the first of them that
    // reads it and is drawn that frame has made (FrameCopies). They are what a particle system's renderers draw by one pass of its material, and show one
    // another no more than the particles of one draw do. What another pass drew, a pass that shows the frame must. 0: its own.
    std::uint32_t sharedCopy = 0;
    std::array<Slot, kSlots> slots{};
    // The sprite sheet in slot 0, whose frame the shader is given; nothing for a plain picture.
    const Uploaded* sheet = nullptr;
    // What a script says of how it plays; null where none can.
    const ScriptRun* sheetRun = nullptr;
    Resolved<double> alpha;
    Resolved<double> brightness;
    Resolved<Vec3> color;
    // Per parameter of the program: which of `constants` the pass sets it by, or -1; and which stands before that once a
    // script has given it a value (EffectPassValues::unset).
    std::vector<std::int32_t> constantOf;
    std::vector<std::int32_t> unsetOf;
    std::vector<Resolved<Constant>> constants;
    // Its block within one frame's uniforms, and its first descriptor set: a sprite sheet has one per
    // image of the sheet, in order.
    VkDeviceSize uniformOffset = 0;
    std::uint32_t firstSet = 0;
    // The sheet's frame, as pose() left it.
    std::size_t frame = 0;

    VkDeviceSize uniformBytes() const { return std::max<VkDeviceSize>(compiled->program.uniformBytes, 16); }
    std::uint32_t sets() const { return sheet ? std::uint32_t(sheet->views.size()) : parities ? (readsKept ? 4 : 2) : 1; }
    std::uint32_t effectSet(std::uint32_t parity, std::uint8_t drawnInto) const { return parity + (readsKept ? 2u * drawnInto : 0u); }
    // The image of slot 0's texture being shown.
    std::uint32_t image() const { return sheet ? sheet->frames->frames[frame].image : 0; }
    // The parameter's value from the pass or the shader's default; `at` for a bound or animated one.
    Values written(std::size_t parameter, const Moment& at) const
    {
        if (unsetOf[parameter] >= 0 && constants[std::size_t(unsetOf[parameter])].given() != nullptr) {
            const Numbers set = valueAt(constants[std::size_t(unsetOf[parameter])], at);
            return set.span();
        }
        if (constantOf[parameter] >= 0) {
            const Numbers set = valueAt(constants[std::size_t(constantOf[parameter])], at);
            return set.span();
        }
        return std::span<const double>(compiled->program.parameters[parameter].defaultValue);
    }
    // Its shader is told where its node stands, as fillUniforms() has it.
    bool usesPlace() const
    {
        return std::ranges::any_of(compiled->roles, [this](Role role) {
            switch (role) {
            case Role::Model:
            case Role::ModelInverse:
            case Role::NormalModel:
                return true;
            case Role::Mvp:
            case Role::MvpInverse:
                return space == Space::Scene && !fullScreen;
            case Role::EffectMvp:
            case Role::EffectMvpInverse:
                return space != Space::Layer && !fullScreen;
            case Role::TextureProjection:
            case Role::TextureProjectionInverse:
                return !fullScreen;
            // Of a particle system's own place, which is always shown with it.
            case Role::FacingRight:
            case Role::FacingUp:
            case Role::FacingForward:
            case Role::SheetFrames:
            case Role::TrailLengths:
            case Role::Eye:
            case Role::ViewRight:
            case Role::ViewUp:
            case Role::TextOutline:
            case Role::TextShadow:
            case Role::TextReaches:
            case Role::TextPlace:
            case Role::TextShadowPlace:
            case Role::TextBoxPlace:
            case Role::TextBoxColor:
            case Role::Material:
            case Role::ViewProjection:
            case Role::ViewProjectionInverse:
            case Role::FrameRotation:
            case Role::FrameTranslation:
            case Role::Resolution:
            case Role::TexelSize:
            case Role::ReductionScale:
            case Role::Screen:
            case Role::Pointer:
            case Role::PointerLast:
            case Role::PointerState:
            case Role::Parallax:
            case Role::Time:
            case Role::FrameTime:
            case Role::Sound:
            case Role::Color4:
            case Role::Color:
            case Role::Alpha:
            case Role::Brightness:
            case Role::Bones:
                return false;
            }
            return false;
        });
    }
    bool movesWithTime(const Moment& at) const
    {
        if (!compiled->readsTime) return false;
        if (!compiled->timeFactors) return true;
        return std::ranges::any_of(*compiled->timeFactors, [&](std::uint32_t parameter) {
            const Values factor = written(parameter, at);
            return std::ranges::any_of(factor.span(), [](double value) { return value != 0; });
        });
    }
};

// Of the videos hidden, how many keep their decoders: those a script goes back and forth between go on at once.
constexpr std::size_t kHiddenDecoders = 2;
// How long one advanceVideos() may wait for the videos it has to open, together, as every screen waits with it. What is not there by then
// is shown by a later frame.
constexpr std::chrono::milliseconds kVideosPatience{150};

struct SceneRenderer::VideoLayer {
    SceneVideo* player = nullptr;
    // Those that sample it, in m_draws.
    std::vector<std::size_t> draws;
    // What a script says of how it plays; null where none can.
    const ScriptRun* run = nullptr;
    // The last advanceVideos() that found it seen.
    std::uint64_t seenAt = 0;
    // That one had no room to decode it.
    bool noRoom = false;
};

struct SceneRenderer::CanvasImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
};

// A picture effects draw into, of a layer's size or a share of it.
struct SceneRenderer::Canvas {
    // In the layer's own units: the size its readers' shaders are told it has.
    std::uint32_t nominalWidth = 0;
    std::uint32_t nominalHeight = 0;
    // As made for what the layer covers on the views' targets (canvasExtent(), canvasSizes()).
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // An effect keeps its picture from frame to frame: it has two of its own, `pictures`, one the
    // effect's steps last left and one as it was before them (EffectLayer::Applied::newest).
    // Otherwise it is `shared`, in m_canvasMemory at `offset`, where
    // other layers' canvases lie too, so its picture lasts only while its layer is being drawn.
    bool kept = false;
    // The effect whose own it is, among its layer's; nothing for the layer's two pictures.
    std::optional<std::size_t> effect;
    // Its nominal size over the layer's.
    TargetSize sizing;
    // Of a kept one: no frame has cleared its pictures since they were made.
    bool blank = false;
    VkDeviceSize offset = 0;
    CanvasImage shared;
    std::array<AllocatedImage, 2> owned;
    std::array<CanvasImage, 2> pictures;
};

// A layer with effects, or whose picture another's draws read, or both. One that takes in what is behind it is there again for each
// earlier layer that reads it, as that is another picture.
struct SceneRenderer::EffectLayer {
    // Between two passes of an effect, besides its draws.
    struct Copy {
        // Canvases by parity.
        std::array<std::size_t, 2> source{};
        std::array<std::size_t, 2> target{};
        // A kept source as the effect's steps this frame have left it, not as before them.
        bool stepped = false;
    };
    struct Step {
        // A draw in m_draws, or a copy.
        std::variant<std::size_t, Copy> what;
    };
    struct Applied {
        Switch visible;
        std::vector<Step> steps;
        // An odd number of its passes draw the layer's next picture, so the one after it reads the
        // other of the layer's two.
        bool flips = false;
        // It reads the frame drawn behind the layer.
        bool readsFrame = false;
        // It reads a kept canvas it also draws, so its picture differs from frame to frame however
        // still the rest is.
        bool feedback = false;
        // It has kept canvases. Their steps run once per scene time, or `timed` once per TimedStep: `steppedTo` is the time they
        // last ran at (nothing: never), and each kept canvas's pictures[newest] is as they left it, the other
        // as it was before. A frame of the same step again draws over pictures[newest] from the other once
        // more; any other frame draws over the other from pictures[newest].
        bool keeps = false;
        // It has feedback, and goes on by g_Frametime.
        bool timed = false;
        std::uint8_t newest = 0;
        std::optional<double> steppedTo;
        // As showNodes() left it.
        mutable bool shown = false;

        // The picture a frame at `seconds`, in `step`, draws its kept canvases into.
        std::uint8_t drawnInto(double seconds, const TimedStep& step) const
        {
            return (timed ? steppedTo && *steppedTo > step.from : steppedTo == seconds) ? newest : 1 - newest;
        }
    };
    // A draw that samples this layer's finished picture, and the layer into whose canvases it draws; nothing: onto the target.
    struct Reader {
        std::size_t draw = 0;
        std::optional<std::size_t> into;
    };
    // Of a composition layer that the layers attached to it are drawn into.
    struct Group {
        // The layer's rectangle, in its units, which its canvas shows.
        Corners rect{0, 0, 1, 1};
        // Its canvas is not as solid as the target, so that the layers are told from what is behind them before anything is done to them.
        bool clear = false;
        // Which of `pictures` they are drawn on: the one from which it ends on the first where it is read, with the effects as they were at
        // the start. Fixed, as layOut() holds that one's memory from the opening on.
        std::uint32_t begins = 0;
        // The copy of what it holds so far, in m_canvases, where one of them reads what is behind it.
        std::optional<std::size_t> backdrop;
        // The first of m_effectLayers to be run once it is open; its own place where there is none before it.
        std::size_t opened = 0;
        // record()'s: `backdrop` is as the canvas is.
        bool copied = false;
    };
    std::size_t node = 0;
    std::int64_t object = 0;
    // As Draw's, while its picture is made.
    std::optional<std::size_t> surface;
    std::optional<Group> group;
    // Of one that passes on what is behind it: the draw, in m_draws, that gives its picture the layer's opacity and colour before the first
    // effect, from one of `pictures` to the other; in a clear group's it first tells the layers from what is behind them.
    std::optional<std::size_t> settle;
    // It is laid in by a blend mode, which shows whatever its effects.
    bool mixes = false;
    // Of a text layer: m_texts' entry.
    std::optional<std::size_t> text;
    // Where its units land on the scene canvas; nothing when a scale may change that.
    std::optional<Axes> axes;
    // Ranges of m_draws: its draws without effects, its picture's, its effects', and the one laying the result in, which one without
    // effects has none of. One that is there for its readers alone has neither the first nor the last.
    std::size_t plainBegin = 0, plainEnd = 0, pictureBegin = 0, pictureEnd = 0, effectsEnd = 0;
    std::optional<std::size_t> compose;
    // The same layer is there before it.
    bool again = false;
    // The two canvases its picture moves between, and the range of m_canvases that is its own.
    std::array<std::size_t, 2> pictures{};
    std::size_t canvasBegin = 0, canvasEnd = 0;
    std::vector<Applied> effects;
    // Its picture reads the frame drawn behind it, whichever effects are shown.
    bool readsFrame = false;
    // Its picture is wanted besides where the layer is laid in: by `readers`.
    bool read = false;
    std::vector<Reader> readers;
    // The last of m_effectLayers to be run while its finished picture is still to be sampled or laid in.
    std::size_t until = 0;
    // As showNodes() left it: something shows by its picture, an effect or its own look; its picture is drawn, for itself or for a reader that
    // is; and `settle` is. The layers of a group that is shown but not made are drawn where it is, cut to its rectangle.
    mutable bool active = false;
    mutable bool made = false;
    mutable bool settled = false;

    // Where a group's layers are drawn.
    std::size_t groupCanvas() const { return pictures[group->begins]; }
    // How often it goes from one of `pictures` to the other, odd or even.
    std::uint32_t flips() const
    {
        std::uint32_t parity = settled;
        for (const Applied& effect : effects) parity ^= std::uint32_t(effect.shown && effect.flips);
        return parity;
    }
    // Which of `pictures` it begins on. One that is read ends on the first whichever effects are shown, as that is the one it holds for its
    // readers; a group by a copy where they are not those of the start.
    std::uint32_t beginsOn() const { return group ? group->begins : read ? flips() : 0; }
    std::uint32_t endsOn() const { return read ? 0 : beginsOn() ^ flips(); }
};

struct SceneRenderer::Framing {
    View view;
    // kUniformSlots frames' worth, each frame written to the place after the one before's.
    AllocatedBuffer uniforms;
    // The same of every particle's four corners, for `particleRoom` of them a frame; nothing until there are some.
    AllocatedBuffer particles;
    std::uint32_t particleRoom = 0;
    // As m_textShortAt, for more room. Only a growth that succeeds clears it: fewer particles do not show that there is memory
    // again. So a later shortage with no such growth in between is deliberately not logged again.
    std::optional<double> particlesShortAt;
    // The place the latest frame was written to, and the batch that last read each place.
    std::uint32_t slot = 0;
    std::array<Device::SubmitTicket, kUniformSlots> slotUse{};
    AllocatedImage frameCopy;
    VkImageView frameCopyView = VK_NULL_HANDLE;
    // With the frame copy when the scene has a glow, drawn or not, so that switching it makes nothing where the
    // copy stays for a layer: its pictures, as kGlowTargets sizes them.
    struct GlowPicture {
        AllocatedImage memory;
        CanvasImage image;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };
    std::array<GlowPicture, kGlowPictures> glow;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;

    std::uint32_t nextSlot() const { return (slot + 1) % kUniformSlots; }
};

struct SceneRenderer::Glow {
    Resolved<bool> on;
    // For Ultra, while `hdr` is on and the scene gives it, this threshold with its feather stands for the normal one.
    Resolved<bool> hdr;
    std::optional<Resolved<double>> hdrThreshold;
    Resolved<double> hdrFeather;
    // In m_draws: one into each of kGlowTargets in turn, then the one onto the frame.
    std::size_t firstDraw = 0;
    // As showNodes() left it.
    mutable bool shown = false;
};

// Freed once every batch in `readBy` has completed: the frames still in flight that drew with it.
struct SceneRenderer::Retired {
    // Canvases not kept, in `memory`.
    std::vector<CanvasImage> images;
    // Kept ones' pictures, each with its own memory.
    std::vector<std::pair<AllocatedImage, CanvasImage>> kept;
    ScratchMemory::Share memory;
    // Text pictures, or only the staging of ones now sent.
    std::vector<TextImage> texts;
    // The same of album pictures.
    std::vector<AlbumImage> albums;
    // A framing's particles, before there were more or far fewer.
    AllocatedBuffer particles;
    // As the budget counts them (countedBytes(), TextImage::bytes(), particleBytes()).
    std::uint64_t bytes = 0;
    std::vector<VkDescriptorPool> pools;
    std::vector<Device::SubmitTicket> readBy;
};

struct SceneRenderer::Showing {
    Switch visible;
    std::optional<std::int64_t> parent;
    // To its parent's bones.
    bool pinned = false;
    // By their place in ImageObject::effects.
    std::vector<Switch> effects;
};
// What some layers ask for in vain, said while one of them may be seen.
struct SceneRenderer::Gap {
    struct Of {
        std::int64_t object = 0;
        // Asker::effects, by their place in Showing::effects.
        std::vector<std::size_t> effects;
    };
    NotDrawn::Kind kind = NotDrawn::Kind::Unknown;
    // Said only while this is on too; nothing: always.
    std::optional<Switch> on;
    // Nothing: said whatever is seen.
    std::optional<std::vector<Of>> of;
};

// The constructor's work: what to draw, read, compiled, budgeted and uploaded.
class SceneRenderer::Builder {
public:
    Builder(SceneRenderer& r, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
            const std::optional<FirstTarget>& first, GiveWay& giveWay, std::uint64_t memoryLimit, TextureResolution textures,
            const PictureCopies* copies = nullptr, std::span<const Setting> settings = {}, SceneScripting* scripting = nullptr,
            const ChosenTextureReader& chosen = {}, const SceneVideoMeans& videos = {})
        : r(r), m_files(files), m_giveWay(giveWay), m_scripts(SceneScripts::scriptsOf(scene)), m_reached(reachedBy(m_scripts)),
          m_scene(asScriptsSee(scene)), m_compiler(compiler), m_copies(copies), m_first(first),
          m_memoryLimit(memoryLimit), m_resolution(textures), m_givenSettings(settings), m_scripting(scripting),
          m_chosen(chosen), m_videoMeans(videos)
    {
        if (r.m_device == nullptr) {
            constexpr std::uint32_t kAny = std::numeric_limits<std::uint32_t>::max();
            m_limits.maxVertexOutputComponents = m_limits.maxFragmentInputComponents = kAny;
            m_limits.maxUniformBufferRange = m_limits.maxVertexInputAttributes = m_limits.maxImageDimension2D = kAny;
            return;
        }
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(r.m_device->physicalDevice(), &properties);
        m_limits = properties.limits;
    }

    void build()
    {
        resolveObjects();
        canvas();
        firstScale();
        startScripts();
        openSounds();
        for (const SceneObject& object : m_scene.objects) {
            planLayer(object, false);
            m_giveWay.step();
        }
        const std::vector<std::size_t> pinned = pinnedForScripts();
        // One read by a layer before it was planned with that one.
        std::ranges::sort(m_plans, {}, [this](const LayerPlan& plan) { return m_rank[placeOf(*plan.object)]; });
        // compileAhead() plans no texts, though layers may read them.
        if (r.m_device != nullptr) dropUnread();
        glow();
        noteUnfilled();
        if (r.m_scripts) r.m_scripts->watch(r.m_particles);
        m_giveWay.step();
        if (r.m_device == nullptr) return;
        findGaps();
        const BudgetPlan plan = budget();
        settle();
        upload(plan);
        r.m_canvasRoom = m_memoryLimit - m_decoderBytes - std::min(r.m_textureMemory.held, m_textureRoom);
        r.m_countedRoom = m_budgetedCanvases + r.m_textReserve;
        createCanvases();
        m_giveWay.step();
        geometry();
        r.makeStill();
        report();
        r.m_posed = false;
        // What the renderer before ran and this does not is dropped with that renderer, and no longer counts for the scripts.
        if (r.m_particles) r.m_particles->systems = std::move(m_running);
        if (r.m_swings) {
            std::map<std::int64_t, std::shared_ptr<PuppetSwing>> puppets;
            for (const Swinging& each : m_swinging) puppets.emplace(each.object, each.motion);
            for (Swinging& each : m_swinging) r.m_puppets[each.puppet].swing = std::move(each.motion);
            r.m_swings->puppets = std::move(puppets);
        }
        for (PuppetLayer& puppet : r.m_puppets) puppet.scripted = r.m_scripts ? r.m_scripts->bones(puppet.object) : nullptr;
        for (const std::size_t place : pinned) r.m_nodes[m_node.at(m_scene.objects[place].id)].told = place;
    }

private:
    struct Parsed {
        std::optional<TextureFile> file;
        // Its compressed copy, where it is held as one.
        std::optional<PictureCopy> copy;
        std::string error;
        // It is the package's own, not the user's or the install's.
        bool packaged = false;
        // It is a video: `file` then only describes the picture it is drawn into, and it is `unopened` until playerOf().
        bool video = false;
        std::optional<VideoFile> unopened;
        std::unique_ptr<SceneVideo> player;
    };
    // Where a pass's slot is filled from. Canvas: a layer plan's own canvas, by parity until flatten()
    // and then m_canvases'. Glow: the glow picture canvas[0]. Text: the picture of m_texts[canvas[0]]. Album: the album
    // picture canvas[0]. Clear: nothing, which is seen as that. Layer: the finished picture of the scene's object canvas[0], until flatten().
    struct Source {
        enum class Kind { Placeholder, Texture, Frame, Canvas, Glow, Text, Album, Clear, Layer };
        Kind kind = Kind::Placeholder;
        // Texture: into m_parsed.
        std::optional<std::size_t> parsed;
        std::array<std::size_t, 2> canvas{};
        // As Draw::Slot's.
        bool stepped = false;
    };
    // One pass that will be drawn, before its textures are uploaded.
    struct Pending {
        const SceneObject* object = nullptr;
        const ImageObject* image = nullptr;
        const MaterialPass* pass = nullptr;
        // An effect's own values for its pass, which outrank the material's.
        const std::map<std::string, Field<Constant>>* constants = nullptr;
        // EffectPassValues::unset.
        const std::map<std::string, Field<Constant>>* unset = nullptr;
        Compiled* compiled = nullptr;
        Blend blend = Blend::Replace;
        Attachment attachment = Attachment::Target;
        Draw::Part part = Draw::Part::Plain;
        Draw::Space space = Draw::Space::Scene;
        // Of a full-screen layer: its rectangle is the scene's canvas, and its pictures cover it as placed.
        bool fullScreen = false;
        std::array<Source, kSlots> slots{};
        std::array<std::size_t, 2> target{};
        bool parities = false;
        std::size_t effect = 0;
        // As Draw's.
        std::uint8_t ofAlbums = 0;
        std::uint8_t albums = 0;
        std::optional<std::size_t> text;
        bool behind = false;
        // The puppet whose mesh its picture is drawn on, instead of the layer's rectangle.
        const Puppet* mesh = nullptr;
        // As Draw's.
        std::optional<std::size_t> particles;
        ParticleSprite facing;
        std::optional<std::size_t> rope;
        std::uint32_t sharedCopy = 0;
        bool cullsBack = false;
        // The layer's opacity and colour are given to what comes of it by EffectLayer::settle.
        bool looksLater = false;
        // Set by flatten() for every pass of a layer with effects.
        std::optional<std::size_t> layer;
        // Set by flatten(), as Draw's; and that it has a Draw::covering of its own.
        std::optional<std::size_t> surface;
        std::uint32_t landings = 1;
        bool covers = false;

        bool readsFrame() const
        {
            return std::ranges::any_of(slots, [](const Source& s) { return s.kind == Source::Kind::Frame; });
        }
        // Picture: the layer's, cut as its texture holds it. Whole: the layer's rectangle with all of
        // texture 0. Clip: what it draws into, whole.
        enum class Quad { Picture, Whole, Clip };
        Quad quad() const
        {
            if (space == Draw::Space::Clip || text) return Quad::Clip;
            return part == Draw::Part::Compose ? Quad::Whole : Quad::Picture;
        }
    };
    // A canvas of a layer's: one of its two pictures, or one of an effect's own targets. In the
    // layer's own units.
    struct CanvasPlan {
        std::uint32_t width = 1;
        std::uint32_t height = 1;
        bool kept = false;
        // The effect it serves, whose canvases not kept share memory with the other effects' of the
        // layer, each effect's being free once it has run; nothing for the layer's two pictures.
        std::optional<std::size_t> effect;
        TargetSize sizing;
    };
    // What a layer with effects is besides them: how its picture is drawn and where it lies.
    struct Subject {
        const ImageObject& image;
        bool fullScreen = false;
        bool passthrough = false;
        Corners rect{0, 0, 1, 1};
        std::optional<std::size_t> text;
        // A puppet's: its picture goes through the effects as it is, and the result is laid in on the mesh, as the effects'
        // masks are painted on the picture.
        const Puppet* mesh = nullptr;
        // Its material's, in order; pass(i, blendMode) is the i-th ready to draw, as layerPass() gives one.
        std::vector<const MaterialPass*> passes;
        // Layers are attached to it to be drawn into its canvas.
        bool gathers = false;
        // Its blend mode or its colour shows with no effect too.
        bool showsAlone = false;
        std::function<std::expected<std::vector<Pending>, std::string>(std::size_t, std::int64_t)> pass;
    };
    struct AppliedPlan {
        const EffectInstance* instance = nullptr;
        std::vector<Pending> draws;
        // A draw by its place in `draws`, or a copy between the layer plan's canvases.
        std::vector<std::variant<std::size_t, EffectLayer::Copy>> steps;
        bool flips = false;
        bool readsFrame = false;
        bool feedback = false;
    };
    // An image layer as it will be drawn.
    struct LayerPlan {
        const SceneObject* object = nullptr;
        // Nothing shows it: it is there for those that read its picture alone.
        bool forOthers = false;
        std::vector<Pending> plain;
        // With effects, which are those that build, or for another layer to read.
        std::vector<Pending> picture;
        // With effects, or where it gathers or shows without any.
        std::optional<Pending> compose;
        // The layers attached to it are drawn into its canvas, over a copy of what is behind it or, without `copies`, over nothing.
        bool gathers = false;
        bool copies = true;
        // As Subject's.
        bool showsAlone = false;
        // Its opacity or colour is, or may come to be, another than its picture has: EffectLayer::settle gives it.
        bool looks = false;
        // It has a canvas whether or not it has effects.
        bool acts() const { return gathers || showsAlone; }
        std::vector<AppliedPlan> effects;
        // The layer's two pictures first.
        std::vector<CanvasPlan> canvases;
        std::optional<Axes> axes;
        std::optional<std::size_t> text;
        // Of a text layer: what the budget counts its words' picture at.
        std::uint64_t textReserve = 0;

        // Whether its own picture, before any effect, reads the frame.
        bool pictureReadsFrame() const { return std::ranges::any_of(picture, &Pending::readsFrame); }
        // What its canvases kept from frame to frame take.
        std::uint64_t keptBytes() const
        {
            std::uint64_t bytes = 0;
            for (const CanvasPlan& c : canvases) bytes += c.kept ? 2 * std::uint64_t(c.width) * c.height * 4 : 0;
            return bytes;
        }
        template <class Fn> void eachPending(Fn&& fn) const
        {
            for (const Pending& p : plain) fn(p);
            for (const Pending& p : picture) fn(p);
            for (const AppliedPlan& e : effects) {
                for (const Pending& p : e.draws) fn(p);
            }
            if (compose) fn(*compose);
        }
    };
    // `fn(place)` for each layer whose picture the pass reads, by that layer's place in the scene's objects.
    template <class Fn> static void eachRead(const Pending& pending, Fn&& fn)
    {
        for (const Source& source : pending.slots) {
            if (source.kind == Source::Kind::Layer) fn(source.canvas[0]);
        }
    }
    static bool readsLayer(const Pending& pending)
    {
        return std::ranges::contains(pending.slots, Source::Kind::Layer, &Source::kind);
    }
    // What fills a pass's slots: a texture by name (parse()), a source already decided, or one of the system's that is not shown.
    struct SlotNames {
        std::array<std::optional<std::string>, kSlots> names{};
        std::array<std::optional<Source>, kSlots> given{};
        std::array<bool, kSlots> systemTexture{};
    };
    // How many ways there are for the two album pictures (albumPictureOf()) to be there, one bit for each.
    static constexpr std::uint8_t kAlbumSets = 1 << 2;
    static Source albumSource(std::size_t which) { return {Source::Kind::Album, std::nullopt, {which, which}}; }

    // Of something refused for `reason`.
    NotDrawn::Kind kindFor(std::string_view reason, NotDrawn::Kind otherwise) const
    {
        const bool video = std::ranges::any_of(m_parsed, [&](const Parsed& parsed) { return parsed.video && !parsed.error.empty() && reason.contains(parsed.error); });
        return video ? NotDrawn::Kind::Video : otherwise;
    }

    void refuse(const SceneObject& object, std::string reason)
    {
        const NotDrawn::Kind kind = kindFor(reason, NotDrawn::Kind::Layer);
        r.m_notDrawn.push_back({.kind = kind, .object = object.id, .what = std::move(reason), .about = aboutOf(kind)});
    }

    void dropEffect(const SceneObject& object, const EffectInstance& effect, std::string_view reason)
    {
        r.m_notDrawn.push_back({kindFor(reason, NotDrawn::Kind::Effect), object.id, shown(effect.file) + ": " + std::string(reason),
                                std::size_t(&effect - lookOf(object)->effects.data())});
    }

    // Every effect of the layer, which then draws as it would without them; its picture stays for those that read it.
    void dropEffects(LayerPlan& plan, std::string_view reason)
    {
        for (const AppliedPlan& applied : plan.effects) dropEffect(*plan.object, *applied.instance, reason);
        plan.effects.clear();
        plan.gathers = plan.showsAlone = false;
        std::erase_if(plan.canvases, [](const CanvasPlan& canvas) { return canvas.effect.has_value(); });
    }
    // The same of one that has no picture.
    void dropPicture(LayerPlan& plan, std::string_view reason)
    {
        dropEffects(plan, reason);
        m_pictures.at(plan.object->id).why = std::format("whose own picture cannot be made: {}", reason);
        plan.picture.clear();
        plan.canvases.clear();
    }

    // A pass that reads the frame has blended with it in its own shader, so it replaces what it covers.
    static Blend blendFor(const Pending& pass, Blending blending)
    {
        return pass.readsFrame() ? Blend::Replace : blendOf(blending);
    }
    static Blend blendOf(Blending blending)
    {
        return blending == Blending::Translucent ? Blend::Alpha : blending == Blending::Additive ? Blend::Add : Blend::Replace;
    }

    void resolveObjects()
    {
        m_byId = objectsById(m_scene);
        m_read = layersNamed();
        findGathering();
    }

    // The nearest layer it is attached to, through any others, for which `with` holds.
    template <class With> const SceneObject* above(const SceneObject& object, With&& with) const
    {
        for (std::optional<std::int64_t> id = object.parent; id;) {
            const SceneObject* const at = m_byId.at(*id);
            if (with(*at)) return at;
            id = at->parent;
        }
        return nullptr;
    }

    // Into m_gathering, m_gathers and m_rank.
    void findGathering()
    {
        const std::size_t count = m_scene.objects.size();
        std::vector<bool> would(count);
        for (std::size_t place = 0; place < count; ++place) would[place] = wouldGather(m_scene.objects[place]);
        m_gathering.assign(count, std::nullopt);
        m_gathers.assign(count, false);
        std::vector<std::vector<std::size_t>> within(count);
        std::vector<std::size_t> outside;
        for (const SceneObject& object : m_scene.objects) {
            const SceneObject* const in = above(object, [&](const SceneObject& at) { return would[placeOf(at)]; });
            if (in != nullptr) m_gathering[placeOf(object)] = placeOf(*in);
            (in != nullptr ? within[placeOf(*in)] : outside).push_back(placeOf(object));
            const bool drawn = std::holds_alternative<ImageObject>(object.content) || std::holds_alternative<TextObject>(object.content) ||
                               std::holds_alternative<ParticleObject>(object.content);
            if (in != nullptr && drawn) m_gathers[placeOf(*in)] = true;
        }
        m_rank.assign(count, 0);
        std::size_t next = 0;
        const auto rank = [&](this const auto& self, std::size_t place) -> void {
            std::ranges::for_each(within[place], self);
            m_rank[place] = next++;
        };
        std::ranges::for_each(outside, rank);
    }
    // It is a composition layer that does something to what is attached to it together. INFERRED: the post-processing layer, which Wallpaper
    // Engine does not name for this, holds no others.
    bool wouldGather(const SceneObject& object) const
    {
        const auto* const image = std::get_if<ImageObject>(&object.content);
        const Model* const model = image != nullptr ? modelOf(*image) : nullptr;
        if (model == nullptr || !model->composition()) return false;
        return image->blendMode != 0 || looksOwn(object, *image) || m_read.contains(object.id) || std::ranges::any_of(image->effects, [&](const EffectInstance& effect) {
            return !fixed(effect.visible) || effect.visible.value || switchOf(object, effect).byScripts;
        });
    }
    // The field is, or may come to be, another than `plain`.
    template <class T> bool differs(const SceneObject& object, const Field<T>& field, const T& plain, const char* name) const
    {
        return !fixed(field) || field.value != plain || scriptMayMove(object, name);
    }
    bool tinted(const SceneObject& object, const ImageObject& image) const
    {
        return differs(object, image.brightness, 1.0, "brightness") || differs(object, image.color, Vec3{1, 1, 1}, "color");
    }
    // It has, or may come to have, another opacity or colour than its picture's.
    bool looksOwn(const SceneObject& object, const ImageObject& image) const { return tinted(object, image) || differs(object, image.alpha, 1.0, "alpha"); }

    // The settings as constructed, at the scene's start: for what is decided once.
    Moment start() const { return {r.m_settings, 0}; }

    // `field` as the renderer reads it from here on. It must be the scene's own, not a copy: its address says which
    // of the scripts' fields it is.
    template <class T> Resolved<T> live(const Field<T>& field) const
    {
        const auto place = m_places.find(&field);
        if (place == m_places.end()) return {field, r.m_settings};
        return {field, r.m_settings, r.m_scripts->given(place->second), r.m_scripts->run(place->second)};
    }

    // `field` turns a layer or an effect on, which scripts may do besides by `reached`; or by starting its animation, which they
    // find by a name anywhere in the scene.
    Switch switchOf(const Field<bool>& field, bool reached) const
    {
        return {live(field), reached || hasScript(field) || (animationOf(field) != nullptr && scriptsMention("getAnimation"))};
    }
    Switch switchOf(const SceneObject& object) const { return switchOf(object.visible, scriptMayMove(object, "visible")); }
    Switch switchOf(const SceneObject& object, const EffectInstance& effect) const
    {
        const bool held = scriptsMention("getEffect") || scriptsMention("effects") || scriptsMention("thisObject");
        return switchOf(effect.visible, held && scriptsReach(object) && scriptsMention("visible"));
    }

    // Whether some script has `word` anywhere in its text or properties. Looked for once, as it is asked for every layer.
    bool scriptsMention(const std::string& word) const
    {
        const auto [held, fresh] = m_mentioned.try_emplace(word);
        if (fresh) held->second = std::ranges::any_of(m_scripts, [&](const auto& script) { return script.script.contains(word) || script.properties.contains(word); });
        return held->second;
    }

    // The layers scripts can take hold of, told from their text, as compileAhead() runs none: those with a script of their own,
    // which it may hand to another; and those looked up by a name or id written out in quotes, or all, where one script of
    // the scene reaches layers in any other way.
    struct Reached {
        bool all = false;
        std::set<std::size_t> own;
        std::set<std::string> names;
    };
    static Reached reachedBy(const std::vector<SceneScripts::Written>& scripts)
    {
        Reached out;
        for (const SceneScripts::Written& script : scripts) {
            if (script.target.owner != ScriptTarget::Owner::Scene) out.own.insert(script.target.object);
            const std::string_view text = script.script;
            for (const std::string_view way : {"enumerateLayers", "getChildren", "getParent"}) out.all = out.all || text.contains(way);
            constexpr std::string_view kLookup = "getLayer";
            for (std::size_t at = text.find(kLookup); at != text.npos && !out.all; at = text.find(kLookup, at + 1)) {
                std::string_view rest = text.substr(at + kLookup.size());
                // These give numbers.
                if (rest.starts_with("Count") || rest.starts_with("Index")) continue;
                if (rest.starts_with("ByID")) rest.remove_prefix(4);
                const auto next = [&rest] {
                    rest.remove_prefix(std::min(rest.find_first_not_of(" \t\r\n"), rest.size()));
                    const char c = rest.empty() ? '\0' : rest.front();
                    if (!rest.empty()) rest.remove_prefix(1);
                    return c;
                };
                const bool called = next() == '(';
                const char quote = next();
                const std::size_t end = rest.find_first_of("\"'\\\n");
                if (!called || (quote != '"' && quote != '\'') || end == rest.npos || rest[end] != quote) {
                    out.all = true;
                    break;
                }
                const std::string_view name = rest.substr(0, end);
                rest.remove_prefix(end + 1);
                if (next() == ')') out.names.emplace(name);
                else out.all = true;
            }
        }
        return out;
    }
    bool scriptsReach(const SceneObject& object) const { return scriptsReach(object, placeOf(object)); }
    bool scriptsReach(const SceneObject& object, std::size_t place) const
    {
        return m_reached.all || m_reached.own.contains(place) || m_reached.names.contains(object.name) || m_reached.names.contains(std::to_string(object.id));
    }
    std::size_t placeOf(const SceneObject& object) const { return std::size_t(&object - m_scene.objects.data()); }
    // Whether a script may change the layer's scale or angles, `name`. One that is missed is drawn blurred once enlarged, and
    // one taken for changing costs canvases of the layer's full size.
    bool scriptMayMove(const SceneObject& object, const std::string& name) const
    {
        if (scriptsReach(object) && (scriptsMention(name) || (name == "angles" && scriptsMention("rotateObjectSpace")))) return true;
        return std::ranges::any_of(m_scripts, [&, place = placeOf(object)](const SceneScripts::Written& script) {
            return script.target.owner == ScriptTarget::Owner::Layer && script.target.object == place && script.target.name == name;
        });
    }

    // Runs the scripts for the first time, so that what is planned below is planned with their values; or goes on
    // with those given.
    void startScripts()
    {
        if (m_scripting != nullptr) r.m_media = m_scripting->media;
        if (r.m_device == nullptr || m_scripts.empty()) return;
        if (m_scripting == nullptr) {
            r.m_notDrawn.push_back({NotDrawn::Kind::ScriptsStopped, std::nullopt, {}});
            return;
        }
        std::shared_ptr<SceneScripts>& scripts = m_scripting->scripts;
        r.m_scriptPictures = scriptPictures();
        std::optional<SceneScripts::Places> places;
        if (scripts) places = scripts->places(m_scene);
        const bool fresh = !places;
        if (fresh) {
            SceneScripts::Setup setup{.program = m_scripting->program, .language = m_scripting->language, .sizes = scriptSizes(), .cutBy = m_gathering, .pictures = r.m_scriptPictures, .puppets = {}, .skeletons = {}, .storage = m_scripting->storage};
            for (std::size_t place = 0; place < m_scene.objects.size(); ++place) {
                const auto* image = std::get_if<ImageObject>(&m_scene.objects[place].content);
                const Puppet* mesh = image != nullptr ? meshOf(*image) : nullptr;
                if (mesh == nullptr || mesh->bones.empty()) continue;
                for (const auto& [i, animation] : playedBy(*image, *mesh)) {
                    setup.puppets.push_back({place, i, trackOf(*animation), playbackOf(image->animationLayers[i]), animation->name});
                }
                if (scriptsReach(m_scene.objects[place], place) && (scriptsMention("Bone") || scriptsMention("hitBox"))) setup.skeletons.push_back(skeletonOf(place, *image, *mesh));
            }
            setup.canvas = {double(r.m_canvasWidth), double(r.m_canvasHeight)};
            setup.screen = m_first ? Vec2{double(m_first->width), double(m_first->height)} : setup.canvas;
            scripts = std::make_shared<SceneScripts>(m_scene, m_givenSettings, std::move(setup));
            scripts->setMedia(m_scripting->media);
            places = scripts->places(m_scene);
        }
        r.m_scripts = scripts;
        if (places) m_places = std::move(*places);
        boxTexts();
        if (!fresh) return;
        r.tellTextBoxes();
        m_giveWay.await([&](std::stop_token stop) {
            using Clock = std::chrono::steady_clock;
            for (const Clock::time_point until = Clock::now() + m_scripting->wait; !scripts->ready() && !stop.stop_requested();) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now());
                if (left.count() <= 0) return;
                scripts->update(m_scripting->seconds, std::min(left, std::chrono::milliseconds(50)));
            }
        });
    }

    // Once the scripts have said what is to begin with them.
    void openSounds()
    {
        if (m_scripting == nullptr || !SceneSounds::any(m_scene)) return;
        std::shared_ptr<SceneSounds>& sounds = m_scripting->sounds;
        if (!sounds || !sounds->goesWith(r.m_scripts)) {
            sounds = std::make_shared<SceneSounds>(m_scene, m_files, m_givenSettings, r.m_scripts, m_places, m_scripting->seconds, m_giveWay);
        }
        r.m_sounds = sounds;
    }

    // Whether the scripts are to know the layer's size: if one of them reads any; or it has one of its own that may have a cursor event,
    // as the pointer is found over a layer by its size.
    bool sizeCounts(const SceneObject& object) const { return scriptsMention("size") || mayHearPointer(object); }
    bool mayHearPointer(const SceneObject& object) const
    {
        return std::ranges::any_of(m_scripts, [place = placeOf(object)](const SceneScripts::Written& script) {
            return script.target.owner != ScriptTarget::Owner::Scene && script.target.object == place && script.script.contains("cursor");
        });
    }

    // The layers pinned to a puppet whose place counts for scripts, by their own place in the scene: as the pointer is to find that layer or one below
    // it, or they ask for the bones or attachments of such a one.
    std::vector<std::size_t> pinnedForScripts()
    {
        std::set<std::size_t> out;
        for (const SceneObject& object : m_scene.objects) {
            if (!r.m_scripts) break;
            const bool counts = mayHearPointer(object) || r.m_scripts->bones(placeOf(object)) != nullptr || (scriptsMention("getAttachment") && scriptsReach(object));
            for (const SceneObject* at = &object; counts && at != nullptr; at = at->parent ? m_byId.at(*at->parent) : nullptr) {
                if (!at->attachment.empty() && r.m_nodes[node(*at)].pin) out.insert(placeOf(*at));
            }
        }
        return {out.begin(), out.end()};
    }

    // SceneScripts::Setup::sizes: of the layers only their picture gives one.
    std::vector<std::optional<Vec2>> scriptSizes()
    {
        std::vector<std::optional<Vec2>> out;
        for (const SceneObject& object : m_scene.objects) {
            auto& size = out.emplace_back();
            const auto* const image = std::get_if<ImageObject>(&object.content);
            const Model* const model = image != nullptr ? modelOf(*image) : nullptr;
            if (model == nullptr || image->size || model->size || model->fullscreen || model->projectLayer) continue;
            if (m_gathers[placeOf(object)]) {
                // As rectOf() has it, for the pointer over what it cuts off.
                size = layerSize(*image).value_or(Vec2{double(r.m_canvasWidth), double(r.m_canvasHeight)});
            } else if (sizeCounts(object)) {
                size = layerSize(*image);
            }
        }
        return out;
    }

    // SceneScripts::Setup::pictures, of the kinds a script asks for. A layer whose picture the user chooses is listed whatever it
    // shows now, as another may be chosen while the scripts run; one that shows none of a kind and never will is not.
    SceneScripts::Setup::Pictures scriptPictures()
    {
        SceneScripts::Setup::Pictures out;
        const bool sheets = scriptsMention("getTextureAnimation"), videos = scriptsMention("getVideoTexture");
        if (!sheets && !videos) return out;
        // Into out.sheets, nothing for one there is no room for: of them all, so that the scripts' first request keeps within its bounds.
        std::map<std::size_t, std::optional<std::size_t>> placeOfSheet;
        std::size_t room = kMaxTextureFrames;
        std::vector<std::size_t> without;
        // Into out.videos, by the picture and the settings that choose it: layers share a video only while they always would.
        std::map<std::pair<std::optional<std::size_t>, std::string>, std::size_t> placeOfVideo;
        for (const SceneObject& object : m_scene.objects) {
            const auto* image = std::get_if<ImageObject>(&object.content);
            if (image == nullptr || !reachable(object)) continue;
            const std::size_t place = placeOf(object);
            const std::string chosenBy = pictureSettings(*image);
            const std::optional<std::size_t> shown = shownPicture(*image);
            const we::Texture* const picture = parsedTexture(shown);
            if (sheets) {
                std::vector<double> ends = picture != nullptr ? frameEndsOf(*picture) : std::vector<double>();
                if (!ends.empty() && ends.back() > 0) {
                    const auto [known, fresh] = placeOfSheet.try_emplace(*shown);
                    if (fresh && ends.size() <= room) {
                        room -= ends.size();
                        known->second = out.sheets.size();
                        out.sheets.push_back({{}, std::move(ends)});
                    }
                    if (known->second) {
                        out.sheets[*known->second].layers.push_back(place);
                    } else {
                        out.sheetsLeftOut.push_back(place);
                        without.push_back(place);
                    }
                } else if (!chosenBy.empty()) {
                    without.push_back(place);
                }
            }
            const bool video = shown && m_parsed[*shown].video;
            if (!videos || (!video && chosenBy.empty())) continue;
            const SceneVideo* const player = video ? playerOf(*shown) : nullptr;
            if (video && player == nullptr) out.videosLeftOut.push_back(place);
            const auto [known, fresh] = placeOfVideo.try_emplace({video ? shown : std::nullopt, chosenBy}, out.videos.size());
            if (fresh) out.videos.push_back({{}, player != nullptr ? player->length() : 0, player != nullptr ? shown : std::nullopt});
            out.videos[known->second].layers.push_back(place);
        }
        if (!without.empty()) out.sheets.push_back({std::move(without), {}});
        return out;
    }

    // The settings whose file may be the picture the layer's first pass draws in slot 0; empty for none.
    std::string pictureSettings(const ImageObject& image) const
    {
        const Model* const model = modelOf(image);
        const auto material = model != nullptr ? m_scene.materials.find(model->material) : m_scene.materials.end();
        std::string out;
        const auto add = [&](const std::vector<UserTexture>& textures) {
            if (const auto* const by = userTextureAt<SettingTexture>(textures, 0)) out += by->setting + '\n';
        };
        if (image.instance) add(image.instance->userTextures);
        if (material != m_scene.materials.end() && !material->second.passes.empty()) add(material->second.passes.front().userTextures);
        return out;
    }

    // Into r.m_boxedTexts.
    void boxTexts()
    {
        for (const SceneObject& object : m_scene.objects) {
            const auto* const text = std::get_if<TextObject>(&object.content);
            if (text == nullptr || !text->error.empty() || !sizeCounts(object)) continue;
            if (auto read = textWithFont(*text)) r.m_boxedTexts.push_back({placeOf(object), std::move(*read)});
        }
    }

    // Of a text's switches: a setting, keyframes, its own script or any other's may turn it on.
    bool mayBeOn(const Field<bool>& field, const char* name) const
    {
        return !fixed(field) || field.value || hasScript(field) || scriptsMention(name);
    }

    TextLayer fieldsOf(const TextObject& text) const
    {
        TextLayer out;
        out.fontName = live(text.font);
        out.horizontal = live(text.horizontal);
        out.vertical = live(text.vertical);
        out.words = live(text.words);
        out.pointSize = live(text.pointSize);
        out.padding = live(text.padding);
        out.limitWidth = live(text.limitWidth);
        out.maxWidth = live(text.maxWidth);
        out.limitRows = live(text.limitRows);
        out.maxRows = live(text.maxRows);
        out.ellipsis = live(text.ellipsis);
        out.filled = live(text.opaqueBackground);
        out.backgroundColor = live(text.backgroundColor);
        out.backgroundBrightness = live(text.backgroundBrightness);
        out.spacing = live(text.spacing);
        out.outline = live(text.outline);
        out.outlineWidth = live(text.outlineWidth);
        out.outlineColor = live(text.outlineColor);
        out.blur = live(text.blur);
        out.blurRadius = live(text.blurRadius);
        out.shadow = live(text.shadow);
        out.shadowRadius = live(text.shadowRadius);
        out.shadowColor = live(text.shadowColor);
        out.shadowOffset = live(text.shadowOffset);
        out.shadowOpacity = live(text.shadowOpacity);
        out.styled = mayBeOn(text.outline, text_keys::kOutline) || mayBeOn(text.blur, text_keys::kBlur) || mayBeOn(text.shadow, text_keys::kShadow);
        const auto moves = [this](const auto& field, const char* name) { return animationOf(field) != nullptr || hasScript(field) || scriptsMention(name); };
        out.lookMoves = moves(text.outlineWidth, text_keys::kOutlineWidth) || moves(text.blurRadius, text_keys::kBlurRadius) ||
                        moves(text.shadowRadius, text_keys::kShadowRadius) || moves(text.shadowOffset, text_keys::kShadowOffset);
        out.scripted = text.writtenByScript();
        if (const auto place = m_places.find(&text.words); place != m_places.end()) out.writer = place->second;
        out.fromMedia = text.writtenFromMedia();
        return out;
    }

    // Its fields and the font it starts with, or why there is none.
    std::expected<TextLayer, std::string> textWithFont(const TextObject& text)
    {
        if (!r.m_fonts) r.m_fonts = std::make_unique<TextFonts>();
        // A setting or a script may name another font while the scene runs.
        if ((!fixed(text.font) || hasScript(text.font) || scriptsMention("font")) && !r.m_files) r.m_files = m_files.duplicate();
        TextLayer out = fieldsOf(text);
        const auto font = r.m_fonts->font(m_files, std::string(out.fontNameAt(start())));
        if (!font) return std::unexpected(font.error());
        out.font = *font;
        return out;
    }

    // Parents first; the scene reader refuses loops.
    std::size_t node(const SceneObject& object)
    {
        if (const auto known = m_node.find(object.id); known != m_node.end()) return known->second;
        std::optional<std::size_t> parent;
        if (object.parent) parent = node(*m_byId.at(*object.parent));
        Node made{live(object.origin), live(object.scale), live(object.angles), switchOf(object), live(object.parallaxDepth), parent};
        if (const auto* image = std::get_if<ImageObject>(&object.content)) made.puppet = puppetLayer(object, *image);
        if (const auto* text = std::get_if<TextObject>(&object.content);
            text != nullptr && (!fixed(text->anchor) || TextObject::screenSide(text->anchor.value) || scriptMayMove(object, "anchor"))) {
            made.anchor = live(text->anchor);
            r.m_keepsToSides = true;
            if (fixed(text->anchor) && made.anchor->given() == nullptr && !scriptMayMove(object, "anchor")) {
                m_alwaysAt.emplace(r.m_nodes.size(), *TextObject::screenSide(text->anchor.value));
            }
        }
        if (const std::optional<std::size_t> on = parent ? r.m_nodes[*parent].puppet : std::nullopt; on && !object.attachment.empty()) {
            const auto& attachments = r.m_puppets[*on].puppet->attachments;
            const auto found = std::ranges::find(attachments, object.attachment, &PuppetAttachment::name);
            if (found != attachments.end()) made.pin = std::size_t(found - attachments.begin());
        }
        r.m_nodes.push_back(std::move(made));
        r.m_posed = false;
        return m_node.emplace(object.id, r.m_nodes.size() - 1).first->second;
    }

    // we::puppetOf() of the layer's model.
    std::expected<std::shared_ptr<const Puppet>, std::string> puppetOf(const ImageObject& image) const
    {
        const Model* model = modelOf(image);
        return model != nullptr ? we::puppetOf(m_scene, *model) : nullptr;
    }

    // The mesh the layer's picture is drawn on; null for its rectangle.
    const Puppet* meshOf(const ImageObject& image) const
    {
        const auto puppet = puppetOf(image);
        return puppet ? puppet->get() : nullptr;
    }

    // Its animation layers that play one of its puppet's animations, in order, by their place among its own.
    std::vector<std::pair<std::size_t, const PuppetAnimation*>> playedBy(const ImageObject& image, const Puppet& puppet) const
    {
        std::vector<std::pair<std::size_t, const PuppetAnimation*>> out;
        for (std::size_t i = 0; i < image.animationLayers.size(); ++i) {
            const auto& id = image.animationLayers[i].animation;
            if (const PuppetAnimation* animation = id ? puppet.animation(*id) : nullptr) out.emplace_back(i, animation);
        }
        return out;
    }

    SceneScripts::Setup::Skeleton skeletonOf(std::size_t place, const ImageObject& image, const Puppet& puppet)
    {
        SceneScripts::Setup::Skeleton out{.layer = place, .middle = middleOf(image), .bones = {}};
        const PuppetSwing motion(puppet.bones);
        for (std::size_t i = 0; i < puppet.bones.size(); ++i) {
            const PuppetBone& bone = puppet.bones[i];
            out.bones.push_back({bone.name, bone.parent, bone.posed, std::nullopt, motion.yields(i)});
        }
        for (const PuppetVertex& vertex : puppet.vertices) {
            // INFERRED: what a bone moves is what goes by it the most.
            const std::size_t bone = vertex.bones[std::size_t(std::ranges::max_element(vertex.weights) - vertex.weights.begin())];
            const ParticleVec at = applied(puppet.bones[bone].unbound, {vertex.position[0], vertex.position[1], vertex.position[2]}, 1);
            auto& box = out.bones[bone].box;
            if (!box) box = {at[0], at[1], at[0], at[1]};
            box = {std::min((*box)[0], at[0]), std::min((*box)[1], at[1]), std::max((*box)[2], at[0]), std::max((*box)[3], at[1])};
        }
        return out;
    }
    // Where its mesh has its middle, in the layer's units. Not full-screen: puppetOf() gives such a layer no mesh.
    std::array<double, 2> middleOf(const ImageObject& image)
    {
        const Corners rect = rectOf(image, false);
        return {(rect.x0 + rect.x1) / 2, (rect.y0 + rect.y1) / 2};
    }

    // In m_puppets, for a layer whose puppet has a skeleton.
    std::optional<std::size_t> puppetLayer(const SceneObject& object, const ImageObject& image)
    {
        auto read = puppetOf(image);
        if (!read || *read == nullptr || (*read)->bones.empty()) return std::nullopt;
        const std::shared_ptr<const Puppet> puppet = std::move(*read);
        PuppetLayer made;
        made.puppet = puppet;
        made.middle = middleOf(image);
        for (const PuppetBone& bone : puppet->bones) {
            made.rest.push_back(poseOf(bone.posed));
            made.world.push_back(bone.parent ? made.world[*bone.parent] * bone.bind : bone.bind);
        }
        made.pose = made.rest;
        made.skin.assign(puppet->bones.size(), translationMatrix(made.middle[0], made.middle[1], 0));
        for (const auto& [i, animation] : playedBy(image, *puppet)) {
            const AnimationLayer& layer = image.animationLayers[i];
            Resolved<double> rate = live(layer.rate);
            auto follows = PuppetLayer::Played::followsOf(rate);
            made.played.push_back({.animation = animation, .track = trackOf(*animation), .visible = live(layer.visible),
                                   .rate = std::move(rate), .blend = live(layer.blend), .additive = layer.additive,
                                   .made = playbackOf(layer),
                                   .run = r.m_scripts ? r.m_scripts->puppetRun(placeOf(object), i) : nullptr, .follows = std::move(follows)});
        }
        made.object = placeOf(object);
        if (r.m_scripts && r.m_scripts->bones(made.object) != nullptr) made.local.resize(puppet->bones.size());
        if (swingPlan(puppet->bones).swings()) {
            m_swinging.push_back({object.id, r.m_puppets.size(), swingOf(object.id, puppet->bones)});
            made.local.resize(puppet->bones.size());
            if (const Scene::Physics& p = m_scene.physics; m_swinging.back().motion->hangs() && !r.m_air) {
                r.m_air = Air{live(p.gravityDirection), live(p.gravityStrength), live(p.windOn), live(p.windDirection), live(p.windStrength)};
            }
        }
        r.m_puppets.push_back(std::move(made));
        return r.m_puppets.size() - 1;
    }

    // Its bones as they swing: as the renderer before this one handed them on, or from their start.
    std::shared_ptr<PuppetSwing> swingOf(std::int64_t object, const std::vector<PuppetBone>& bones)
    {
        if (!r.m_swings) {
            r.m_swings = m_scripting != nullptr && m_scripting->swings ? m_scripting->swings : std::make_shared<SceneSwings>();
            if (m_scripting != nullptr) m_scripting->swings = r.m_swings;
        }
        const auto before = r.m_swings->puppets.find(object);
        // A scene read again has made another of the same.
        const bool same = before != r.m_swings->puppets.end() && before->second->bones() == bones;
        return same ? before->second : std::make_shared<PuppetSwing>(bones);
    }

    // Whether any setting, moment or script shows the object: it and its ancestors are not plainly hidden, nor it by a
    // puppet that cannot be drawn (notDrawn(scene) lists that).
    bool canShow(const SceneObject& object)
    {
        const auto why = we::hiddenByPuppet(m_scene, object, m_byId);
        if (why && r.m_device != nullptr) std::fprintf(stderr, "SceneRenderer: object %lld is not drawn: %s\n", static_cast<long long>(object.id), why->c_str());
        return !why && reachable(object);
    }
    // The same, whatever puppet hides it. One drawn into a layer whose picture is read shows by that.
    bool reachable(const SceneObject& object)
    {
        std::optional<std::size_t> in = m_gathering[placeOf(object)];
        for (const SceneObject* at = &object; at != nullptr; at = at->parent ? m_byId.at(*at->parent) : nullptr) {
            if (in == placeOf(*at)) {
                if (m_read.contains(at->id)) return true;
                in = m_gathering[*in];
            }
            if (fixed(at->visible) && !at->visible.value && !scriptsReach(*at)) return false;
        }
        return true;
    }

    const Model* modelOf(const ImageObject& image) const
    {
        const auto model = m_scene.models.find(image.model);
        return model == m_scene.models.end() ? nullptr : &model->second;
    }

    std::optional<std::size_t> parse(const std::string& name)
    {
        if (const auto known = m_parsedByName.find(name); known != m_parsedByName.end()) return known->second;
        const auto file = textureFile(name);
        if (!file) return std::nullopt;
        Parsed parsed;
        std::optional<TextureVideo> video;
        std::optional<SceneFiles::Opened> held;
        m_giveWay.await([&](std::stop_token) {
            // Only its beginning, as one that is a video is read as it plays.
            if (auto opened = m_files.open(*file, kMaxVideoTextureBytes)) {
                video = textureVideo(opened->fd.get(), opened->offset, opened->size);
                if (video) held = std::move(*opened);
            }
            if (video) return;
            auto bytes = m_files.read(*file, kMaxTextureFileBytes);
            if (!bytes) {
                parsed.error = bytes.error().reason;
            } else if (auto texture = TextureFile::parse(std::move(bytes->bytes)); !texture) {
                parsed.error = std::format("{} is not a texture it can read: {}", shown(*file), texture.error());
            } else {
                parsed.file = std::move(*texture);
                parsed.packaged = bytes->origin == SceneFiles::Origin::Package;
                if (m_copies != nullptr && parsed.packaged && r.m_device->textureCompressionBC()) {
                    parsed.copy = m_copies->copyOf(*file, parsed.file->texture());
                }
            }
        });
        if (video) {
            VideoFile::Part part{sharedFd(std::move(held->fd)), held->offset + video->offset, video->size};
            parsed.video = true;
            parsed.unopened = VideoFile{*file, std::move(part)};
            parsed.file = TextureFile::of(std::move(video->texture), {});
        }
        m_parsed.push_back(std::move(parsed));
        m_parsedName.push_back(*file);
        m_parsedByName.emplace(name, m_parsed.size() - 1);
        return m_parsed.size() - 1;
    }

    // What plays that texture, opened by the first who draws or asks for it; null for a picture, and for a video that cannot be
    // played, as Parsed::error then says.
    SceneVideo* playerOf(std::size_t index)
    {
        Parsed& parsed = m_parsed[index];
        if (const auto file = std::exchange(parsed.unopened, std::nullopt)) {
            openVideo(parsed, *file, {.mode = PositionMode::Stretch});
            if (!parsed.error.empty()) parsed.error = std::format("{} is a video that cannot be played: {}", shown(m_parsedName[index]), parsed.error);
        }
        return parsed.player.get();
    }

    // Has `parsed` be that video, or say why not. Of the scene's decoders only those that budget() may keep stay until it is drawn, and
    // where there is no memory for another, none does. Want of memory even so is thrown, unless SceneVideoMeans::withoutRoom.
    void openVideo(Parsed& parsed, const VideoFile& file, const Placement& placement)
    {
        parsed.video = true;
        if (r.m_device == nullptr) return;
        if (m_videoMeans.shaderDir.empty()) {
            parsed.error = "nothing plays videos here";
            return;
        }
        if (m_videoMeans.met != nullptr) *m_videoMeans.met = true;
        m_giveWay.step();
        const auto open = [&] {
            try {
                parsed.player = std::make_unique<SceneVideo>(*r.m_device, file, m_videoMeans, placement, [this] { m_giveWay.step(); });
            } catch (const std::bad_alloc&) {
                throw ResourceExhausted("out of memory");
            }
        };
        try {
            try {
                open();
            } catch (const ResourceExhausted&) {
                for (const Parsed& other : m_parsed) {
                    if (other.player) other.player->rest();
                }
                open();
            }
        } catch (const WallpaperContentError& e) {
            parsed.error = e.what();
            return;
        } catch (const ResourceExhausted& e) {
            if (!m_videoMeans.withoutRoom) throw;
            std::fprintf(stderr, "SceneRenderer: no memory to play a video in the scene: %s\n", sanitizeForLog(e.what()).c_str());
            parsed.error = kNoVideoMemory;
            return;
        }
        std::size_t decoding = 1;
        std::uint64_t bytes = bytesDecoding(*parsed.player);
        for (const Parsed& other : m_parsed) {
            if (&other == &parsed || !other.player || !other.player->decoding()) continue;
            ++decoding;
            bytes += bytesDecoding(*other.player);
        }
        if (m_videoMeans.withoutRoom || decoding > kMostSceneVideos || (decoding > 1 && bytes > m_memoryLimit / 2)) parsed.player->rest();
    }
    static constexpr const char* kNoVideoMemory = "there is not enough free graphics memory to play it";
    static std::uint64_t bytesDecoding(const SceneVideo& video) { return SceneVideo::decoderBytes(video.width(), video.height()); }

    // The name, for parse(), of the picture the user chose for the setting that fills `slot`, cut to `shape`; nothing where the author's own
    // texture stays: no setting fills it, none is chosen, or it cannot be read, which is then told. `moves` as ChosenShape's.
    std::optional<std::string> chosenFor(const std::vector<UserTexture>& textures, std::uint32_t slot, const std::optional<std::string>& authors,
                                         ChosenShape shape, bool moves)
    {
        const auto* const by = userTextureAt<SettingTexture>(textures, slot);
        if (by == nullptr || !m_chosen) return std::nullopt;
        const auto setting = std::ranges::find(m_givenSettings, by->setting, &Setting::name);
        if (setting == m_givenSettings.end() || setting->type != Setting::Type::SceneTexture) return std::nullopt;
        const auto* const path = std::get_if<std::string>(&setting->value);
        if (path == nullptr || path->empty()) return std::nullopt;
        shape.moves = moves;
        // How the author's is sampled stays so; one with none ends at its edges.
        const we::Texture* const own = authors ? parsedTexture(parse(*authors)) : nullptr;
        const std::uint32_t flags = own != nullptr ? own->flags & 0x3 : 0x2;
        const std::string name = std::format("chosen for {}: {}x{} {} {}", by->setting, shape.width, shape.height, shape.moves, flags);
        if (m_parsedByName.contains(name)) return name;
        if (m_chosenRefused.contains(name)) return std::nullopt;
        Parsed parsed;
        bool stopped = false;
        bool video = false;
        // One that is a video is the same wherever that shape is, as nothing there is made of what may move.
        const std::string videoName = std::format("chosen video {}x{} {}: {}", shape.width, shape.height, flags, *path);
        if (const auto known = m_parsedByName.find(videoName); known != m_parsedByName.end()) {
            m_parsedByName.emplace(name, known->second);
            return name;
        }
        m_giveWay.await([&](std::stop_token stop) {
            auto read = m_chosen(*path, shape, stop);
            if (!read) {
                parsed.error = std::move(read.error());
                return;
            }
            auto* const texture = std::get_if<ChosenTexture>(&*read);
            video = texture == nullptr;
            if (video) return;
            stopped = texture->stopped;
            texture->texture.flags = flags;
            parsed.file = TextureFile::of(std::move(texture->texture), std::move(texture->bytes));
        });
        if (video) {
            openVideo(parsed, *path, {.mode = PositionMode::Cover});
            if (parsed.player) {
                parsed.file = TextureFile::of(pictureOf(*parsed.player, shape, flags), {});
            } else {
                std::fprintf(stderr, "SceneRenderer: a video chosen for the scene is not shown: %s\n", sanitizeForLog(parsed.error).c_str());
                if (parsed.error != kNoVideoMemory) parsed.error = "it is a video that cannot be played";
            }
        }
        std::string amiss;
        if (!parsed.file) amiss = "is not shown, " + parsed.error;
        else if (stopped) amiss = moves ? "stands still, as it is too long or too large to be shown moving" : "stands still, as nothing can move in its place";
        if (ChosenAmiss told{*path, std::move(amiss), parsed.file.has_value()}; !told.what.empty() && !std::ranges::contains(r.m_chosenAmiss, told)) {
            r.m_chosenAmiss.push_back(std::move(told));
        }
        if (!parsed.file) {
            m_chosenRefused.insert(name);
            return std::nullopt;
        }
        m_parsed.push_back(std::move(parsed));
        m_parsedName.push_back((video ? "the video chosen for " : "the picture chosen for ") + by->setting);
        m_parsedByName.emplace(name, m_parsed.size() - 1);
        if (video) m_parsedByName.emplace(videoName, m_parsed.size() - 1);
        return name;
    }

    // What a chosen video is drawn into: as large as what is seen of it cut to the shape, and as this device holds.
    we::Texture pictureOf(const SceneVideo& video, const ChosenShape& shape, std::uint32_t flags) const
    {
        double width = video.width(), height = video.height();
        if (shape.width != 0 && shape.height != 0) {
            const double ratio = double(shape.width) / shape.height;
            if (width > height * ratio) width = height * ratio;
            else height = width / ratio;
        }
        const double most = std::min(m_limits.maxImageDimension2D, kMaxTextureDimension);
        const double smaller = std::min({1.0, most / width, most / height});
        const auto whole = [&](double side) { return std::uint32_t(std::clamp(std::round(side * smaller), 1.0, most)); };
        we::Texture out;
        out.width = out.pictureWidth = whole(width);
        out.height = out.pictureHeight = whole(height);
        out.flags = flags;
        out.images.push_back({{{out.width, out.height, 1, std::uint64_t(out.width) * out.height * 4}}});
        return out;
    }
    // The same for a slot of the layer's own pass, which its own word fills before the pass's. INFERRED: what is seen as the layer keeps the
    // layer's shape, anything else that of the texture it stands in for.
    std::optional<std::string> chosenFor(const ImageObject& image, const MaterialPass& pass, std::uint32_t slot, bool moves)
    {
        const std::optional<std::string> authors = slotTexture(image, pass, slot);
        const auto shape = [&] {
            const we::Texture* const own = authors ? parsedTexture(parse(*authors)) : nullptr;
            if (own != nullptr && (slot != 0 || meshOf(image) != nullptr)) return shapeOf(*own);
            const Model* const model = modelOf(image);
            const Corners rect = rectOf(image, model != nullptr && model->fullscreen);
            return shapeOf(rect.x1 - rect.x0, rect.y1 - rect.y0);
        };
        for (const auto* textures : {image.instance ? &image.instance->userTextures : nullptr, &pass.userTextures}) {
            if (textures == nullptr || userTextureAt<SettingTexture>(*textures, slot) == nullptr) continue;
            if (auto name = chosenFor(*textures, slot, authors, shape(), moves)) return name;
        }
        return std::nullopt;
    }

    const we::Texture* parsedTexture(std::optional<std::size_t> index) const
    {
        if (!index || !m_parsed[*index].file) return nullptr;
        return &m_parsed[*index].file->texture();
    }

    // The first image layer's size stands for a canvas sized by its picture (the GIF templates).
    void canvas()
    {
        if (m_scene.canvas) {
            r.m_canvasWidth = std::uint32_t(m_scene.canvas->width);
            r.m_canvasHeight = std::uint32_t(m_scene.canvas->height);
        } else {
            for (const SceneObject& object : m_scene.objects) {
                const auto* image = std::get_if<ImageObject>(&object.content);
                if (image == nullptr) continue;
                const auto size = layerSize(*image);
                if (size && (*size)[0] >= 1 && (*size)[1] >= 1 && (*size)[0] <= 1 << 20 && (*size)[1] <= 1 << 20) {
                    r.m_canvasWidth = std::uint32_t(std::lround((*size)[0]));
                    r.m_canvasHeight = std::uint32_t(std::lround((*size)[1]));
                }
                break;
            }
            if (r.m_canvasWidth == 0) {
                throw WallpaperContentError(
                    "SceneRenderer: the scene takes its size from its picture, and its first image layer has none");
            }
        }
        r.m_cameraDistance = r.m_canvasHeight / 2.0 / std::tan(m_scene.perspectiveFov.value * std::numbers::pi / 360);
    }

    // The scale the canvases are made for, the first target's as laid out, the least where the scene lies
    // wholly off it; and the one they are budgeted for, the largest that covering it or a screen needs,
    // so that no zoom decides whether the scene fits. Past every layer's own size without a target or
    // screen of any size.
    void firstScale()
    {
        r.m_budgetScale = {kMostPerUnit, kMostPerUnit};
        r.m_canvasScale = {kMostPerUnit, kMostPerUnit};
        if (!m_first || placementRefusal(m_first->placement)) return;
        const auto scaleOn = [&](const Placement& placement, std::uint32_t width, std::uint32_t height) -> std::optional<Scale> {
            if (width == 0 || height == 0) return std::nullopt;
            const auto region = placedRegion(placement, r.m_canvasWidth, r.m_canvasHeight, width, height);
            if (!region) return std::nullopt;
            return canvasScaleOf(*region);
        };
        const Placement cover;
        std::optional<Scale> largest = scaleOn(cover, m_first->width, m_first->height);
        for (const auto& [width, height] : m_first->screens) {
            if (const auto scale = scaleOn(cover, width, height)) largest = largest ? largerScale(*largest, *scale) : *scale;
        }
        if (!largest) return;
        r.m_budgetScale = {pixelsPerUnit(scaleStep((*largest)[0])), pixelsPerUnit(scaleStep((*largest)[1]))};
        r.m_canvasScale = scaleOn(m_first->placement, m_first->width, m_first->height).value_or(Scale{kLeastPerUnit, kLeastPerUnit});
    }

    // Where one unit of the object's layer lands on the scene canvas, through its own and its
    // ancestors' scales and angles; nothing when a setting, the time or a script can change a scale. Angles
    // that may change are taken at whatever turn lengthens an axis most, which no turn makes longer
    // than the largest of the scales.
    std::optional<Axes> axesOf(const SceneObject& object) const
    {
        Mat4 world = identity();
        double longest = 1;
        bool turning = false;
        const auto moves = [this](const SceneObject& of, const Field<Vec3>& field, const char* name) {
            return !fixed(field) || live(field).given() != nullptr || scriptMayMove(of, name);
        };
        for (const SceneObject* at = &object; at != nullptr; at = at->parent ? m_byId.at(*at->parent) : nullptr) {
            if (moves(*at, at->scale, "scale")) return std::nullopt;
            const Vec3& s = at->scale.value;
            const Vec3& a = at->angles.value;
            longest *= std::max({std::abs(s[0]), std::abs(s[1]), std::abs(s[2])});
            turning = turning || moves(*at, at->angles, "angles");
            world = rotationMatrix(2, a[2]) * rotationMatrix(1, a[1]) * rotationMatrix(0, a[0]) * scalingMatrix(s[0], s[1], s[2]) * world;
        }
        if (turning) return Axes{longest, 0, 0, longest};
        return Axes{world[0], world[1], world[4], world[5]};
    }

    // The layer's own size, its model's, or that of the picture its first pass draws in slot 0.
    std::optional<Vec2> layerSize(const ImageObject& image)
    {
        if (image.size) return valueAt(Resolved<Vec2>(*image.size, r.m_settings), start());
        const Model* model = modelOf(image);
        if (model == nullptr) return std::nullopt;
        if (model->size) return model->size;
        const we::Texture* picture = parsedTexture(firstPicture(image));
        if (picture == nullptr) return std::nullopt;
        return Vec2{double(picture->pictureWidth), double(picture->pictureHeight)};
    }

    // The texture the layer's first pass draws in slot 0, into m_parsed.
    std::optional<std::size_t> firstPicture(const ImageObject& image)
    {
        const Model* model = modelOf(image);
        if (model == nullptr) return std::nullopt;
        const auto material = m_scene.materials.find(model->material);
        if (material == m_scene.materials.end() || material->second.passes.empty()) return std::nullopt;
        const auto name = slotTexture(image, material->second.passes.front(), 0);
        return name ? parse(*name) : std::nullopt;
    }
    // The one seen there: the user's own, where one is chosen.
    std::optional<std::size_t> shownPicture(const ImageObject& image)
    {
        const Model* const model = modelOf(image);
        const auto material = model != nullptr ? m_scene.materials.find(model->material) : m_scene.materials.end();
        if (material != m_scene.materials.end() && !material->second.passes.empty()) {
            if (const auto name = chosenFor(image, material->second.passes.front(), 0, true)) return parse(*name);
        }
        return firstPicture(image);
    }

    // The layers whose picture anything in the scene names, but for a layer that names its own.
    std::set<std::int64_t> layersNamed() const
    {
        std::set<std::int64_t> out;
        const auto take = [&](const std::string& name, std::optional<std::int64_t> by) {
            if (const auto id = layerNamed(name); id && id != by) out.insert(*id);
        };
        const auto takeAll = [&](const TextureSlots& textures, std::optional<std::int64_t> by) {
            for (const auto& name : textures) {
                if (name) take(*name, by);
            }
        };
        for (const auto& [file, material] : m_scene.materials) {
            for (const MaterialPass& pass : material.passes) takeAll(pass.textures, std::nullopt);
        }
        for (const auto& [file, effect] : m_scene.effects) {
            if (!effect) continue;
            for (const EffectPass& pass : effect->passes) {
                for (const EffectBind& bind : pass.binds) take(bind.name, std::nullopt);
            }
        }
        for (const SceneObject& object : m_scene.objects) {
            const ImageObject* const look = lookOf(object);
            if (look == nullptr) continue;
            if (look->instance) takeAll(look->instance->textures, object.id);
            for (const EffectInstance& effect : look->effects) {
                for (const EffectPassValues& pass : effect.passes) takeAll(pass.textures, object.id);
            }
        }
        return out;
    }

    // Plans the layer, unless it is; `asked`: for another that reads its picture, so though nothing shows it itself.
    void planLayer(const SceneObject& object, bool asked)
    {
        if (!m_pictures.try_emplace(object.id).second) return;
        const SceneObject* const asker = std::exchange(m_asker, &object);
        if (const auto* text = std::get_if<TextObject>(&object.content)) {
            textLayer(object, *text, asked);
        } else if (const auto* particles = std::get_if<ParticleObject>(&object.content)) {
            particleLayer(object, *particles);
        } else {
            layer(object, asked);
        }
        m_asker = asker;
        const bool planned = !m_plans.empty() && m_plans.back().object == &object;
        if (planned) {
            std::size_t from = m_plans.back().gathers ? m_rank[placeOf(object)] : 0;
            // Of what it still reads: an effect that was dropped may have asked for more.
            m_plans.back().eachPending([&](const Pending& pending) {
                eachRead(pending, [&](std::size_t place) {
                    if (const auto read = m_pictures.find(m_scene.objects[place].id); read != m_pictures.end()) from = std::max(from, read->second.notBefore);
                });
            });
            m_pictures[object.id].notBefore = from;
        }
        if (planned && !m_plans.back().canvases.empty()) m_pictures[object.id].state = Pictured::State::Made;
        else if (planned || asked || reachable(object)) m_pictures[object.id].state = Pictured::State::None;
        // It may yet be asked for.
        else m_pictures.erase(object.id);
    }

    // Whether to plan the layer: it can be shown, or it is `asked` for and could be drawn.
    bool wanted(const SceneObject& object, bool asked)
    {
        return canShow(object) || (asked && !we::hiddenByPuppet(m_scene, object, m_byId));
    }

    // The finished picture of the layer with that id, planned now if it is not yet, for a pass that samples it; or why there is none.
    std::expected<Source, std::string> layerPicture(std::int64_t id)
    {
        const auto refused = [&](std::string_view why) { return std::unexpected(std::format("it reads the picture of the layer {}, {}", id, why)); };
        const auto found = m_byId.find(id);
        if (found == m_byId.end()) return refused("which the scene does not have");
        const SceneObject& object = *found->second;
        if (lookOf(object) == nullptr) return refused("which is of a kind whose picture cannot be read yet");
        const Source source{Source::Kind::Layer, std::nullopt, {placeOf(object), placeOf(object)}};
        // compileAhead() plans no texts.
        if (r.m_device == nullptr && std::holds_alternative<TextObject>(object.content)) return source;
        if (!m_pictures.contains(id)) {
            if (m_pictureDepth == kMostPictureDepth) return refused("which reads another's in turn, and so on too many times");
            ++m_pictureDepth;
            planLayer(object, true);
            --m_pictureDepth;
        }
        const Pictured& picture = m_pictures.at(id);
        switch (picture.state) {
        case Pictured::State::Planning:
            return refused("which itself is made from this one's");
        case Pictured::State::Made:
            if (m_asker != nullptr && picture.notBefore > m_rank[placeOf(*m_asker)]) {
                return refused("which has to wait for layers attached to a composition layer, drawn only after this one");
            }
            if (m_pictureReads == kMostPictureReads) return refused(std::format("past the {} times a scene's layers may read another's", kMostPictureReads));
            ++m_pictureReads;
            return source;
        case Pictured::State::None:
            break;
        }
        if (!picture.why.empty()) return refused(picture.why);
        const auto why = std::ranges::find_if(r.m_notDrawn, [&](const NotDrawn& item) { return item.object == id && !item.effect && !item.what.empty(); });
        return refused(why == r.m_notDrawn.end() ? std::string("which is not drawn") : "which is not drawn: " + why->what);
    }

    void layer(const SceneObject& object, bool asked)
    {
        const auto* image = std::get_if<ImageObject>(&object.content);
        if (image == nullptr || !wanted(object, asked)) return;
        const Model* model = modelOf(*image);
        if (model == nullptr) return;
        const auto material = m_scene.materials.find(model->material);
        if (material == m_scene.materials.end()) return;
        LayerPlan plan{&object, !reachable(object)};
        // A helper layer passes on what is behind it, which only its effects change.
        if (!model->passthrough && !model->fullscreen) {
            for (const MaterialPass& pass : material->second.passes) {
                auto versions = layerPass(object, *image, pass, image->blendMode, true);
                if (!versions) {
                    refuse(object, std::move(versions.error()));
                    return;
                }
                for (Pending& pending : *versions) {
                    pending.blend = blendFor(pending, pass.blending);
                    plan.plain.push_back(std::move(pending));
                }
            }
        }
        plan.copies = image->copyBackground || !model->composition();
        const bool gathers = m_gathers[placeOf(object)];
        // Of a copy of what is behind it laid over that, its opacity shows nothing.
        const bool showsAlone = model->passthrough && plan.copies && (image->blendMode != 0 || tinted(object, *image));
        if (!image->effects.empty() || m_read.contains(object.id) || gathers || showsAlone) {
            Subject subject{.image = *image, .fullScreen = model->fullscreen, .passthrough = model->passthrough,
                            .rect = rectOf(*image, model->fullscreen), .mesh = meshOf(*image), .gathers = gathers, .showsAlone = showsAlone};
            for (const MaterialPass& pass : material->second.passes) subject.passes.push_back(&pass);
            subject.pass = [&](std::size_t i, std::int64_t blendMode) {
                return layerPass(object, *image, material->second.passes[i], blendMode, false);
            };
            effects(plan, subject);
        }
        if (!plan.plain.empty() || !plan.canvases.empty()) m_plans.push_back(std::move(plan));
    }

    // Its words drawn at once, at what the first target needs but no larger than the budget counts them, the
    // size covering the largest screen needs: a closer zoom is prepare()'s to draw, in the room left. Then
    // planned as an image layer whose picture they are.
    void textLayer(const SceneObject& object, const TextObject& text, bool asked)
    {
        // Its words are drawn on the device as they are planned.
        if (r.m_device == nullptr) return;
        if (lookOf(object) == nullptr || !wanted(object, asked)) return;
        const auto list = [&](NotDrawn::Kind kind, std::string what) { r.m_notDrawn.push_back({.kind = kind, .object = object.id, .what = std::move(what), .about = aboutOf(kind)}); };
        auto read = textWithFont(text);
        if (!read) return list(NotDrawn::Kind::Text, std::move(read.error()));
        const std::size_t index = r.m_texts.size();
        TextLayer& made = r.m_texts.emplace_back(std::move(*read));
        const bool canFill = mayBeOn(text.opaqueBackground, "opaquebackground");
        const bool shownElsewhere = m_read.contains(object.id), onCanvas = !text.look.effects.empty() || shownElsewhere;
        made.ownShader = made.styled || (canFill && onCanvas);
        made.areaStands = made.styled && made.lookMoves && !shownElsewhere;
        made.node = node(object);
        made.object = object.id;
        made.laidWords = r.wordsOf(made);
        made.laidStyle = made.styleAt(start());
        made.look = made.lookAt(start());
        made.layout = r.m_fonts->lay(made.font, made.laidStyle, made.laidWords);
        made.area = made.areaFor(made.layout, made.look, true);
        r.pose();
        // Without a target to size it by, a pixel a scene unit. Off every target, as once moved into view.
        const std::int16_t planned = r.textStep(made, r.m_budgetScale[0] == kMostPerUnit ? Scale{1, 1} : r.m_budgetScale);
        const bool offTarget = r.m_canvasScale[0] == kLeastPerUnit;
        const std::int16_t step = offTarget ? planned : std::min(planned, r.textStep(made, r.m_canvasScale));
        const std::uint64_t left = kSceneTextBudgetBytes - std::min(r.m_textBytes, kSceneTextBudgetBytes);
        made.picture = r.makeText(made.ownShader, made.layout, made.look, r.fittingStep(made.layout, made.look, step, left, kLeastScale));
        r.m_textBytes += made.picture.bytes();
        const TextPictureShape largest = TextFonts::measure(made.layout, pixelsPerUnit(planned), r.m_maxImageSide, made.look);
        const std::uint64_t reserve = made.layout.empty() ? 0 : largest.bytes();
        const bool ownShader = made.ownShader;

        // The words with `pass`, or behind them their box.
        const auto drawnBy = [&, index](const MaterialPass& pass, bool behind, std::int64_t blendMode) -> std::expected<Pending, std::string> {
            SlotNames slots;
            if (!behind) slots.given[0] = Source{Source::Kind::Text, std::nullopt, {index, index}};
            ProgramRequest request;
            request.shader = pass.shader;
            addCombos(request.combos, pass.combos, &request.spellings);
            request.symbols.blendMode = blendMode;
            auto out = preparePass(std::move(request), slots);
            if (!out) return std::unexpected(std::move(out.error()));
            out->object = &object;
            out->image = &text.look;
            out->pass = &pass;
            out->text = index;
            out->behind = behind;
            return out;
        };
        const MaterialPass& wordsPass = ownShader ? kStyledTextPass : kTextPass;
        // On a canvas of its own the box is drawn for itself only where there are no words: laid there under words that are partly
        // clear, it would show for more than it is.
        Subject subject{.image = text.look, .rect = made.area, .text = index};
        if (canFill) subject.passes.push_back(&kTextPass);
        subject.passes.push_back(canFill ? &kStyledTextOnBox : ownShader ? &kStyledTextOnCanvas : &kTextPass);
        subject.pass = [&](std::size_t i, std::int64_t blendMode) -> std::expected<std::vector<Pending>, std::string> {
            auto out = drawnBy(*subject.passes[i], canFill && i == 0, blendMode);
            if (!out) return std::unexpected(std::move(out.error()));
            std::vector<Pending> one;
            one.push_back(std::move(*out));
            return one;
        };
        LayerPlan plan{&object, !reachable(object)};
        plan.text = index;
        plan.textReserve = reserve;
        for (const bool behind : {true, false}) {
            if (behind && !canFill) continue;
            auto pending = drawnBy(behind ? kTextPass : wordsPass, behind, text.look.blendMode);
            if (!pending) {
                refuse(object, std::move(pending.error()));
                r.m_textBytes -= r.m_texts.back().picture.bytes();
                r.releaseText(r.m_texts.back().picture);
                r.m_texts.pop_back();
                return;
            }
            pending->blend = blendFor(*pending, kTextPass.blending);
            plan.plain.push_back(std::move(*pending));
        }
        if (onCanvas) effects(plan, subject);
        m_plans.push_back(std::move(plan));
    }

    // What one system of a layer is drawn with: a draw for each sprite renderer and pass of its material.
    struct ParticleDraws {
        std::vector<Pending> draws;
        std::vector<ParticleRope> ropes;
        // Of its sprite sheet, 1 for a plain picture.
        std::uint32_t frames = 1;
    };
    // Or why it is not drawn.
    std::expected<ParticleDraws, std::string> particleDraws(const SceneObject& object, const PlacedParticles& placed)
    {
        static const ImageObject kNoLook{};
        const ParticleSystem& system = *placed.system;
        ParticleDraws out;
        // Of the plain sprites, of those drawn along their way, and of ropes.
        enum : std::size_t { Plain, Along, Roped, Kinds };
        const auto kindOf = [](const ParticleSprite& sprite) { return sprite.rope ? Roped : sprite.trail ? Along : Plain; };
        std::array<std::vector<Pending>, Kinds> passes;
        for (std::size_t kind = 0; kind < Kinds; ++kind) {
            if (std::ranges::none_of(system.sprites, [&](const ParticleSprite& sprite) { return kindOf(sprite) == kind; })) continue;
            for (const MaterialPass& pass : m_scene.materials.at(system.material).passes) {
                if (!pass.colorWrite) continue;
                auto made = particlePass(system, pass, kind == Along, kind == Roped, out.frames);
                if (!made) return std::unexpected(std::format("{}: {}", shown(placed.file), made.error()));
                made->object = &object;
                made->image = &kNoLook;
                made->pass = &pass;
                // One that shows the frame behind it bent lays that over the frame as any other its own colour.
                made->blend = blendOf(pass.blending);
                // A ribbon has no back: it is laid to face the eye.
                made->cullsBack = pass.cullsBack && kind != Roped;
                passes[kind].push_back(std::move(*made));
            }
        }
        // At most, as each may be the first of its number that is drawn.
        std::size_t copies = 0;
        FrameCopies counted;
        for (const ParticleSprite& facing : system.sprites) {
            std::optional<std::size_t> rope;
            if (facing.rope) {
                rope = out.ropes.size();
                out.ropes.push_back({.sprite = facing});
            }
            for (const Pending& pass : passes[kindOf(facing)]) {
                const bool repeats = !out.draws.empty() && out.draws.back().pass == pass.pass;
                Pending& draw = out.draws.emplace_back(pass);
                draw.facing = facing;
                draw.rope = rope;
                if (!repeats) ++m_sharedCopies;
                draw.sharedCopy = m_sharedCopies;
                copies += counted.before(draw.readsFrame(), draw.sharedCopy);
            }
        }
        if (copies > kMaxSceneFrameCopies - m_particleCopies) {
            return std::unexpected(std::format("{}: past the {} times a scene's particles may show the picture behind them", shown(placed.file), kMaxSceneFrameCopies));
        }
        m_particleCopies += copies;
        return out;
    }

    // Each of its systems that is drawn, in order, and those that these go by. One whose program does not build is listed and left out alone.
    void particleLayer(const SceneObject& object, const ParticleObject& layer)
    {
        if (!canShow(object)) return;
        LayerPlan plan{&object};
        const std::vector<PlacedParticles> placed = placedParticles(m_scene.particles, layer.file, lenderOf(m_scene, layer, ParticleLoan::Path, m_byId).has_value());
        std::vector<ParticleDraws> draws(placed.size());
        std::vector<bool> drawn(placed.size());
        std::set<std::string> refused;
        for (std::size_t place = 0; place < placed.size(); ++place) {
            if (placed[place].system == nullptr || !placed[place].reached || !placed[place].system->shown()) continue;
            auto made = particleDraws(object, placed[place]);
            if (made) {
                draws[place] = std::move(*made);
                drawn[place] = !draws[place].draws.empty();
            } else if (refused.insert(made.error()).second) {
                // Once, however many times the layer places the file.
                r.m_notDrawn.push_back({NotDrawn::Kind::Particles, object.id, std::move(made.error())});
            }
        }
        // Only now that every refusal is known.
        const std::vector<ParticleNeed> need = needOf(placed, drawn);

        // By place, in m_particleOwners; and in m_particleLayers.
        std::vector<std::optional<std::size_t>> owners(placed.size()), made(placed.size());
        // What each takes from other layers, or what it sets off does.
        std::vector<std::array<bool, kParticleLoans>> borrows(placed.size());
        bool updates = false;
        for (std::size_t place = 0; place < placed.size(); ++place) {
            if (!need[place].runs) continue;
            std::size_t from = place;
            while (placed[from].copied) from = *placed[from].parent;
            const auto own = placed[place].system->borrows();
            for (std::size_t loan = 0; loan < kParticleLoans; ++loan) borrows[from][loan] = borrows[from][loan] || own[loan];
            updates = updates || std::ranges::any_of(placed[place].system->emitters, [](const ParticleEmitter& each) { return each.borrows() == ParticleLoan::Picture && each.within.updates; });
        }
        // The systems a system's control points go by, itself last: with its parents while each copies one of the next one's.
        const auto pointed = [&](std::size_t place) {
            std::vector<ParticleLayer::Pointed> out;
            const bool own = std::ranges::all_of(placed[place].system->pointRules, [](const ParticlePointRule& rule) { return rule.of == ParticlePointRule::Of::System; });
            // Those of a copy are its own affair (ParticleCopies).
            if (placed[place].copied || (own && !placed[place].system->followsPointer() && !std::ranges::contains(borrows[place], true))) return out;
            const auto copies = [&](std::size_t at) { return std::ranges::any_of(placed[at].system->pointRules, &ParticlePointRule::ofParent); };
            for (std::optional<std::size_t> at = place; at; at = copies(*at) ? placed[*at].parent : std::nullopt) {
                if (!owners[*at] && (*at == 0 || need[*at].led)) {
                    owners[*at] = r.m_particleOwners.size();
                    r.m_particleOwners.push_back({*at == 0 ? std::optional(valuesOf(object, layer, true)) : std::nullopt, {}});
                }
                out.insert(out.begin(), {placed[*at].system, affine(placed[*at].place), owners[*at]});
            }
            return out;
        };
        // By place: the one that sets it off, or what set that off, down to one that runs as the scene does; which of its copies it is; and of
        // that one, all of them, by place too.
        std::vector<std::size_t> root(placed.size());
        std::vector<std::optional<std::size_t>> child(placed.size());
        std::vector<std::vector<ParticleCopies::Child>> children(placed.size());
        std::vector<std::vector<std::size_t>> places(placed.size());
        for (std::size_t place = 0; place < placed.size(); ++place) {
            const PlacedParticles& each = placed[place];
            root[place] = each.copied ? root[*each.parent] : place;
            if (!each.copied || !need[place].runs) continue;
            child[place] = children[root[place]].size();
            children[root[place]].push_back({each.system, each.child, child[*each.parent], draws[place].frames});
            places[root[place]].push_back(place);
        }
        for (std::size_t place = 0; place < placed.size(); ++place) {
            const std::shared_ptr<const ParticleSystem>& system = placed[place].system;
            const ParticleChild& how = placed[place].child;
            if (!need[place].runs) continue;
            for (Pending& draw : draws[place].draws) {
                draw.particles = r.m_particleLayers.size();
                plan.plain.push_back(std::move(draw));
            }
            if (r.m_device == nullptr) continue;
            ParticleLayer layered{.node = node(object), .running = {}, .child = child[place], .children = {}, .parent = {}, .pointsFrom = {}, .draws = drawn[place],
                                  .system = system, .place = affine(placed[place].place), .values = valuesOf(object, layer, place == 0), .pointed = pointed(place),
                                  .ropes = std::move(draws[place].ropes), .frames = draws[place].frames};
            if (child[place]) {
                ParticleLayer& first = r.m_particleLayers[*made[root[place]]];
                layered.running = first.running;

                first.children.push_back(r.m_particleLayers.size());
            } else {
                layered.leaves = system->worldSpace || std::ranges::any_of(children[place], [](const ParticleCopies::Child& each) { return each.system->worldSpace; });
                if (need[place].led) {
                    layered.parent = made[*placed[place].parent];
                    layered.pointsFrom = how.pointsFrom;
                }
                ParticleBeginning beginning;
                for (std::optional<std::size_t> at = place; at; at = placed[*at].parent) {
                    if (const double probability = placed[*at].child.probability; probability < 1) beginning.turns.push_back({seedAt(object, *at), probability});
                }
                std::shared_ptr<SceneParticles::Running> beside;
                if (how.restarts) {
                    beginning.every = placed[*placed[place].parent].system->periodsEvery();
                    beside = r.m_particleLayers[*made[*placed[place].parent]].running;
                    beside->motion.keepPeriods(system->longestLife());
                }
                layered.running = running({object.id, place, placed[place].file, std::move(places[place]), drawn[place]}, system, seedAt(object, place),
                                          draws[place].frames, layered.values.written(), beginning, std::move(beside), std::move(children[place]));
            }
            made[place] = r.m_particleLayers.size();
            layered.followsPointer = drawn[place] && need[place].pointer;
            layered.hears = drawn[place] && need[place].sound;
            r.m_readsPointer = r.m_readsPointer || layered.followsPointer;
            r.m_readsSound = r.m_readsSound || layered.hears;
            carriedByPuppets(layered.node);
            for (std::size_t loan = 0; loan < kParticleLoans; ++loan) {
                if (!borrows[place][loan]) continue;
                auto from = lender(layer, ParticleLoan(loan), loan == std::size_t(ParticleLoan::Picture) && updates);
                if (from) {
                    layered.lent[loan] = *from;
                    if (*from && !movedAlike(r.m_lenders[**from].node, layered.node)) r.m_particlesAcross = true;
                    continue;
                }
                auto what = std::format("{}: {}", kLoanNames[loan], from.error());
                if (refused.insert(what).second) r.m_notDrawn.push_back({NotDrawn::Kind::ParticleMotion, object.id, std::move(what)});
            }
            r.m_particleLayers.push_back(std::move(layered));
        }
        for (std::size_t place = 0; place < placed.size(); ++place) {
            if (made[place]) r.m_particleLayers[*made[place]].owner = owners[place];
        }
        if (!plan.plain.empty()) m_plans.push_back(std::move(plan));
    }

    // Particles are on that node, or go by it.
    void carriedByPuppets(std::size_t on)
    {
        for (std::optional<std::size_t> at = on; at; at = r.m_nodes[*at].parent) {
            const Node& under = r.m_nodes[*at];
            if (under.pin) r.m_puppets[*r.m_nodes[*under.parent].puppet].carriesParticles = true;
        }
    }

    // Which node says what side of the screen that one keeps to: it, or the nearest it is in; nothing for none.
    std::optional<std::size_t> anchoredAt(std::size_t node) const
    {
        std::optional<std::size_t> at = node;
        while (at && !r.m_nodes[*at].anchor) at = r.m_nodes[*at].parent;
        return at;
    }

    // Whether a screen's sides always move the two nodes by the same.
    bool movedAlike(std::size_t one, std::size_t other) const
    {
        const auto a = anchoredAt(one), b = anchoredAt(other);
        if (a == b) return true;
        const auto side = [this](const std::optional<std::size_t>& at) { return at ? m_alwaysAt.find(*at) : m_alwaysAt.end(); };
        return side(a) != m_alwaysAt.end() && side(b) != m_alwaysAt.end() && side(a)->second == side(b)->second;
    }

    // Into r.m_lenders, the layer that a layer is connected to for that; nothing where there is none or it cannot be taken from, which notDrawn(scene)
    // lists; or why its picture cannot be taken, a phrase.
    std::expected<std::optional<std::size_t>, std::string> lender(const ParticleObject& layer, ParticleLoan loan, bool updates)
    {
        const auto found = lenderOf(m_scene, layer, loan, m_byId);
        if (!found || *found == nullptr) return std::nullopt;
        const SceneObject& object = **found;
        const bool picture = loan == ParticleLoan::Picture;
        // One picture alone is never another.
        if (const auto* image = std::get_if<ImageObject>(&object.content); updates && image != nullptr) {
            const we::Texture* const read = parsedTexture(shownPicture(*image));
            updates = read != nullptr && read->frames && read->frames->frames.size() > 1;
        }
        auto known = m_lenders.find({object.id, picture, updates});
        if (known == m_lenders.end()) {
            auto made = lenderFrom(object, picture, updates);
            const std::size_t place = r.m_lenders.size();
            if (made) r.m_lenders.push_back(std::move(*made));
            known = m_lenders.emplace(std::tuple(object.id, picture, updates), std::move(made).transform([&](const Lender&) { return place; })).first;
        }
        if (!known->second) return std::unexpected(known->second.error());
        const std::size_t on = r.m_lenders[*known->second].node;
        carriedByPuppets(on);
        if (const auto& puppet = r.m_nodes[on].puppet) {
            PuppetLayer& bones = r.m_puppets[*puppet];
            bones.carriesParticles = true;
            if (!bones.poses) bones.poses.emplace();
            if (loan == ParticleLoan::Bones) bones.poses->addCapsules(*bones.puppet);
        }
        return *known->second;
    }
    // Or why its picture cannot be taken, a phrase.
    std::expected<Lender, std::string> lenderFrom(const SceneObject& object, bool picture, bool updates)
    {
        Lender out{.object = object.id, .updates = updates, .node = node(object)};
        if (const auto* path = std::get_if<PathObject>(&object.content)) out.path.emplace(path->points, path->closed);
        if (!picture) return out;
        const std::unexpected tooMany(std::string("more pictures than a scene may give off"));
        const std::size_t left = kMostPictureWork - m_pictureWork;
        const ImageObject& look = *lookOf(object);
        out.color = live(look.color);
        out.brightness = live(look.brightness);
        if (const auto* text = std::get_if<TextObject>(&object.content)) {
            // Its words may become as large as any.
            out.mostCells = std::min(kMostCells, left / 2 / kCellWork);
            if (out.mostCells < 2 * kFewestCells) return tooMany;
            auto made = textWithFont(*text);
            if (!made) return std::unexpected(std::move(made.error()));
            out.text = std::move(*made);
            m_pictureWork += out.mostCells * kCellWork;
            return out;
        }
        const auto& passes = m_scene.materials.find(modelOf(look)->material);
        if (passes != m_scene.materials.end() && !passes->second.passes.empty()) {
            const bool own = look.instance && albumAt(look.instance->userTextures, 0);
            if (own || albumAt(passes->second.passes.front().userTextures, 0)) return std::unexpected("an album picture");
        }
        const auto parsed = shownPicture(look);
        if (parsed && !m_parsed[*parsed].file) return std::unexpected(m_parsed[*parsed].error);
        if (parsed && m_parsed[*parsed].video) return std::unexpected("a video");
        const Corners rect = rectOf(look, false);
        const std::array size{std::abs(rect.x1 - rect.x0), std::abs(rect.y1 - rect.y0)};
        const Puppet* const mesh = meshOf(look);
        std::string why;
        PicturePlan plan;
        std::size_t empty = 0;
        m_giveWay.await([&](std::stop_token) {
            plan = planPicture(parsed ? &*m_parsed[*parsed].file : nullptr, size, updates, mesh, left);
            if (plan.pictures == 0) return;
            std::vector<CellColors> colors;
            if (!parsed) {
                colors.push_back(plainCells(plan.cells));
            } else if (auto read = cellColors(*m_parsed[*parsed].file, plan); !read) {
                why = std::move(read.error());
            } else {
                colors = std::move(*read);
            }
            for (const CellColors& each : colors) {
                out.pictures.emplace_back(each, std::array{rect.x0, rect.x1, rect.y0, rect.y1}, mesh);
                empty += each.colors.size() - out.pictures.back().cells();
            }
        });
        m_pictureWork += plan.work - empty * (kCellWork - kEmptyCellWork);
        if (plan.pictures == 0) return tooMany;
        if (!why.empty()) return std::unexpected(std::move(why));
        out.thinned = plan.thinned;
        out.skips = plan.skips;
        if (out.pictures.size() > 1) {
            out.frameEnds = frameEndsOf(*parsedTexture(parsed));
            if (r.m_scripts) out.sheetRun = r.m_scripts->sheetRun(placeOf(object));
        }
        return out;
    }

    // Of the system at that place of a layer, what all its particles follow from.
    static std::uint64_t seedAt(const SceneObject& object, std::size_t place) { return std::uint64_t(object.id) * kMaxLayerSystems + place; }

    // `own`: for the layer's own system, whose control points the layer places (INFERRED: a child's follow only where its file says so).
    ParticleLayer::Values valuesOf(const SceneObject& object, const ParticleObject& layer, bool own) const
    {
        ParticleLayer::Values out;
        for (std::size_t i = 0; i < (own ? kParticleOverrides.size() : std::size_t(ParticleOverride::Point)); ++i) {
            const std::string name(kParticleOverrides[i]);
            const auto given = layer.overrides.find(name);
            const auto unset = layer.unset.find(name);
            out.unset[i] = given == layer.overrides.end() && unset != layer.unset.end();
            if (given != layer.overrides.end()) out.given[i].emplace(live(given->second));
            else if (out.unset[i]) out.given[i].emplace(live(unset->second));
        }
        if (r.m_scripts) out.run = r.m_scripts->particles(object.id);
        return out;
    }

    // The system as it runs: as the renderer before this one handed it on, or from its start. Listed in r.m_particles once the
    // build is done (build()), as the renderer before may draw until then.
    std::shared_ptr<SceneParticles::Running> running(SceneParticles::Key key, const std::shared_ptr<const ParticleSystem>& system, std::uint64_t seed,
                                                     std::uint32_t frames, const ParticleFactors& written, const ParticleBeginning& beginning,
                                                     std::shared_ptr<const SceneParticles::Running> beside, std::vector<ParticleCopies::Child> children)
    {
        if (!r.m_particles) {
            if (m_scripting != nullptr && m_scripting->particles) {
                r.m_particles = m_scripting->particles;
            } else {
                r.m_particles = std::make_shared<SceneParticles>();
                if (m_scripting != nullptr) m_scripting->particles = r.m_particles;
            }
        }
        const auto same = [&](const std::shared_ptr<SceneParticles::Running>& each) { return each->key == key && each->parent == beside; };
        if (const auto mine = std::ranges::find_if(m_running, same); mine != m_running.end()) return *mine;
        const auto& before = r.m_particles->systems;
        const auto known = std::ranges::find_if(before, same);
        if (known != before.end()) return m_running.emplace_back(*known);
        ParticleCopies copies;
        if (!children.empty()) copies = ParticleCopies(system, std::move(children), seed, written);
        return m_running.emplace_back(std::make_shared<SceneParticles::Running>(std::move(key), ParticleMotion(system, seed, frames, written, beginning), std::move(copies),
                                                                                  std::move(beside)));
    }

    // The pass over the system's particles; `frames` becomes those of its sprite sheet, 1 for a plain picture.
    std::expected<Pending, std::string> particlePass(const ParticleSystem& system, const MaterialPass& pass, bool trail, bool rope, std::uint32_t& frames)
    {
        SlotNames slots;
        for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
            if (slot < pass.textures.size()) slots.names[slot] = pass.textures[slot];
            slots.systemTexture[slot] = userTextureAt<SystemTexture>(pass.userTextures, slot) != nullptr;
            const we::Texture* const own = slots.names[slot] ? parsedTexture(parse(*slots.names[slot])) : nullptr;
            if (auto name = chosenFor(pass.userTextures, slot, slots.names[slot], own != nullptr ? shapeOf(*own) : ChosenShape{}, slot == 0 && !rope)) {
                slots.names[slot] = std::move(name);
            }
        }
        ProgramRequest request;
        request.shader = pass.shader;
        addCombos(request.combos, pass.combos, &request.spellings);
        request.symbols.blendMode = std::nullopt;
        if (trail) {
            request.combos.insert_or_assign(std::string(kThickFormat), 1);
            request.combos.insert_or_assign(std::string(kTrail), 1);
        }
        if (rope && request.shader == kSpriteShader) request.shader = kRopeShader;
        if (const auto refracts = request.combos.find(std::string(kRefract)); refracts != request.combos.end() && refracts->second != 0) {
            request.symbols.fragmentAsHlsl = true;
        }
        const we::Texture* picture = slots.names[0] ? parsedTexture(parse(*slots.names[0])) : nullptr;
        if (picture != nullptr && picture->frames) {
            const std::vector<TextureFrame>& table = picture->frames->frames;
            // The shader finds a frame by its number alone, in one picture's rows.
            if (picture->images.size() > 1) return std::unexpected(std::string("its sprite sheet is in several pictures"));
            if (!(table.front().ux > 0) || !(table.front().vy > 0)) return std::unexpected(std::string("its sprite sheet's frames are turned"));
            frames = std::uint32_t(table.size());
            // The install's rope shader knows no frames: a rope shows the whole of the picture.
            if (rope) return preparePass(std::move(request), slots, Vertices::Ropes);
            request.combos.insert_or_assign(std::string(kThickFormat), 1);
            if (system.blendFrames) request.combos.insert_or_assign(std::string(kSheetBlend), 1);
            if (picture->pictureWidth < picture->images.front().levels.front().width) request.combos.insert_or_assign(std::string(kSheetPadded), 1);
        }
        return preparePass(std::move(request), slots, rope ? Vertices::Ropes : Vertices::Particles);
    }

    // A program drawing on `mesh` with its skeleton's bones; any other as it is.
    static void skinned(ProgramRequest& request, const Puppet* mesh)
    {
        if (mesh == nullptr || mesh->bones.empty()) return;
        request.combos.insert_or_assign(std::string(kSkinning), 1);
        request.combos.insert_or_assign(std::string(kBoneCount), std::int64_t(mesh->bones.size()));
    }

    // Of one that shows album pictures, a version for each of those being there or not (Draw::ofAlbums); of any other, the one.
    // `onMesh`: drawn on a puppet's mesh where the layer has one, not on its rectangle.
    std::expected<std::vector<Pending>, std::string> layerPass(const SceneObject& object, const ImageObject& image, const MaterialPass& pass,
                                                               std::int64_t blendMode, bool onMesh)
    {
        SlotNames slots;
        std::array<std::optional<std::size_t>, kSlots> album{};
        std::uint8_t ofAlbums = 0;
        for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
            const auto chosen = chosenFor(image, pass, slot, slot == 0);
            slots.names[slot] = chosen ? chosen : slotTexture(image, pass, slot);
            if (image.instance) album[slot] = albumAt(image.instance->userTextures, slot);
            if (!album[slot]) album[slot] = albumAt(pass.userTextures, slot);
            if (album[slot]) ofAlbums |= std::uint8_t(1u << *album[slot]);
            // One of the system's that the layer itself names is not shown yet: the layer has no picture without, and any other
            // slot goes as if it named none.
            const bool own = slot == 0 && image.instance && userTextureAt<SystemTexture>(image.instance->userTextures, slot) != nullptr;
            slots.systemTexture[slot] = !album[slot] && (own || userTextureAt<SystemTexture>(pass.userTextures, slot) != nullptr);
        }
        // Without a picture of the author's, the layer is there for the user's.
        const bool forUser = userTextureAt<SettingTexture>(pass.userTextures, 0) != nullptr ||
                             (image.instance && userTextureAt<SettingTexture>(image.instance->userTextures, 0) != nullptr);
        if (forUser && !slots.names[0] && ofAlbums == 0) return std::vector<Pending>{};
        ProgramRequest request;
        request.shader = pass.shader;
        addCombos(request.combos, pass.combos, &request.spellings);
        if (image.instance) addCombos(request.combos, image.instance->combos, &request.spellings);
        request.symbols.blendMode = blendMode;
        const Puppet* mesh = onMesh ? meshOf(image) : nullptr;
        skinned(request, mesh);
        std::vector<Pending> out;
        for (std::uint8_t there = 0; there < kAlbumSets; ++there) {
            if ((there & ~ofAlbums) != 0) continue;
            SlotNames filled = slots;
            for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                if (!album[slot]) continue;
                if ((there >> *album[slot] & 1) != 0) {
                    filled.given[slot] = albumSource(*album[slot]);
                } else if (!filled.names[slot] || (slot == 0 && *filled.names[slot] == kPlainWhite)) {
                    filled.given[slot] = Source{Source::Kind::Clear, std::nullopt, {}};
                }
            }
            // Without a picture at all the layer shows nothing, whatever its shader would make of a clear one.
            if (filled.given[0] && filled.given[0]->kind == Source::Kind::Clear) continue;
            auto made = preparePass(request, filled);
            // A program that cannot place a frame would show the whole of a sheet.
            const we::Texture* const picture = made && forUser && filled.names[0] ? parsedTexture(parse(*filled.names[0])) : nullptr;
            if (picture != nullptr && picture->frames && !made->compiled->placesPicture) {
                if (auto still = chosenFor(image, pass, 0, false)) {
                    filled.names[0] = std::move(still);
                    made = preparePass(request, filled);
                }
            }
            if (!made) return std::unexpected(std::move(made.error()));
            made->object = &object;
            made->image = &image;
            made->pass = &pass;
            made->mesh = mesh;
            made->ofAlbums = ofAlbums;
            made->albums = there;
            out.push_back(std::move(*made));
        }
        return out;
    }

    // Compiles the request with what fills its slots, and decides where each slot it samples is filled
    // from: a source given, a texture named, another layer's picture named so, or the sampler's own default.
    std::expected<Pending, std::string> preparePass(ProgramRequest request, SlotNames slots, Vertices vertices = Vertices::Quads)
    {
        Pending out;
        for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
            const auto layer = slots.names[slot] && !slots.given[slot] ? layerNamed(*slots.names[slot]) : std::nullopt;
            if (!layer) continue;
            auto picture = layerPicture(*layer);
            if (!picture) return std::unexpected(std::move(picture.error()));
            slots.given[slot] = std::move(*picture);
        }
        for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
            const auto& given = slots.given[slot];
            request.boundTextures[slot] = slots.names[slot].has_value() || given.has_value() || slots.systemTexture[slot];
            if (given && given->kind != Source::Kind::Frame) {
                request.symbols.textureFormats[slot] = TextureFormat::Rgba8;
            }
            if (given || !slots.names[slot]) continue;
            if (const we::Texture* texture = parsedTexture(parse(*slots.names[slot]))) {
                request.symbols.textureFormats[slot] = texture->format;
                if (slot == 0) request.symbols.spriteSheet = texture->frames.has_value();
            }
        }

        auto compiled = compile(request);
        if (!compiled) return std::unexpected(std::move(compiled.error()));
        // A sampler's own default texture is known only once compiled; its format is then defined
        // for the shader as a bound texture's is, which can change the program.
        bool defaultFormats = false;
        for (const Sampler& sampler : (*compiled)->program.samplers) {
            const std::uint32_t slot = sampler.slot;
            if (request.boundTextures[slot] || sampler.defaultTexture.empty()) continue;
            if (const we::Texture* texture = parsedTexture(parse(sampler.defaultTexture))) {
                defaultFormats = defaultFormats || request.symbols.textureFormats[slot] != texture->format;
                request.symbols.textureFormats[slot] = texture->format;
            }
        }
        if (defaultFormats) {
            compiled = compile(request);
            if (!compiled) return std::unexpected(std::move(compiled.error()));
        }
        out.compiled = *compiled;
        const we::Program& program = out.compiled->program;
        if (auto why = unsupported(program, request.combos.contains(std::string(kSkinning)), vertices)) return std::unexpected(std::move(*why));

        for (const Sampler& sampler : program.samplers) {
            const std::uint32_t slot = sampler.slot;
            if (slots.given[slot]) {
                out.slots[slot] = *slots.given[slot];
                continue;
            }
            std::string name;
            if (slots.names[slot]) {
                name = *slots.names[slot];
            } else if (slots.systemTexture[slot]) {
                return std::unexpected(std::format("its texture {} is a picture of the system's that is not shown yet", slot));
            } else {
                name = sampler.defaultTexture;
            }
            if (name.empty()) continue;
            if (name == kFrameTarget) {
                out.slots[slot].kind = Source::Kind::Frame;
                continue;
            }
            const auto index = parse(name);
            if (!index) return std::unexpected(std::format("it reads {}, which WallpaperX does not draw yet", shown(name)));
            playerOf(*index);
            const Parsed& parsed = m_parsed[*index];
            if (!parsed.error.empty()) return std::unexpected(parsed.error);
            const we::Texture& texture = parsed.file->texture();
            if (texture.volume()) return std::unexpected(std::format("its texture {} is a volume", shown(name)));
            for (const TextureImage& held : texture.images) {
                if (held.levels.front().width > m_limits.maxImageDimension2D ||
                    held.levels.front().height > m_limits.maxImageDimension2D) {
                    return std::unexpected(std::format("its texture {} is larger than this GPU holds", shown(name)));
                }
            }
            out.slots[slot] = {Source::Kind::Texture, *index, {}};
        }
        return out;
    }

    // A full-screen layer's is the scene's.
    Corners rectOf(const ImageObject& image, bool fullScreen)
    {
        if (fullScreen) return {0, 0, double(r.m_canvasWidth), double(r.m_canvasHeight)};
        const auto size = layerSize(image).value_or(Vec2{double(r.m_canvasWidth), double(r.m_canvasHeight)});
        return corners(image.alignment, size[0], size[1]);
    }

    // The layer drawn into a canvas, each effect run over it, and the result laid into the scene: as
    // much of that as builds. An effect that does not is listed and left out alone; when the picture or
    // the laying-in does not, every effect is, and the layer is drawn as it would be without them.
    // The effects are planned first, so a layer none of whose effects builds compiles nothing more, but for the picture
    // of one that others read.
    void effects(LayerPlan& plan, const Subject& subject)
    {
        const SceneObject& object = *plan.object;
        const ImageObject& image = subject.image;
        const bool fullScreen = subject.fullScreen;
        const auto [width, height] = canvasSize(subject.rect, r.m_maxImageSide);
        plan.canvases = {{width, height, false, std::nullopt}, {width, height, false, std::nullopt}};
        // A full-screen layer's rectangle is the scene canvas, placed as it is.
        plan.axes = fullScreen ? std::optional(Axes{1, 0, 0, 1}) : axesOf(object);
        for (const EffectInstance& instance : image.effects) {
            auto applied = effect(plan, image, instance, {width, height}, fullScreen);
            if (!applied) {
                dropEffect(object, instance, applied.error());
                continue;
            }
            for (Pending& pending : applied->draws) pending.text = subject.text;
            plan.effects.push_back(std::move(*applied));
        }
        plan.looks = subject.passthrough && looksOwn(object, image);
        plan.showsAlone = subject.showsAlone;
        const bool gathers = subject.gathers && (!plan.effects.empty() || m_read.contains(object.id) || plan.looks || image.blendMode != 0);
        if (plan.effects.empty() && !m_read.contains(object.id) && !gathers && !plan.showsAlone) {
            plan.canvases.clear();
            return;
        }

        // The picture as the material draws it, at the layer's own colour and opacity but without its
        // blend mode, which the laying-in applies.
        for (std::size_t i = 0; i < subject.passes.size(); ++i) {
            auto versions = subject.pass(i, 0);
            if (!versions) return dropPicture(plan, "the layer's own picture cannot be drawn apart from the scene: " + versions.error());
            for (Pending& pending : *versions) {
                // The frame is copied once, before the layer, so it never holds the picture's earlier passes.
                if (i > 0 && pending.readsFrame()) {
                    return dropPicture(plan, "a later pass of the layer's own picture reads the frame drawn so far, which its canvas "
                                             "does not hold");
                }
                if (gathers && readsLayer(pending)) {
                    return dropPicture(plan, "layers are attached to it, and its own picture reads another layer's, which is not drawn yet");
                }
                pending.part = Draw::Part::Picture;
                // Without a copy of what is behind it, only its colour is there, wholly clear: what an effect mixes with it then has no dark rim.
                pending.attachment = plan.copies ? Attachment::Canvas : Attachment::Target;
                pending.looksLater = plan.looks;
                // A helper reads the frame at its place on the target, which its shader works out itself.
                pending.space = fullScreen ? Draw::Space::Clip : subject.passthrough ? Draw::Space::Scene : Draw::Space::Layer;
                pending.fullScreen = fullScreen;
                // Onto a cleared canvas the first pass is the picture itself, its alpha kept for the laying-in.
                pending.blend = i == 0 ? Blend::Replace : blendFor(pending, subject.passes[i]->blending);
                plan.picture.push_back(std::move(pending));
            }
        }
        plan.gathers = gathers;
        // A hidden one is never laid in.
        if ((plan.effects.empty() && !plan.acts()) || plan.forOthers) return;

        static const MaterialPass kCompose{.shader = std::string(kComposeShader)};
        SlotNames composeSlots;
        composeSlots.given[0] = Source{Source::Kind::Canvas, std::nullopt, {0, 1}};
        ProgramRequest request;
        request.shader = kCompose.shader;
        request.symbols.blendMode = image.blendMode;
        skinned(request, subject.mesh);
        auto compose = preparePass(std::move(request), composeSlots);
        if (!compose) return dropEffects(plan, "its result cannot be laid into the scene: " + compose.error());
        compose->object = &object;
        compose->image = &image;
        compose->pass = &kCompose;
        compose->mesh = subject.mesh;
        compose->part = Draw::Part::Compose;
        compose->space = fullScreen ? Draw::Space::Clip : Draw::Space::Scene;
        compose->fullScreen = fullScreen;
        compose->parities = true;
        compose->text = subject.text;
        compose->blend = blendFor(*compose, subject.passes.front()->blending);
        plan.compose = std::move(*compose);
    }

    // EffectLayer::settle of the plan; `clear`: its canvas is EffectLayer::Group::clear.
    Pending settling(const LayerPlan& plan, bool clear)
    {
        static const MaterialPass kSettling{.shader = "gathered"};
        const bool fullScreen = plan.picture.front().fullScreen;
        Pending out;
        out.object = plan.object;
        out.image = plan.picture.front().image;
        out.pass = &kSettling;
        out.compiled = gathered(clear);
        out.attachment = Attachment::Canvas;
        out.part = Draw::Part::Picture;
        out.space = fullScreen ? Draw::Space::Clip : Draw::Space::Scene;
        out.fullScreen = fullScreen;
        out.slots[0] = {Source::Kind::Canvas, std::nullopt, {0, 1}};
        if (clear) out.slots[1].kind = Source::Kind::Frame;
        out.target = {1, 0};
        out.parities = true;
        return out;
    }
    // Of shaders/gathered.vert and .frag, whose block is laid out here as it is there.
    Compiled* gathered(bool clear)
    {
        Compiled*& held = m_gathered[clear];
        if (held != nullptr) return held;
        auto made = std::make_unique<Compiled>();
        we::Program& program = made->program;
        program.vertex.assign(std::begin(kGatheredVertex), std::end(kGatheredVertex));
        program.fragment.assign(std::begin(kGatheredFragment), std::end(kGatheredFragment));
        program.uniformBytes = 96;
        program.parameters = {{.name = "g_ModelViewProjectionMatrix", .type = {GlslType::Base::Float, 4, 4}},
                              {.name = "g_Color4", .type = {GlslType::Base::Float, 1, 4}, .offset = 64},
                              {.name = "apart", .type = {GlslType::Base::Float, 1, 1}, .offset = 80, .defaultValue = {clear ? 1.0 : 0.0}}};
        for (std::uint32_t slot = 0; slot < 2; ++slot) program.samplers.push_back({slot, Sampler::Kind::Texture2D, {}});
        program.attributes = {{"a_Position", {GlslType::Base::Float, 1, 3}, 0}, {"a_TexCoord", {GlslType::Base::Float, 1, 2}, 1}};
        program.varyingLocations = 1;
        made->roles = {Role::Mvp, Role::Color4, Role::Material};
        made->reads = readsOf(program);
        r.m_programs.push_back(std::move(made));
        return held = r.m_programs.back().get();
    }

    // The effect's passes over the layer plan's pictures, its targets added to the plan's canvases.
    // `fullScreen`: the pictures cover the placed canvas. `carried`: its targets kept from frame to frame though it does not say so.
    std::expected<AppliedPlan, std::string> effect(LayerPlan& plan, const ImageObject& image, const EffectInstance& instance,
                                                   std::array<std::uint32_t, 2> size, bool fullScreen, const std::set<std::string>& carried = {})
    {
        if (!instance.error.empty()) return std::unexpected(instance.error);
        const auto found = m_scene.effects.find(instance.file);
        if (found == m_scene.effects.end()) return std::unexpected(std::string("it is not read"));
        if (!found->second) return std::unexpected(found->second.error());
        const Effect& effect = *found->second;
        const std::size_t index = plan.effects.size();

        // What its passes are drawn with, which its conditions test (INFERRED: the switches of every
        // pass together, the scene's over the material's, later passes over earlier).
        std::map<std::string, std::int64_t> combos;
        std::vector<const MaterialPass*> materials;
        for (const EffectPass& pass : effect.passes) {
            if (pass.kind != EffectPass::Kind::Draw) continue;
            const Material& material = m_scene.materials.at(pass.material);
            if (material.passes.size() != 1) {
                return std::unexpected(std::format("its material {} has {} passes, and an effect's pass draws one",
                                                   shown(pass.material), material.passes.size()));
            }
            addCombos(combos, material.passes.front().combos);
            if (materials.size() < instance.passes.size()) addCombos(combos, instance.passes[materials.size()].combos);
            materials.push_back(&material.passes.front());
        }
        const std::set<std::string> tested = testedSwitches(effect);

        std::vector<CanvasPlan> own;
        std::map<std::string, std::size_t> named;
        for (const EffectTarget& target : effect.targets) {
            if (!holds(target.conditions, combos)) continue;
            named[target.name] = plan.canvases.size() + own.size();
            const TargetSize sizing{std::uint32_t(target.scale), std::uint32_t(target.fit)};
            const auto [width, height] = sizing.over(size);
            own.push_back({width, height, target.kept || carried.contains(target.name), index, sizing});
        }
        const std::map<std::string, std::size_t> declared = named;
        const auto canvasAt = [&](std::size_t at) -> const CanvasPlan& {
            return at < plan.canvases.size() ? plan.canvases[at] : own[at - plan.canvases.size()];
        };

        AppliedPlan out;
        out.instance = &instance;
        // The layer's picture by the parity the effect starts on, as it began and as its passes leave it.
        const std::array<std::size_t, 2> previous{0, 1};
        std::array<std::size_t, 2> current = previous;
        // INFERRED: the layer's own two pictures by name are what the effect found, "previous"; real
        // scenes write them in the slots the stock effects bind "previous" to.
        const auto source = [&](const std::string& name) -> std::expected<std::optional<Source>, std::string> {
            if (name == kPrevious || layerNamed(name) == plan.object->id) return Source{Source::Kind::Canvas, std::nullopt, previous};
            if (const auto at = named.find(name); at != named.end()) return Source{Source::Kind::Canvas, std::nullopt, {at->second, at->second}};
            if (name == kFrameTarget) return Source{Source::Kind::Frame, std::nullopt, {}};
            // Another layer's is preparePass()'s to find.
            if (layerNamed(name)) return std::nullopt;
            if (name.starts_with(kTargetPrefix) || name.starts_with("_alias_")) {
                return std::unexpected(std::format("it reads {}, which WallpaperX does not draw yet", shown(name)));
            }
            return std::nullopt;
        };
        const auto targetOf = [&](const std::string& name) -> std::expected<std::size_t, std::string> {
            const auto at = named.find(name);
            if (at == named.end()) return std::unexpected(std::format("it uses {}, which it does not declare", shown(name)));
            return at->second;
        };

        // Its own canvases that a frame reads before it draws them, and those it draws: a kept one in
        // both carries its picture over from frame to frame.
        std::set<std::size_t> keptRead;
        std::set<std::size_t> keptDrawn;
        // The same of its others, but for those that change names.
        std::set<std::size_t> readEarly;
        std::set<std::size_t> drawnAny;
        std::set<std::size_t> swapped;
        const auto reads = [&](std::size_t at) {
            if (canvasAt(at).kept && !keptDrawn.contains(at)) keptRead.insert(at);
            if (at >= plan.canvases.size() && !canvasAt(at).kept && !drawnAny.contains(at)) readEarly.insert(at);
        };
        const auto draws = [&](std::size_t at) {
            if (canvasAt(at).kept) keptDrawn.insert(at);
            drawnAny.insert(at);
        };

        std::size_t drawn = 0;
        std::size_t flips = 0;
        for (const EffectPass& pass : effect.passes) {
            const std::size_t position = drawn;
            if (pass.kind == EffectPass::Kind::Draw) ++drawn;
            if (!holds(pass.conditions, combos)) continue;
            if (pass.kind == EffectPass::Kind::Swap) {
                const auto from = targetOf(pass.source);
                const auto to = targetOf(pass.target);
                if (!from) return std::unexpected(from.error());
                if (!to) return std::unexpected(to.error());
                if (*from == *to) continue;
                const CanvasPlan& a = canvasAt(*from);
                const CanvasPlan& b = canvasAt(*to);
                if (a.width != b.width || a.height != b.height) {
                    return std::unexpected(
                        std::format("it swaps {} and {}, which differ in size", shown(pass.source), shown(pass.target)));
                }
                // Which name a kept target goes by would carry over to the next frame.
                if (a.kept || b.kept) {
                    return std::unexpected(std::string("it swaps a target it keeps from frame to frame, which is not drawn yet"));
                }
                swapped.insert({*from, *to});
                std::swap(named[pass.source], named[pass.target]);
                continue;
            }
            if (pass.kind == EffectPass::Kind::Copy) {
                // From a target of its own, or the layer's picture as a bind would read it.
                const auto from = source(pass.source);
                if (!from) return std::unexpected(from.error());
                if (!*from || (*from)->kind != Source::Kind::Canvas) {
                    return std::unexpected(std::format("it copies from {}, which it does not declare", shown(pass.source)));
                }
                const std::array<std::size_t, 2> copied = (*from)->canvas;
                const auto to = targetOf(pass.target);
                if (!to) return std::unexpected(to.error());
                if (copied[0] == *to && copied[1] == *to) continue;
                const CanvasPlan& a = canvasAt(copied[0]);
                const CanvasPlan& b = canvasAt(*to);
                if (a.width != b.width || a.height != b.height) {
                    return std::unexpected(
                        std::format("it copies {} into {}, which differ in size", shown(pass.source), shown(pass.target)));
                }
                reads(copied[0]);
                const bool stepped = keptDrawn.contains(copied[0]);
                draws(*to);
                out.steps.emplace_back(EffectLayer::Copy{copied, {*to, *to}, stepped});
                continue;
            }

            const MaterialPass& material = *materials[position];
            const EffectPassValues* values = position < instance.passes.size() ? &instance.passes[position] : nullptr;
            // The album pictures its slots show, and what fills those while of these just `there` are, a bit each.
            std::uint8_t ofAlbums = 0;
            const auto filled = [&](std::uint8_t there) -> std::expected<SlotNames, std::string> {
                SlotNames slots;
                for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                    std::optional<std::string> name;
                    for (const EffectBind& bind : pass.binds) {
                        if (bind.slot == slot && holds(bind.conditions, combos)) name = bind.name;
                    }
                    // The scene's own word on the slot stands before the material's.
                    std::optional<std::size_t> album;
                    const auto chosen = [&](const std::vector<UserTexture>& by, const TextureSlots& own) {
                        std::optional<std::string> authors;
                        if (slot < own.size()) authors = own[slot];
                        if (!authors && slot < material.textures.size()) authors = material.textures[slot];
                        const we::Texture* const texture = authors ? parsedTexture(parse(*authors)) : nullptr;
                        return chosenFor(by, slot, authors, texture != nullptr ? shapeOf(*texture) : shapeOf(size[0], size[1]), false);
                    };
                    if (!name && values) name = chosen(values->userTextures, values->textures);
                    if (!name && values) album = albumAt(values->userTextures, slot);
                    if (!name && values && slot < values->textures.size()) name = values->textures[slot];
                    if (!name && !album) name = chosen(material.userTextures, material.textures);
                    if (!name && !album) album = albumAt(material.userTextures, slot);
                    if (!name && slot < material.textures.size()) name = material.textures[slot];
                    if (album) {
                        ofAlbums |= std::uint8_t(1u << *album);
                        if ((there >> *album & 1) != 0) {
                            slots.given[slot] = albumSource(*album);
                            continue;
                        }
                        if (!name && slot != 0) {
                            slots.given[slot] = Source{Source::Kind::Clear, std::nullopt, {}};
                            continue;
                        }
                    }
                    const bool ofSystem = !album && ((values && userTextureAt<SystemTexture>(values->userTextures, slot) != nullptr) ||
                                                     userTextureAt<SystemTexture>(material.userTextures, slot) != nullptr);
                    if (!name && ofSystem) {
                        slots.systemTexture[slot] = true;
                        continue;
                    }
                    if (!name) {
                        // INFERRED: slot 0 is the picture as the passes before left it.
                        if (slot == 0) slots.given[0] = Source{Source::Kind::Canvas, std::nullopt, current};
                        continue;
                    }
                    auto given = source(*name);
                    if (!given) return std::unexpected(given.error());
                    if (*given) {
                        slots.given[slot] = **given;
                    } else {
                        slots.names[slot] = *name;
                    }
                }
                return slots;
            };

            std::array<std::size_t, 2> target{};
            if (pass.target.empty()) {
                target = {1 - current[0], 1 - current[1]};
            } else {
                const auto to = targetOf(pass.target);
                if (!to) return std::unexpected(to.error());
                target = {*to, *to};
            }
            ProgramRequest request;
            request.shader = material.shader;
            addCombos(request.combos, material.combos, &request.spellings);
            if (values) addCombos(request.combos, values->combos, &request.spellings);
            request.symbols.blendMode = std::nullopt;
            // Of which a frame draws the one that fits (Draw::ofAlbums).
            std::vector<Pending> versions;
            for (std::uint8_t there = 0; there < kAlbumSets; ++there) {
                if ((there & ~ofAlbums) != 0) continue;
                const auto slots = filled(there);
                if (!slots) return std::unexpected(slots.error());
                for (const auto& given : slots->given) {
                    if (!given || given->kind != Source::Kind::Canvas) continue;
                    if (given->canvas[0] == target[0] || given->canvas[1] == target[1]) {
                        return std::unexpected(std::string("one of its passes reads the picture it draws"));
                    }
                }
                auto pending = preparePass(request, *slots);
                if (!pending) return std::unexpected(std::move(pending.error()));
                if (auto why = conditionsMisread(tested, combos, pass.material, material, values, *pending->compiled)) {
                    return std::unexpected(std::move(*why));
                }
                pending->object = plan.object;
                pending->image = &image;
                pending->pass = &material;
                pending->constants = values ? &values->constants : nullptr;
                pending->unset = values ? &values->unset : nullptr;
                pending->part = Draw::Part::Effect;
                pending->space = Draw::Space::Clip;
                pending->fullScreen = fullScreen;
                pending->attachment = Attachment::Canvas;
                pending->blend = blendFor(*pending, material.blending);
                pending->target = target;
                pending->parities = true;
                pending->effect = index;
                pending->albums = there;
                for (Source& sampled : pending->slots) {
                    if (sampled.kind != Source::Kind::Canvas) continue;
                    reads(sampled.canvas[0]);
                    sampled.stepped = keptDrawn.contains(sampled.canvas[0]);
                }
                versions.push_back(std::move(*pending));
            }
            // A first drawing of a kept canvas in a frame would start from a cleared picture: one that
            // blends onto it starts from a copy of the picture as it was before this step.
            const bool blends = std::ranges::any_of(versions, [](const Pending& version) { return version.blend != Blend::Replace; });
            if (canvasAt(target[0]).kept && !keptDrawn.contains(target[0]) && blends) {
                reads(target[0]);
                out.steps.emplace_back(EffectLayer::Copy{target, target, false});
            }
            draws(target[0]);
            for (Pending& version : versions) {
                version.ofAlbums = ofAlbums;
                out.readsFrame = out.readsFrame || pass.compose || version.readsFrame();
                out.steps.emplace_back(out.draws.size());
                out.draws.push_back(std::move(version));
            }
            if (pass.target.empty()) {
                current = target;
                ++flips;
            }
        }
        // INFERRED from the stock cursor ripple, whose passes read one that does not say it is kept before they draw it: there is
        // nothing to read there but what the frame before left.
        std::set<std::string> carries = carried;
        for (const auto& [name, at] : declared) {
            if (readEarly.contains(at) && drawnAny.contains(at) && !swapped.contains(at)) carries.insert(name);
        }
        if (carries.size() > carried.size()) {
            // Two pictures each, of the layer's size whatever the screen's. The scene is not refused for what only this keeps.
            std::uint64_t kept = plan.keptBytes();
            for (const LayerPlan& other : m_plans) kept += other.keptBytes();
            for (const std::string& name : carries) kept += 2 * std::uint64_t(canvasAt(declared.at(name)).width) * canvasAt(declared.at(name)).height * 4;
            if (kept > m_memoryLimit / 2) {
                return std::unexpected(std::format("with it the scene would keep {} of pictures from one frame to the next, which is more than half of "
                                                   "its limit on this graphics card, {}", mebibytes(kept), mebibytes(m_memoryLimit)));
            }
            return this->effect(plan, image, instance, size, fullScreen, carries);
        }
        out.flips = flips % 2 == 1;
        out.feedback = std::ranges::any_of(keptRead, [&](std::size_t at) { return keptDrawn.contains(at); });
        for (CanvasPlan& canvas : own) plan.canvases.push_back(canvas);
        return out;
    }

    // The scene-wide glow over the finished frame, unless bloom is plainly off. One that does not build
    // is logged, stays listed unless its bloom was unreadable and so taken as off, and the scene is
    // drawn without it.
    void glow()
    {
        if (m_scene.glowPasses && m_scene.glowPasses->empty()) return;
        auto draws = glowDraws();
        if (!draws) {
            std::fprintf(stderr, "SceneRenderer: the scene's glow is not drawn: %s\n", draws.error().c_str());
            return;
        }
        m_glow = std::move(*draws);
        std::erase_if(r.m_notDrawn, [](const NotDrawn& item) { return item.kind == NotDrawn::Kind::Bloom; });
        for (NotDrawn& item : r.m_notDrawn) {
            if (item.kind == NotDrawn::Kind::Hdr) item.kind = NotDrawn::Kind::HdrGlow;
        }
    }

    std::expected<std::vector<Pending>, std::string> glowDraws()
    {
        if (!m_scene.glowPasses) return std::unexpected(m_scene.glowPasses.error());
        const std::vector<MaterialPass>& passes = *m_scene.glowPasses;
        std::vector<Pending> out;
        for (std::size_t i = 0; i < passes.size(); ++i) {
            const MaterialPass& pass = passes[i];
            const auto refuse = [&](std::string_view why) {
                return std::unexpected(std::format("{}: {}", shown(kGlowMaterials[i]), why));
            };
            SlotNames slots;
            for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                slots.systemTexture[slot] = userTextureAt<SystemTexture>(pass.userTextures, slot) != nullptr;
                if (slot >= pass.textures.size() || !pass.textures[slot]) continue;
                const std::string& name = *pass.textures[slot];
                if (name == kFrameTarget) {
                    slots.given[slot] = Source{Source::Kind::Frame, std::nullopt, {}};
                    continue;
                }
                const auto read = std::ranges::find(kGlowTargets, std::string_view(name), &GlowTarget::name);
                const auto picture = std::size_t(read - std::begin(kGlowTargets));
                if (read == std::end(kGlowTargets)) return refuse(std::format("it reads {}, which the glow does not draw", shown(name)));
                // Drawn by the passes before this one only.
                if (picture >= i) return refuse(std::format("it reads {} before it is drawn", shown(name)));
                slots.given[slot] = Source{Source::Kind::Glow, std::nullopt, {picture, picture}};
            }
            ProgramRequest request;
            request.shader = pass.shader;
            addCombos(request.combos, pass.combos, &request.spellings);
            request.symbols.blendMode = std::nullopt;
            auto pending = preparePass(std::move(request), slots);
            if (!pending) return refuse(pending.error());
            // Not budgeted, as no layer's are.
            if (std::ranges::any_of(pending->slots, [](const Source& s) { return s.kind == Source::Kind::Texture; })) {
                return refuse("it samples a texture file");
            }
            pending->pass = &pass;
            pending->constants = &m_scene.bloomValues;
            pending->part = Draw::Part::Glow;
            pending->space = Draw::Space::Clip;
            pending->fullScreen = true;
            pending->attachment = i + 1 == passes.size() ? Attachment::Target : Attachment::Canvas;
            pending->blend = blendFor(*pending, pass.blending);
            out.push_back(std::move(*pending));
        }
        return out;
    }

    // Whether the player leaves it at nothing where the draw has no particles: neither the shader nor a scene has a value for it, or
    // none that it is given.
    static bool mayBeUnfilled(const Parameter& parameter, Role role)
    {
        if (role != Role::Material && !keepsWritten(role)) return onlyForParticles(role);
        return parameter.material.empty() && parameter.defaultValue.empty();
    }

    // Whether the parameter, which may be unfilled, shows in nothing. Worked out for all such of the program at once, as most programs
    // have none to ask for.
    static bool showsInNothing(Compiled& compiled, std::size_t parameter)
    {
        ProgramReads& reads = compiled.reads;
        if (!reads.unseen) {
            // By every id one is reached by.
            std::map<std::size_t, bool> shows;
            for (const auto& [i, id] : reads.byVertexOnly) {
                if (!mayBeUnfilled(compiled.program.parameters[i], compiled.roles[i])) continue;
                bool& seen = shows[i];
                seen = seen || reachesPicture(compiled.program, id);
            }
            reads.unseen.emplace();
            for (const auto& [i, seen] : shows) {
                if (!seen) reads.unseen->insert(i);
            }
        }
        return reads.unseen->contains(parameter);
    }

    // What the programs of the planned passes read and nothing fills.
    void noteUnfilled()
    {
        const auto fileOf = [&](const Pending& pending) -> std::string {
            for (const auto& [file, material] : m_scene.materials) {
                if (std::ranges::any_of(material.passes, [&](const MaterialPass& pass) { return &pass == pending.pass; })) return file;
            }
            return pending.pass->shader;
        };
        const auto note = [&](const Pending& pending, const std::string& effect) {
            const we::Program& program = pending.compiled->program;
            const ProgramReads& reads = pending.compiled->reads;
            if (!reads.sure) return;
            const auto add = [&](Unmet::Shows shows, std::string_view what, std::optional<NotDrawnKind> said = std::nullopt) {
                UnmetPlace place{effect.empty() ? fileOf(pending) : effect, {}, {}};
                if (pending.object != nullptr) {
                    place.object = pending.object->id;
                    place.layer = pending.object->name;
                }
                r.m_unmet.add(Unmet::Kind::ShaderInput, shows, what, place, said);
            };
            for (std::size_t i = 0; i < program.parameters.size(); ++i) {
                const Parameter& parameter = program.parameters[i];
                const Role role = pending.compiled->roles[i];
                if (!reads.parameters[i] || !mayBeUnfilled(parameter, role)) continue;
                if ((pending.particles && onlyForParticles(role)) || showsInNothing(*pending.compiled, i)) continue;
                // Wallpaper Engine's own begin so; any other is the author's, who gave it no name to be set by.
                if (parameter.name.starts_with("g_")) add(Unmet::Shows::Seen, parameter.name, NotDrawnKind::Effect);
                else add(Unmet::Shows::Unknown, parameter.name);
            }
            for (const Sampler& sampler : program.samplers) {
                if (!reads.textures[sampler.slot] || pending.slots[sampler.slot].kind != Source::Kind::Placeholder) continue;
                add(Unmet::Shows::Unknown, std::format("g_Texture{}", sampler.slot));
            }
        };
        for (const LayerPlan& plan : m_plans) {
            for (const Pending& pending : plan.plain) note(pending, {});
            for (const Pending& pending : plan.picture) note(pending, {});
            if (plan.compose) note(*plan.compose, {});
            for (const AppliedPlan& applied : plan.effects) {
                for (const Pending& pending : applied.draws) note(pending, applied.instance->file);
            }
        }
        for (const Pending& pending : m_glow) note(pending, "the scene's glow");
    }

    // What toTell() is to say, of what no list has said yet, and when each object may be seen.
    void findGaps()
    {
        const auto tilts = [&](const SceneObject& object) {
            for (const SceneObject* at = &object; at != nullptr; at = at->parent ? m_byId.at(*at->parent) : nullptr) {
                if (mayTilt(*at) || scriptMayMove(*at, "angles")) return true;
            }
            return false;
        };
        for (const SceneObject& object : m_scene.objects) {
            r.m_showingOf.emplace(object.id, r.m_showing.size());
            Showing& showing = r.m_showing.emplace_back(switchOf(object), object.parent, !object.attachment.empty());
            if (const ImageObject* look = lookOf(object)) {
                for (const EffectInstance& effect : look->effects) showing.effects.push_back(switchOf(object, effect));
            }
        }
        r.m_tilts = std::ranges::any_of(m_scene.objects, tilts);
        for (const Unmet& entry : r.m_unmet.entries()) {
            const auto& kind = entry.said;
            // Without a script that is told of them, clicks do nothing.
            if (!kind || (*kind == NotDrawn::Kind::Clicks && !scriptsMention("cursor"))) continue;
            auto askers = askersOf(m_scene, entry);
            Gap gap{*kind, std::nullopt, std::nullopt};
            // Its script is not run.
            if (*kind == NotDrawn::Kind::CameraShake && !hasScript(m_scene.cameraShake)) gap.on = switchOf(m_scene.cameraShake, false);
            if (askers) {
                std::erase_if(*askers, [&](const Asker& asker) {
                    return (*kind == NotDrawn::Kind::Tilted && !tilts(*asker.object)) || we::hiddenByPuppet(m_scene, *asker.object, m_byId);
                });
                if (askers->empty()) continue;
                for (const Asker& asker : *askers) {
                    Gap::Of& of = gap.of ? gap.of->emplace_back() : gap.of.emplace().emplace_back();
                    of.object = asker.object->id;
                    for (const EffectInstance* effect : asker.effects) of.effects.push_back(std::size_t(effect - lookOf(*asker.object)->effects.data()));
                }
            }
            r.m_gaps.push_back(std::move(gap));
        }
    }

    // Every switch the effect's targets, passes and binds test.
    static std::set<std::string> testedSwitches(const Effect& effect)
    {
        std::set<std::string> tested;
        const auto test = [&](const Conditions& conditions) {
            for (const auto& wanted : conditions) {
                for (const auto& [name, value] : wanted) tested.insert(name);
            }
        };
        for (const EffectTarget& target : effect.targets) test(target.conditions);
        for (const EffectPass& pass : effect.passes) {
            test(pass.conditions);
            for (const EffectBind& bind : pass.binds) test(bind.conditions);
        }
        return tested;
    }

    // The conditions were tested once for the whole effect, with `combos`. A tested switch a pass's
    // compiled program holds otherwise -- its shader's own default, a bound texture's, or its own
    // value where another pass set the same switch differently -- would have chosen other targets,
    // passes or binds.
    static std::optional<std::string> conditionsMisread(const std::set<std::string>& tested,
                                                        const std::map<std::string, std::int64_t>& combos,
                                                        const std::string& materialName, const MaterialPass& material,
                                                        const EffectPassValues* values, const Compiled& compiled)
    {
        const auto& defines = compiled.program.defines;
        // Whichever gave the program its value: the scene's over the material's over the shader's.
        const auto from = [&](const std::string& name) {
            std::map<std::string, std::int64_t> given;
            if (values) addCombos(given, values->combos);
            if (given.contains(name)) return std::string("the scene's value for that pass");
            given.clear();
            addCombos(given, material.combos);
            if (given.contains(name)) return std::format("its material {}", shown(materialName));
            return std::format("its shader {}", shown(material.shader));
        };
        for (const std::string& name : tested) {
            const auto held = defines.find(name);
            const auto read = combos.find(name);
            const std::int64_t assumed = read == combos.end() ? 0 : read->second;
            if (held != defines.end() && held->second != assumed) {
                return std::format("its conditions test the switch {}, which {} sets to {} where it was read as {}",
                                   shown(name), from(name), held->second, assumed);
            }
        }
        return std::nullopt;
    }

    std::expected<Compiled*, std::string> compile(const ProgramRequest& request)
    {
        std::string key = we::requestIdentity(request);
        if (const auto known = m_compiled.find(key); known != m_compiled.end()) return known->second;

        // Gathered here, not by the compiler, for the files the program was read from.
        std::expected<ProgramInput, CompileFailure>* input = nullptr;
        std::expected<we::Program, CompileFailure> program;
        m_giveWay.await([&](std::stop_token stop) {
            input = &filesOf(request.shader);
            if (*input) {
                (*input)->request = request;
                program = m_compiler.compile(**input, std::move(stop));
            } else {
                program = std::unexpected(input->error());
            }
        });
        std::expected<Compiled*, std::string> result;
        ++m_compiledAhead.programs;
        if (!program && program.error().kind == CompileFailure::Kind::Compiler) ++m_compiledAhead.compilerFailures;
        if (!program) {
            // More than shown() gives, as the reason follows the shader's name and its file's. It comes before
            // the errors the shader has as written, which are what the cut takes.
            result = std::unexpected(std::format("its shader {} does not compile: {}", shown(request.shader),
                                                 sanitizeForLog(program.error().reason, 1024)));
        } else {
            auto compiled = std::make_unique<Compiled>();
            const auto sheet = program->defines.find("SPRITESHEET");
            const bool spriteSheet = sheet != program->defines.end() && sheet->second != 0;
            compiled->program = std::move(*program);
            const auto& parameters = compiled->program.parameters;
            for (const Parameter& parameter : parameters) compiled->roles.push_back(roleOf(parameter.name));
            compiled->reads = readsOf(compiled->program);
            const std::vector<bool>& read = compiled->reads.parameters;
            const auto reads = [&](Role role) {
                for (std::size_t i = 0; i < parameters.size(); ++i) {
                    if (compiled->roles[i] == role && read[i]) return true;
                }
                return false;
            };
            compiled->readsTime = reads(Role::Time);
            compiled->readsSound = reads(Role::Sound);
            compiled->readsPointer = reads(Role::Pointer);
            compiled->readsPointerLast = reads(Role::PointerLast);
            compiled->readsPointerState = reads(Role::PointerState);
            compiled->readsFrameTime = reads(Role::FrameTime);
            compiled->readsParallax = reads(Role::Parallax);
            compiled->placesPicture = spriteSheet && reads(Role::FrameRotation);
            const auto installed = [&](const std::string& file) { return m_files.locate(file) == SceneFiles::Origin::Assets; };
            const bool builtIn =
                request.shader == kScrollShader && installed((*input)->vertex.name) && installed((*input)->fragment.name) &&
                std::ranges::all_of((*input)->includes, [&](const ProgramInput::File& include) { return installed(includeFile(include.name)); });
            std::vector<std::uint32_t> scrolls;
            for (std::uint32_t i = 0; builtIn && i < parameters.size(); ++i) {
                if (std::ranges::find(kScrollParameters, parameters[i].name) != std::end(kScrollParameters)) scrolls.push_back(i);
            }
            // With none of them it is not the shader this rule was read from, so g_Time is taken to move it.
            if (!scrolls.empty()) compiled->timeFactors = std::move(scrolls);
            r.m_programs.push_back(std::move(compiled));
            result = r.m_programs.back().get();
        }
        m_compiled.emplace(std::move(key), result);
        return result;
    }

    // What this device or this stage cannot give the program; `skinned`, drawn on a puppet's mesh bent by its skeleton.
    std::optional<std::string> unsupported(const we::Program& program, bool skinned, Vertices vertices) const
    {
        const std::uint32_t components =
            std::min(m_limits.maxVertexOutputComponents, m_limits.maxFragmentInputComponents);
        if (program.varyingLocations * 4 > components) {
            return std::format("its shader passes {} locations between its stages, more than this GPU's {}",
                               program.varyingLocations, components / 4);
        }
        if (program.uniformBytes > m_limits.maxUniformBufferRange) {
            return std::format("its shader's {} bytes of parameters are more than this GPU's {}", program.uniformBytes,
                               m_limits.maxUniformBufferRange);
        }
        for (const Attribute& attribute : program.attributes) {
            if (attribute.location >= m_limits.maxVertexInputAttributes) {
                return std::format("its shader's vertex input {} is past this GPU's {} inputs", shown(attribute.name),
                                   m_limits.maxVertexInputAttributes);
            }
            const std::span<const Input> inputs = kInputsOf[std::size_t(vertices)];
            const bool supplied = std::ranges::any_of(inputs, [&](const Input& input) {
                return attribute.name == input.name && attribute.type.base == input.base && attribute.type.columns == 1 &&
                       (skinned || !input.skinning);
            });
            if (!supplied) {
                return std::format("its shader takes the vertex input {}, which {}", shown(attribute.name),
                                   vertices == Vertices::Ropes       ? "ropes do not supply"
                                   : vertices == Vertices::Particles ? "particles do not supply"
                                                                     : "only puppets and particles supply");
            }
        }
        for (const Sampler& sampler : program.samplers) {
            if (sampler.kind != Sampler::Kind::Texture2D) {
                return std::format("its shader samples texture {} as a 3D or shadow texture, which is not drawn yet", sampler.slot);
            }
        }
        return std::nullopt;
    }

    // Fits the textures, the canvases, the text pictures and the videos' decoders into m_memoryLimit together. The canvases, at
    // four bytes a pixel each, the text and the decoders are counted first; the textures take what is left, halved as
    // m_resolution says. Where they cannot, but for textures HighQuality lets past it, or where pictures would be made again more than
    // kMaxSceneFrameCopies times a frame, each of what reads another layer's picture is left out that does not fit beside the rest,
    // those earlier in the scene staying rather; and where that is not enough the scene is refused; never for the
    // decoders: it has fewer, or none, where that is what makes it fit. Leaves the plans laid out (flatten()).
    BudgetPlan budget()
    {
        BudgetPlan plan;
        // Why the plans cannot stay as they are; nothing where they can.
        const auto amiss = [&]() -> std::string_view {
            if (!flatten()) return kMadeTooOften;
            // Only what making them again adds: fitted() counts all that is kept.
            std::uint64_t keptAgain = 0;
            for (const EffectLayer& layer : r.m_effectLayers) {
                for (std::size_t c = layer.canvasBegin; layer.again && c < layer.canvasEnd; ++c) {
                    if (const Canvas& canvas = r.m_canvases[c]; canvas.kept) keptAgain += 2 * std::uint64_t(canvas.width) * canvas.height * 4;
                }
            }
            if (keptAgain > m_memoryLimit / 2) return kKeepsTooMuch;
            plan = fitted();
            return r.m_texturesUnder[std::size_t(m_resolution)] ? std::string_view() : kNoMemoryForPicture;
        };
        std::string_view why = amiss();
        if (why.empty()) return plan;
        if (const std::vector<Reader> readers = this->readers(); !readers.empty()) {
            const std::vector<LayerPlan> all = m_plans;
            const std::string_view together = why;
            // Why each is left out; nothing for one that stays.
            std::vector<std::string_view> out(readers.size(), together);
            const auto fitsSo = [&] {
                m_giveWay.step();
                why = leave(all, readers, out) ? amiss() : kSourceLeftOut;
                return why.empty();
            };
            // Out one by one they may free nothing, as one picture may have many readers. So all are, and are put back as far as they fit, by halves.
            if (fitsSo()) {
                // Of [begin, end), which is out and does not fit whole, for `reason`.
                const auto putBack = [&](this const auto& self, std::size_t begin, std::size_t end, std::string_view reason) -> void {
                    if (end - begin == 1) {
                        out[begin] = reason;
                        return;
                    }
                    const auto whole = [&](std::size_t from, std::size_t to) {
                        const std::span<std::string_view> half = std::span(out).subspan(from, to - from);
                        std::ranges::fill(half, std::string_view());
                        if (fitsSo()) return true;
                        const std::string_view found = why;
                        std::ranges::fill(half, found);
                        self(from, to, found);
                        return false;
                    };
                    const std::size_t middle = begin + (end - begin) / 2;
                    // Beside one half whole, the other is known not to fit whole.
                    if (whole(middle, end)) self(begin, middle, reason);
                    else whole(begin, middle);
                };
                putBack(0, readers.size(), together);
                if (!why.empty()) fitsSo();
                tellLeftOut(readers, out);
                return plan;
            }
        }
        const std::uint64_t taken = m_budgetedCanvases + r.m_textReserve;
        if (m_resolution == TextureResolution::HighQuality) {
            throw SceneTooLarge(std::format("this scene's effects and text need {} of graphics memory without its pictures, "
                                                    "and the limit for one scene on this graphics card is {}",
                                                    mebibytes(taken), mebibytes(m_memoryLimit)));
        }
        throw SceneTooLarge(std::format("this scene needs {} of graphics memory even with every picture that can be at half size, "
                                        "and the limit for one scene on this graphics card is {}",
                                        mebibytes(taken + plan.bytes), mebibytes(m_memoryLimit)));
    }

    // The same as flatten() left the plans: nothing in m_texturesUnder for a resolution they do not fit with. The canvases others are drawn
    // into are as sharp as the screen where, with the textures as m_resolution holds them, all of it stays within the limit and nothing
    // else loses its place; else at their layers' own size.
    BudgetPlan fitted()
    {
        r.m_sharpGroups = false;
        BudgetPlan plan = counted();
        if (r.m_budgetScale[0] == kMostPerUnit || std::ranges::none_of(r.m_effectLayers, [](const EffectLayer& layer) { return layer.group.has_value(); })) return plan;
        const auto under = r.m_texturesUnder;
        const std::size_t decoding = r.m_mostDecoding;
        r.m_sharpGroups = true;
        plan = counted();
        const std::size_t chosen = std::size_t(m_resolution);
        const bool unchanged = under[chosen] && r.m_texturesUnder[chosen] == under[chosen] && r.m_mostDecoding == decoding;
        // HighQuality goes past the limit by itself.
        if (unchanged && plan.bytes <= m_textureRoom) {
            // Each of the others would settle the canvases for itself, and never at the cost of a texture.
            r.m_texturesUnder = under;
            return plan;
        }
        r.m_sharpGroups = false;
        return counted();
    }
    BudgetPlan counted()
    {
        r.m_texturesUnder = {};
        // Every texture sampled, once each, in the order first sampled.
        m_used.clear();
        std::vector<const we::Texture*> textures;
        std::vector<bool> copied;
        for (const Pending& pending : m_flat) {
            for (const Source& source : pending.slots) {
                if (!source.parsed || std::ranges::contains(m_used, *source.parsed)) continue;
                m_used.push_back(*source.parsed);
                textures.push_back(&m_parsed[*source.parsed].file->texture());
                copied.push_back(m_parsed[*source.parsed].copy.has_value());
            }
        }
        Scale scale = r.m_budgetScale;
        m_budgetedCanvases = r.countedBytes(r.canvasSizes(scale, std::numeric_limits<std::uint64_t>::max()));
        const std::uint64_t taken = m_budgetedCanvases + r.m_textReserve;
        const std::vector<std::uint64_t> decoders = decoderSums();
        BudgetPlan plan;
        for (const auto& row : kTextureResolutions) {
            for (std::size_t most = decoders.size(); most-- > 0;) {
                const std::uint64_t before = taken + decoders[most];
                const std::uint64_t room = m_memoryLimit - std::min(before, m_memoryLimit);
                const std::uint64_t halvedTo = row.action == TextureResolution::HighQuality       ? std::numeric_limits<std::uint64_t>::max()
                                               : row.action == TextureResolution::HighPerformance ? 0
                                                                                                  : room;
                BudgetPlan under = planBudget(textures, r.m_device->textureCompressionBC(), halvedTo, copied);
                const bool fits = before <= m_memoryLimit && (row.action == TextureResolution::HighQuality || under.bytes <= room);
                if (!fits && most > 0) continue;
                if (fits) r.m_texturesUnder[std::size_t(row.action)] = under.bytes;
                if (row.action == m_resolution) {
                    r.m_mostDecoding = most;
                    m_decoderBytes = decoders[most];
                    m_textureRoom = room;
                    // Where it is refused too: the refusal's text tells of its size.
                    plan = std::move(under);
                }
                break;
            }
        }
        return plan;
    }

    // An effect that reads another layer's picture; or, without one, a layer whose own draws do.
    struct Reader {
        const SceneObject* object = nullptr;
        const EffectInstance* effect = nullptr;
    };
    // By a layer's place in the scene's objects, its place in m_plans.
    std::unordered_map<std::size_t, std::size_t> plansByPlace() const
    {
        std::unordered_map<std::size_t, std::size_t> out;
        for (std::size_t p = 0; p < m_plans.size(); ++p) out.emplace(placeOf(*m_plans[p].object), p);
        return out;
    }
    // Every one of them there is, those to be put back first last: the layers, each after those that read it; the effects of shown layers,
    // the first in the scene last; and those of hidden ones, each before those of a layer that reads it, as without that no one sees it.
    std::vector<Reader> readers() const
    {
        std::vector<Reader> out;
        const auto effectsOf = [&](std::size_t p) {
            for (const AppliedPlan& applied : m_plans[p].effects | std::views::reverse) {
                if (std::ranges::any_of(applied.draws, readsLayer)) out.push_back({m_plans[p].object, applied.instance});
            }
        };
        const Seen seen = this->seen();
        std::vector<bool> looked(m_plans.size());
        // Each after all it reads, so that it is put back before them. As deep as layers read one another, which kMostPictureReads bounds.
        const auto look = [&](this const auto& self, std::size_t p) -> void {
            if (looked[p]) return;
            looked[p] = true;
            std::ranges::for_each(seen.sources[p] | std::views::reverse, self);
            if (m_plans[p].forOthers) effectsOf(p);
        };
        for (std::size_t p = m_plans.size(); p-- > 0;) {
            if (!m_plans[p].forOthers) look(p);
        }
        for (std::size_t p = m_plans.size(); p-- > 0;) {
            if (!m_plans[p].forOthers) effectsOf(p);
        }
        const auto planOf = plansByPlace();
        const auto eachOwnRead = [&](const LayerPlan& plan, const auto& fn) {
            for (const auto* own : {&plan.plain, &plan.picture}) {
                for (const Pending& pending : *own) eachRead(pending, [&](std::size_t place) { fn(planOf.at(place)); });
            }
        };
        std::vector<std::size_t> readBy(m_plans.size());
        for (const LayerPlan& plan : m_plans) eachOwnRead(plan, [&](std::size_t source) { ++readBy[source]; });
        std::set<std::size_t> unread;
        const auto offer = [&](std::size_t p) {
            if (readBy[p] == 0 && (std::ranges::any_of(m_plans[p].plain, readsLayer) || std::ranges::any_of(m_plans[p].picture, readsLayer))) unread.insert(p);
        };
        for (std::size_t p = 0; p < m_plans.size(); ++p) offer(p);
        while (!unread.empty()) {
            const std::size_t last = *unread.rbegin();
            unread.erase(last);
            out.push_back({m_plans[last].object, nullptr});
            eachOwnRead(m_plans[last], [&](std::size_t source) {
                --readBy[source];
                offer(source);
            });
        }
        return out;
    }

    // The hidden layers planned for an effect that was left out after all.
    void dropUnread()
    {
        std::vector<bool> unread(m_plans.size());
        for (std::size_t p = 0; p < m_plans.size(); ++p) unread[p] = m_plans[p].forOthers;
        for (const std::size_t p : seen().hidden) unread[p] = false;
        std::erase_if(m_plans, [&](const LayerPlan& plan) { return unread[std::size_t(&plan - m_plans.data())]; });
    }

    // Leaves in m_plans `all` but for those of `readers` that are `out`. False where one that stays reads a layer that does not.
    bool leave(const std::vector<LayerPlan>& all, const std::vector<Reader>& readers, const std::vector<std::string_view>& out)
    {
        m_plans = all;
        const auto planOf = plansByPlace();
        std::vector<bool> gone(m_plans.size());
        for (std::size_t i = 0; i < readers.size(); ++i) {
            if (out[i].empty()) continue;
            const std::size_t p = planOf.at(placeOf(*readers[i].object));
            if (readers[i].effect == nullptr) gone[p] = true;
            else takeOut(m_plans[p], std::size_t(std::ranges::find(m_plans[p].effects, readers[i].effect, &AppliedPlan::instance) - m_plans[p].effects.begin()));
        }
        bool whole = true;
        for (std::size_t p = 0; p < m_plans.size(); ++p) {
            if (gone[p]) continue;
            m_plans[p].eachPending([&](const Pending& pending) { eachRead(pending, [&](std::size_t place) { whole = whole && !gone[planOf.at(place)]; }); });
        }
        std::erase_if(m_plans, [&](const LayerPlan& plan) { return gone[std::size_t(&plan - m_plans.data())]; });
        return whole;
    }
    // Of `readers` those left out, for what `out` says; but nothing of a hidden layer that no one sees as the plans are now.
    void tellLeftOut(const std::vector<Reader>& readers, const std::vector<std::string_view>& out)
    {
        std::set<const SceneObject*> unseen, layers;
        for (const Reader& reader : readers) {
            if (!reachable(*reader.object)) unseen.insert(reader.object);
        }
        for (const std::size_t p : seen().hidden) unseen.erase(m_plans[p].object);
        for (std::size_t i = 0; i < readers.size(); ++i) {
            if (!out[i].empty() && readers[i].effect == nullptr) layers.insert(readers[i].object);
        }
        for (std::size_t i = 0; i < readers.size(); ++i) {
            if (out[i].empty() || unseen.contains(readers[i].object)) continue;
            if (readers[i].effect == nullptr) refuse(*readers[i].object, std::string(out[i]));
            else if (!layers.contains(readers[i].object)) dropEffect(*readers[i].object, *readers[i].effect, out[i]);
        }
    }

    // The plan without that effect, whose canvases and number the later ones move up to.
    static void takeOut(LayerPlan& plan, std::size_t effect)
    {
        const auto own = [&](const CanvasPlan& canvas) { return canvas.effect == effect; };
        const auto first = std::size_t(std::ranges::find_if(plan.canvases, own) - plan.canvases.begin());
        const std::size_t gone = std::erase_if(plan.canvases, own);
        for (CanvasPlan& canvas : plan.canvases) {
            if (canvas.effect && *canvas.effect > effect) --*canvas.effect;
        }
        const auto move = [&](std::array<std::size_t, 2>& canvas) {
            for (std::size_t& at : canvas) at -= at >= first ? gone : 0;
        };
        plan.effects.erase(plan.effects.begin() + std::ptrdiff_t(effect));
        for (AppliedPlan& applied : plan.effects | std::views::drop(effect)) {
            for (Pending& pending : applied.draws) {
                --pending.effect;
                move(pending.target);
                for (Source& source : pending.slots) {
                    if (source.kind == Source::Kind::Canvas) move(source.canvas);
                }
            }
            for (auto& step : applied.steps) {
                if (auto* const copy = std::get_if<EffectLayer::Copy>(&step)) {
                    move(copy->source);
                    move(copy->target);
                }
            }
        }
        if (plan.effects.empty() && !plan.acts()) plan.compose.reset();
    }

    // What the decoders of so many of the scene's videos take at most, from none to as many as may be kept at a time.
    std::vector<std::uint64_t> decoderSums() const
    {
        std::vector<std::uint64_t> each;
        for (const std::size_t index : m_used) {
            if (const SceneVideo* const video = m_parsed[index].player.get()) each.push_back(bytesDecoding(*video));
        }
        std::ranges::sort(each, std::greater());
        std::vector<std::uint64_t> sums{0};
        for (const std::uint64_t bytes : each) {
            if (sums.size() > kMostSceneVideos || (sums.size() > 1 && sums.back() + bytes > m_memoryLimit / 2)) break;
            sums.push_back(sums.back() + bytes);
        }
        return sums;
    }

    // What is shown, and what that reads, directly or through others. All else decides nothing.
    struct Seen {
        // By plan, those whose pictures it reads.
        std::vector<std::vector<std::size_t>> sources;
        // By plan: it is wanted at its own place, being shown there or read by one that comes after it. One read only sooner is not.
        std::vector<bool> atOwnPlace;
        // The plans that are there for others alone, each after one that reads it.
        std::vector<std::size_t> hidden;
        // By plan: the one whose canvas it is drawn on, a later one; nothing for the target.
        std::vector<std::optional<std::size_t>> surface;
        // By plan: it is shown at its own place, on that.
        std::vector<bool> laidIn;
    };
    Seen seen() const
    {
        Seen out{std::vector<std::vector<std::size_t>>(m_plans.size()), std::vector<bool>(m_plans.size()), {}, {}, {}};
        out.surface.resize(m_plans.size());
        out.laidIn.resize(m_plans.size());
        const auto planOf = plansByPlace();
        for (std::size_t p = 0; p < m_plans.size(); ++p) {
            m_plans[p].eachPending([&](const Pending& pending) {
                eachRead(pending, [&, &sources = out.sources[p]](std::size_t place) {
                    if (!std::ranges::contains(sources, planOf.at(place))) sources.push_back(planOf.at(place));
                });
            });
        }
        // From the last place down, so that whatever comes after the one looked at is settled. One looked into needs no second look: what it
        // leads to between the two places has had its own turn since.
        std::vector<bool> looked(m_plans.size());
        for (std::size_t p = m_plans.size(); p-- > 0;) {
            out.laidIn[p] = !m_plans[p].forOthers;
            for (auto in = m_gathering[placeOf(*m_plans[p].object)]; in && !out.surface[p]; in = m_gathering[*in]) {
                const auto by = planOf.find(*in);
                if (by == planOf.end() || !m_plans[by->second].gathers) continue;
                if (out.atOwnPlace[by->second]) out.surface[p] = by->second;
                // A hidden one that nothing reads after all, and all in it.
                else out.laidIn[p] = false;
            }
            if (!out.laidIn[p] && !out.atOwnPlace[p]) continue;
            out.atOwnPlace[p] = true;
            const auto look = [&](this const auto& self, std::size_t at) -> void {
                if (looked[at]) return;
                looked[at] = true;
                if (m_plans[at].forOthers) out.hidden.push_back(at);
                for (const std::size_t source : out.sources[at]) {
                    if (source < p) out.atOwnPlace[source] = true;
                    else self(source);
                }
            };
            look(p);
        }
        return out;
    }

    // A layer drawn, or its picture made, at one moment of the frame. Each is laid in or read, and one made before its layer's place is read.
    struct Making {
        std::size_t plan = 0;
        // Whose turn it is then, by place in m_plans: its own, or an earlier layer's that reads it.
        std::size_t turn = 0;
        // The makings whose pictures it reads, all before it.
        std::vector<std::size_t> sources;
        // The layer is shown with it at its own place.
        bool laidIn = false;
        bool read = false;
        // Its m_effectLayers' entry, where it has one.
        std::optional<std::size_t> layer;
    };
    struct Schedule {
        std::vector<Making> makings;
        // By plan that is shown, or that others are drawn into, the one that stands at its own place.
        std::vector<std::size_t> own;
        Seen seen;
    };
    // When each layer's picture is made, how often, and which of them each reader reads. One is enough for all, made at the layer's place or
    // before its first reader if that comes sooner; but where it takes in the frame behind it, itself or by what it reads, a reader
    // before its place needs one of what is behind that reader, and its own place another. Nothing where that is too often.
    std::optional<Schedule> schedule() const
    {
        Schedule out;
        out.seen = this->seen();
        const Seen& seen = out.seen;
        out.own.resize(m_plans.size());
        std::vector<std::optional<std::size_t>> last(m_plans.size());
        // The turn from which on its picture is no longer another one: its own place where it reads the frame, or as soon as all it reads is.
        std::vector<std::size_t> settled(m_plans.size());
        std::size_t again = 0;
        const auto make = [&](this const auto& self, std::size_t p, std::size_t turn) -> std::size_t {
            if (last[p] && out.makings[*last[p]].turn >= std::min(settled[p], turn)) return *last[p];
            Making making{.plan = p, .turn = turn};
            const bool readsFrame = m_plans[p].pictureReadsFrame() || std::ranges::any_of(m_plans[p].effects, &AppliedPlan::readsFrame);
            settled[p] = readsFrame ? p : 0;
            for (const std::size_t source : seen.sources[p]) {
                making.sources.push_back(self(source, turn));
                out.makings[making.sources.back()].read = true;
                settled[p] = std::max(settled[p], std::min(settled[source], p));
            }
            again += last[p].has_value();
            last[p] = out.makings.size();
            out.makings.push_back(std::move(making));
            return *last[p];
        };
        for (std::size_t p = 0; p < m_plans.size(); ++p) {
            if (!seen.atOwnPlace[p]) continue;
            out.own[p] = make(p, p);
            if (seen.laidIn[p]) out.makings[out.own[p]].laidIn = true;
            if (again > kMaxSceneFrameCopies) return std::nullopt;
        }
        return out;
    }

    // The plans in drawing order, as they are now: the passes in m_flat, the records record() walks, and each layer's
    // canvases, from here on indexed in m_canvases. With schedule() the one place that says who reads whose picture: when each is made, how
    // long it is held and what its size goes by all follow from here (EffectLayer::readers, `until`). False, with nothing laid out, where
    // schedule() has nothing.
    bool flatten()
    {
        r.m_items.clear();
        r.m_effectLayers.clear();
        r.m_canvases.clear();
        m_flat.clear();
        std::optional<Schedule> scheduled = schedule();
        if (!scheduled) return false;
        Schedule& order = *scheduled;
        const auto planOf = plansByPlace();
        // By plan that others are drawn into: how many layers were run before it was opened; and whether one of them reads what is behind it.
        std::vector<std::optional<std::size_t>> opened(m_plans.size());
        std::vector<bool> backdrop(m_plans.size());
        const auto open = [&](this const auto& self, std::size_t p) -> void {
            if (opened[p]) return;
            if (order.seen.surface[p]) self(*order.seen.surface[p]);
            opened[p] = r.m_effectLayers.size();
            r.m_items.push_back({Item::Kind::Open, p});
        };
        // The canvas of a plan that others are drawn into is as solid as the target: a copy of that, or of one that is.
        const auto solid = [&](this const auto& self, std::size_t p) -> bool {
            return m_plans[p].copies && (!order.seen.surface[p] || self(*order.seen.surface[p]));
        };
        const auto layerRead = [&](const Making& by, std::size_t place) -> EffectLayer& {
            const auto source = std::ranges::find_if(by.sources, [&, from = planOf.at(place)](std::size_t at) { return order.makings[at].plan == from; });
            return r.m_effectLayers[order.makings[*source].layer.value()];
        };
        const auto add = [&](Pending pending, const Making& by, std::size_t canvasBase) {
            const bool onCanvas = pending.part == Draw::Part::Picture || pending.part == Draw::Part::Effect;
            for (Source& source : pending.slots) {
                if (source.kind == Source::Kind::Canvas) source.canvas = {source.canvas[0] + canvasBase, source.canvas[1] + canvasBase};
                if (source.kind != Source::Kind::Layer) continue;
                EffectLayer& of = layerRead(by, source.canvas[0]);
                of.readers.push_back({m_flat.size(), onCanvas ? by.layer : std::nullopt});
                source = {Source::Kind::Canvas, std::nullopt, {of.pictures[0], of.pictures[0]}};
            }
            pending.target = {pending.target[0] + canvasBase, pending.target[1] + canvasBase};
            pending.layer = by.layer;
            // A picture is made at its first reader's turn, but laid in at the layer's own place.
            pending.surface = order.seen.surface[onCanvas ? by.turn : by.plan];
            for (auto in = pending.surface; in && pending.readsFrame(); in = order.seen.surface[*in]) {
                backdrop[*in] = true;
                ++pending.landings;
            }
            m_flat.push_back(std::move(pending));
            return m_flat.size() - 1;
        };
        // What is sampled now is held until the last layer run so far; or the next, before which layOut() places a canvas opened since.
        const auto sampledNow = [&] {
            const std::size_t next = r.m_effectLayers.size();
            return std::ranges::contains(opened, std::optional(next)) ? next : next - 1;
        };
        const auto held = [&](const Pending& pending, const Making& by) {
            eachRead(pending, [&](std::size_t place) { layerRead(by, place).until = sampledNow(); });
        };
        std::vector<bool> entered(m_plans.size());
        const auto enter = [&](Making& making) {
            const LayerPlan& plan = m_plans[making.plan];
            const std::size_t layer = r.m_effectLayers.size();
            const std::size_t base = r.m_canvases.size();
            making.layer = layer;
            EffectLayer out;
            out.node = node(*plan.object);
            out.object = plan.object->id;
            out.axes = plan.axes;
            out.again = entered[making.plan];
            out.read = making.read;
            entered[making.plan] = true;
            const bool clear = plan.gathers && !solid(making.plan);
            out.readsFrame = plan.pictureReadsFrame() || clear;
            out.surface = order.seen.surface[making.turn];
            out.pictures = {base, base + 1};
            out.canvasBegin = base;
            out.until = layer;
            for (const CanvasPlan& canvas : plan.canvases) {
                Canvas& made = r.m_canvases.emplace_back();
                made.nominalWidth = canvas.width;
                made.nominalHeight = canvas.height;
                made.kept = canvas.kept;
                made.effect = canvas.effect;
                made.sizing = canvas.sizing;
                if (!canvas.kept) continue;
                made.width = canvas.width;
                made.height = canvas.height;
            }
            if (plan.gathers) {
                EffectLayer::Group& group = out.group.emplace();
                group.rect = rectOf(std::get<ImageObject>(plan.object->content), false);
                group.clear = clear;
                group.opened = opened[making.plan].value();
                if (backdrop[making.plan]) {
                    group.backdrop = r.m_canvases.size();
                    Canvas& made = r.m_canvases.emplace_back();
                    made.nominalWidth = plan.canvases.front().width;
                    made.nominalHeight = plan.canvases.front().height;
                }
            }
            out.canvasEnd = r.m_canvases.size();
            out.text = plan.text;
            const auto tagged = [&](const Pending& pending) { return add(pending, making, base); };
            out.plainBegin = m_flat.size();
            if (making.laidIn) std::ranges::for_each(plan.plain, tagged);
            out.plainEnd = out.pictureBegin = m_flat.size();
            for (const Pending& pending : plan.picture) tagged(pending);
            out.pictureEnd = m_flat.size();
            if (clear || plan.looks) out.settle = tagged(settling(plan, clear));
            for (const AppliedPlan& applied : plan.effects) {
                EffectLayer::Applied run{switchOf(*plan.object, *applied.instance), {}, applied.flips, applied.readsFrame, applied.feedback};
                run.keeps = std::ranges::any_of(plan.canvases, [&](const CanvasPlan& c) { return c.kept && c.effect == out.effects.size(); });
                std::vector<std::size_t> draws;
                for (const Pending& pending : applied.draws) {
                    run.timed = run.timed || (run.feedback && pending.compiled->readsFrameTime);
                    draws.push_back(tagged(pending));
                }
                for (const auto& step : applied.steps) {
                    if (const auto* draw = std::get_if<std::size_t>(&step)) {
                        run.steps.push_back({draws[*draw]});
                    } else {
                        const auto& copy = std::get<EffectLayer::Copy>(step);
                        run.steps.push_back({EffectLayer::Copy{{copy.source[0] + base, copy.source[1] + base},
                                                               {copy.target[0] + base, copy.target[1] + base},
                                                               copy.stepped}});
                    }
                }
                out.effects.push_back(std::move(run));
            }
            out.effectsEnd = m_flat.size();
            if (plan.compose && making.laidIn) out.compose = tagged(*plan.compose);
            out.mixes = plan.acts() && out.compose && plan.compose->image->blendMode != 0;
            if (out.group && out.read) {
                bool odd = out.settle.has_value();
                for (const EffectLayer::Applied& effect : out.effects) odd = odd != (effect.flips && valueAt(effect.visible.on, start()));
                out.group->begins = odd;
            }
            r.m_effectLayers.push_back(std::move(out));
            plan.eachPending([&](const Pending& pending) { held(pending, making); });
            r.m_items.push_back({Item::Kind::Picture, layer});
        };
        std::vector<bool> counted(m_plans.size());
        std::uint64_t text = 0;
        auto next = order.makings.begin();
        for (std::size_t p = 0; p < m_plans.size(); ++p) {
            if (order.seen.atOwnPlace[p]) {
                if (order.seen.surface[p]) open(*order.seen.surface[p]);
                if (m_plans[p].gathers) open(p);
            }
            for (; next != order.makings.end() && next->turn == p; ++next) {
                const LayerPlan& plan = m_plans[next->plan];
                if (!counted[next->plan]) text += plan.textReserve;
                counted[next->plan] = true;
                if (next->read || !plan.effects.empty() || plan.acts()) enter(*next);
            }
            const LayerPlan& plan = m_plans[p];
            if (!order.seen.laidIn[p]) continue;
            const Making& own = order.makings[order.own[p]];
            if (own.layer) {
                // Laid in, or drawn without its effects, only here.
                r.m_items.push_back({Item::Kind::EffectLayer, *own.layer});
                r.m_effectLayers[*own.layer].until = sampledNow();
            }
            for (const Pending& pending : plan.plain) {
                held(pending, own);
                if (!own.layer) r.m_items.push_back({Item::Kind::Draw, add(pending, own, 0)});
            }
        }
        r.m_textReserve = std::min(text, kSceneTextBudgetBytes);

        // What is drawn into another layer came before that layer, which has its place only now.
        const auto layerOf = [&](std::size_t p) { return *order.makings[order.own[p]].layer; };
        for (Pending& pending : m_flat) {
            if (!pending.surface) continue;
            const std::size_t p = *pending.surface;
            pending.surface = layerOf(p);
            // One added to what is there, or mixed with it by its own shader, covers none of it: how far it does is told by the change alone.
            const bool adds = pending.blend == Blend::Add || (pending.blend == Blend::Replace && pending.readsFrame());
            pending.covers = (pending.part == Draw::Part::Plain || pending.part == Draw::Part::Compose) && !adds && !solid(p);
        }
        for (EffectLayer& layer : r.m_effectLayers) {
            if (layer.surface) layer.surface = layerOf(*layer.surface);
        }
        for (Item& item : r.m_items) {
            if (item.kind == Item::Kind::Open) item.index = layerOf(item.index);
        }
        return true;
    }

    // What the plans hold besides, once budget() has settled which they are; none is needed after it.
    void settle()
    {
        // The words' pictures of hidden texts that nothing reads after all.
        for (std::size_t i = 0; i < r.m_texts.size(); ++i) {
            if (std::ranges::contains(m_flat, std::optional(i), &Pending::text)) continue;
            TextLayer& text = r.m_texts[i];
            r.m_textBytes -= text.picture.bytes();
            r.releaseText(text.picture);
            text.layout = {};
            text.look = {};
        }
        m_plans.clear();
        if (m_scene.clearEnabled) r.m_clearColor = live(m_scene.clearColor);
        const Scene::Parallax& parallax = m_scene.parallax;
        if (!fixed(parallax.on) || parallax.on.value) {
            r.m_parallax = Parallax{live(parallax.on), live(parallax.amount), live(parallax.delay), live(parallax.mouseInfluence)};
        }
        r.m_readsPointer = r.m_readsPointer || std::ranges::any_of(m_flat, [](const Pending& pending) {
            return pending.compiled != nullptr && pending.compiled->followsPointer();
        });
        if (m_glow.empty()) return;
        r.m_glow = std::make_unique<Glow>(Glow{.on = live(m_scene.bloom),
                                               .hdr = {m_scene.hdr, r.m_settings},
                                               .hdrThreshold = std::nullopt,
                                               .hdrFeather = {m_scene.bloomHdrFeather.value_or(Field<double>{}), r.m_settings},
                                               .firstDraw = m_flat.size()});
        if (m_scene.bloomHdrThreshold) r.m_glow->hdrThreshold.emplace(*m_scene.bloomHdrThreshold, r.m_settings);
        std::ranges::move(m_glow, std::back_inserter(m_flat));
        m_glow.clear();
    }

    // Uploads every texture a pass to be drawn samples, once each, as `plan` holds it.
    void upload(const BudgetPlan& plan)
    {
        solid("placeholder", 0xff);
        solid("clear", 0);
        const std::vector<std::size_t>& used = m_used;
        std::vector<const we::Texture*> textures;
        for (std::size_t index : used) textures.push_back(&m_parsed[index].file->texture());
        const bool blocks = r.m_device->textureCompressionBC();
        r.m_textureMemory.before = plan.bytesBefore;
        r.m_textureMemory.held = plan.bytes;
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (plan.shapes[i].halved) {
                r.m_textureMemory.shrunk.push_back({shown(m_parsedName[used[i]]),
                                                    textureShape(*textures[i], blocks, false, plan.shapes[i].copied).bytes,
                                                    plan.shapes[i].bytes});
            }
        }
        if (m_resolution == TextureResolution::HighPerformance) {
            std::fprintf(stderr, "SceneRenderer: %zu of the scene's %zu textures are held at half size as set, %s instead of %s\n",
                         r.m_textureMemory.shrunk.size(), used.size(), mebibytes(plan.bytes).c_str(), mebibytes(plan.bytesBefore).c_str());
        } else if (!r.m_textureMemory.shrunk.empty()) {
            std::string list;
            for (const Shrunk& shrunk : r.m_textureMemory.shrunk) {
                list += std::format("{}{} ({} -> {})", list.empty() ? "" : ", ", shrunk.file, mebibytes(shrunk.bytesBefore),
                                    mebibytes(shrunk.bytes));
            }
            std::fprintf(stderr, "SceneRenderer: the scene's textures take %s, which with %s of effect canvases, %s of text and %s for its videos is "
                                 "more than its limit of %s, so the largest were halved to %s: %s\n",
                         mebibytes(plan.bytesBefore).c_str(), mebibytes(m_budgetedCanvases).c_str(),
                         mebibytes(r.m_textReserve).c_str(), mebibytes(m_decoderBytes).c_str(), mebibytes(m_memoryLimit).c_str(),
                         mebibytes(plan.bytes).c_str(), list.c_str());
        }
        // Those that will not be kept make room before anything else asks for it.
        for (std::size_t index = 0; index < m_parsed.size(); ++index) {
            if (!std::ranges::contains(used, index)) m_parsed[index].player.reset();
        }
        std::size_t players = 0;
        for (const std::size_t index : used) {
            if (SceneVideo* const player = m_parsed[index].player.get(); player != nullptr && ++players > r.m_mostDecoding) player->rest();
        }

        std::unordered_map<std::size_t, std::size_t> uploadedIndex;
        std::map<std::size_t, std::size_t> videoOf;
        for (std::size_t i = 0; i < used.size(); ++i) {
            Parsed& parsed = m_parsed[used[i]];
            uploadTexture(parsed, plan.shapes[i], m_parsedName[used[i]]);
            uploadedIndex.emplace(used[i], r.m_textures.size() - 1);
            if (SceneVideo* const player = r.m_textures.back()->video.get()) {
                videoOf.emplace(r.m_textures.size() - 1, r.m_videos.size());
                VideoLayer& video = r.m_videos.emplace_back();
                video.player = player;
                // Its first picture is drawn, and it opens again where it finds room.
                if (m_videoMeans.withoutRoom || r.m_videos.size() > r.m_mostDecoding) player->rest();
                // Any layer's, as those of all that show it say the same (Setup::Pictures::Video::same).
                for (std::size_t place = 0; r.m_scripts && video.run == nullptr && place < m_scene.objects.size(); ++place) {
                    const ScriptRun* const run = r.m_scripts->videoRun(place);
                    if (run != nullptr && shownPicture(std::get<ImageObject>(m_scene.objects[place].content)) == used[i]) video.run = run;
                }
            }
            m_giveWay.step();
        }
        for (const Pending& pending : m_flat) {
            Draw draw;
            draw.compiled = pending.compiled;
            draw.part = pending.part;
            draw.space = pending.space;
            draw.layer = pending.layer;
            draw.effect = pending.effect;
            draw.surface = pending.surface;
            draw.landings = pending.landings;
            draw.fullScreen = pending.fullScreen;
            draw.target = pending.target;
            draw.parities = pending.parities;
            draw.text = pending.text;
            draw.behind = pending.behind;
            draw.ofAlbums = pending.ofAlbums;
            draw.albums = pending.albums;
            draw.particles = pending.particles;
            draw.facing = pending.facing;
            draw.rope = pending.rope;
            r.m_showsAlbums = r.m_showsAlbums || draw.ofAlbums != 0;
            r.m_readsSound = r.m_readsSound || draw.compiled->readsSound;
            for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                const Source& source = pending.slots[slot];
                switch (source.kind) {
                case Source::Kind::Placeholder:
                    break;
                case Source::Kind::Texture:
                    draw.slots[slot].index[0] = uploadedIndex.at(*source.parsed);
                    if (const auto video = videoOf.find(draw.slots[slot].index[0]); video != videoOf.end()) {
                        std::vector<std::size_t>& draws = r.m_videos[video->second].draws;
                        if (draws.empty() || draws.back() != r.m_draws.size()) draws.push_back(r.m_draws.size());
                    }
                    break;
                case Source::Kind::Album:
                    draw.slots[slot] = {Draw::Slot::Kind::Album, source.canvas, false};
                    break;
                case Source::Kind::Clear:
                    draw.slots[slot].index[0] = 1;
                    break;
                case Source::Kind::Frame:
                    draw.slots[slot].kind = Draw::Slot::Kind::Frame;
                    draw.readsFrame = true;
                    break;
                case Source::Kind::Canvas:
                    draw.slots[slot] = {Draw::Slot::Kind::Canvas, source.canvas, source.stepped};
                    draw.readsKept = draw.readsKept || r.m_canvases[source.canvas[0]].kept;
                    break;
                case Source::Kind::Glow:
                    draw.slots[slot] = {Draw::Slot::Kind::Glow, source.canvas, false};
                    break;
                case Source::Kind::Text:
                    draw.slots[slot] = {Draw::Slot::Kind::Text, source.canvas, false};
                    break;
                case Source::Kind::Layer:
                    // flatten() has made it a Canvas.
                    break;
                }
            }
            draw.sharedCopy = pending.sharedCopy;
            draw.pipeline = r.pipelineFor(*pending.compiled, pending.blend, pending.attachment,
                                            pending.rope        ? Vertices::Ropes
                                            : pending.particles ? Vertices::Particles
                                                                : Vertices::Quads,
                                            pending.cullsBack);
            draw.covering = draw.pipeline;
            if (pending.covers) draw.covering = r.pipelineFor(*pending.compiled, pending.blend, Attachment::Canvas, draw.pipeline.vertices, pending.cullsBack);
            r.m_layersReadFrame = r.m_layersReadFrame || (draw.readsFrame && draw.part != Draw::Part::Glow);
            r.m_draws.push_back(draw);
            m_giveWay.step();
        }
        // Every effect's, shown or not, so the copy is there when a setting shows one.
        for (const EffectLayer& layer : r.m_effectLayers) {
            r.m_layersReadFrame = r.m_layersReadFrame || layer.readsFrame ||
                                  std::ranges::any_of(layer.effects, [](const EffectLayer::Applied& e) { return e.readsFrame; });
        }
    }

    // Owned by the renderer before anything is made for it, so releaseObjects() frees what a throw
    // leaves part made.
    Uploaded& emplaceTexture(std::string name, TextureShape shape)
    {
        Uploaded& held = *r.m_textures.emplace_back(std::make_unique<Uploaded>());
        held.name = std::move(name);
        held.images.reserve(shape.images.size());
        held.views.reserve(shape.images.size());
        held.shape = std::move(shape);
        return held;
    }

    // One pixel, each of its bytes `value`.
    void solid(const char* name, std::uint8_t value)
    {
        TextureShape shape;
        shape.format = TextureFormat::Rgba8;
        shape.images.push_back({0, false, {{1, 1}}});
        Uploaded& held = emplaceTexture(name, std::move(shape));
        held.stored.push_back({1, 1});
        held.sampler = r.m_samplers[1];
        held.images.push_back(createImage(held.shape, 0));
        copyLevels(held.images[0].image, held.name, held.shape, held.shape.images[0].levels,
                   [value](std::size_t) { return std::vector<std::uint8_t>(4, value); });
        held.views.push_back(createView(held.images[0].image, vkFormat(TextureFormat::Rgba8), 1));
    }

    // At the first target's sizes, the kept ones at their own.
    void createCanvases()
    {
        r.m_canvasWritten.assign(r.m_canvases.size(), 0);
        if (r.m_canvases.empty()) return;
        const CanvasSizes sizes = r.canvasSizes(r.m_canvasScale, r.canvasRoomLeft());
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            r.m_canvases[i].width = sizes[i][0];
            r.m_canvases[i].height = sizes[i][1];
        }
        r.m_canvasBytes = r.makeSharedCanvases(r.m_canvases, r.m_canvasMemory);
        for (Canvas& canvas : r.m_canvases) {
            if (canvas.kept) r.makeKept(canvas);
        }
    }

    AllocatedImage createImage(const TextureShape& shape, std::size_t image)
    {
        const auto& levels = shape.images[image].levels;
        return r.m_device->memory().createImage(
            sampledImageInfo(heldFormat(shape), levels.front().width, levels.front().height, std::uint32_t(levels.size())), "scene-texture");
    }

    VkImageView createView(VkImage image, VkFormat format, std::uint32_t levels)
    {
        return createImageView(r.m_device->device(), image, format, levels, "SceneRenderer: vkCreateImageView");
    }

    // Every level of `image` through one staging buffer, left ready to sample. `level(i)` gives level i
    // in `format`, as textureLevelBytes() sizes it, and is called only under await(); each is copied in and
    // dropped before the next. The
    // buffer is made only once level 0, the largest, is decoded, so the buffer and that decode's own
    // working memory (a whole picture, or a level before halving) are never held together.
    void copyLevels(VkImage image, std::string_view name, const TextureShape& shape, const std::vector<HeldLevel>& sizes,
                    const std::function<std::vector<std::uint8_t>(std::size_t)>& level)
    {
        std::vector<VkBufferImageCopy> copies;
        VkDeviceSize total = 0;
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            VkBufferImageCopy copy{};
            // Each level's start must be a multiple of its texel or block size, which every level's size is.
            copy.bufferOffset = total;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, std::uint32_t(i), 0, 1};
            copy.imageExtent = {sizes[i].width, sizes[i].height, 1};
            copies.push_back(copy);
            total += heldLevelBytes(shape, sizes[i].width, sizes[i].height);
        }
        std::vector<std::uint8_t> first;
        m_giveWay.await([&](std::stop_token) { first = level(0); });
        AllocatedBuffer staging = r.m_device->memory().createBuffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, HostAccess::Write,
                                                                   "scene-texture-staging");
        StagingGuard guard(*r.m_device, staging, "a scene texture's staging buffer");
        m_giveWay.await([&](std::stop_token stop) {
            for (std::size_t i = 0; i < sizes.size() && !stop.stop_requested(); ++i) {
                const std::vector<std::uint8_t> bytes = i == 0 ? std::move(first) : level(i);
                const VkDeviceSize end = i + 1 < copies.size() ? copies[i + 1].bufferOffset : total;
                if (bytes.size() != end - copies[i].bufferOffset) {
                    throw WallpaperContentError(std::format("SceneRenderer: the texture {} decodes level {} to {} bytes, not {}",
                                                            shown(name), i, bytes.size(), end - copies[i].bufferOffset));
                }
                std::memcpy(static_cast<std::uint8_t*>(staging.mapped) + copies[i].bufferOffset, bytes.data(), bytes.size());
            }
        });
        r.m_device->memory().flushForHostWrite(staging);
        guard.read = true;
        r.m_device->immediateSubmit([&](VkCommandBuffer cmd) { recordLevelCopies(cmd, staging.buffer, image, copies); });
    }

    // What SharedPictures knows a picture of the package by: the package's file as it was opened, the name in it, and all that makes
    // the image what it is.
    std::string sharedName(const std::string& name, const TextureShape& shape, std::size_t image) const
    {
        const std::vector<HeldLevel>& levels = shape.images[image].levels;
        return std::format("{} {} {} {} {} {} {}x{} {}", identityText(m_files.package().identity()), name, int(heldFormat(shape)), shape.copied,
                           shape.halved, image, levels.front().width, levels.front().height, levels.size());
    }

    // Where the shape is copied, it is held as its compressed copy. Where it is a video, that draws into it, its first picture at once.
    void uploadTexture(Parsed& parsed, const TextureShape& shape, const std::string& name)
    {
        const TextureFile& file = *parsed.file;
        const we::Texture& texture = file.texture();
        Uploaded& held = emplaceTexture(name, shape);
        held.pictureWidth = texture.pictureWidth;
        held.pictureHeight = texture.pictureHeight;
        held.frames = texture.frames;
        held.frameEnds = frameEndsOf(texture);
        held.sampler = r.m_samplers[(texture.nearestFilter() ? 2 : 0) + (texture.clampToEdge() ? 1 : 0)];
        for (const TextureImage& image : texture.images) held.stored.push_back({image.levels.front().width, image.levels.front().height});
        if (parsed.player) {
            const HeldLevel& size = shape.images.front().levels.front();
            VkImageCreateInfo info = sampledImageInfo(OffscreenTargetManager::kFormat, size.width, size.height, 1);
            info.usage = OffscreenTargetManager::kUsage;
            held.images.push_back(r.m_device->memory().createImage(info, "scene-video"));
            held.views.push_back(createView(held.images.back().image, OffscreenTargetManager::kFormat, 1));
            held.video = std::move(parsed.player);
            held.video->drawOnto(held.images.back(), held.views.back(), size.width, size.height, m_videoMeans.withoutRoom, [this] { m_giveWay.step(); });
            return;
        }
        for (std::size_t i = 0; i < texture.images.size(); ++i) {
            const auto& levels = shape.images[i].levels;
            SharedPictures& pictures = r.m_sharing->pictures;
            const std::string shared = parsed.packaged ? sharedName(name, shape, i) : std::string();
            AllocatedImage& image = held.images.emplace_back(shared.empty() ? AllocatedImage{} : pictures.hold(shared));
            if (image.image == VK_NULL_HANDLE) {
                image = createImage(shape, i);
                copyLevels(image.image, name, shape, levels, [&](std::size_t level) {
                    if (shape.copied) {
                        auto blocks = parsed.copy->level(texture, i, shape.images[i].firstLevel + level);
                        if (!blocks) {
                            throw PictureCopyUnreadable(
                                std::format("SceneRenderer: the compressed copy of the texture {} {}", shown(name), blocks.error()));
                        }
                        return std::move(*blocks);
                    }
                    auto decoded = heldLevel(file, shape, i, level);
                    if (!decoded) {
                        throw WallpaperContentError(
                            std::format("SceneRenderer: the texture {} does not decode: {}", shown(name), decoded.error()));
                    }
                    return std::move(*decoded);
                });
                if (!shared.empty()) pictures.offer(shared, image);
            }
            held.views.push_back(createView(image.image, heldFormat(shape), std::uint32_t(levels.size())));
        }
    }

    // Each pass's quads, the fields its uniforms are filled from each frame, and its place among the
    // uniforms and descriptor sets.
    void geometry()
    {
        std::vector<Vertex> vertices;
        std::vector<std::uint16_t> indices(kQuadIndices.begin(), kQuadIndices.end());
        // Each mesh as laid down: its puppet, texture coordinate scales and middle; its first vertex and first index.
        std::map<std::tuple<const Puppet*, double, double, double, double>, std::array<std::uint32_t, 2>> meshes;
        // By node, the layers that others are drawn into.
        std::unordered_map<std::size_t, std::size_t> groups;
        for (std::size_t i = 0; i < m_flat.size(); ++i) {
            const Pending& pending = m_flat[i];
            Draw& draw = r.m_draws[i];
            const bool ownPicture = pending.part == Draw::Part::Plain || pending.part == Draw::Part::Picture;
            const bool ownValues = ownPicture && !pending.looksLater;
            const bool hasPicture = draw.slots[0].kind == Draw::Slot::Kind::Texture && draw.slots[0].index[0] != 0;
            const Uploaded* picture = hasPicture ? r.m_textures[draw.slots[0].index[0]].get() : nullptr;
            if (ownPicture && !repeats(draw) && pending.image->size && !fixed(*pending.image->size)) ++m_movingSizes;
            // A glow pass is of no layer: it covers what it draws into, through no node.
            const bool ofLayer = pending.part != Draw::Part::Glow;
            if (ofLayer && !pending.text) draw.rect = rectOf(*pending.image, pending.fullScreen);
            const Corners at = draw.rect;
            // A frame table on a program that cannot place a frame is no sheet: the program samples the
            // layer's 0..1 over the whole first image, so that is drawn, still, as any plain picture.
            const Pending::Quad shape = pending.quad();
            if (shape == Pending::Quad::Picture && hasPicture && pending.compiled->placesPicture && picture->frames) {
                draw.sheet = picture;
                if (r.m_scripts) draw.sheetRun = r.m_scripts->sheetRun(placeOf(*pending.object));
            }

            // The part `part` of the layer, its texture coordinates running to (u1, v1) over the whole.
            const bool clip = shape == Pending::Quad::Clip;
            const auto quad = [&](const FramePart& part, double u1, double v1) {
                const auto vertex = [&](double u, double v) {
                    const float x = clip ? float(2 * u - 1) : float(at.x0 + u * (at.x1 - at.x0));
                    const float y = clip ? float(2 * v - 1) : float(at.y1 - v * (at.y1 - at.y0));
                    vertices.push_back({{x, y, 0.0f}, {float(u * u1), float(v * v1)}, {1.0f, 1.0f, 1.0f, 1.0f}});
                };
                vertex(part.u0, part.v0);
                vertex(part.u0, part.v1);
                vertex(part.u1, part.v0);
                vertex(part.u1, part.v1);
            };
            // Its texture coordinates running to (u1, v1) over the picture, as a quad's do; each mesh once for each of those. One
            // bent by a skeleton stays in its own space: its bones' skin matrices place it in the layer (PuppetLayer::middle), as
            // they place the points pinned to it.
            const auto mesh = [&](const Puppet& puppet, double u1, double v1) {
                const bool bent = !puppet.bones.empty();
                const std::array<double, 2> middle = bent ? std::array<double, 2>{} : std::array{(at.x0 + at.x1) / 2, (at.y0 + at.y1) / 2};
                const auto [held, fresh] = meshes.try_emplace({&puppet, u1, v1, middle[0], middle[1]});
                if (fresh) {
                    held->second = {std::uint32_t(vertices.size()), std::uint32_t(indices.size())};
                    for (const PuppetVertex& from : puppet.vertices) {
                        Vertex& made = vertices.emplace_back(Vertex{{float(from.position[0] + middle[0]), float(from.position[1] + middle[1]),
                                                                     from.position[2]},
                                                                    {float(from.texCoord[0] * u1), float(from.texCoord[1] * v1)}});
                        std::ranges::copy(from.bones, made.blendIndices);
                        std::ranges::copy(from.weights, made.blendWeights);
                    }
                    indices.insert(indices.end(), puppet.indices.begin(), puppet.indices.end());
                }
                draw.firstVertex = held->second[0];
                draw.firstIndex = held->second[1];
                draw.indexCount = std::uint32_t(puppet.indices.size());
                if (bent) {
                    draw.puppet = r.m_nodes[draw.node].puppet;
                    r.m_puppets[*draw.puppet].drawn = true;
                }
            };
            if (ofLayer) draw.node = node(*pending.object);
            draw.firstVertex = std::uint32_t(vertices.size());
            if (pending.particles) {
                // Its quads are the framing's, made anew each frame.
            } else if (pending.mesh != nullptr && !clip) {
                // A sheet's frame is placed by g_Texture0Rotation, and its picture within a padded texture is unless the
                // program places it itself, as for a quad; the effects' result fills its canvas.
                const bool corner = hasPicture && !draw.sheet && !pending.compiled->placesPicture;
                mesh(*pending.mesh, corner ? std::min(1.0, double(picture->pictureWidth) / picture->stored.front().width) : 1,
                     corner ? std::min(1.0, double(picture->pictureHeight) / picture->stored.front().height) : 1);
            } else if (shape != Pending::Quad::Picture) {
                quad({}, 1, 1);
            } else if (draw.sheet) {
                // Texture coordinates run over the frame, which g_Texture0Rotation and
                // g_Texture0Translation place in its image.
                const auto part = [&](const TextureFrame& frame) { return framePart(frame, picture->stored.at(frame.image)); };
                const auto& frames = picture->frames->frames;
                draw.quadPerFrame = std::ranges::any_of(frames, [&](const TextureFrame& frame) {
                    const auto inside = part(frame);
                    return !inside || !inside->whole();
                });
                if (!draw.quadPerFrame) quad({}, 1, 1);
                // A frame wholly outside its picture gets a quad of no area.
                for (std::size_t f = 0; draw.quadPerFrame && f < frames.size(); ++f) quad(part(frames[f]).value_or(FramePart{0, 0, 0, 0}), 1, 1);
            } else if (hasPicture && !pending.compiled->placesPicture) {
                // To the picture's corner within a padded texture; a program that places its picture
                // is given that share in g_Texture0Rotation instead.
                quad({}, std::min(1.0, double(picture->pictureWidth) / picture->stored.front().width),
                     std::min(1.0, double(picture->pictureHeight) / picture->stored.front().height));
            } else {
                quad({}, 1, 1);
            }

            // An effect's passes and the laying-in are neither tinted nor faded: the picture was.
            const Resolved<double> whole({1.0}, r.m_settings);
            draw.alpha = ownValues ? live(pending.image->alpha) : whole;
            draw.brightness = ownValues ? live(pending.image->brightness) : whole;
            draw.color = ownValues ? live(pending.image->color) : Resolved<Vec3>({{1.0, 1.0, 1.0}}, r.m_settings);
            for (const Parameter& parameter : pending.compiled->program.parameters) {
                const Field<Constant>* set = nullptr;
                for (const auto* constants : {pending.constants, &pending.pass->constants}) {
                    if (set != nullptr || constants == nullptr || parameter.material.empty()) continue;
                    if (const auto found = constants->find(parameter.material); found != constants->end()) set = &found->second;
                }
                const Field<Constant>* unset = nullptr;
                if (pending.unset != nullptr && !parameter.material.empty()) {
                    if (const auto found = pending.unset->find(parameter.material); found != pending.unset->end()) unset = &found->second;
                }
                // The material's own, which a script may set there.
                if (set != nullptr && unset != nullptr) set = std::exchange(unset, nullptr);
                for (const auto& [of, from] : {std::pair{&draw.constantOf, set}, std::pair{&draw.unsetOf, unset}}) {
                    of->push_back(from == nullptr ? -1 : std::int32_t(draw.constants.size()));
                    if (from != nullptr) draw.constants.push_back(live(*from));
                }
            }

            draw.uniformOffset = r.m_frameUniformBytes;
            r.m_frameUniformBytes += (draw.uniformBytes() + r.m_uniformAlignment - 1) / r.m_uniformAlignment * r.m_uniformAlignment;
            draw.firstSet = r.m_descriptorSets;
            r.m_descriptorSets += draw.sets() * draw.landings;
        }
        for (std::size_t l = 0; l < r.m_effectLayers.size(); ++l) {
            if (r.m_effectLayers[l].group) groups.emplace(r.m_effectLayers[l].node, l);
        }
        // Each after its parent.
        for (Node& each : r.m_nodes) {
            if (!each.parent || groups.empty()) continue;
            const auto in = groups.find(*each.parent);
            each.group = in != groups.end() ? std::optional(in->second) : r.m_nodes[*each.parent].group;
        }
        particleIndices();
        if (vertices.empty()) return;
        const VkDeviceSize bytes = vertices.size() * sizeof(Vertex);
        r.m_vertices = r.m_device->memory().createBuffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, HostAccess::Write, "scene-quads");
        std::memcpy(r.m_vertices.mapped, vertices.data(), bytes);
        r.m_device->memory().flushForHostWrite(r.m_vertices);
        const VkDeviceSize indexBytes = indices.size() * sizeof(std::uint16_t);
        r.m_indices = r.m_device->memory().createBuffer(indexBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, HostAccess::Write, "scene-indices");
        std::memcpy(r.m_indices.mapped, indices.data(), indexBytes);
        r.m_device->memory().flushForHostWrite(r.m_indices);
    }

    void particleIndices()
    {
        std::uint32_t quads = 0;
        for (const ParticleLayer& layer : r.m_particleLayers) {
            std::uint64_t most = 1;
            for (const ParticleRope& rope : layer.ropes) most = std::max(most, std::uint64_t(layer.system->quadsEach(*rope.sprite.rope)) * (rope.sprite.rope->subdivision + 1));
            most *= std::uint64_t(layer.system->maxCount) * (layer.child ? kMaxCopies : 1);
            quads = std::uint32_t(std::max(std::uint64_t(quads), std::min<std::uint64_t>(most, kMaxLiveParticles)));
        }
        if (quads == 0) return;
        r.m_particleIndices = r.m_device->memory().createBuffer(VkDeviceSize(quads) * kQuadIndices.size() * sizeof(std::uint16_t),
                                                                VK_BUFFER_USAGE_INDEX_BUFFER_BIT, HostAccess::Write, "scene-particle-indices");
        auto* index = static_cast<std::uint16_t*>(r.m_particleIndices.mapped);
        for (std::uint32_t quad = 0; quad < quads; ++quad) {
            for (const std::uint16_t corner : kQuadIndices) *index++ = std::uint16_t(quad * kQuadVertices + corner);
        }
        r.m_device->memory().flushForHostWrite(r.m_particleIndices);
        r.m_particleIndexQuads = quads;
    }

    // Its values are another draw's again: a picture draw's of a layer that has plain ones, and all of a layer that is there again.
    bool repeats(const Draw& draw) const
    {
        if (!draw.layer) return false;
        const EffectLayer& layer = r.m_effectLayers[*draw.layer];
        return layer.again || (draw.part == Draw::Part::Picture && layer.plainBegin != layer.plainEnd);
    }

    // What a reader of the log would otherwise take for a fault in the drawing.
    void report() const
    {
        const auto both = [](const auto& resolved) -> std::size_t { return boundAndAnimated(resolved.field()); };
        std::size_t count = (r.m_clearColor ? both(*r.m_clearColor) : 0) + (r.m_glow ? both(r.m_glow->on) : 0);
        for (const Node& node : r.m_nodes) count += both(node.origin) + both(node.scale) + both(node.angles) + both(node.visible.on);
        for (const Draw& draw : r.m_draws) {
            if (repeats(draw)) continue;
            count += both(draw.alpha) + both(draw.brightness) + both(draw.color);
            for (const Resolved<Constant>& constant : draw.constants) count += both(constant);
        }
        if (count > 0) {
            std::fprintf(stderr, "SceneRenderer: %zu value%s both bound to a setting and keyframe-animated; the animation runs "
                                 "and the setting is ignored\n",
                         count, count == 1 ? " is" : "s are");
        }
        if (m_movingSizes > 0) {
            std::fprintf(stderr, "SceneRenderer: %zu layer pass%s a size bound to a setting or animated; it stays as first drawn\n",
                         m_movingSizes, m_movingSizes == 1 ? " has" : "es have");
        }
        const auto ignored = [](const NotDrawn& item) { return item.kind == NotDrawn::Kind::Animation; };
        if (const auto first = std::ranges::find_if(r.m_notDrawn, ignored); first != r.m_notDrawn.end()) {
            const std::string owner = first->object ? std::format("object {}", *first->object) : std::string("the scene");
            const auto others = std::ranges::count_if(r.m_notDrawn, ignored) - 1;
            const std::string more = others == 0 ? "" : std::format(", and {} more", others);
            std::fprintf(stderr, "SceneRenderer: an animation is ignored and its value stays as written: %s, %s%s\n", owner.c_str(),
                         shown(first->what).c_str(), more.c_str());
        }
    }

    // `scene` itself, or a copy with what its scripts ask for and the files leave out: effects' settings, particle layers'
    // instance members. Called while the members after m_scene are not there yet.
    const Scene& asScriptsSee(const Scene& scene)
    {
        if (r.m_device == nullptr) return scene;
        if (scriptsMention("instance")) writeOutInstances(scene);
        const bool asks = scriptsMention("getMaterial") || scriptsMention("setMaterialProperty") ||
                          std::ranges::any_of(m_scripts, [](const auto& script) { return script.target.owner == ScriptTarget::Owner::Material; });
        if (!asks) return m_writtenOut ? *m_writtenOut : scene;
        if (!m_writtenOut) m_writtenOut.emplace(scene);
        m_giveWay.await([&](std::stop_token) {
            writeOutSettings(*m_writtenOut, [this](const std::string& shader) {
                const auto& files = filesOf(shader);
                return files ? &*files : nullptr;
            });
        });
        return *m_writtenOut;
    }

    // ParticleObject::unset, in m_writtenOut, made at the first: of each layer the scripts reach, what they name of an instance's
    // documented members and `scene` leaves out.
    void writeOutInstances(const Scene& scene)
    {
        const bool points = scriptsMention("controlpoint");
        const bool angles = scriptsMention("controlpointangle");
        for (std::size_t place = 0; place < scene.objects.size(); ++place) {
            const SceneObject& object = scene.objects[place];
            const auto* layer = std::get_if<ParticleObject>(&object.content);
            if (layer == nullptr || !scriptsReach(object, place)) continue;
            const auto file = scene.particles.find(layer->file);
            const ParticleSystem* system = file != scene.particles.end() && file->second ? file->second->get() : nullptr;
            for (std::size_t i = 0; i < kParticleOverrides.size(); ++i) {
                const std::string name(kParticleOverrides[i]);
                const auto which = ParticleOverride(i);
                const bool angle = which >= ParticleOverride::PointAngle;
                const bool point = which >= ParticleOverride::Point && !angle;
                if (which == ParticleOverride::Color255 || layer->overrides.contains(name) ||
                    !(angle ? angles : point ? points : scriptsMention(name))) {
                    continue;
                }
                std::vector<double> value{1};
                if (which == ParticleOverride::Color) {
                    const auto older = layer->overrides.find(std::string(kParticleOverrides[std::size_t(ParticleOverride::Color255)]));
                    value = older != layer->overrides.end() && older->second.value.size() == 3 ? older->second.value : std::vector<double>(3, 255);
                    for (double& channel : value) channel /= 255;
                } else if (point) {
                    const ParticleVec at = system != nullptr ? system->controlPoints[i - std::size_t(ParticleOverride::Point)] : ParticleVec{};
                    value.assign(at.begin(), at.end());
                } else if (angle) {
                    const ParticleVec at = system != nullptr ? system->pointRules[i - std::size_t(ParticleOverride::PointAngle)].angles : ParticleVec{};
                    value.assign(at.begin(), at.end());
                }
                if (!m_writtenOut) m_writtenOut.emplace(scene);
                std::get<ParticleObject>(m_writtenOut->objects[place].content).unset.emplace(name, Field<Constant>{std::move(value)});
            }
        }
    }

    // The shader's files, read once however many of its programs are asked for. Their `request` is the last of those.
    std::expected<ProgramInput, CompileFailure>& filesOf(const std::string& shader)
    {
        const auto known = m_shaderFiles.find(shader);
        if (known != m_shaderFiles.end()) return known->second;
        ProgramRequest request;
        request.shader = shader;
        if (shader == kStyledTextShader) {
            ProgramInput input{request, {shader + ".vert", kStyledTextVertex}, {shader + ".frag", kStyledTextFragment}, {}, {}};
            return m_shaderFiles.emplace(shader, we::gatherIncludes(m_files, std::move(input))).first->second;
        }
        return m_shaderFiles.emplace(shader, we::gatherProgramInput(m_files, request)).first->second;
    }

    SceneRenderer& r;
    const SceneFiles& m_files;
    // No frame of this renderer is drawn in its breaks, so nothing here changes across one.
    GiveWay& m_giveWay;
    const std::vector<SceneScripts::Written> m_scripts;
    const Reached m_reached;
    // scriptsMention()'s answers.
    mutable std::map<std::string, bool> m_mentioned;
    std::map<std::string, std::expected<ProgramInput, CompileFailure>> m_shaderFiles;
    std::optional<Scene> m_writtenOut;
    const Scene& m_scene;
    const ShaderCompiler& m_compiler;
    const PictureCopies* m_copies;
    VkPhysicalDeviceLimits m_limits{};
    ObjectsById m_byId;
    // Each object's place in the renderer's nodes.
    std::unordered_map<std::int64_t, std::size_t> m_node;
    // By an object's place in the scene: that of the nearest composition layer it is attached to that would have its layers drawn into it
    // (wouldGather()); and when it is drawn among all, such layers just before that one, all others in the scene's order.
    std::vector<std::optional<std::size_t>> m_gathering;
    std::vector<std::size_t> m_rank;
    // By place too: something that is drawn is attached to it so.
    std::vector<bool> m_gathers;
    // gathered()'s, by `clear`.
    std::array<Compiled*, 2> m_gathered{};
    // By such a place, the side of the screen its own anchor names, where nothing can change it.
    std::unordered_map<std::size_t, Alignment> m_alwaysAt;
    std::size_t m_movingSizes = 0;
    // How often a frame is copied for the particle systems taken in so far, at most: kMaxSceneFrameCopies.
    std::size_t m_particleCopies = 0;
    // In r.m_lenders, by the layer, whether it is there for its picture, and whether that is looked at again, or why it cannot be taken; and how
    // much of kMostPictureWork those pictures took.
    std::map<std::tuple<std::int64_t, bool, bool>, std::expected<std::size_t, std::string>> m_lenders;
    std::size_t m_pictureWork = 0;
    // The last Draw::sharedCopy given.
    std::uint32_t m_sharedCopies = 0;
    std::vector<Parsed> m_parsed;
    // The file each was read from, by index.
    std::vector<std::string> m_parsedName;
    std::unordered_map<std::string, std::size_t> m_parsedByName;
    std::unordered_map<std::string, std::expected<Compiled*, std::string>> m_compiled;
    // In the order the layers were planned, and then the scene's.
    std::vector<LayerPlan> m_plans;
    // layersNamed(); what became of each layer planned so far, by id; how many layerPicture() is planning one inside the other; and how
    // often it gave one.
    std::set<std::int64_t> m_read;
    struct Pictured {
        enum class State { Planning, Made, None };
        State state = State::Planning;
        // Of None: why one that may be drawn all the same has no picture of its own.
        std::string why;
        // Its picture needs that of a layer others are drawn into, which is there only from this m_rank on.
        std::size_t notBefore = 0;
    };
    std::unordered_map<std::int64_t, Pictured> m_pictures;
    // The layer planLayer() is at.
    const SceneObject* m_asker = nullptr;
    std::size_t m_pictureDepth = 0;
    std::size_t m_pictureReads = 0;
    // The glow's passes, in order; none without one.
    std::vector<Pending> m_glow;
    // What budget() settled: the textures to upload, in BudgetPlan's order, and the canvases' share.
    std::vector<std::size_t> m_used;
    std::uint64_t m_budgetedCanvases = 0;
    // In drawing order, each the draw of m_draws at its index.
    std::vector<Pending> m_flat;
    std::optional<FirstTarget> m_first;
    std::uint64_t m_memoryLimit;
    TextureResolution m_resolution;
    // Set by budget(): what the canvases and the text leave of the limit for the textures.
    std::uint64_t m_textureRoom = 0;
    std::span<const Setting> m_givenSettings;
    SceneScripting* m_scripting;
    // Its own, as the constructor's default does not outlive it.
    ChosenTextureReader m_chosen;
    SceneVideoMeans m_videoMeans;
    // Set by budget(), of the videos' decoders.
    std::uint64_t m_decoderBytes = 0;
    // Those of chosenFor() that cannot be read.
    std::set<std::string> m_chosenRefused;
    // Of r.m_scripts; empty without.
    SceneScripts::Places m_places;
    // The particle systems this renderer runs, each once.
    std::vector<std::shared_ptr<SceneParticles::Running>> m_running;
    // The puppets that swing, by their place in r.m_puppets. Only the end of build() gives them their motion: the renderer before may draw
    // with it until then, and this one poses at the scene's start as it is built, with the bones as their animations have them.
    // Nor does it take what scripts do to bones before then, or tell them of its own.
    struct Swinging {
        std::int64_t object = 0;
        std::size_t puppet = 0;
        std::shared_ptr<PuppetSwing> motion;
    };
    std::vector<Swinging> m_swinging;

public:
    CompiledAhead m_compiledAhead;
};

std::uint64_t sceneMemoryLimit(const Device& device)
{
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device.physicalDevice(), &properties);
    if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return sceneMemoryLimit(std::nullopt);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(device.physicalDevice(), &memory);
    std::uint64_t largest = 0;
    for (std::uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
        const VkMemoryHeap& heap = memory.memoryHeaps[i];
        if (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) largest = std::max<std::uint64_t>(largest, heap.size);
    }
    return sceneMemoryLimit(largest);
}

SceneRenderer::SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                             std::span<const Setting> settings, std::optional<FirstTarget> first, GiveWay& giveWay,
                             const SceneMemory& memory, SceneScripting* scripting, const ChosenTextureReader& chosen, const SceneVideoMeans& videos)
    : m_device(&device), m_notDrawn(we::notDrawn(scene)), m_unmet(scene.unmet), m_settings(settings), m_albums(std::make_unique<std::array<AlbumImage, 2>>()),
      m_sharing(memory.sharing ? memory.sharing : std::make_shared<SceneSharing>(device.memory()))
{
    m_device->assertGpuThread("SceneRenderer::SceneRenderer");
    noteScriptsNotRun(scene);
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(m_device->physicalDevice(), &properties);
    m_uniformAlignment = std::max<VkDeviceSize>(properties.limits.minUniformBufferOffsetAlignment, 16);
    // Of what is drawn into too.
    m_maxImageSide = std::min({properties.limits.maxImageDimension2D, properties.limits.maxFramebufferWidth, properties.limits.maxFramebufferHeight});
    try {
        createLayouts();
        Builder(*this, scene, files, compiler, first, giveWay, memory.limit ? *memory.limit : sceneMemoryLimit(device), memory.textures,
                memory.copies, settings, scripting, chosen, videos)
            .build();
    } catch (...) {
        // Of this renderer's only uploads were submitted, and each was waited for.
        if (m_device->safeToFree("a scene's textures, pipelines and layouts, built part way")) releaseObjects();
        throw;
    }
}

SceneRenderer::SceneRenderer(NoDevice, const Scene& scene, std::span<const Setting> settings)
    : m_device(nullptr), m_notDrawn(we::notDrawn(scene)), m_unmet(scene.unmet), m_settings(settings), m_albums(std::make_unique<std::array<AlbumImage, 2>>())
{
    // Only what effects' canvases are planned at: none is made.
    m_maxImageSide = kMaxTextureDimension;
}

void SceneRenderer::noteScriptsNotRun(const Scene& scene)
{
    const ObjectsById byId = objectsById(scene);
    for (const NotDrawn& item : m_notDrawn) {
        if (item.kind != NotDrawn::Kind::Script) continue;
        UnmetPlace place{item.material, {}, {}};
        // Not of the layers a material's are listed for: past the first, not every one of its scripts is.
        if (item.material.empty()) {
            const auto on = item.object ? byId.find(*item.object) : byId.end();
            place = {"scene.json", item.object, on != byId.end() ? on->second->name : std::string()};
        }
        m_unmet.add(Unmet::Kind::Key, Unmet::Shows::Seen, std::format("a script on {}, which is not run", item.what), place);
    }
}

SceneRenderer::CompiledAhead SceneRenderer::compileAhead(const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                                                         std::span<const Setting> settings, GiveWay& giveWay)
{
    SceneRenderer r(NoDevice{}, scene, settings);
    r.noteScriptsNotRun(scene);
    Builder builder(r, scene, files, compiler, std::nullopt, giveWay, 0, kDefaultTextureResolution);
    builder.build();
    builder.m_compiledAhead.unmet = std::move(r.m_unmet);
    return builder.m_compiledAhead;
}

SceneRenderer::~SceneRenderer()
{
    if (m_device == nullptr) return;
    if (m_device->safeToFree("a scene's textures, pipelines, quads, uniforms and frame copies")) releaseObjects();
}

void SceneRenderer::releaseObjects() noexcept
{
    const VkDevice vk = m_device->device();
    for (auto& framing : m_framings) releaseFraming(*framing);
    m_framings.clear();
    for (Retired& retired : m_retired) releaseRetired(retired);
    m_retired.clear();
    m_videos.clear();
    for (auto& texture : m_textures) {
        texture->video.reset();
        for (VkImageView view : texture->views) {
            if (view) vkDestroyImageView(vk, view, nullptr);
        }
        for (AllocatedImage& image : texture->images) m_sharing->pictures.release(image);
    }
    m_textures.clear();
    for (TextLayer& text : m_texts) releaseText(text.picture);
    m_texts.clear();
    for (AlbumImage& image : *m_albums) releaseAlbum(image);
    for (auto& compiled : m_programs) {
        for (const Pipeline& made : compiled->pipelines) vkDestroyPipeline(vk, made.handle, nullptr);
    }
    m_programs.clear();
    m_draws.clear();
    m_items.clear();
    m_effectLayers.clear();
    m_glow.reset();
    m_nodes.clear();
    releaseCanvases(m_canvases, m_canvasMemory);
    m_canvases.clear();
    m_device->memory().destroyBuffer(m_vertices);
    m_device->memory().destroyBuffer(m_indices);
    m_device->memory().destroyBuffer(m_particleIndices);
    m_particleLayers.clear();
    m_particleOwners.clear();
    m_lenders.clear();
    m_puppets.clear();
    if (m_stillPipeline) vkDestroyPipeline(vk, m_stillPipeline, nullptr);
    if (m_stillTarget) vkDestroyFramebuffer(vk, m_stillTarget, nullptr);
    if (m_stillPass) vkDestroyRenderPass(vk, m_stillPass, nullptr);
    if (m_stillQueries) vkDestroyQueryPool(vk, m_stillQueries, nullptr);
    m_stillPipeline = VK_NULL_HANDLE;
    m_stillTarget = VK_NULL_HANDLE;
    m_stillPass = VK_NULL_HANDLE;
    m_stillQueries = VK_NULL_HANDLE;
    m_carried.clear();
    for (VkRenderPass& pass : m_renderPasses) {
        if (pass) vkDestroyRenderPass(vk, pass, nullptr);
        pass = VK_NULL_HANDLE;
    }
    for (VkRenderPass& pass : m_canvasPasses) {
        if (pass) vkDestroyRenderPass(vk, pass, nullptr);
        pass = VK_NULL_HANDLE;
    }
    if (m_pipelineLayout) vkDestroyPipelineLayout(vk, m_pipelineLayout, nullptr);
    if (m_setLayout) vkDestroyDescriptorSetLayout(vk, m_setLayout, nullptr);
    m_pipelineLayout = VK_NULL_HANDLE;
    m_setLayout = VK_NULL_HANDLE;
    for (VkSampler& sampler : m_samplers) {
        if (sampler) vkDestroySampler(vk, sampler, nullptr);
        sampler = VK_NULL_HANDLE;
    }
}

void SceneRenderer::finishCanvas(CanvasImage& canvas, std::uint32_t width, std::uint32_t height)
{
    const VkDevice vk = m_device->device();
    canvas.view = createImageView(vk, canvas.image, OffscreenTargetManager::kFormat, 1, "SceneRenderer: vkCreateImageView (effect canvas)");
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = canvasPass(true);
    framebuffer.attachmentCount = 1;
    framebuffer.pAttachments = &canvas.view;
    framebuffer.width = width;
    framebuffer.height = height;
    framebuffer.layers = 1;
    if (const VkResult result = vkCreateFramebuffer(vk, &framebuffer, nullptr, &canvas.framebuffer); result != VK_SUCCESS) {
        throwVkFailure("SceneRenderer: vkCreateFramebuffer (effect canvas)", result);
    }
}

// The view and framebuffer; the image is its owner's to free.
void SceneRenderer::releaseCanvas(CanvasImage& canvas) noexcept
{
    const VkDevice vk = m_device->device();
    if (canvas.framebuffer) vkDestroyFramebuffer(vk, canvas.framebuffer, nullptr);
    if (canvas.view) vkDestroyImageView(vk, canvas.view, nullptr);
    canvas.framebuffer = VK_NULL_HANDLE;
    canvas.view = VK_NULL_HANDLE;
}

void SceneRenderer::releaseShared(CanvasImage& canvas) noexcept
{
    releaseCanvas(canvas);
    if (canvas.image) vkDestroyImage(m_device->device(), canvas.image, nullptr);
    canvas.image = VK_NULL_HANDLE;
}

// Their images, views and framebuffers, and the block; what the canvases are stays.
void SceneRenderer::releaseCanvases(std::vector<Canvas>& canvases, ScratchMemory::Share& memory) noexcept
{
    for (Canvas& canvas : canvases) {
        releaseShared(canvas.shared);
        for (std::size_t p = 0; p < 2; ++p) {
            releaseCanvas(canvas.pictures[p]);
            canvas.pictures[p].image = VK_NULL_HANDLE;
            m_device->memory().destroyImage(canvas.owned[p]);
        }
    }
    m_sharing->scratch.release(memory);
}

void SceneRenderer::releaseRetired(Retired& retired) noexcept
{
    for (CanvasImage& image : retired.images) releaseShared(image);
    retired.images.clear();
    for (auto& [memory, image] : retired.kept) {
        releaseCanvas(image);
        m_device->memory().destroyImage(memory);
    }
    retired.kept.clear();
    for (TextImage& text : retired.texts) releaseText(text);
    retired.texts.clear();
    for (AlbumImage& image : retired.albums) releaseAlbum(image);
    retired.albums.clear();
    m_device->memory().destroyBuffer(retired.particles);
    m_sharing->scratch.release(retired.memory);
    retired.bytes = 0;
    for (VkDescriptorPool pool : retired.pools) vkDestroyDescriptorPool(m_device->device(), pool, nullptr);
    retired.pools.clear();
}

void SceneRenderer::freeRetired() noexcept
{
    std::erase_if(m_retired, [&](Retired& retired) {
        if (!std::ranges::all_of(retired.readBy, [&](Device::SubmitTicket use) { return m_device->hasCompleted(use); })) {
            return false;
        }
        releaseRetired(retired);
        return true;
    });
}

void SceneRenderer::dropRetired()
{
    for (const Retired& retired : m_retired) {
        for (const Device::SubmitTicket use : retired.readBy) {
            if (!m_device->hasCompleted(use)) m_device->wait(use);
        }
    }
    freeRetired();
}

std::uint64_t SceneRenderer::canvasRoomBeside(std::uint64_t textBytes) const
{
    const std::uint64_t room = roomBesideParticles();
    return room - std::min(std::max(textBytes, m_textReserve), room);
}

std::uint64_t SceneRenderer::roomBesideParticles() const
{
    std::uint64_t held = 0;
    for (const auto& framing : m_framings) held += particleBytes(framing->particleRoom);
    return std::max(m_canvasRoom - std::min(held, m_canvasRoom), std::min(m_countedRoom, m_canvasRoom));
}

std::uint64_t SceneRenderer::canvasRoomLeft() const
{
    const std::uint64_t room = canvasRoomBeside(m_textBytes);
    std::uint64_t held = 0;
    for (const Retired& retired : m_retired) held += retired.bytes;
    return room - std::min(held, room);
}

bool SceneRenderer::keepsCanvases() const { return std::ranges::any_of(m_canvases, &Canvas::kept); }

std::uint64_t SceneRenderer::keptCanvasBytes() const
{
    std::uint64_t bytes = 0;
    for (const Canvas& canvas : m_canvases) {
        if (canvas.kept) bytes += 2 * std::uint64_t(canvas.width) * canvas.height * 4;
    }
    return bytes;
}

SceneRenderer::CanvasSizes SceneRenderer::madeSizes() const
{
    CanvasSizes sizes;
    sizes.reserve(m_canvases.size());
    for (const Canvas& canvas : m_canvases) sizes.push_back({canvas.width, canvas.height});
    return sizes;
}

std::vector<double> SceneRenderer::layerScales(Scale scale) const
{
    std::vector<double> out(m_effectLayers.size());
    // Its readers come after it.
    for (std::size_t l = m_effectLayers.size(); l-- > 0;) {
        const EffectLayer& layer = m_effectLayers[l];
        const Canvas& own = m_canvases[layer.pictures[0]];
        double most = layerScale(layer.axes, scale[0], scale[1], own.nominalWidth, own.nominalHeight);
        // Drawn by an effect onto a canvas of its own, or read for another layer's: those shaders step in the layer's units, and would skip
        // pixels finer than one.
        const auto canvases = std::span(m_canvases).subspan(layer.canvasBegin, layer.canvasEnd - layer.canvasBegin);
        const bool stepped = std::ranges::any_of(canvases, [](const Canvas& canvas) { return canvas.effect.has_value(); }) ||
                             std::ranges::any_of(layer.readers, [](const EffectLayer::Reader& reader) { return reader.into.has_value(); });
        double atMost = 1;
        if (layer.group && m_sharpGroups && !stepped) {
            // To the layers drawn on it, it is the target, whose pixels may be finer than its own units. No finer than where it covers the
            // largest screen, however far one zooms in; nor larger than all of the scene there, most of it then lying off the screen.
            const Scale on{std::min(scale[0], m_budgetScale[0]), std::min(scale[1], m_budgetScale[1])};
            const double side = std::min(std::max(m_canvasWidth * on[0], m_canvasHeight * on[1]), double(m_maxImageSide));
            atMost = std::max(side / std::max(own.nominalWidth, own.nominalHeight), 1.0);
            most = std::max(most, layerScale(layer.axes, on[0], on[1], own.nominalWidth, own.nominalHeight, atMost));
        }
        for (const EffectLayer::Reader& reader : layer.readers) {
            // Taken to show all of it once over, at whatever size it is shown on the target itself.
            if (!reader.into) {
                most = std::max(most, 1.0);
                break;
            }
            const Canvas& on = m_canvases[m_effectLayers[*reader.into].pictures[0]];
            const double across = double(on.nominalWidth) / own.nominalWidth, along = double(on.nominalHeight) / own.nominalHeight;
            most = std::max(most, out[*reader.into] * std::max(across, along));
        }
        out[l] = std::min(most, atMost);
    }
    return out;
}

void SceneRenderer::sizeShared(const EffectLayer& layer, double perUnit, CanvasSizes& sizes) const
{
    const Canvas& picture = m_canvases[layer.pictures[0]];
    for (std::size_t i = layer.canvasBegin; i < layer.canvasEnd; ++i) {
        const Canvas& canvas = m_canvases[i];
        if (!canvas.kept) sizes[i] = canvasExtent({picture.nominalWidth, picture.nominalHeight}, canvas.sizing, false, perUnit);
    }
}

std::uint64_t SceneRenderer::countedBytes(const CanvasSizes& sizes) const
{
    // At four bytes a pixel.
    std::uint64_t kept = 0;
    std::vector<Lying> shared(sizes.size());
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        const std::uint64_t bytes = std::uint64_t(sizes[i][0]) * sizes[i][1] * 4;
        if (m_canvases[i].kept) kept += 2 * bytes;
        else shared[i].size = bytes;
    }
    return layOut(shared) + kept;
}

// Every layer's lie where the one's before it did, so that the block is as large as the layer that needs most: its two pictures,
// and beside them each of its effects' own canvases, at the same place as its other effects', which have run by then. Only a finished picture
// others are still to read lies clear of whatever is drawn until the last of them, which goes into the gaps around it; and so does the canvas
// others are drawn into, with the copy of it that they read, from when it is opened.
VkDeviceSize SceneRenderer::layOut(std::vector<Lying>& canvases) const
{
    const auto align = [](VkDeviceSize at, VkDeviceSize alignment) { return (at + alignment - 1) / alignment * alignment; };
    const auto end = [](const Lying& canvas) { return canvas.offset + canvas.size; };
    VkDeviceSize block = 0;
    struct Held {
        std::size_t canvas = 0;
        std::size_t until = 0;
    };
    std::vector<Held> held;
    // By where they lie: what the layer's canvases must not cover, and an effect's.
    std::vector<std::size_t> taken, beside;
    // The outer ones first, as they are opened.
    std::vector<std::size_t> groups;
    for (std::size_t l = m_effectLayers.size(); l-- > 0;) {
        if (m_effectLayers[l].group) groups.push_back(l);
    }
    // In the first gap that takes it; after all of them where nothing is held.
    const auto place = [&](std::size_t index, std::vector<std::size_t>& among) {
        Lying& canvas = canvases[index];
        const bool after = held.empty() && !among.empty();
        canvas.offset = after ? align(end(canvases[among.back()]), canvas.alignment) : 0;
        auto before = after ? among.end() : among.begin();
        for (; before != among.end() && end(canvas) > canvases[*before].offset; ++before) {
            canvas.offset = align(std::max(canvas.offset, end(canvases[*before])), canvas.alignment);
        }
        among.insert(before, index);
        block = std::max(block, end(canvas));
    };
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
        const EffectLayer& layer = m_effectLayers[l];
        std::erase_if(held, [&](const Held& other) { return other.until < l; });
        taken.clear();
        for (const Held& other : held) taken.push_back(other.canvas);
        std::ranges::sort(taken, {}, [&](std::size_t i) { return canvases[i].offset; });
        for (const std::size_t g : groups) {
            const EffectLayer& of = m_effectLayers[g];
            if (of.group->opened != l) continue;
            place(of.groupCanvas(), taken);
            held.push_back({of.groupCanvas(), g});
            if (!of.group->backdrop) continue;
            place(*of.group->backdrop, taken);
            held.push_back({*of.group->backdrop, std::max<std::size_t>(g, 1) - 1});
        }
        // The layer's two pictures come before its effects' canvases, and those one effect after another.
        std::optional<std::size_t> effect;
        for (std::size_t i = layer.canvasBegin; i < layer.canvasEnd; ++i) {
            const Canvas& canvas = m_canvases[i];
            if (canvas.kept || (layer.group && (i == layer.groupCanvas() || i == layer.group->backdrop))) continue;
            if (!canvas.effect) {
                place(i, taken);
                continue;
            }
            if (effect != canvas.effect) beside = taken;
            effect = canvas.effect;
            place(i, beside);
        }
        if (layer.read) held.push_back({layer.pictures[0], layer.until});
    }
    return block;
}

namespace {

bool isLeast(Scale scale) { return scale[0] <= kLeastPerUnit && scale[1] <= kLeastPerUnit; }

// Runs `attempt`. Short of memory, throws on for CanvasShortfall::Throw, else calls `fellShort` with why
// and answers false.
template <class Attempt, class FellShort> bool fits(CanvasShortfall shortfall, Attempt&& attempt, FellShort&& fellShort)
{
    try {
        attempt();
        return true;
    } catch (const ResourceExhausted& e) {
        if (shortfall == CanvasShortfall::Throw) throw;
        fellShort(e.what());
    } catch (const std::bad_alloc& e) {
        if (shortfall == CanvasShortfall::Throw) throw;
        fellShort(e.what());
    }
    return false;
}

} // namespace

SceneRenderer::Scale SceneRenderer::stepDown(Scale scale) const
{
    const double down = std::exp2(-1.0 / kScaleSteps);
    const bool above = scale[0] > m_budgetScale[0] || scale[1] > m_budgetScale[1];
    Scale next;
    for (std::size_t a = 0; a < 2; ++a) {
        if (scale[a] > m_budgetScale[a]) {
            next[a] = std::max(scale[a] * down, m_budgetScale[a]);
        } else {
            next[a] = above ? scale[a] : std::max(scale[a] * down, kLeastPerUnit);
        }
    }
    return next;
}

SceneRenderer::CanvasSizes SceneRenderer::canvasSizes(Scale& scale, std::uint64_t room) const
{
    CanvasSizes sizes = madeSizes();
    for (;; scale = stepDown(scale)) {
        const std::vector<double> perUnit = layerScales(scale);
        for (std::size_t l = 0; l < m_effectLayers.size(); ++l) sizeShared(m_effectLayers[l], perUnit[l], sizes);
        // Smaller steps seldom take more, by how they fall into the gaps (layOut()). The budget's scale, which stepDown() stops on, fits at construction; later,
        // words grown since and what m_retired holds may leave too little even for the least.
        if (countedBytes(sizes) <= room || isLeast(scale)) return sizes;
    }
}

SceneRenderer::CanvasSizes SceneRenderer::textCanvasSizes(std::uint64_t room, bool& fellShort) const
{
    CanvasSizes sizes = madeSizes();
    const std::uint64_t most = std::max(room, countedBytes(sizes));
    // layerScales() at m_canvasScale and each step below it.
    std::vector<std::vector<double>> perUnit;
    // Sizes the layer's canvases, its kept ones as its words ask or as they are; how many steps below
    // m_canvasScale the others had to go, or nothing when even the least does not fit.
    const auto fitted = [&](std::size_t l, bool nominal) -> std::optional<std::size_t> {
        const EffectLayer& layer = m_effectLayers[l];
        for (std::size_t i = layer.canvasBegin; i < layer.canvasEnd; ++i) {
            const Canvas& canvas = m_canvases[i];
            if (canvas.kept) sizes[i] = nominal ? std::array{canvas.nominalWidth, canvas.nominalHeight} : std::array{canvas.width, canvas.height};
        }
        std::size_t down = 0;
        for (Scale scale = m_canvasScale;; scale = stepDown(scale), ++down) {
            if (down == perUnit.size()) perUnit.push_back(layerScales(scale));
            sizeShared(layer, perUnit[down][l], sizes);
            if (countedBytes(sizes) <= most) return down;
            if (isLeast(scale)) return std::nullopt;
        }
    };
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
        if (!m_effectLayers[l].text) continue;
        const std::optional<std::size_t> asked = fitted(l, true);
        if (asked == 0) continue;
        fellShort = true;
        // The kept ones take their new size only where that costs the words no sharpness.
        const std::optional<std::size_t> asTheyAre = fitted(l, false);
        if (asked && (!asTheyAre || *asked <= *asTheyAre)) fitted(l, true);
    }
    // What a text reads is sized by what it shows of it. After the texts, in what they leave, and never made smaller for want of it.
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
        const EffectLayer& layer = m_effectLayers[l];
        if (layer.text || !layer.read) continue;
        const CanvasSizes before = sizes;
        const std::optional<std::size_t> asked = fitted(l, true);
        if (asked == 0) continue;
        fellShort = true;
        const std::size_t own = layer.pictures[0];
        if (!asked || sizes[own][0] < before[own][0] || sizes[own][1] < before[own][1]) sizes = before;
    }
    return sizes;
}

bool SceneRenderer::fitCanvases(Scale wanted, Scale least, std::uint64_t room, const CanvasSizes& floor)
{
    if (m_canvases.empty() || wanted == m_canvasScale) return false;
    const CanvasSizes sizes = canvasSizes(wanted, room);
    if (wanted[0] < least[0] || wanted[1] < least[1]) return false;
    for (std::size_t i = 0; i < floor.size(); ++i) {
        if (sizes[i][0] < floor[i][0] || sizes[i][1] < floor[i][1]) return false;
    }
    const bool remade = sizes != madeSizes();
    if (remade) remake(sizes);
    if (wanted != m_canvasScale) m_resizedAt = std::chrono::steady_clock::now();
    m_canvasScale = wanted;
    m_shortfallLogged = false;
    return remade;
}

std::size_t SceneRenderer::textsDrawn() const { return m_texts.size(); }

std::int16_t SceneRenderer::textStep(const TextLayer& text, Scale scale, double read) const
{
    if (read > 0 && !m_nodes[text.node].shown) return scaleStep(read);
    const Mat4& w = m_nodes[text.node].world.matrix;
    const double x = scale[0];
    const double y = scale[1];
    const double own = std::max(std::hypot(x * w[0], y * w[1]), std::hypot(x * w[4], y * w[5]));
    return scaleStep(std::max(own, read));
}

void SceneRenderer::releaseText(TextImage& image) noexcept
{
    if (image.view) vkDestroyImageView(m_device->device(), image.view, nullptr);
    m_device->memory().destroyImage(image.image);
    m_device->memory().destroyBuffer(image.staging);
    image = {};
}

std::int16_t SceneRenderer::fittingStep(const TextLayout& layout, const TextLook& look, std::int16_t step, std::uint64_t room, std::int16_t least) const
{
    for (; step > least; --step) {
        const TextPictureShape size = TextFonts::measure(layout, pixelsPerUnit(step), m_maxImageSide, look);
        if (size.bytes() <= room) break;
        // Its bytes go with the square of its scale at most, so none in between would do.
        const double fits = size.pixelsPerUnit() * std::sqrt(double(room) / double(size.bytes()));
        step = std::max(std::min(step, std::int16_t(fits > 0 ? scaleStep(fits) + 2 : least + 1)), std::int16_t(least + 1));
    }
    return step;
}

SceneRenderer::TextImage SceneRenderer::makeText(bool ownShader, const TextLayout& layout, const TextLook& look, std::int16_t step)
{
    TextImage made;
    made.step = step;
    if (layout.empty()) return made;
    TextPicture drawn = m_fonts->draw(layout, pixelsPerUnit(step), m_maxImageSide, look);
    if (ownShader && !drawn.reach) markOutside(drawn, layout);
    struct Partial {
        SceneRenderer& r;
        TextImage& made;
        bool done = false;
        ~Partial()
        {
            if (!done) r.releaseText(made);
        }
    } partial{*this, made};
    static_cast<TextPictureShape&>(made) = drawn;
    made.staging = m_device->memory().createBuffer(made.bytes(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, HostAccess::Write, "scene-text-staging");
    if (drawn.reach) {
        std::array<std::uint16_t, 256> share;
        for (std::size_t i = 0; i < share.size(); ++i) share[i] = halfFloat(float(i) / 255);
        auto* to = static_cast<std::uint16_t*>(made.staging.mapped);
        for (std::size_t i = 0; i < drawn.coverage.size(); ++i) {
            *to++ = share[drawn.coverage[i]];
            *to++ = drawn.inside[i];
        }
    } else {
        std::memcpy(made.staging.mapped, drawn.coverage.data(), drawn.coverage.size());
    }
    m_device->memory().flushForHostWrite(made.staging);
    const VkImageCreateInfo info = sampledImageInfo(drawn.reach ? VK_FORMAT_R16G16_SFLOAT : VK_FORMAT_R8_UNORM, drawn.width, drawn.height, 1);
    made.image = m_device->memory().createImage(info, "scene-text");
    // White of the words' coverage, as an image layer's picture would hold them; the shader for styled text takes it as it is.
    const VkComponentMapping white{VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R};
    made.view = createImageView(m_device->device(), made.image.image, info.format, 1, "SceneRenderer: vkCreateImageView (text)",
                                ownShader ? VkComponentMapping{} : white);
    partial.done = true;
    return made;
}

static std::string someCharactersIn(const std::string& family) { return "some characters in " + family; }

std::vector<NotDrawn> SceneRenderer::notDrawn() const
{
    std::vector<NotDrawn> out = m_notDrawn;
    if (m_scripts) {
        for (const std::string& what : m_scripts->stopped()) out.push_back({NotDrawn::Kind::ScriptsStopped, std::nullopt, what});
        if (m_scripts->ended()) out.push_back({NotDrawn::Kind::ScriptsStopped, std::nullopt, {}});
    }
    if (m_sounds) std::ranges::move(m_sounds->amiss(), std::back_inserter(out));
    if (const std::size_t failed = m_videosAmiss[0]; failed > 0) {
        out.push_back({NotDrawn::Kind::Video, std::nullopt, std::format("{} of the scene's videos stand still: they cannot be played on", failed)});
    }
    if (const std::size_t tooMany = m_videosAmiss[1]; tooMany > 0) {
        const bool memory = m_mostDecoding < kMostSceneVideos;
        const std::string why = m_mostDecoding == 0 ? "the rest of the scene leaves them no graphics memory"
                                                    : std::format("no more than {} play at a time{}", m_mostDecoding, memory ? ", for want of graphics memory" : "");
        out.push_back({memory ? NotDrawn::Kind::VideoMemory : NotDrawn::Kind::VideoStill, std::nullopt, std::format("{} of the scene's videos: {}", tooMany, why)});
    }
    std::set<std::int64_t> looked;
    for (const ParticleLayer& layer : m_particleLayers) {
        const auto& lent = layer.lent[std::size_t(ParticleLoan::Picture)];
        if (!lent || !looked.insert(layer.running->key.object).second) continue;
        const auto list = [&](std::string_view what) {
            out.push_back({NotDrawn::Kind::ParticleMotion, layer.running->key.object, std::format("{}: {}", kLoanNames[std::size_t(ParticleLoan::Picture)], what)});
        };
        if (m_lenders[*lent].thinned) list("its connected picture in fewer places than its size asks for");
        if (m_lenders[*lent].skips) list("its connected picture with some of its frames left out");
    }
    std::set<std::string> families;
    for (const TextLayer& text : m_texts) {
        if (const std::string& standIn = m_fonts->standIn(text.font); !standIn.empty()) {
            out.push_back({.kind = NotDrawn::Kind::Font, .object = text.object, .what = standIn, .about = aboutOf(NotDrawn::Kind::Font)});
        }
        for (std::string& family : m_fonts->substitutes(text.font, text.layout)) families.insert(std::move(family));
    }
    for (const std::string& family : families) out.push_back({NotDrawn::Kind::Font, std::nullopt, someCharactersIn(family)});
    makePrintable(out);
    return out;
}

bool SceneRenderer::offForGood(const Switch& what, const Moment& at) const
{
    if (what.byScripts && m_scripts && !m_scripts->ended()) return false;
    return !valueAt(what.on, at) && !we::nextChange(what.on, at);
}

std::vector<bool> SceneRenderer::hiddenForGood(const std::vector<bool>& read) const
{
    std::set<std::int64_t> shown;
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
        if (m_effectLayers[l].group && read[l]) shown.insert(m_effectLayers[l].object);
    }
    std::vector<bool> hidden(m_showing.size()), known(m_showing.size());
    std::vector<std::size_t> below;
    for (std::size_t each = 0; each < m_showing.size(); ++each) {
        // Up to one that is known, and down again.
        for (std::optional<std::size_t> at = each; at && !known[*at];) {
            below.push_back(*at);
            const auto& parent = m_showing[*at].parent;
            at = parent ? std::optional(m_showingOf.at(*parent)) : std::nullopt;
        }
        for (; !below.empty(); below.pop_back()) {
            const std::size_t at = below.back();
            const Showing& showing = m_showing[at];
            hidden[at] = (showing.parent && hidden[m_showingOf.at(*showing.parent)] && !shown.contains(*showing.parent)) || offForGood(showing.visible, now());
            known[at] = true;
        }
    }
    return hidden;
}

std::optional<double> SceneRenderer::nextHidden() const
{
    std::optional<double> soonest;
    const auto look = [&, at = now()](const Switch& what) {
        const std::optional<double> ends = lastChange(what.on, at);
        if (!ends || (soonest && *ends >= *soonest)) return;
        if (Moment then = at; then.seconds = *ends, offForGood(what, then)) soonest = ends;
    };
    for (const Showing& showing : m_showing) {
        look(showing.visible);
        std::ranges::for_each(showing.effects, look);
    }
    for (const Gap& gap : m_gaps) {
        if (gap.on) look(*gap.on);
    }
    return soonest;
}

std::vector<NotDrawn> SceneRenderer::toTell() const
{
    using About = NotDrawn::About;
    std::vector<NotDrawn> out = notDrawn();
    const std::vector<bool> readStill = this->readStill();
    const std::vector<bool> hidden = hiddenForGood(readStill);
    const auto isHidden = [&](std::int64_t object) { return hidden[m_showingOf.at(object)]; };
    // By NotDrawn::About, the layers of which that shows by particles, hidden or not. A lender stands where its parents have it, and one
    // that is pinned where its parent's bones do.
    std::array<std::set<std::int64_t>, 4> lent;
    const auto of = [&lent](About about) -> std::set<std::int64_t>& { return lent[std::size_t(about)]; };
    for (const ParticleLayer& layer : m_particleLayers) {
        if (isHidden(layer.running->key.object)) continue;
        for (std::size_t loan = 0; loan < layer.lent.size(); ++loan) {
            if (!layer.lent[loan]) continue;
            const std::int64_t lender = m_lenders[*layer.lent[loan]].object;
            if (loan == std::size_t(ParticleLoan::Picture)) of(About::Look).insert(lender);
            if (loan != std::size_t(ParticleLoan::Path)) of(About::Bones).insert(lender);
            for (std::optional<std::int64_t> at = lender; at && of(About::Place).insert(*at).second;) {
                const Showing& showing = m_showing[m_showingOf.at(*at)];
                if (showing.pinned && showing.parent) of(About::Bones).insert(*showing.parent);
                at = showing.parent;
            }
        }
    }
    const auto unseen = [&](std::int64_t object, About about) { return isHidden(object) && !of(about).contains(object); };
    // Of a layer whose picture another one's effect reads, the picture with its effects; and where it stands, if that is told of it.
    std::set<std::int64_t> read;
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
        const EffectLayer& layer = m_effectLayers[l];
        if (!readStill[l]) continue;
        read.insert(layer.object);
        of(About::Look).insert(layer.object);
        const auto draws = std::span(m_draws).subspan(layer.pictureBegin, layer.effectsEnd - layer.pictureBegin);
        if (std::ranges::any_of(draws, [&](const Draw& draw) { return draw.usesPlace() && !hiddenForGood(draw, readStill); })) of(About::Place).insert(layer.object);
    }
    // Particles take the layer's picture as it is without them.
    const auto effectUnseen = [&](std::int64_t object, std::size_t effect) {
        return (isHidden(object) && !read.contains(object)) || offForGood(m_showing[m_showingOf.at(object)].effects[effect], now());
    };
    // A font only some characters are taken from is listed for no text in particular.
    std::set<std::string> characters;
    for (const TextLayer& text : m_texts) {
        if (unseen(text.object, About::Look)) continue;
        for (const std::string& family : m_fonts->substitutes(text.font, text.layout)) characters.insert(someCharactersIn(family));
    }
    std::erase_if(out, [&](const NotDrawn& item) {
        if (item.object) return item.effect ? effectUnseen(*item.object, *item.effect) : unseen(*item.object, item.about);
        return item.kind == NotDrawn::Kind::Font && !characters.contains(item.what);
    });
    const auto say = [&out](NotDrawn::Kind kind) {
        if (!std::ranges::contains(out, kind, &NotDrawn::kind)) out.push_back({kind, std::nullopt, {}});
    };
    for (const Gap& gap : m_gaps) {
        const auto seen = [&](const Gap::Of& asker) {
            if (asker.effects.empty()) return !unseen(asker.object, aboutOf(gap.kind));
            return std::ranges::any_of(asker.effects, [&](std::size_t effect) { return !effectUnseen(asker.object, effect); });
        };
        if ((!gap.on || !offForGood(*gap.on, now())) && (!gap.of || std::ranges::any_of(*gap.of, seen))) say(gap.kind);
    }
    if (m_scripts) {
        for (const Unmet& entry : m_scripts->unmet().entries()) {
            if (entry.said && (*entry.said != NotDrawn::Kind::Tilted || m_tilts)) say(*entry.said);
        }
    }
    // Of nothing there is nothing to take back.
    m_tellAgain = out.empty() ? std::nullopt : nextHidden();
    makePrintable(out);
    return out;
}

void SceneRenderer::resizeFor(const EffectLayer& layer, const std::array<std::uint32_t, 2>& size)
{
    for (std::size_t i = layer.canvasBegin; i < layer.canvasEnd; ++i) {
        const auto [width, height] = m_canvases[i].sizing.over(size);
        m_canvases[i].nominalWidth = width;
        m_canvases[i].nominalHeight = height;
    }
    m_textsRead.reset();
}

void SceneRenderer::refreshTexts(std::optional<Scale> scale, bool shrink)
{
    if (m_texts.empty()) return;
    pose();
    const Moment at = now();
    std::vector<TextPlan> plans(m_texts.size());
    for (std::size_t i = 0; i < m_texts.size(); ++i) {
        TextLayer& text = m_texts[i];
        TextPlan& plan = plans[i];
        plan.layout = &text.layout;
        plan.held = text.picture.bytes();
        plan.had = plan.step = text.picture.step;
        plan.shown = text.seen;
        plan.look = text.look;
        plan.area = text.area;
        // One hidden keeps its old words until it shows, which a prepare() comes before.
        if (!plan.shown) continue;
        plan.look = text.lookAt(at);
        const std::size_t font = fontOf(text);
        const std::string_view words = wordsOf(text);
        const TextStyle style = text.styleAt(at);
        if (font != text.font || words != text.laidWords || style != text.laidStyle) {
            TextLayout laid = m_fonts->lay(font, style, words);
            if (laid != text.layout) {
                plan.anew = TextPlan::Anew{font, std::string(words), style, std::move(laid)};
                plan.layout = &plan.anew->layout;
            } else {
                text.laidWords = words;
                text.laidStyle = style;
                text.font = font;
            }
        }
        plan.area = text.areaFor(*plan.layout, plan.look, plan.anew.has_value());
        plan.outdated = plan.anew || (!text.layout.empty() && !plan.look.drawnFrom(text.picture.reach));
        // One that moves would be made larger again.
        if (!plan.outdated && !plan.look.moves && text.picture.reach) {
            const std::optional<double> now = TextFonts::measure(text.layout, pixelsPerUnit(plan.had), m_maxImageSide, plan.look).reach;
            plan.wide = !now || *text.picture.reach > *now;
        }
    }
    // An effect layer's canvases follow its words; back as they were if the making throws.
    struct Resized {
        SceneRenderer& r;
        std::vector<const EffectLayer*> layers;
        ~Resized()
        {
            for (const EffectLayer* layer : layers) {
                r.resizeFor(*layer, canvasSize(r.m_texts[*layer->text].area, r.m_maxImageSide));
            }
        }
    } resized{*this, {}};
    for (const EffectLayer& layer : m_effectLayers) {
        if (!layer.text) continue;
        const TextPlan& plan = plans[*layer.text];
        if (!plan.anew && plan.area == m_texts[*layer.text].area) continue;
        resized.layers.push_back(&layer);
        resizeFor(layer, canvasSize(plan.area, m_maxImageSide));
    }
    // By the new sizes, as what reads a text may be one that changed.
    if (scale && (!m_textsRead || m_textsRead->scale != *scale)) {
        TextsRead read{*scale, std::vector<double>(m_texts.size())};
        if (std::ranges::any_of(m_effectLayers, [](const EffectLayer& layer) { return layer.text && layer.read; })) {
            const std::vector<double> perUnit = layerScales(*scale);
            for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
                const EffectLayer& layer = m_effectLayers[l];
                if (layer.text && layer.read) read.perUnit[*layer.text] = std::max(read.perUnit[*layer.text], perUnit[l]);
            }
        }
        m_textsRead = std::move(read);
    }
    for (std::size_t i = 0; i < plans.size(); ++i) plans[i].need = scale ? textStep(m_texts[i], *scale, m_textsRead->perUnit[i]) : plans[i].had;
    // Pictures far larger than any view needs go only when their room is wanted: one that pulses would
    // else be drawn again each time round.
    const bool canvasesShort = (m_shortfall || m_fitShortfall || m_textCanvasShort) && m_textBytes > m_textReserve;
    const std::uint64_t canvases = countedBytes(madeSizes());
    const std::uint64_t most = roomBesideParticles();
    const std::uint64_t share = std::min(most - std::min(canvases, most), kSceneTextBudgetBytes);
    const std::uint64_t left = fitTexts(plans, share, shrink || canvasesShort);
    // Nor for canvases that were too short in as much room already.
    const bool onlyTheirs = !shrink && !m_shortfall && !m_fitShortfall;
    if (canvasesShort && onlyTheirs && canvasRoomBeside(left) <= *m_textCanvasShort) fitTexts(plans, share, false);

    std::uint64_t held = m_textBytes;
    struct Fresh {
        SceneRenderer& r;
        std::vector<std::pair<std::size_t, TextImage>> images;
        ~Fresh()
        {
            for (auto& [text, image] : images) r.releaseText(image);
        }
    } fresh{*this, {}};
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const TextPlan& plan = plans[i];
        if (!plan.redrawn()) continue;
        // Before the picture is made, which nothing would free if growing the list threw.
        if (fresh.images.empty()) fresh.images.reserve(plans.size());
        held += fresh.images.emplace_back(i, makeText(m_texts[i].ownShader, *plan.layout, plan.look, plan.step)).second.bytes() - plan.held;
    }

    // Not less what m_retired holds, which is gone in a few frames.
    const std::uint64_t room = canvasRoomBeside(held);
    const bool refit = shrink || !resized.layers.empty() || (m_textCanvasShort && room > *m_textCanvasShort);
    bool fellShort = false;
    const CanvasSizes sizes = refit ? textCanvasSizes(room, fellShort) : madeSizes();
    if (!fresh.images.empty() || sizes != madeSizes()) remake(sizes, fresh.images);
    else if (!std::ranges::equal(plans, m_texts, {}, &TextPlan::look, &TextLayer::look)) ++m_given;

    // Nothing below throws.
    if (refit) m_textCanvasShort = fellShort ? std::optional(room) : std::nullopt;
    for (std::size_t i = 0; i < plans.size(); ++i) {
        TextLayer& text = m_texts[i];
        text.look = plans[i].look;
        text.area = plans[i].area;
        if (!plans[i].anew) continue;
        TextPlan::Anew& anew = *plans[i].anew;
        text.font = anew.font;
        text.laidWords = std::move(anew.words);
        text.laidStyle = anew.style;
        text.layout = std::move(anew.layout);
        // Which texts are empty may have changed.
        m_posed = false;
    }
    resized.layers.clear();
}

void SceneRenderer::tellTextBoxes()
{
    if (!m_scripts || m_scripts->ended()) return;
    for (BoxedText& boxed : m_boxedTexts) {
        // Without the memory for it the box before stands, and it is tried again.
        fits(CanvasShortfall::DrawSmaller, [&] {
            TextLayer& text = boxed.text;
            const std::size_t font = fontOf(text);
            // Those a script has yet to give too, as init() may ask how large they are.
            const std::string_view words = valueAt(text.words, now());
            const TextStyle style = text.styleAt(now());
            if (boxed.told && font == text.font && words == text.laidWords && style == text.laidStyle) return;
            const TextBox box = m_fonts->lay(font, style, words).box;
            text.laidWords = words;
            text.laidStyle = style;
            text.font = font;
            m_scripts->lays(boxed.place, {box.x0, box.y0}, {box.x1 - box.x0, box.y1 - box.y0});
            boxed.told = true;
        }, [](const char*) {});
    }
}

std::string_view SceneRenderer::wordsOf(const TextLayer& text) const
{
    if (text.scripted) {
        if (!m_scripts || !text.writer || !m_scripts->spoke(*text.writer)) return {};
        // Until something plays, one waiting for it leaves the words its author wrote.
        if (text.fromMedia && text.words.given() == nullptr) return {};
    }
    return valueAt(text.words, now());
}

std::size_t SceneRenderer::fontOf(const TextLayer& text)
{
    if (!m_files || (fixed(text.fontName.field()) && text.fontName.given() == nullptr)) return text.font;
    return m_fonts->font(*m_files, std::string(text.fontNameAt(now()))).value_or(text.font);
}

std::uint64_t SceneRenderer::fitTexts(std::vector<TextPlan>& plans, std::uint64_t share, bool reclaim) const
{
    const auto trim = [&](bool wanted) {
        for (TextPlan& plan : plans) plan.trimmed = wanted && plan.wide;
    };
    // Gives each picture the step `stepOf` says; what they all take then.
    std::uint64_t bytes = 0;
    const auto sized = [&](const TextPlan& plan, int step) {
        return TextFonts::measure(*plan.layout, pixelsPerUnit(std::int16_t(step)), m_maxImageSide, plan.look).bytes();
    };
    const auto total = [&](const auto& stepOf) {
        bytes = 0;
        for (TextPlan& plan : plans) {
            if (plan.layout->empty()) continue;
            plan.step = std::int16_t(std::clamp<int>(stepOf(plan), kLeastScale, kMostScale));
            bytes += plan.redrawn() ? sized(plan, plan.step) : plan.held;
        }
        return bytes;
    };
    const auto larger = [](const TextPlan& plan) { return plan.shown && plan.need > plan.had; };
    const auto spare = [](const TextPlan& plan) { return plan.had - plan.need > kScaleSteps; };

    // With room to spare: those that need more, with headroom, and no other.
    trim(reclaim);
    if (total([&](const TextPlan& plan) {
            return larger(plan) ? plan.need + kGrowHeadroom : reclaim && spare(plan) ? plan.need : plan.had;
        }) <= share ||
        std::ranges::none_of(plans, &TextPlan::redrawn)) {
        return bytes;
    }
    // With what the far too large ones hold.
    trim(true);
    if (total([&](const TextPlan& plan) { return larger(plan) || spare(plan) ? plan.need : plan.had; }) <= share) return bytes;

    // None then takes more than any other may, so that the shortage is borne by those that fill the room and not by a small one
    // beside them; a hidden one as if it showed, so that its showing costs no other picture. What each may is a scale step less
    // of all the room at a time, a step being an eighth of a halving of a picture's bytes.
    constexpr int kMostLowered = 8 * std::numeric_limits<std::uint64_t>::digits;
    const auto allowed = [&](int lowered) { return std::uint64_t(double(share) * std::exp2(-double(lowered) / 8)); };
    const auto within = [&](const TextPlan& plan, int lowered) -> int {
        const int step = fittingStep(*plan.layout, plan.look, plan.need, allowed(lowered), kLeastScale);
        return plan.shown ? step : std::min<int>(plan.had, step);
    };
    // The same words drawn larger are worth it for a whole headroom, or for all they need.
    const auto worth = [](const TextPlan& plan) { return std::min(kGrowHeadroom, plan.need - plan.had); };
    // Each picture as it is to be with that much for each, which is what is counted. One of a look that moves may hold more than
    // that needs now: it is made again for it only where it takes more than it may.
    const auto lowered = [&](int by) {
        return total([&](TextPlan& plan) -> int {
            const int step = within(plan, by);
            if (plan.outdated || step < plan.had || (larger(plan) && step - plan.had >= worth(plan))) return step;
            plan.trimmed = plan.wide || (plan.held > allowed(by) && sized(plan, plan.had) < plan.held);
            return plan.had;
        });
    };
    // Lowered by so much, they fit.
    int enough = kMostLowered;
    if (std::ranges::none_of(plans, &TextPlan::outdated)) {
        // Then that is all there is to gain, and one look tells whether any would be: a scene short of
        // room asks on every frame.
        std::optional<std::uint64_t> least;
        for (const TextPlan& plan : plans) {
            if (!larger(plan) || plan.layout->empty()) continue;
            const std::uint64_t asks = sized(plan, plan.had + worth(plan));
            least = std::min(least.value_or(asks), asks);
        }
        const bool may = least && *least <= share;
        if (may) enough = int(std::floor(8 * std::log2(double(share) / double(*least))));
        if (!may || lowered(enough) > share) {
            trim(true);
            total([&](const TextPlan& plan) { return reclaim && spare(plan) ? plan.need : plan.had; });
            return bytes;
        }
    }
    int by = 0;
    while (by < enough) {
        const int middle = (by + enough) / 2;
        if (lowered(middle) <= share) {
            enough = middle;
        } else {
            by = middle + 1;
        }
    }
    return lowered(by);
}

// Each picture not yet on the GPU copied there, before anything of the frame samples it.
void SceneRenderer::sendTexts(VkCommandBuffer cmd)
{
    std::vector<VkImageMemoryBarrier> barriers;
    const auto all = [&](VkImageLayout from, VkImageLayout to, VkAccessFlags before, VkAccessFlags after, VkPipelineStageFlags first,
                         VkPipelineStageFlags second) {
        barriers.clear();
        for (const TextLayer& text : m_texts) {
            if (text.picture.staging.buffer) barriers.push_back(imageLayoutBarrier(text.picture.image.image, from, to, before, after));
        }
        if (barriers.empty()) return false;
        vkCmdPipelineBarrier(cmd, first, second, 0, 0, nullptr, 0, nullptr, std::uint32_t(barriers.size()), barriers.data());
        return true;
    };
    if (!all(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT)) {
        return;
    }
    for (const TextLayer& text : m_texts) {
        const TextImage& picture = text.picture;
        if (!picture.staging.buffer) continue;
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {picture.width, picture.height, 1};
        vkCmdCopyBufferToImage(cmd, picture.staging.buffer, picture.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    all(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

const MediaState* SceneRenderer::shownMedia() const { return m_scripts ? m_scripts->media().get() : m_media.get(); }

void SceneRenderer::setMedia(std::shared_ptr<const MediaState> media)
{
    if (m_scripts) m_scripts->setMedia(media);
    m_media = std::move(media);
}

void SceneRenderer::setSound(const SoundLevels& sound)
{
    if (m_scripts) m_scripts->setSound(sound);
    // Where no draw reads it, other levels would only have scriptRevision() work out again what they cannot change.
    if (!m_readsSound || sound == m_sound) return;
    m_sound = sound;
    ++m_soundSerial;
}

bool SceneRenderer::soundSeen() const
{
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    return std::ranges::any_of(m_draws, [this](const Draw& draw) {
        return (draw.compiled->readsSound || (draw.particles && m_particleLayers[*draw.particles].hears)) && drawn(draw);
    });
}

void SceneRenderer::releaseAlbum(AlbumImage& image) noexcept
{
    if (image.view) vkDestroyImageView(m_device->device(), image.view, nullptr);
    m_device->memory().destroyImage(image.image);
    m_device->memory().destroyBuffer(image.staging);
    image = {};
}

SceneRenderer::AlbumImage SceneRenderer::makeAlbum(std::shared_ptr<const MediaPicture> picture)
{
    AlbumImage made;
    if (!picture) return made;
    made.of = std::move(picture);
    struct Partial {
        SceneRenderer& r;
        AlbumImage& made;
        bool done = false;
        ~Partial()
        {
            if (!done) r.releaseAlbum(made);
        }
    } partial{*this, made};
    made.staging = m_device->memory().createBuffer(made.of->levels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, HostAccess::Write,
                                                  "scene-album-staging");
    std::memcpy(made.staging.mapped, made.of->levels.data(), made.of->levels.size());
    m_device->memory().flushForHostWrite(made.staging);
    const VkImageCreateInfo info = sampledImageInfo(vkFormat(TextureFormat::Rgba8), made.of->width, made.of->height,
                                                    std::uint32_t(std::bit_width(std::max(made.of->width, made.of->height))));
    made.image = m_device->memory().createImage(info, "scene-album");
    made.view = createImageView(m_device->device(), made.image.image, info.format, info.mipLevels, "SceneRenderer: vkCreateImageView (album)");
    partial.done = true;
    return made;
}

void SceneRenderer::refreshAlbums(CanvasShortfall shortfall)
{
    if (!m_showsAlbums) return;
    const MediaState* media = shownMedia();
    const std::uint64_t serial = media != nullptr ? media->pictureSerial : 0;
    if (serial == m_albumsSerial) {
        m_albumsShort.reset();
        return;
    }
    const bool tried = m_albumsShort && m_albumsShort->serial == serial && std::abs(m_seconds - m_albumsShort->at) < 1;
    if (tried && shortfall != CanvasShortfall::Throw) return;
    const auto attempt = [&] {
        struct Made {
            SceneRenderer& r;
            std::array<AlbumImage, 2> images;
            ~Made()
            {
                // One held already is the renderer's.
                for (AlbumImage& image : images) {
                    if (std::ranges::none_of(*r.m_albums, [&](const AlbumImage& held) { return held.view == image.view; })) r.releaseAlbum(image);
                }
            }
        } made{*this, {}};
        const std::shared_ptr<const MediaPicture> none;
        const std::shared_ptr<const MediaPicture>* const wanted[] = {media != nullptr ? &media->picture : &none,
                                                                     media != nullptr ? &media->previousPicture : &none};
        for (std::size_t i = 0; i < made.images.size(); ++i) {
            const auto held = std::ranges::find_if(*m_albums, [&](const AlbumImage& image) { return image.of && image.of == *wanted[i]; });
            made.images[i] = held != m_albums->end() ? *held : makeAlbum(*wanted[i]);
        }
        std::vector<std::pair<std::size_t, TextImage>> noTexts;
        remake(madeSizes(), noTexts, &made.images);
        m_albumsSerial = serial;
        m_albumsShort.reset();
    };
    // Those before stay until a frame nextChange() asks for.
    fits(shortfall, attempt, [&](const char* why) {
        if (!m_albumsShort) std::fprintf(stderr, "SceneRenderer: no memory for the album picture, tried again: %s\n", why);
        m_albumsShort = {m_seconds, serial};
    });
}

// Each not yet on the GPU copied there, before anything of the frame samples it.
void SceneRenderer::sendAlbums(VkCommandBuffer cmd)
{
    for (const AlbumImage& album : *m_albums) {
        if (!album.staging.buffer) continue;
        std::vector<VkBufferImageCopy> copies;
        VkDeviceSize offset = 0;
        const auto levels = std::uint32_t(std::bit_width(std::max(album.of->width, album.of->height)));
        for (std::uint32_t level = 0; level < levels; ++level) {
            VkBufferImageCopy copy{};
            copy.bufferOffset = offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
            copy.imageExtent = {std::max(album.of->width >> level, 1u), std::max(album.of->height >> level, 1u), 1};
            offset += VkDeviceSize(copy.imageExtent.width) * copy.imageExtent.height * 4;
            copies.push_back(copy);
        }
        recordLevelCopies(cmd, album.staging.buffer, album.image.image, copies);
    }
}

std::uint8_t SceneRenderer::heldAlbums() const
{
    std::uint8_t held = 0;
    for (std::size_t i = 0; i < m_albums->size(); ++i) held |= std::uint8_t(((*m_albums)[i].of != nullptr) << i);
    return held;
}

void SceneRenderer::makeKept(Canvas& canvas)
{
    VkImageCreateInfo info = canvasImageInfo();
    info.extent = {canvas.width, canvas.height, 1};
    for (std::size_t p = 0; p < 2; ++p) {
        canvas.owned[p] = m_device->memory().createImage(info, "scene-effect-canvas-kept");
        canvas.pictures[p].image = canvas.owned[p].image;
        finishCanvas(canvas.pictures[p], canvas.width, canvas.height);
    }
    canvas.blank = true;
}

void SceneRenderer::clearKept(VkCommandBuffer cmd)
{
    std::vector<VkImage> images;
    for (const Canvas& canvas : m_canvases) {
        if (!canvas.blank) continue;
        for (const CanvasImage& picture : canvas.pictures) images.push_back(picture.image);
    }
    if (images.empty()) return;
    std::vector<VkImageMemoryBarrier> barriers;
    for (VkImage image : images) {
        barriers.push_back(imageLayoutBarrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                                              VK_ACCESS_TRANSFER_WRITE_BIT));
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                         std::uint32_t(barriers.size()), barriers.data());
    const VkClearColorValue transparent{};
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (VkImage image : images) vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &all);
    barriers.clear();
    for (VkImage image : images) {
        barriers.push_back(imageLayoutBarrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled, VK_ACCESS_TRANSFER_WRITE_BIT,
                                              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT));
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                         std::uint32_t(barriers.size()), barriers.data());
}

void SceneRenderer::growCanvases(Scale need, CanvasShortfall shortfall)
{
    const Scale made = m_canvasScale;
    if (need[0] <= made[0] && need[1] <= made[1]) return;
    const std::uint64_t room = canvasRoomLeft();
    // Nothing that could let it through has changed: not tried again on every frame, nor on every move of a zoom.
    if (shortfall == CanvasShortfall::DrawSmaller && m_shortfall && scaleStep(m_shortfall->need[0]) == scaleStep(need[0]) &&
        scaleStep(m_shortfall->need[1]) == scaleStep(need[1]) && (!m_shortfall->room || room <= *m_shortfall->room)) {
        return;
    }
    const auto ahead = [](double perUnit) { return pixelsPerUnit(std::int16_t(std::min(scaleStep(perUnit) + kGrowHeadroom, int(kMostScale)))); };
    const auto fellShort = [&](const char* why) {
        m_shortfall = Shortfall{need, std::nullopt};
        logCanvasesShort(why);
    };
    if (!fits(shortfall, [&] { fitCanvases(largerScale(made, {ahead(need[0]), ahead(need[1])}), made, room); }, fellShort)) return;
    if (m_canvasScale[0] >= need[0] && m_canvasScale[1] >= need[1]) {
        m_shortfall.reset();
        if (m_fitShortfall && m_canvasScale[0] >= m_fitShortfall->need[0] && m_canvasScale[1] >= m_fitShortfall->need[1]) {
            m_fitShortfall.reset();
        }
    } else {
        m_shortfall = Shortfall{need, room};
    }
}

void SceneRenderer::logCanvasesShort(const char* why)
{
    if (!m_shortfallLogged) {
        std::fprintf(stderr,
                     "SceneRenderer: no memory to make the effects' canvases as large as the screen asks; drawn with "
                     "them as they are for now: %s\n",
                     why);
    }
    m_shortfallLogged = true;
}

// Every canvas not kept lies in one block, as layOut() says, and is drawn over what another left there (from VK_IMAGE_LAYOUT_UNDEFINED, which
// record() keeps to).
VkDeviceSize SceneRenderer::makeSharedCanvases(std::vector<Canvas>& canvases, ScratchMemory::Share& memory, bool move)
{
    const VkDevice vk = m_device->device();
    VkImageCreateInfo info = canvasImageInfo();
    VkMemoryRequirements block{0, 1, ~0u};
    std::vector<Lying> lying(canvases.size());
    for (std::size_t i = 0; i < canvases.size(); ++i) {
        Canvas& canvas = canvases[i];
        if (canvas.kept) continue;
        info.extent = {canvas.width, canvas.height, 1};
        if (const VkResult result = vkCreateImage(vk, &info, nullptr, &canvas.shared.image); result != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkCreateImage (effect canvas)", result);
        }
        VkMemoryRequirements need{};
        vkGetImageMemoryRequirements(vk, canvas.shared.image, &need);
        block.alignment = std::max(block.alignment, need.alignment);
        block.memoryTypeBits &= need.memoryTypeBits;
        lying[i] = {need.size, need.alignment};
    }
    block.size = layOut(lying);
    for (std::size_t i = 0; i < canvases.size(); ++i) canvases[i].offset = lying[i].offset;
    if (block.size > 0) {
        if (block.memoryTypeBits == 0) throw std::runtime_error("SceneRenderer: no memory type holds every effect canvas");
        ScratchMemory& scratch = m_sharing->scratch;
        memory = move ? scratch.takeBest(m_canvasMemory) : scratch.take(block, m_canvasMemory);
    }
    for (Canvas& canvas : canvases) {
        if (canvas.kept) continue;
        m_device->memory().bindImage(memory.memory, canvas.shared.image, canvas.offset);
        finishCanvas(canvas.shared, canvas.width, canvas.height);
    }
    return block.size;
}

void SceneRenderer::remake(const CanvasSizes& sizes)
{
    std::vector<std::pair<std::size_t, TextImage>> none;
    remake(sizes, none);
}

void SceneRenderer::remake(const CanvasSizes& sizes, std::vector<std::pair<std::size_t, TextImage>>& texts, std::array<AlbumImage, 2>* albums, bool move)
{
    // None at all when their sizes stand.
    std::vector<Canvas> made(sizes == madeSizes() && !move ? 0 : m_canvases.size());
    // Kept ones hold a picture no later frame draws again, so one of the size asked stays.
    const auto stays = [&](std::size_t i) {
        return m_canvases[i].kept && m_canvases[i].width == made[i].width && m_canvases[i].height == made[i].height;
    };
    for (std::size_t i = 0; i < made.size(); ++i) {
        const Canvas& was = m_canvases[i];
        made[i].width = sizes[i][0];
        made[i].height = sizes[i][1];
        made[i].kept = was.kept;
        made[i].effect = was.effect;
    }
    // What a throw leaves made is freed; nothing has read it.
    struct Partial {
        SceneRenderer& r;
        std::vector<Canvas>& made;
        Retired parts;
        std::vector<std::vector<VkDescriptorSet>> sets;
        ~Partial()
        {
            r.releaseCanvases(made, parts.memory);
            r.releaseRetired(parts);
        }
    } fresh{*this, made};
    const VkDeviceSize blockBytes = made.empty() ? 0 : makeSharedCanvases(made, fresh.parts.memory, move);
    for (std::size_t i = 0; i < made.size(); ++i) {
        if (made[i].kept && !stays(i)) makeKept(made[i]);
    }
    // Frames in flight still bind each view's sets, so they are replaced, never rewritten.
    fresh.parts.pools.resize(m_framings.size());
    fresh.sets.resize(m_framings.size());
    for (std::size_t f = 0; f < m_framings.size(); ++f) {
        if (m_framings[f]->pool) allocateSets(fresh.parts.pools[f], fresh.sets[f]);
    }
    // Every frame drawn with the old ones is in some view's slotUse: a slot is written again only once
    // its frame is done, and a view is freed only once all of its are.
    Retired retired;
    for (const auto& framing : m_framings) {
        for (const Device::SubmitTicket use : framing->slotUse) {
            if (!m_device->hasCompleted(use)) retired.readBy.push_back(use);
        }
    }
    retired.images.reserve(made.size());
    retired.kept.reserve(2 * made.size());
    retired.texts.reserve(texts.size());
    if (albums != nullptr) retired.albums.reserve(m_albums->size());
    retired.pools.reserve(m_framings.size());
    m_retired.reserve(m_retired.size() + 1);
    const std::uint64_t before = countedBytes(madeSizes());

    // Nothing below throws.
    // Where the canvases lie shows in no picture.
    if (!move) ++m_given;
    std::uint64_t keptStaying = 0;
    for (std::size_t i = 0; i < made.size(); ++i) {
        Canvas& canvas = m_canvases[i];
        if (stays(i)) {
            keptStaying += 2 * std::uint64_t(canvas.width) * canvas.height * 4;
            continue;
        }
        if (canvas.kept) {
            for (std::size_t p = 0; p < 2; ++p) {
                retired.kept.emplace_back(std::exchange(canvas.owned[p], std::exchange(made[i].owned[p], {})),
                                          std::exchange(canvas.pictures[p], std::exchange(made[i].pictures[p], {})));
            }
            canvas.blank = true;
        } else {
            retired.images.push_back(std::exchange(canvas.shared, std::exchange(made[i].shared, {})));
        }
        canvas.width = made[i].width;
        canvas.height = made[i].height;
        canvas.offset = made[i].offset;
    }
    if (!made.empty()) {
        retired.memory = std::exchange(m_canvasMemory, std::exchange(fresh.parts.memory, {}));
        m_canvasBytes = blockBytes;
        // What these took, as the limit counts: the size of the block may be another scene's doing.
        retired.bytes = before - keptStaying;
        m_sharing->scratch.leave(retired.memory);
    }
    for (auto& [text, image] : texts) {
        TextImage old = std::exchange(m_texts[text].picture, std::exchange(image, {}));
        m_textBytes += m_texts[text].picture.bytes() - old.bytes();
        retired.bytes += old.bytes();
        retired.texts.push_back(old);
    }
    if (albums != nullptr) {
        m_albums->swap(*albums);
        for (AlbumImage& old : *albums) {
            const bool stands = std::ranges::any_of(*m_albums, [&old](const AlbumImage& one) { return one.view == old.view; });
            if (old.view && !stands) retired.albums.push_back(old);
            old = {};
        }
    }
    for (std::size_t f = 0; f < m_framings.size(); ++f) {
        Framing& framing = *m_framings[f];
        if (!framing.pool) continue;
        retired.pools.push_back(std::exchange(framing.pool, std::exchange(fresh.parts.pools[f], VK_NULL_HANDLE)));
        framing.sets.swap(fresh.sets[f]);
        writeSets(framing);
    }
    m_retired.push_back(std::move(retired));
    freeRetired();
}

void SceneRenderer::allocateSets(VkDescriptorPool& pool, std::vector<VkDescriptorSet>& sets)
{
    const VkDevice vk = m_device->device();
    const std::array<VkDescriptorPoolSize, 2> sizes{
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, m_descriptorSets},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, m_descriptorSets * kSlots}};
    VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    info.maxSets = m_descriptorSets;
    info.poolSizeCount = std::uint32_t(sizes.size());
    info.pPoolSizes = sizes.data();
    if (const VkResult r = vkCreateDescriptorPool(vk, &info, nullptr, &pool); r != VK_SUCCESS) {
        throwVkFailure("SceneRenderer: vkCreateDescriptorPool", r);
    }
    const std::vector<VkDescriptorSetLayout> layouts(m_descriptorSets, m_setLayout);
    sets.resize(m_descriptorSets);
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = pool;
    allocate.descriptorSetCount = std::uint32_t(layouts.size());
    allocate.pSetLayouts = layouts.data();
    if (const VkResult r = vkAllocateDescriptorSets(vk, &allocate, sets.data()); r != VK_SUCCESS) {
        throwVkFailure("SceneRenderer: vkAllocateDescriptorSets", r);
    }
}

const SceneRenderer::CanvasImage& SceneRenderer::canvasImage(std::size_t index, std::uint8_t drawnInto, bool stepped) const
{
    const Canvas& canvas = m_canvases[index];
    if (!canvas.kept) return canvas.shared;
    return canvas.pictures[stepped ? drawnInto : 1 - drawnInto];
}

std::size_t SceneRenderer::effectsDrawn() const
{
    std::size_t out = 0;
    for (const EffectLayer& layer : m_effectLayers) out += layer.again ? 0 : layer.effects.size();
    return out;
}

void SceneRenderer::releaseFraming(Framing& framing) noexcept
{
    const VkDevice vk = m_device->device();
    if (framing.pool) vkDestroyDescriptorPool(vk, framing.pool, nullptr);
    framing.pool = VK_NULL_HANDLE;
    framing.sets.clear();
    if (framing.frameCopyView) vkDestroyImageView(vk, framing.frameCopyView, nullptr);
    framing.frameCopyView = VK_NULL_HANDLE;
    m_device->memory().destroyImage(framing.frameCopy);
    for (Framing::GlowPicture& picture : framing.glow) {
        releaseCanvas(picture.image);
        picture.image.image = VK_NULL_HANDLE;
        m_device->memory().destroyImage(picture.memory);
    }
    m_device->memory().destroyBuffer(framing.uniforms);
    m_device->memory().destroyBuffer(framing.particles);
}

void SceneRenderer::createLayouts()
{
    const VkDevice vk = m_device->device();
    for (int i = 0; i < 4; ++i) {
        VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        const bool nearest = i & 2;
        const VkSamplerAddressMode address = (i & 1) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.magFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        info.minFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        info.mipmapMode = nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
        info.addressModeU = address;
        info.addressModeV = address;
        info.addressModeW = address;
        info.maxLod = VK_LOD_CLAMP_NONE;
        if (const VkResult r = vkCreateSampler(vk, &info, nullptr, &m_samplers[i]); r != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkCreateSampler", r);
        }
    }

    std::array<VkDescriptorSetLayoutBinding, 1 + kSlots> bindings{};
    // Dynamic: a set is not rewritten from frame to frame (writeSets()), and each frame's draw names
    // where in the buffer its block is.
    bindings[0] = {shader_layout::kUniformBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, kStages, nullptr};
    for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
        bindings[1 + slot] = {shader_layout::textureBinding(slot), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, kStages, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = std::uint32_t(bindings.size());
    layout.pBindings = bindings.data();
    if (const VkResult r = vkCreateDescriptorSetLayout(vk, &layout, nullptr, &m_setLayout); r != VK_SUCCESS) {
        throwVkFailure("SceneRenderer: vkCreateDescriptorSetLayout", r);
    }
    VkPipelineLayoutCreateInfo pipelineLayout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayout.setLayoutCount = 1;
    pipelineLayout.pSetLayouts = &m_setLayout;
    if (const VkResult r = vkCreatePipelineLayout(vk, &pipelineLayout, nullptr, &m_pipelineLayout); r != VK_SUCCESS) {
        throwVkFailure("SceneRenderer: vkCreatePipelineLayout", r);
    }
}

// The targets' own pass, but split where a layer reads the frame: a pass that does not end the frame
// leaves the target ready to be copied from, and the one after it loads what was drawn.
VkRenderPass SceneRenderer::renderPass(bool first, bool last)
{
    VkRenderPass& pass = m_renderPasses[(first ? 2 : 0) + (last ? 1 : 0)];
    // A pass that loads follows the copy's barrier, which makes the copy's read and the earlier
    // writes available to the load.
    if (!pass) {
        pass = createOffscreenRenderPass(m_device->device(), first ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                         first ? VK_IMAGE_LAYOUT_UNDEFINED : kAttachment, last ? kRenderedLayout : kAttachment,
                                         kComponent);
    }
    return pass;
}

// Of the canvas's format, so every pipeline suits it as it suits the target's own pass. A canvas being
// cleared starts from UNDEFINED: its memory may hold another layer's canvas by then.
VkRenderPass SceneRenderer::canvasPass(bool clear)
{
    VkRenderPass& pass = m_canvasPasses[clear ? 1 : 0];
    if (!pass) {
        pass = createOffscreenRenderPass(m_device->device(), clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                         clear ? VK_IMAGE_LAYOUT_UNDEFINED : kSampled, kSampled, kComponent);
    }
    return pass;
}

SceneRenderer::Pipeline SceneRenderer::pipelineFor(Compiled& compiled, Blend blend, Attachment target, Vertices vertices, bool cullsBack)
{
    for (const Pipeline& made : compiled.pipelines) {
        if (made.blend == blend && made.attachment == target && made.vertices == vertices && made.cullsBack == cullsBack) return made;
    }
    const we::Program& program = compiled.program;
    const VkDevice vk = m_device->device();
    const ShaderModule vertex(vk, program.vertex, kComponent);
    const ShaderModule fragment(vk, program.fragment, kComponent);

    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vertex.get(),
                 "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragment.get(),
                 "main", nullptr};

    const VkVertexInputBindingDescription binding{0, std::uint32_t(vertices == Vertices::Quads ? sizeof(Vertex) : sizeof(ParticleVertex)),
                                                  VK_VERTEX_INPUT_RATE_VERTEX};
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (const Attribute& attribute : program.attributes) {
        for (const Input& input : kInputsOf[std::size_t(vertices)]) {
            if (attribute.name != input.name) continue;
            const VkFormat format = input.base == GlslType::Base::UInt ? VK_FORMAT_R32G32B32A32_UINT
                                    : input.components == 1            ? VK_FORMAT_R32_SFLOAT
                                    : input.components == 2            ? VK_FORMAT_R32G32_SFLOAT
                                    : input.components == 3            ? VK_FORMAT_R32G32B32_SFLOAT
                                                                       : VK_FORMAT_R32G32B32A32_SFLOAT;
            attributes.push_back({attribute.location, 0, format, input.offset});
        }
    }
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &binding;
    vertexInput.vertexAttributeDescriptionCount = std::uint32_t(attributes.size());
    vertexInput.pVertexAttributeDescriptions = attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = cullsBack ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    // On the target, colour only: its alpha stays the clear's 1, so the frame shown is opaque. On a
    // canvas the alpha is the picture's, covered as the colour is.
    const bool canvas = target == Attachment::Canvas;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                (canvas ? VK_COLOR_COMPONENT_A_BIT : 0);
    if (blend != Blend::Replace) {
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = blend == Blend::Alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
        attachment.colorBlendOp = VK_BLEND_OP_ADD;
        attachment.srcAlphaBlendFactor = canvas ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
        attachment.dstAlphaBlendFactor = canvas && blend == Blend::Alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
        attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &attachment;
    // Which side is the back changes as a layer is turned over; the others show both.
    const std::array<VkDynamicState, 3> dynamic{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_FRONT_FACE};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = std::uint32_t(cullsBack ? dynamic.size() : dynamic.size() - 1);
    dynamicState.pDynamicStates = dynamic.data();

    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = std::uint32_t(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &colorBlend;
    info.pDynamicState = &dynamicState;
    info.layout = m_pipelineLayout;
    // Every split of the pass is compatible with every other, and with the canvases': one format, one
    // subpass.
    info.renderPass = renderPass(true, true);
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult r = vkCreateGraphicsPipelines(vk, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline); r != VK_SUCCESS) {
        throwVkRejection("SceneRenderer: vkCreateGraphicsPipelines", r);
    }
    return compiled.pipelines.emplace_back(blend, target, vertices, cullsBack, pipeline);
}

void SceneRenderer::place(const Placement& placement)
{
    if (const char* refusal = placementRefusal(placement)) throw std::invalid_argument(refusal);
    if (std::exchange(m_placement, placement) != placement) ++m_given;
}

void SceneRenderer::handOn(SceneScripting& to) const
{
    to.scripts = m_scripts;
    to.particles = m_particles;
    to.swings = m_swings;
    to.sounds = m_sounds;
}

double SceneRenderer::ranTo() const
{
    return std::max({m_scripts ? m_scripts->time() : 0.0, m_particles ? m_particles->time() : 0.0, m_swings ? m_swings->time() : 0.0});
}

void SceneRenderer::putToUse()
{
    if (m_scripts) m_scripts->show(m_scriptPictures);
    for (const ParticleLayer& layer : m_particleLayers) {
        if (layer.child) layer.running->copies.setSheetFrames(*layer.child, layer.frames);
        else layer.running->motion.setSheetFrames(layer.frames);
    }
}

SceneRenderer::View SceneRenderer::viewFor(std::uint32_t width, std::uint32_t height, const Placement& placement) const
{
    View view{width, height};
    if (!readsFrame() && m_canvases.empty() && m_texts.empty()) return view;
    const auto region = placedRegion(placement, m_canvasWidth, m_canvasHeight, width, height);
    if (readsFrame() && region) {
        view.copyWidth = std::uint32_t(region->target.x1 - region->target.x0);
        view.copyHeight = std::uint32_t(region->target.y1 - region->target.y0);
    }
    if ((!m_canvases.empty() || !m_texts.empty()) && region) view.canvasScale = canvasScaleOf(*region);
    return view;
}

std::uint64_t SceneRenderer::frameCopyBytes(std::uint32_t width, std::uint32_t height) const
{
    const View view = viewFor(width, height, m_placement);
    std::uint64_t bytes = std::uint64_t(view.copyWidth) * view.copyHeight * 4;
    for (std::size_t p = 0; m_glow && view.copyWidth != 0 && p < kGlowPictures; ++p) {
        const auto [w, h] = glowSize(view.copyWidth, view.copyHeight, p);
        bytes += std::uint64_t(w) * h * 4;
    }
    return bytes;
}

bool SceneRenderer::kept(const Framing& framing) const { return std::ranges::contains(m_kept, framing.view); }

bool SceneRenderer::videoSeen(const VideoLayer& video) const
{
    return std::ranges::any_of(video.draws, [this](std::size_t draw) { return drawn(m_draws[draw]); });
}

Playhead SceneRenderer::videoHead(const VideoLayer& video) const
{
    return playhead(sheetTrack(video.player->length()), video.run != nullptr ? video.run->playback : Playback{}, m_seconds, kVideoTiming);
}

double SceneRenderer::videoRate(const VideoLayer& video, const Playhead& head)
{
    if (!head.moving) return 0;
    return video.run != nullptr ? video.run->playback.rate : 1;
}

std::size_t SceneRenderer::restHidden(std::size_t most, std::size_t mostOfAll)
{
    for (;;) {
        VideoLayer* longest = nullptr;
        std::size_t decoding = 0, hidden = 0;
        for (VideoLayer& video : m_videos) {
            if (!video.player->decoding()) continue;
            ++decoding;
            if (video.seenAt == m_videoTurn) continue;
            ++hidden;
            if (longest == nullptr || video.seenAt < longest->seenAt) longest = &video;
        }
        if (longest == nullptr || (hidden <= most && decoding <= mostOfAll)) return decoding;
        longest->player->rest();
    }
}

void SceneRenderer::advanceVideos()
{
    if (m_videos.empty()) return;
    m_videosAt = m_seconds;
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    ++m_videoTurn;
    for (VideoLayer& video : m_videos) {
        if (videoSeen(video)) video.seenAt = m_videoTurn;
    }
    restHidden(kHiddenDecoders, m_mostDecoding);
    const auto anotherFits = [this] { return m_mostDecoding > 0 && restHidden(kHiddenDecoders, m_mostDecoding - 1) < m_mostDecoding; };
    const auto patience = std::chrono::steady_clock::now() + kVideosPatience;
    for (VideoLayer& video : m_videos) video.noRoom = video.seenAt == m_videoTurn;
    // Over again for those without room, once one that had a decoder gave it up.
    for (bool freed = true; std::exchange(freed, false);) {
        for (VideoLayer& video : m_videos) {
            if (!video.noRoom) continue;
            SceneVideo& player = *video.player;
            const Playhead head = videoHead(video);
            const double rate = videoRate(video, head);
            video.noRoom = !player.decoding() && !player.stands(head.frame, rate) && !anotherFits();
            if (video.noRoom) continue;
            const bool held = player.decoding();
            if (player.bringTo(head.frame, rate, m_seconds, patience)) ++m_videoSerial;
            freed = freed || (held && !player.decoding());
        }
    }
    std::array<std::size_t, 2> amiss{};
    for (const VideoLayer& video : m_videos) {
        if (video.player->failed()) ++amiss[0];
        if (video.noRoom) ++amiss[1];
    }
    m_thinnedAnew = m_thinnedAnew || amiss != m_videosAmiss;
    m_videosAmiss = amiss;
}

void SceneRenderer::prepare(std::uint32_t width, std::uint32_t height, CanvasShortfall shortfall)
{
    m_device->assertGpuThread("SceneRenderer::prepare");
    // First, so what it frees makes room for a growth.
    freeRetired();
    if (m_videosAt != m_seconds) advanceVideos();
    m_videosAt.reset();
    const View view = viewFor(width, height, m_placement);
    if (m_pointerScreen != std::array{width, height}) ++m_given;
    m_pointerScreen = {width, height};
    seeSides(width, height);
    tellScriptsAnew(m_seconds);
    if (view.canvasScale && !m_canvases.empty()) growCanvases(*view.canvasScale, shortfall);
    if (!m_textShortAt || shortfall == CanvasShortfall::Throw || std::abs(m_seconds - *m_textShortAt) >= 1) {
        const auto fellShort = [&](const char* why) {
            if (!m_textShortAt || *m_textShortAt == kUntried) {
                std::fprintf(stderr, "SceneRenderer: no memory to draw the scene's text again; shown as it was for now: %s\n", why);
            }
            m_textShortAt = m_seconds;
        };
        // The pictures are every screen's, so one another screen still needs large is not taken for too large.
        std::optional<Scale> scale = view.canvasScale;
        for (const View& other : m_kept) {
            if (scale && other.canvasScale) scale = largerScale(*scale, *other.canvasScale);
        }
        if (fits(shortfall, [&] { refreshTexts(scale, false); }, fellShort)) m_textShortAt.reset();
    }
    refreshAlbums(shortfall);
    Framing& framing = framingFor(view);
    if (m_particleLayers.empty()) return;
    pose();
    growParticles(framing, shortfall);
}

void SceneRenderer::keep(std::span<const View> views)
{
    m_device->assertGpuThread("SceneRenderer::keep");
    if (views.size() > kMaxViews) throw std::invalid_argument("SceneRenderer: more views than it keeps at once");
    const std::optional<Scale> needBefore = keptNeed();
    m_kept.assign(views.begin(), views.end());
    const std::optional<Scale> need = keptNeed();
    // What fell short is tried again for another ask, and only then where memory ran out.
    if (need != needBefore) {
        m_resizedAt = std::chrono::steady_clock::now();
        m_shortfall.reset();
        m_fitShortfall.reset();
    }
    // Waited for first, so a failed wait frees nothing the GPU may still read.
    for (const auto& framing : m_framings) {
        if (kept(*framing)) continue;
        for (const Device::SubmitTicket use : framing->slotUse) {
            if (!m_device->hasCompleted(use)) m_device->wait(use);
        }
    }
    std::erase_if(m_framings, [&](std::unique_ptr<Framing>& framing) {
        if (kept(*framing)) return false;
        releaseFraming(*framing);
        return true;
    });
    // Room for particles long gone, as after a burst. Where there is no memory for less, all of it stays.
    const std::uint32_t room = m_particleQuads > 0 ? particleRoomFor(m_particleQuads) : 0;
    for (const auto& framing : m_framings) {
        if (framing->particleRoom <= 2 * particleRoomFor(m_particleQuads)) continue;
        fits(CanvasShortfall::DrawSmaller, [&] { makeParticles(*framing, room); }, [](const char*) {});
    }
    // Before the shrink, so it has the whole room.
    dropRetired();
    // Smaller only past a doubling, so a zoom dragged back and forth settles.
    const Scale made = m_canvasScale;
    if (need && made[0] > 2 * (*need)[0] && made[1] > 2 * (*need)[1]) {
        fitCanvases(*need, {kLeastPerUnit, kLeastPerUnit}, canvasRoomLeft());
        dropRetired();
    }
    // Not forgotten: the caller is yet to be told of the words that were short.
    if (m_textShortAt) m_textShortAt = kUntried;
    retryShort();
    if (need) {
        refreshTexts(need, true);
        m_textShortAt.reset();
        dropRetired();
    }
}

void SceneRenderer::retryShort() noexcept
{
    if (m_albumsShort) m_albumsShort->at = kUntried;
    for (const auto& framing : m_framings) {
        if (framing->particlesShortAt) framing->particlesShortAt = kUntried;
    }
}

std::optional<Scale> SceneRenderer::keptNeed() const noexcept
{
    std::optional<Scale> need;
    for (const View& view : m_kept) {
        if (view.canvasScale) need = need ? largerScale(*need, *view.canvasScale) : *view.canvasScale;
    }
    return need;
}

std::optional<Scale> SceneRenderer::unfittedNeed() const
{
    const std::optional<Scale> need = keptNeed();
    if (!need || m_canvases.empty() || m_canvasScale == *need) return std::nullopt;
    // Short of memory for this ask, or of room and none has come since. A growth's falling short does not count: it
    // went for more, in coarser steps.
    if (m_fitShortfall && m_fitShortfall->need == *need && (!m_fitShortfall->room || canvasRoomLeft() <= *m_fitShortfall->room)) {
        return std::nullopt;
    }
    return need;
}

std::optional<std::chrono::steady_clock::time_point> SceneRenderer::unfittedSince() const
{
    if (!unfittedNeed()) return std::nullopt;
    return m_resizedAt;
}

std::optional<std::chrono::steady_clock::time_point> SceneRenderer::canvasMoveDue() { return m_sharing->scratch.moveDue(m_canvasMemory); }

bool SceneRenderer::moveCanvases()
{
    m_device->assertGpuThread("SceneRenderer::moveCanvases");
    if (!canvasMoveDue()) return false;
    freeRetired();
    ScratchMemory& scratch = m_sharing->scratch;
    std::vector<std::pair<std::size_t, TextImage>> none;
    const auto move = [&] {
        remake(madeSizes(), none, nullptr, true);
        scratch.moved();
    };
    try {
        return fits(CanvasShortfall::DrawSmaller, move, [&](const char* why) { scratch.moveRefused(m_canvasMemory, why); });
    } catch (const std::exception&) {
        scratch.putOffMove(m_canvasMemory);
        throw;
    }
}

bool SceneRenderer::fitExactly()
{
    m_device->assertGpuThread("SceneRenderer::fitExactly");
    const std::optional<Scale> need = unfittedNeed();
    if (!need) return false;
    // What the GPU is done with gives its room back first.
    freeRetired();
    const std::uint64_t room = canvasRoomLeft();
    const Scale made = m_canvasScale;
    const CanvasSizes madeNow = madeSizes();
    // Per canvas, not per axis: a layer's size follows both axes, and canvasSizes() steps both down together.
    CanvasSizes floor = madeNow;
    const std::vector<double> perUnit = layerScales(*need);
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) sizeShared(m_effectLayers[l], perUnit[l], floor);
    for (std::size_t i = 0; i < floor.size(); ++i) floor[i] = {std::min(floor[i][0], madeNow[i][0]), std::min(floor[i][1], madeNow[i][1])};
    const Scale smaller{std::min(made[0], (*need)[0]), std::min(made[1], (*need)[1])};
    const Scale anyScale{kLeastPerUnit, kLeastPerUnit};
    // Until it is known to have reached it, so that a refusal is not tried again for the same ask in the same room.
    m_fitShortfall = Shortfall{*need, room};
    const auto fellShort = [&](const char* why) {
        m_fitShortfall->room.reset();
        logCanvasesShort(why);
    };
    bool remade = false;
    fits(CanvasShortfall::DrawSmaller, [&] { remade = fitCanvases(*need, anyScale, room, floor); }, fellShort);
    if (m_canvasScale == made) {
        fits(CanvasShortfall::DrawSmaller, [&] { remade = fitCanvases(smaller, anyScale, room, floor); }, fellShort);
    }
    // The room has shrunk below them, as when text has grown since: down together from them as far as it needs. Against
    // the room without what m_retired holds, which the GPU is done with in a few frames.
    if (const std::uint64_t lasting = canvasRoomBeside(m_textBytes); m_canvasScale == made && countedBytes(madeNow) > lasting) {
        fits(CanvasShortfall::DrawSmaller, [&] { remade = fitCanvases(stepDown(made), anyScale, lasting); }, fellShort);
    }
    if (m_canvasScale == *need) m_fitShortfall.reset();
    if (m_shortfall && m_canvasScale[0] >= m_shortfall->need[0] && m_canvasScale[1] >= m_shortfall->need[1]) m_shortfall.reset();
    return remade;
}

SceneRenderer::Framing& SceneRenderer::framingFor(const View& view)
{
    for (auto& framing : m_framings) {
        if (framing->view == view) return *framing;
    }
    // Any other not kept that the GPU has finished with goes; one a pending batch still reads stays
    // until it has.
    std::erase_if(m_framings, [&](std::unique_ptr<Framing>& framing) {
        const auto done = [&](Device::SubmitTicket use) { return m_device->hasCompleted(use); };
        if (kept(*framing) || !std::ranges::all_of(framing->slotUse, done)) return false;
        releaseFraming(*framing);
        return true;
    });

    auto framing = std::make_unique<Framing>();
    framing->view = view;
    struct Partial {
        SceneRenderer& r;
        std::unique_ptr<Framing>& framing;
        ~Partial()
        {
            if (framing) r.releaseFraming(*framing);
        }
    } partial{*this, framing};

    const VkDevice vk = m_device->device();
    if (!m_draws.empty()) {
        const VkDeviceSize bytes = m_frameUniformBytes * kUniformSlots;
        framing->uniforms =
            m_device->memory().createBuffer(bytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, HostAccess::Write, "scene-uniforms");
        std::memset(framing->uniforms.mapped, 0, bytes);
    }
    if (view.copyWidth != 0 && view.copyHeight != 0) {
        const VkImageCreateInfo info = sampledImageInfo(OffscreenTargetManager::kFormat, view.copyWidth, view.copyHeight, 1);
        framing->frameCopy = m_device->memory().createImage(info, "scene-frame-copy");
        framing->frameCopyView =
            createImageView(vk, framing->frameCopy.image, info.format, 1, "SceneRenderer: vkCreateImageView (frame copy)");
        VkImageCreateInfo glow = canvasImageInfo();
        for (std::size_t p = 0; m_glow && p < kGlowPictures; ++p) {
            Framing::GlowPicture& picture = framing->glow[p];
            const auto [width, height] = glowSize(view.copyWidth, view.copyHeight, p);
            glow.extent = {width, height, 1};
            picture.memory = m_device->memory().createImage(glow, "scene-glow");
            picture.image.image = picture.memory.image;
            picture.width = width;
            picture.height = height;
            finishCanvas(picture.image, width, height);
        }
    }
    if (!m_draws.empty()) {
        allocateSets(framing->pool, framing->sets);
        writeSets(*framing);
    }
    m_framings.push_back(std::move(framing));
    return *m_framings.back();
}

// Written once, into sets no frame has bound yet: when the framing is built, or when the canvases are
// remade and the framing given new sets. What differs from frame to frame is which set a draw binds and
// where in the buffer its block is.
void SceneRenderer::writeSets(Framing& framing)
{
    const VkDevice vk = m_device->device();
    for (const Draw& draw : m_draws) {
        for (std::uint32_t index = 0; index < draw.sets() * draw.landings; ++index) {
            const VkDescriptorSet set = framing.sets[draw.firstSet + index];
            const std::uint32_t image = index % draw.sets();
            // As Landing::past counts them.
            std::optional<std::size_t> on = draw.landings > 1 ? draw.surface : std::nullopt;
            for (std::uint32_t past = index / draw.sets(); past > 0; --past) on = m_effectLayers[*on].surface;
            // As Draw::effectSet numbers them.
            const std::uint32_t parity = image % 2;
            const auto drawnInto = std::uint8_t(image / 2);
            const VkDescriptorBufferInfo buffer{framing.uniforms.buffer, 0, draw.uniformBytes()};
            std::array<VkDescriptorImageInfo, kSlots> images{};
            std::array<VkWriteDescriptorSet, 1 + kSlots> writes{};
            writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, shader_layout::kUniformBinding, 0, 1,
                         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &buffer, nullptr};
            for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                const Draw::Slot& source = draw.slots[slot];
                const Uploaded& placeholder = *m_textures[0];
                if (source.kind == Draw::Slot::Kind::Frame && on) {
                    images[slot] = {m_samplers[1], m_canvases[*m_effectLayers[*on].group->backdrop].shared.view, kSampled};
                } else if (source.kind == Draw::Slot::Kind::Frame && framing.frameCopyView) {
                    images[slot] = {m_samplers[1], framing.frameCopyView, kSampled};
                } else if (source.kind == Draw::Slot::Kind::Glow && framing.glow[source.index[0]].image.view) {
                    images[slot] = {m_samplers[1], framing.glow[source.index[0]].image.view, kSampled};
                } else if (source.kind == Draw::Slot::Kind::Canvas) {
                    images[slot] = {m_samplers[1], canvasImage(source.index[draw.parities ? parity : 0], drawnInto, source.stepped).view,
                                    kSampled};
                } else if (source.kind == Draw::Slot::Kind::Text && m_texts[source.index[0]].picture.view) {
                    images[slot] = {m_samplers[1], m_texts[source.index[0]].picture.view, kSampled};
                } else if (source.kind == Draw::Slot::Kind::Album && (*m_albums)[source.index[0]].view) {
                    images[slot] = {m_samplers[1], (*m_albums)[source.index[0]].view, kSampled};
                } else if (source.kind == Draw::Slot::Kind::Texture) {
                    const Uploaded& texture = *m_textures[source.index[0]];
                    images[slot] = {texture.sampler, texture.views.at(slot == 0 && draw.sheet ? image : 0), kSampled};
                } else {
                    images[slot] = {placeholder.sampler, placeholder.views.front(), kSampled};
                }
                writes[1 + slot] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, shader_layout::textureBinding(slot), 0, 1,
                                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[slot], nullptr, nullptr};
            }
            vkUpdateDescriptorSets(vk, std::uint32_t(writes.size()), writes.data(), 0, nullptr);
        }
    }
    // Both pictures of each canvas askStill() compares, and a block its shaders do not read.
    for (std::size_t c = 0; c < m_carried.size(); ++c) {
        const VkDescriptorSet set = framing.sets[m_carriedSets + c];
        const VkDescriptorBufferInfo buffer{framing.uniforms.buffer, 0, 16};
        std::array<VkDescriptorImageInfo, 2> images{};
        std::array<VkWriteDescriptorSet, 3> writes{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, shader_layout::kUniformBinding, 0, 1,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &buffer, nullptr};
        for (std::uint32_t p = 0; p < 2; ++p) {
            images[p] = {m_samplers[1], m_canvases[m_carried[c].canvas].pictures[p].view, kSampled};
            writes[1 + p] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, shader_layout::textureBinding(p), 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[p], nullptr, nullptr};
        }
        vkUpdateDescriptorSets(vk, std::uint32_t(writes.size()), writes.data(), 0, nullptr);
    }
}

namespace {

void writeParameter(std::uint8_t* block, const Parameter& parameter, std::span<const double> values)
{
    const GlslType& type = parameter.type;
    for (std::uint32_t c = 0; c < type.columns; ++c) {
        for (std::uint32_t r = 0; r < type.rows; ++r) {
            const std::size_t index = std::size_t(c) * type.rows + r;
            if (index >= values.size()) return;
            std::uint8_t* at = block + parameter.offset + c * 16 + r * 4;
            const double value = values[index];
            switch (type.base) {
            case GlslType::Base::Float: {
                const float f = float(value);
                std::memcpy(at, &f, 4);
                break;
            }
            case GlslType::Base::Int: {
                const auto i = std::int32_t(std::clamp(value, -2147483648.0, 2147483647.0));
                std::memcpy(at, &i, 4);
                break;
            }
            case GlslType::Base::UInt: {
                const auto u = std::uint32_t(std::clamp(value, 0.0, 4294967295.0));
                std::memcpy(at, &u, 4);
                break;
            }
            case GlslType::Base::Bool: {
                const std::uint32_t b = value != 0 ? 1 : 0;
                std::memcpy(at, &b, 4);
                break;
            }
            }
        }
    }
}

// Each band into its place in the array, as many as both have; a parameter of any other shape is given 0.
void writeSound(std::uint8_t* block, const Parameter& parameter, const SoundLevels& sound)
{
    const auto bands = soundBands(parameter.name);
    const GlslType& type = parameter.type;
    std::uint8_t* at = block + parameter.offset;
    if (!bands || type.base != GlslType::Base::Float || type.columns != 1 || type.rows != 1 || parameter.arraySize == 0) {
        writeParameter(block, parameter, std::array<double, 16>{});
        return;
    }
    const auto& side = bands->second ? sound.right : sound.left;
    for (std::size_t i = 0; i < parameter.arraySize; ++i) {
        const float level = i < bands->first ? SoundLevels::band(side, bands->first, i) : 0.0f;
        std::memcpy(at + i * parameter.arrayStride, &level, sizeof level);
    }
}

// Each bone's matrix, as many as both have, into its place in a mat4x3 array: its first three rows. Bones past them, and a
// parameter of any other shape, are given 0.
void writeBones(std::uint8_t* block, const Parameter& parameter, std::span<const Mat4> bones)
{
    const GlslType& type = parameter.type;
    std::memset(block + parameter.offset, 0, parameterBytes(parameter));
    if (type.base != GlslType::Base::Float || type.columns != 4 || type.rows != 3) return;
    const std::size_t count = std::min<std::size_t>(std::max<std::uint32_t>(parameter.arraySize, 1), bones.size());
    for (std::size_t i = 0; i < count; ++i) {
        std::uint8_t* at = block + parameter.offset + i * parameter.arrayStride;
        for (std::uint32_t c = 0; c < 4; ++c) {
            for (std::uint32_t r = 0; r < 3; ++r) {
                const float value = float(bones[i][c * 4 + r]);
                std::memcpy(at + c * 16 + r * 4, &value, sizeof value);
            }
        }
    }
}

} // namespace

bool SceneRenderer::apply(std::span<const Setting> settings)
{
    bool changed = false;
    for (const Setting& setting : settings) changed = m_settings.set(setting) || changed;
    if (m_scripts) m_scripts->apply(settings);
    if (m_sounds) m_sounds->apply(settings);
    if (changed) {
        m_textShortAt = kUntried;
        retryShort();
        m_posed = false;
        ++m_given;
    }
    return changed;
}

bool SceneRenderer::setPostProcessing(PostProcessing setting)
{
    if (std::exchange(m_postProcessing, setting) == setting) return false;
    m_posed = false;
    ++m_given;
    return true;
}

GlowKind SceneRenderer::glowKind() const
{
    if (!m_glow) return GlowKind::None;
    const bool hdr = m_glow->hdrThreshold && (!fixed(m_glow->hdr.field()) || m_glow->hdr.field().value);
    return hdr ? GlowKind::Hdr : GlowKind::Normal;
}

void SceneRenderer::setTime(double seconds)
{
    const double held = std::exchange(m_seconds, std::isfinite(seconds) && seconds > 0 ? seconds : 0);
    if (m_seconds != held) m_posed = false;
}

std::array<double, 2> SceneRenderer::parallaxAt(double seconds) const
{
    const Parallax& parallax = *m_parallax;
    const double delay = valueAt(parallax.delay, now());
    const double left = delay > 0 ? std::exp(-std::max(seconds - parallax.since, 0.0) / delay) : 0;
    return {parallax.aim[0] + (parallax.from[0] - parallax.aim[0]) * left, parallax.aim[1] + (parallax.from[1] - parallax.aim[1]) * left};
}

std::array<double, 2> SceneRenderer::parallaxShift(double seconds) const
{
    const Moment at = now();
    if (!m_parallax || !valueAt(m_parallax->on, at)) return {};
    const std::array<double, 2> camera = parallaxAt(seconds);
    const double amount = valueAt(m_parallax->amount, at);
    // INFERRED: away from where the camera stands, by the amount in halves of the canvas.
    return {-camera[0] * amount * m_canvasWidth / 2, -camera[1] * amount * m_canvasHeight / 2};
}

std::optional<ScreenSides> SceneRenderer::sidesOf(std::uint32_t width, std::uint32_t height) const
{
    if (!m_keepsToSides || width == 0 || height == 0) return std::nullopt;
    const std::optional<Region> region = placedRegion(m_placement, m_canvasWidth, m_canvasHeight, width, height);
    if (!region) return std::nullopt;
    // Finer than anything seen, and what rounding leaves of screens of one shape is none.
    const auto rounded = [](double units) { return std::round(units * 1024) / 1024 + 0.0; };
    const auto sides = [&](double first, double last) { return std::array{rounded(first), rounded((first + last) / 2), rounded(last)}; };
    const Area& seen = region->exact;
    return ScreenSides{sides(seen.x0, seen.x1 - m_canvasWidth), sides(m_canvasHeight - seen.y1, -seen.y0)};
}

Vec2 SceneRenderer::keptOf(const Node& node, const Moment& at) const
{
    const auto side = node.anchor ? TextObject::screenSide(valueAt(*node.anchor, at)) : std::nullopt;
    return side ? m_sides.moves(*side) : node.parent ? m_nodes[*node.parent].kept : Vec2{};
}

void SceneRenderer::seeSides(std::uint32_t width, std::uint32_t height)
{
    const std::optional<ScreenSides> sides = sidesOf(width, height);
    if (!sides || std::exchange(m_sides, *sides) == *sides) return;
    // Particles that take from a layer another side moves go otherwise by it.
    if (m_particlesAcross) m_posed = false;
    if (!m_posed || m_posedRevision != allScriptsRevision()) return;
    // Else it only moves what pose() left, over the scene: the bones and the particles stand as they do on every screen.
    const auto shiftParticles = [this](double by) {
        for (ParticleLayer& layer : m_particleLayers) {
            const Vec2& shift = m_nodes[layer.node].shift;
            layer.seen = translation(by * shift[0], by * shift[1], 0) * layer.seen;
        }
    };
    const Moment at = now();
    shiftParticles(-1);
    for (Node& node : m_nodes) {
        const Vec2 was = std::exchange(node.kept, keptOf(node, at));
        const double across = node.kept[0] - was[0], up = node.kept[1] - was[1];
        if (across == 0 && up == 0) continue;
        node.shift = {node.shift[0] + across, node.shift[1] + up};
        node.world = translation(across, up, 0) * node.world;
    }
    shiftParticles(1);
}

bool SceneRenderer::hiddenForGood(const Draw& draw, const std::vector<bool>& read) const
{
    if (draw.part == Draw::Part::Glow) return false;
    if (draw.part == Draw::Part::Effect && offForGood(m_effectLayers[*draw.layer].effects[draw.effect].visible, now())) return true;
    if ((draw.part == Draw::Part::Effect || draw.part == Draw::Part::Picture) && read[*draw.layer]) return false;
    for (std::optional<std::size_t> at = draw.node; at; at = m_nodes[*at].parent) {
        const Node& node = m_nodes[*at];
        if (offForGood(node.visible, now())) return true;
        // Drawn into a layer that is read, it shows by that.
        if (node.group && node.parent == m_effectLayers[*node.group].node && read[*node.group]) return false;
    }
    return false;
}

std::vector<bool> SceneRenderer::readStill() const
{
    std::vector<bool> read(m_effectLayers.size());
    // Its readers come after it, and are known first.
    for (std::size_t l = m_effectLayers.size(); l-- > 0;) {
        read[l] = std::ranges::any_of(m_effectLayers[l].readers, [&](const EffectLayer::Reader& reader) { return !hiddenForGood(m_draws[reader.draw], read); });
    }
    return read;
}

bool SceneRenderer::followsPointer() const
{
    if (m_scripts && m_scripts->followsPointer()) return true;
    const Moment at = now();
    const bool parallax = m_parallax && valueAt(m_parallax->on, at);
    if (parallax && valueAt(m_parallax->amount, at) != 0) return true;
    if (!m_readsPointer && !parallax) return false;
    const std::vector<bool> read = readStill();
    return std::ranges::any_of(m_draws, [&](const Draw& draw) {
        const Compiled& compiled = *draw.compiled;
        const bool reads = compiled.followsPointer() || (draw.particles && m_particleLayers[*draw.particles].followsPointer);
        return (reads || (parallax && compiled.readsParallax)) && !hiddenForGood(draw, read);
    });
}

bool SceneRenderer::parallaxShown() const
{
    const Moment at = now();
    if (!m_parallax || !valueAt(m_parallax->on, at)) return false;
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    if (valueAt(m_parallax->amount, at) != 0) {
        for (const Node& node : m_nodes) {
            if (node.parent || !node.carries) continue;
            const Vec2 depth = valueAt(node.depth, at);
            if (depth[0] != 0 || depth[1] != 0) return true;
        }
    }
    return std::ranges::any_of(m_draws, [this](const Draw& draw) { return draw.compiled->readsParallax && drawn(draw); });
}

bool SceneRenderer::pointerShown(PointerUse use) const
{
    if (!m_readsPointer) return false;
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    return std::ranges::any_of(m_draws, [&](const Draw& draw) {
        const Compiled& by = *draw.compiled;
        const bool reads = use == PointerUse::Place ? by.readsPointer || by.readsPointerLast : use == PointerUse::Last ? by.readsPointerLast : by.readsPointerState;
        return reads && drawn(draw);
    });
}

std::optional<double> SceneRenderer::pointerCatchUp() const
{
    // Still to within this of where it eases to, each way: a ten-thousandth of half the screen.
    constexpr double kStill = 1e-4;
    if (m_pointerBefore != m_pointerDrawn && pointerShown(PointerUse::Last)) return m_seconds;
    if (buttonOwed() && pointerShown(PointerUse::Button)) return m_seconds;
    if (!m_parallax || !parallaxShown()) return std::nullopt;
    const std::array<double, 2> at = parallaxAt(m_seconds);
    const bool easing = std::abs(at[0] - m_parallax->aim[0]) > kStill || std::abs(at[1] - m_parallax->aim[1]) > kStill;
    return easing ? std::optional(m_seconds) : std::nullopt;
}

void SceneRenderer::point(std::span<const Pointer> trail, std::uint32_t width, std::uint32_t height, double seconds)
{
    const bool stood = std::exchange(m_pointerStood, false);
    if (trail.empty()) {
        if (stood) tellScriptsAnew(seconds);
        return;
    }
    const Vec2 was = m_pointer;
    const Button buttonWas = buttonNow();
    bool over = !stood && m_pointerTold.has_value();
    // Nothing while it is away, when its button is not known.
    Pointer before = m_pointerTold;
    for (const Pointer& state : trail) {
        if (state) {
            m_pointer = {std::clamp(state->x, 0.0, 1.0), std::clamp(state->y, 0.0, 1.0)};
            // It did not cross the screen to where it comes in.
            if (!over) enterAt(m_pointer);
        }
        // After standing it may be of any time since.
        if (!stood && before && !before->leftDown && state && state->leftDown) m_pressDue = true;
        before = state;
        over = state.has_value();
    }
    // It does not wait for what reads it to be shown.
    if (m_pressDue && !pointerShown(PointerUse::Button)) m_pressDue = false;
    const Pointer& last = trail.back();
    const bool moved = m_pointer != was;
    const bool wasOver = m_pointerTold.has_value();
    m_pointerTold = last;
    bool shows = (moved && pointerShown(PointerUse::Place)) || (buttonNow() != buttonWas && pointerShown(PointerUse::Button));
    // A pointer that is away is nowhere for particles, not where it was last.
    if (last.has_value() != wasOver || (last && moved)) shows = shows || particlesFollowPointer();

    if (m_parallax) {
        const Moment at = now();
        const double influence = valueAt(m_parallax->influence, at);
        // From the middle of the screen, y up; the middle while away.
        const std::array<double, 2> aim = last ? std::array{(2 * last->x - 1) * influence, (1 - 2 * last->y) * influence} : std::array{0.0, 0.0};
        if (aim != m_parallax->aim) {
            const double since = std::max(seconds, m_parallax->since);
            m_parallax->from = parallaxAt(since);
            m_parallax->since = since;
            m_parallax->aim = aim;
            m_posed = false;
            shows = shows || parallaxShown();
        }
    }
    if (shows) ++m_pointerRevision;

    if (width == 0 || height == 0) return;
    m_pointerScreen = {width, height};
    // Told whether they follow it or not, as they may yet.
    if (m_scripts == nullptr) return;
    for (const Pointer& state : trail) tellScripts(state, seconds);
}

void SceneRenderer::enterAt(const Vec2& at)
{
    // What the last frame shows of its way is to go, which pointerCatchUp() no longer tells.
    if (m_pointerBefore != m_pointerDrawn && pointerShown(PointerUse::Last)) ++m_pointerRevision;
    m_pointerBefore = m_pointerDrawn = at;
    if (m_lastFrame) m_lastFrame->step.pointer = at;
}

void SceneRenderer::pointerStood()
{
    m_pointerStood = true;
    m_pressDue = false;
}

PointerKept SceneRenderer::pointerKept(double seconds) const
{
    PointerKept kept{.at = m_pointer, .told = m_pointerTold, .pressDue = m_pressDue, .stood = m_pointerStood, .revision = m_pointerRevision, .camera = {}};
    if (m_parallax) kept.camera = PointerKept::Camera{parallaxAt(seconds), m_parallax->aim};
    return kept;
}

void SceneRenderer::goOnFrom(const PointerKept& before, double seconds)
{
    m_pointer = m_pointerDrawn = m_pointerBefore = before.at;
    m_pointerTold = before.told;
    m_pointerStood = before.stood;
    m_pointerRevision = before.revision;
    m_pressDue = before.pressDue && pointerShown(PointerUse::Button);
    if (m_parallax && before.camera) {
        m_parallax->from = before.camera->at;
        m_parallax->aim = before.camera->aim;
        m_parallax->since = seconds;
    }
    m_posed = false;
}

SceneRenderer::Button SceneRenderer::buttonNow() const
{
    // Not in the first frame, whose step has no length to show a press in: it stays due for the next.
    return {.held = m_pressDue || (m_pointerTold && m_pointerTold->leftDown), .pressed = m_pressDue && m_lastFrame};
}

bool SceneRenderer::buttonOwed() const
{
    if (!m_lastFrame) return false;
    const Button next = buttonNow();
    const auto differs = [&](const Button& shown) { return next.pressed || shown.pressed || shown.held != next.held; };
    return differs(m_lastFrame->button) || differs(m_lastFrame->step.button);
}

Vec2 SceneRenderer::pointerOnScreen(const PointerOver& state) const
{
    return {std::clamp(state.x, 0.0, 1.0) * m_pointerScreen[0], std::clamp(state.y, 0.0, 1.0) * m_pointerScreen[1]};
}

Vec2 SceneRenderer::pointerInScene(const PointerOver& state) const
{
    const Laid laid = laidOut(m_placement, m_canvasWidth, m_canvasHeight, m_pointerScreen[0], m_pointerScreen[1]);
    const Vec2 on = pointerOnScreen(state);
    // y up from the canvas's bottom.
    return {(on[0] - laid.left) / laid.scaleX, m_canvasHeight - (on[1] - laid.top) / laid.scaleY};
}

ScreenSides SceneRenderer::pointerSides() const { return sidesOf(m_pointerScreen[0], m_pointerScreen[1]).value_or(ScreenSides{}); }

void SceneRenderer::tellScripts(const Pointer& state, double seconds)
{
    if (!state) {
        m_scripts->point(std::nullopt);
        return;
    }
    const std::array<double, 2> shift = parallaxShift(seconds);
    m_scripts->point(ScriptPointerOver{pointerOnScreen(*state), pointerInScene(*state), state->leftDown, {shift[0], shift[1]},
                                       pointerSides()});
}

void SceneRenderer::tellScriptsAnew(double seconds)
{
    if (!m_pointerTold || !m_scripts || !m_scripts->followsPointer() || m_pointerScreen[0] == 0 || m_pointerScreen[1] == 0) return;
    const ScriptPointer& heard = m_scripts->pointed();
    const bool stands = heard ? heard->screen == pointerOnScreen(*m_pointerTold) && heard->world == pointerInScene(*m_pointerTold) &&
                                    heard->sides == pointerSides()
                              : m_pointerStood;
    if (!stands) tellScripts(m_pointerTold, seconds);
}

bool SceneRenderer::particlesFollowPointer() const
{
    if (std::ranges::none_of(m_particleLayers, &ParticleLayer::followsPointer)) return false;
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    return std::ranges::any_of(m_particleLayers, [this](const ParticleLayer& layer) { return layer.followsPointer && m_nodes[layer.node].shown; });
}

// A node's part of showNodes(): `above`, what it is in is shown, `z` from the scene's plane.
static void showNode(const auto& node, bool above, double z, const Moment& at)
{
    node.above = above;
    node.visibleHere = valueAt(node.visible.on, at) && above;
    node.z = valueAt(node.origin, at)[2] + z;
    node.carries = node.shown = node.visibleHere && std::abs(node.z) <= kFarthest;
}

// Every node's `shown`, and every effect's and layer with effects' own, at the time and settings held:
// the one place those rules are, each node coming after its parent.
void SceneRenderer::showNodes() const
{
    const Moment at = now();
    for (const Node& node : m_nodes) {
        const Node* parent = node.parent ? &m_nodes[*node.parent] : nullptr;
        showNode(node, parent == nullptr || parent->visibleHere, parent != nullptr ? parent->z : 0, at);
    }
    for (const TextLayer& text : m_texts) text.seen = m_nodes[text.node].shown;
    // Each after those that read it.
    for (const EffectLayer& layer : m_effectLayers | std::views::reverse) {
        layer.active = layer.mixes;
        for (const EffectLayer::Applied& effect : layer.effects) {
            effect.shown = valueAt(effect.visible.on, at);
            layer.active = layer.active || effect.shown;
        }
        layer.settled = false;
        if (layer.settle) {
            const Draw& look = m_draws[*layer.settle];
            const Vec3 color = valueAt(look.color, at);
            const double brightness = valueAt(look.brightness, at), alpha = valueAt(look.alpha, at);
            // A read group's always, so that no change of its look changes which of `pictures` it ends on.
            layer.settled = (layer.group && (layer.group->clear || layer.read)) || !plainLook(color, brightness, alpha);
            // Its opacity alone shows by the layers in it.
            layer.active = layer.active || (layer.compose && !plainLook(color, brightness, layer.group ? alpha : 1));
        }
        if (layer.text && m_texts[*layer.text].layout.empty() && !m_texts[*layer.text].boxShown(at)) layer.active = false;
        const bool read = std::ranges::any_of(layer.readers, [this](const EffectLayer::Reader& reader) { return visible(m_draws[reader.draw]); });
        // While nothing is done to them together, the layers in it need no canvas, but for one to end at its rectangle.
        if (layer.group && layer.compose) layer.active = layer.active || read || !cutsStraight(layer, at);
        layer.made = (layer.compose && m_nodes[layer.node].shown && layer.active) || read;
        // Before those in it, which are run before it.
        if (layer.group) showGroup(std::size_t(&layer - m_effectLayers.data()), at);
        if (!layer.made) continue;
        // A hidden one's place counts where its shaders are told of it.
        const auto draws = std::span(m_draws).subspan(layer.pictureBegin, layer.effectsEnd - layer.pictureBegin);
        const Node& node = m_nodes[layer.node];
        node.carries = node.carries || std::ranges::any_of(draws, [this](const Draw& draw) { return draw.usesPlace() && visible(draw); });
        if (layer.text) m_texts[*layer.text].seen = true;
    }
    for (std::size_t i = m_nodes.size(); i-- > 0;) {
        if (m_nodes[i].carries && m_nodes[i].parent) m_nodes[*m_nodes[i].parent].carries = true;
    }
    for (const Node& node : m_nodes) {
        if (!node.puppet) continue;
        const PuppetLayer& puppet = m_puppets[*node.puppet];
        puppet.seen = puppet.drawn && node.shown;
    }
    for (const Node& node : m_nodes) {
        if (node.pin && node.carries) m_puppets[*m_nodes[*node.parent].puppet].seen = true;
    }
    for (const Lender& lender : m_lenders) lender.seen = false;
    for (const ParticleLayer& layer : m_particleLayers) {
        if (const auto& lent = layer.lent[std::size_t(ParticleLoan::Picture)]; lent && m_nodes[layer.node].shown) m_lenders[*lent].seen = true;
    }
    if (m_glow) m_glow->shown = glowDrawn() && valueAt(m_glow->on, at);
}

// They show while it is shown or, however hidden or far off it is itself, made for one that reads it.
void SceneRenderer::showGroup(std::size_t layer, const Moment& at) const
{
    const EffectLayer& in = m_effectLayers[layer];
    for (const Node& node : m_nodes) {
        if (node.group != layer) continue;
        const Node& parent = m_nodes[*node.parent];
        const bool inIt = *node.parent == in.node;
        showNode(node, inIt ? in.made || parent.shown : parent.visibleHere, inIt ? 0 : parent.z, at);
    }
    for (const TextLayer& text : m_texts) {
        if (m_nodes[text.node].group == layer) text.seen = m_nodes[text.node].shown;
    }
}

SceneRenderer::Landing SceneRenderer::landing(std::optional<std::size_t> surface) const
{
    Landing out{surface, 0};
    for (; out.surface && !m_effectLayers[*out.surface].made; ++out.past) out.surface = m_effectLayers[*out.surface].surface;
    return out;
}

bool SceneRenderer::cutsStraight(const EffectLayer& layer, const Moment& at) const
{
    const std::optional<std::size_t> on = landing(layer.surface).surface;
    for (std::optional<std::size_t> up = layer.node; up && (!on || *up != m_effectLayers[*on].node); up = m_nodes[*up].parent) {
        if (m_nodes[*up].pin || valueAt(m_nodes[*up].angles, at) != Vec3{}) return false;
    }
    return true;
}

// Whether a record() with the nodes and effects as showNodes() left them draws it, or would with the album pictures it is for.
bool SceneRenderer::visible(const Draw& draw) const
{
    if (draw.part == Draw::Part::Glow) return m_glow->shown;
    const bool picture = draw.part == Draw::Part::Picture || draw.part == Draw::Part::Effect;
    if (picture ? !m_effectLayers[*draw.layer].made : !m_nodes[draw.node].shown) return false;
    if (draw.text && (draw.part == Draw::Part::Plain || draw.part == Draw::Part::Picture)) {
        const TextLayer& text = m_texts[*draw.text];
        const bool box = text.boxShown(now());
        if (text.layout.empty() && !(draw.behind && box)) return false;
        if (draw.behind && !box) return false;
    }
    if (!draw.layer) return true;
    const EffectLayer& layer = m_effectLayers[*draw.layer];
    switch (draw.part) {
    case Draw::Part::Plain:
        return !layer.active;
    case Draw::Part::Picture:
        return true;
    case Draw::Part::Compose:
        return layer.active;
    case Draw::Part::Effect:
        return layer.effects[draw.effect].shown;
    case Draw::Part::Glow:
        break;
    }
    return false;
}

bool SceneRenderer::drawn(const Draw& draw) const
{
    return visible(draw) && (heldAlbums() & draw.ofAlbums) == draw.albums;
}

bool SceneRenderer::recorded(const Draw& draw) const
{
    return drawn(draw) && (!draw.particles || m_particleLayers[*draw.particles].quads(draw.rope).drawn > 0);
}

bool SceneRenderer::albumSeen() const
{
    return std::ranges::any_of(m_draws, [this](const Draw& draw) { return draw.ofAlbums != 0 && visible(draw); });
}

// Calls `field` for every value the text's own picture is made from now.
template <class OnField> static void eachTextField(const auto& text, const Moment& at, OnField&& field)
{
    field(text.words);
    field(text.fontName);
    field(text.horizontal);
    field(text.vertical);
    field(text.pointSize);
    field(text.padding);
    field(text.limitWidth);
    if (valueAt(text.limitWidth, at)) field(text.maxWidth);
    field(text.limitRows);
    if (valueAt(text.limitRows, at)) field(text.maxRows);
    field(text.ellipsis);
    field(text.spacing);
    field(text.outline);
    if (valueAt(text.outline, at)) {
        field(text.outlineWidth);
        field(text.outlineColor);
    }
    field(text.blur);
    if (valueAt(text.blur, at)) field(text.blurRadius);
    field(text.shadow);
    if (valueAt(text.shadow, at)) {
        field(text.shadowRadius);
        field(text.shadowColor);
        field(text.shadowOffset);
        field(text.shadowOpacity);
    }
    field(text.filled);
    if (!valueAt(text.filled, at)) return;
    field(text.backgroundColor);
    field(text.backgroundBrightness);
}

// The same of a text particles are given off by, whose picture may have its layer's colours in it.
template <class OnField> static void eachLentField(const auto& lender, const Moment& at, OnField&& field)
{
    eachTextField(*lender.text, at, field);
    if (!lender.made || !lender.made->painted) return;
    field(lender.color);
    field(lender.brightness);
}

void SceneRenderer::dropUnseenPushes()
{
    const auto pushed = [](const PuppetLayer& puppet) { return puppet.scripted != nullptr && !puppet.scripted->pushes.empty(); };
    if (std::ranges::none_of(m_puppets, pushed)) return;
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    for (const PuppetLayer& puppet : m_puppets) {
        if (pushed(puppet) && !puppet.seen) puppet.scripted->pushes.clear();
    }
}

// Calls `field` for every value the picture is made from as the scene stands, `sheet` for every
// draw of a sprite sheet shown, `time` for every draw shown whose shader moves with g_Time and every puppet seen whose bones still swing, `carried` for every layer
// shown with an effect shown that carries its picture over, and `puppet` for every animation layer shown of a puppet
// seen. A hidden layer's own values are left out; what could show it is not.
template <class OnField, class OnSheet, class OnTime, class OnCarried, class OnPuppet>
void SceneRenderer::eachSource(OnField&& field, OnSheet&& sheet, OnTime&& time, OnCarried&& carried, OnPuppet&& puppet) const
{
    const Moment at = now();
    // pose() left them so, unless something moved since.
    if (!m_posed || m_posedRevision != allScriptsRevision()) showNodes();
    if (m_clearColor) field(*m_clearColor);
    if (glowDrawn()) {
        field(m_glow->on);
        if (m_postProcessing == PostProcessing::Ultra) {
            field(m_glow->hdr);
            if (m_glow->hdrThreshold) field(*m_glow->hdrThreshold);
            field(m_glow->hdrFeather);
        }
    }
    for (const TextLayer& text : m_texts) {
        if (text.seen) eachTextField(text, at, field);
    }
    for (const Node& node : m_nodes) {
        if (!node.above && !node.carries) continue;
        field(node.visible.on);
        // Which may bring it near enough.
        if (node.visibleHere || node.carries) field(node.origin);
        if (!node.carries) continue;
        field(node.scale);
        field(node.angles);
        if (node.anchor) field(*node.anchor);
    }
    for (const EffectLayer& layer : m_effectLayers) {
        if (!m_nodes[layer.node].shown && !layer.made) continue;
        for (const EffectLayer::Applied& effect : layer.effects) field(effect.visible.on);
        if (layer.settle) {
            const Draw& look = m_draws[*layer.settle];
            field(look.alpha);
            field(look.brightness);
            field(look.color);
        }
        if (std::ranges::any_of(layer.effects, [](const EffectLayer::Applied& e) { return e.shown && e.feedback; })) carried();
    }
    for (const Draw& draw : m_draws) {
        if (!drawn(draw)) continue;
        field(draw.alpha);
        field(draw.brightness);
        field(draw.color);
        for (const Resolved<Constant>& constant : draw.constants) field(constant);
        if (draw.particles) {
            const ParticleLayer& layer = m_particleLayers[*draw.particles];
            for (const auto& value : layer.values.given) {
                if (value) field(*value);
            }
            if (layer.goesOn(at)) time();
        }
        if (draw.sheet) sheet(draw);
        if (draw.movesWithTime(at)) time();
    }
    bool hangs = false;
    for (const PuppetLayer& seen : m_puppets) {
        if (!seen.seen) continue;
        for (const PuppetLayer::Played& layer : seen.played) {
            field(layer.visible);
            if (!valueAt(layer.visible, at)) continue;
            field(layer.rate);
            field(layer.blend);
            if (valueAt(layer.blend, at) != 0) puppet(layer);
        }
        if (!seen.swing) continue;
        if (!seen.swing->resting()) time();
        hangs = hangs || seen.swing->hangs();
    }
    if (hangs && m_air) {
        field(m_air->gravityDirection);
        field(m_air->gravityStrength);
        field(m_air->windOn);
        field(m_air->windDirection);
        field(m_air->windStrength);
    }
}

std::optional<double> SceneRenderer::nextMove() const
{
    bool carries = false;
    const std::optional<double> next = nextMove(carries);
    return carries && !resting() ? std::optional(m_seconds) : next;
}

std::optional<double> SceneRenderer::nextMove(bool& carries) const
{
    const Moment at = now();
    std::optional<double> next;
    const auto take = [&](double change) {
        if (!next || change < *next) next = change;
    };
    eachSource(
        [&](const auto& field) {
            if (const auto change = we::nextChange(field, at)) take(change->seconds);
        },
        [&](const Draw& draw) {
            if (const auto frame = draw.sheet->nextFrame(m_seconds, draw.sheetRun)) take(*frame);
        },
        [&] { take(m_seconds); },
        [&] { carries = true; },
        [&](const PuppetLayer::Played& layer) {
            const Playhead head = layer.head(at);
            if (head.moving) take(head.next);
        });
    for (const VideoLayer& video : m_videos) {
        const Playhead head = videoHead(video);
        if (!head.moving || video.noRoom || !videoSeen(video)) continue;
        if (const auto on = video.player->nextIn(head.frame, videoRate(video, head))) take(m_seconds + *on);
    }
    return next;
}

std::optional<double> SceneRenderer::orSooner(std::optional<double> next) const
{
    const auto take = [&](double retry) {
        if (!next || retry < *next) next = retry;
    };
    // One marked to be tried whenever a frame comes is not tried before a second from now either.
    const auto takeAgain = [&](double shortAt) { take((shortAt == kUntried ? m_seconds : shortAt) + 1); };
    if (m_textShortAt && *m_textShortAt != kUntried) take(*m_textShortAt + 1);
    if (m_albumsShort && albumSeen()) takeAgain(m_albumsShort->at);
    for (const auto& framing : m_framings) {
        if (framing->particlesShortAt && m_particleQuads > framing->particleRoom) takeAgain(*framing->particlesShortAt);
    }
    if (!m_lenders.empty()) {
        eachPictureSeen([&, at = this->now()](const Lender& lender) {
            if (const auto due = lookDue(lender, at)) take(*due);
        });
    }
    // One that stands may still owe the picture of the place it was sent to.
    for (const VideoLayer& video : m_videos) {
        const Playhead head = videoHead(video);
        if (head.moving || video.noRoom || !videoSeen(video)) continue;
        if (const auto owed = video.player->nextIn(head.frame, 0)) take(m_seconds + *owed);
    }
    if (m_sound.moves() && soundSeen()) take(m_seconds);
    if (const auto catchUp = pointerCatchUp()) take(*catchUp);
    // Once past, the frame it was wanted for has come, however long toTell() is put off.
    if (m_tellAgain && !tellsAnew()) take(*m_tellAgain);
    return next;
}

SceneRenderer::Motion SceneRenderer::motion() const
{
    const Moment at = now();
    Motion motion;
    eachSource(
        [&](const auto& field) {
            const auto change = we::nextChange(field, at);
            if (!change) return;
            ++motion.keyframed;
            motion.keyframeFps = std::max(motion.keyframeFps, change->fps);
        },
        [&](const Draw& draw) {
            if (!draw.sheet->showing(m_seconds, draw.sheetRun).left) return;
            const double rate = draw.sheetRun != nullptr ? std::abs(draw.sheetRun->playback.rate) : 1;
            ++motion.spriteSheets;
            motion.spriteFps = std::max(motion.spriteFps, double(draw.sheet->frameEnds.size()) / draw.sheet->frameEnds.back() * rate);
        },
        [&] { ++motion.timeShaders; },
        [&] { ++motion.timeShaders; },
        [&](const PuppetLayer::Played& layer) {
            if (layer.head(at).moving) ++motion.puppetLayers;
        });
    motion.videos = std::size_t(std::ranges::count_if(m_videos, [this](const VideoLayer& video) {
        return !video.player->failed() && videoHead(video).moving && videoSeen(video);
    }));
    return motion;
}

SceneRenderer::ScriptRevision SceneRenderer::scriptRevision() const
{
    const MediaState* media = m_showsAlbums ? shownMedia() : nullptr;
    const ScriptRevision now{allScriptsRevision(), media != nullptr ? media->pictureSerial : 0, m_soundSerial};
    if (std::exchange(m_shownRevisionAt, now) != now) {
        // Where a change hid or showed something, that change is the latest of all, and is among these.
        std::uint64_t& moved = m_shownRevision.fields;
        moved = 0;
        eachSource([&](const auto& field) { moved = std::max(moved, field.moved()); },
                   [&](const Draw& draw) { moved = std::max(moved, draw.sheetRun != nullptr ? draw.sheetRun->moved : 0); }, [] {}, [] {},
                   [&](const PuppetLayer::Played& layer) { moved = std::max(moved, layer.run != nullptr ? layer.run->moved : 0); });
        for (const VideoLayer& video : m_videos) moved = std::max(moved, video.run != nullptr && videoSeen(video) ? video.run->moved : 0);
        for (const PuppetLayer& puppet : m_puppets) moved = std::max(moved, puppet.scripted != nullptr && puppet.seen ? puppet.scripted->moved : 0);
        // Hidden ones too: what a script has them do begins as it says so, not as they are next seen.
        for (const ParticleLayer& layer : m_particleLayers) moved = std::max(moved, layer.values.run != nullptr ? layer.values.run->moved : 0);
        // What particles are given off by is mostly hidden itself.
        eachPictureSeen([&, at = this->now()](const Lender& lender) {
            if (lender.sheetRun != nullptr) moved = std::max(moved, lender.sheetRun->moved);
            if (lender.text && !lender.stands()) eachLentField(lender, at, [&](const auto& field) { moved = std::max(moved, field.moved()); });
        });
        if (albumSeen()) m_shownRevision.album = now.album;
        if (soundSeen()) m_shownRevision.sound = now.sound;
    }
    const bool waited = std::ranges::any_of(m_videos, [this](const VideoLayer& video) { return video.player->waited() && videoSeen(video); });
    m_shownRevision.video = 2 * m_videoSerial + (waited ? 1 : 0);
    return m_shownRevision;
}

void SceneRenderer::pose()
{
    if (m_posed && m_posedRevision == allScriptsRevision()) return;
    const Moment at = now();
    showNodes();
    for (PuppetLayer& puppet : m_puppets) posePuppet(puppet, at);
    // A layer without a parent is shifted by the camera parallax times its depth.
    const std::array<double, 2> parallax = parallaxShift(m_seconds);
    PuppetSwing::Air air;
    if (m_air) {
        air = PuppetSwing::airOf(valueAt(m_air->gravityDirection, at), valueAt(m_air->gravityStrength, at), valueAt(m_air->windOn, at),
                                 valueAt(m_air->windDirection, at), valueAt(m_air->windStrength, at));
    }
    for (Node& node : m_nodes) {
        Vec3 origin = valueAt(node.origin, at);
        node.shift = node.parent ? m_nodes[*node.parent].shift : Vec2{};
        node.kept = keptOf(node, at);
        Vec2 moved{};
        if (!node.parent && (parallax[0] != 0 || parallax[1] != 0)) {
            const Vec2 depth = valueAt(node.depth, at);
            moved = {parallax[0] * depth[0], parallax[1] * depth[1]};
        }
        // INFERRED: one within another goes by its own side, not by both.
        const Vec2 before = node.parent ? m_nodes[*node.parent].kept : Vec2{};
        for (std::size_t axis = 0; axis < 2; ++axis) moved[axis] += node.kept[axis] - before[axis];
        const bool moves = moved[0] != 0 || moved[1] != 0;
        for (std::size_t axis = 0; moves && axis < 2; ++axis) {
            node.shift[axis] += moved[axis];
            if (!node.parent) origin[axis] += moved[axis];
        }
        const Vec3 scale = valueAt(node.scale, at);
        const Vec3 angles = valueAt(node.angles, at);
        node.world = translation(origin[0], origin[1], origin[2]) * rotation(2, angles[2]) * rotation(1, angles[1]) *
                     rotation(0, angles[0]) * scaling(scale[0], scale[1], scale[2]);
        if (node.pin) {
            const PuppetLayer& on = m_puppets[*m_nodes[*node.parent].puppet];
            const Mat4 point = on.pinned(*node.pin);
            if (node.told) m_scripts->pins(*node.told, point);
            node.world = affine(point) * node.world;
        }
        if (node.parent) node.world = m_nodes[*node.parent].world * node.world;
        if (node.parent && moves) node.world = translation(moved[0], moved[1], 0) * node.world;
        // Before those pinned to it, which come after it.
        if (node.puppet && (m_puppets[*node.puppet].swing || m_puppets[*node.puppet].scripted != nullptr)) swingPuppet(m_puppets[*node.puppet], node, air);
    }
    for (Draw& draw : m_draws) draw.frame = draw.sheet ? draw.sheet->showing(m_seconds, draw.sheetRun).frame : 0;
    if (!m_lenders.empty()) look(at);
    stepParticles(at);
    m_posed = true;
    m_posedRevision = allScriptsRevision();
}

// An animation's keys place each bone in its parent's space outright: in pictures that hold a figure's parts apart, its first
// frame is what puts them together. So the first layer shown that moves a bone places it, additive or not, and an additive one after it
// adds only its movement since its first frame. The bones start from their posed place, not their bind: where a file gives
// one it is that first frame, so a figure whose leading layer blends out stays put together. INFERRED: Wallpaper Engine
// documents neither. A blend past 1, which authors key on purpose, goes past the pose; one below 0 is as 0. A puppet not
// seen that carries no particles only keeps its layers' playback up to date.
void SceneRenderer::posePuppet(PuppetLayer& puppet, const Moment& at)
{
    const Puppet& mesh = *puppet.puppet;
    const std::size_t bones = mesh.bones.size();
    const bool posed = puppet.seen || puppet.carriesParticles;
    if (posed) std::ranges::copy(puppet.rest, puppet.pose.begin());
    std::bitset<kMaxPuppetBones> placed;
    bool played = false;
    for (PuppetLayer::Played& layer : puppet.played) {
        const PuppetLayer::Played::Course course = layer.take(at);
        if (!posed || !valueAt(layer.visible, at)) continue;
        played = true;
        const double blend = std::max(valueAt(layer.blend, at), 0.0);
        const PuppetAnimation& animation = *layer.animation;
        const double frame = std::clamp(playhead(layer.track, course.playback, course.seconds, kPuppetTiming).frame, 0.0, double(animation.frames));
        const std::size_t before = std::size_t(frame);
        const std::size_t after = std::min<std::size_t>(before + 1, animation.frames);
        const double between = frame - double(before);
        for (const std::size_t bone : animation.moves) {
            const bool adds = layer.additive && placed[bone];
            placed[bone] = true;
            const BonePose& first = animation.keys[bone];
            const BonePose& a = animation.keys[before * bones + bone];
            const BonePose& b = animation.keys[after * bones + bone];
            BonePose& pose = puppet.pose[bone];
            for (std::size_t i = 0; i < 3; ++i) {
                const double position = std::lerp(a.position[i], b.position[i], between);
                const double angle = std::lerp(a.angles[i], b.angles[i], between);
                const double scale = std::lerp(a.scale[i], b.scale[i], between);
                if (adds) {
                    pose.position[i] += (position - first.position[i]) * blend;
                    pose.angles[i] += (angle - first.angles[i]) * blend;
                    if (first.scale[i] != 0) pose.scale[i] *= 1 + (scale / first.scale[i] - 1) * blend;
                } else {
                    pose.position[i] = std::lerp(pose.position[i], position, blend);
                    pose.angles[i] = std::lerp(pose.angles[i], angle, blend);
                    pose.scale[i] = std::lerp(pose.scale[i], scale, blend);
                }
            }
        }
    }
    if (!posed) return;
    if (puppet.swing || puppet.scripted != nullptr) {
        puppet.animated = played;
        std::ranges::transform(puppet.pose, puppet.local.begin(), poseMatrix);
    } else {
        placeBones(puppet, {});
    }
}

void SceneRenderer::swingPuppet(PuppetLayer& puppet, const Node& node, const PuppetSwing::Air& air)
{
    PuppetSwing* const swing = puppet.swing.get();
    ScriptBones* const scripted = puppet.scripted;
    if (!puppet.seen && !puppet.carriesParticles) {
        if (swing != nullptr) swing->unseen();
        if (scripted != nullptr) scripted->done();
        return;
    }
    PuppetSwing::Drive drive{.seconds = m_seconds, .layer = {}, .local = puppet.local, .animated = puppet.animated, .air = air};
    // INFERRED: the camera parallax does not swing them; and screens that share the scene see it shifted otherwise.
    drive.layer = translationMatrix(-node.shift[0], -node.shift[1], 0) * node.world.matrix * translationMatrix(puppet.middle[0], puppet.middle[1], 0);
    // `places` and what unset() makes are for frames where a script sets some.
    const bool sets = scripted != nullptr && !scripted->sets.empty();
    std::vector<PuppetMatrix> places;
    const auto unset = [&puppet](const PuppetSwing* by) {
        std::vector<PuppetMatrix> out = puppet.local;
        for (std::size_t bone = 0; by != nullptr && bone < out.size(); ++bone) {
            if (by->swings(bone)) out[bone] = by->swung()[bone];
        }
        return out;
    };
    // What does not swing moves what hangs from it, set by a script or not; one set in the scene lies there by where `by` has those above it.
    const auto drivenBy = [&](const PuppetSwing& by) {
        const std::vector<PuppetMatrix> set = asScripted(puppet, drive.layer, unset(&by));
        places = puppet.local;
        for (const ScriptBones::Set& each : scripted->sets) {
            if (!swing->swings(each.bone)) places[each.bone] = set[each.bone];
        }
        drive.local = places;
    };
    if (sets && swing != nullptr) {
        // In its first frame it has no places yet: they are as it hangs with nothing set, as what is set moves only what is below it.
        std::optional<PuppetSwing> first;
        if (!swing->begun()) first.emplace(*swing).advance(drive);
        drivenBy(first ? *first : *swing);
    }
    const bool goesOn = swing == nullptr || swing->advance(drive);
    if (scripted != nullptr && swing != nullptr && !scripted->resets.empty()) {
        swing->reset(scripted->resets, drive);
        // Where that laid what is above a bone set in the scene is known only now.
        if (sets) {
            drivenBy(*swing);
            swing->reset(scripted->resets, drive);
        }
    }
    std::span<const PuppetMatrix> shown = swing != nullptr ? swing->swung() : puppet.local;
    if (scripted != nullptr) {
        // Told without what they set.
        if (sets) shown = places = unset(swing);
        // At one moment again, as for another screen, what swings is already where they set it.
        if (goesOn) m_scripts->stands(puppet.object, shown);
        if (sets) shown = places = asScripted(puppet, drive.layer, std::move(places));
    }
    if (scripted != nullptr && swing != nullptr) {
        for (const auto& [bone, push] : scripted->pushes) swing->push(bone, push.way, push.turn, shown);
        for (const ScriptBones::Set& set : scripted->sets) {
            if (swing->swings(set.bone)) swing->hold(set.bone, shown);
        }
    }
    if (scripted != nullptr) scripted->done();
    placeBones(puppet, shown);
}

std::vector<PuppetMatrix> SceneRenderer::asScripted(const PuppetLayer& puppet, const PuppetMatrix& space, std::vector<PuppetMatrix> places) const
{
    std::vector<PuppetMatrix> scene(places.size());
    auto set = puppet.scripted->sets.begin();
    for (std::size_t bone = 0; bone < places.size(); ++bone) {
        const auto parent = puppet.puppet->bones[bone].parent;
        const PuppetMatrix& above = parent ? scene[*parent] : space;
        if (set != puppet.scripted->sets.end() && set->bone == bone) {
            const auto back = set->inScene ? affineInverse(above) : std::nullopt;
            if (!set->inScene) places[bone] = set->place;
            else if (back) places[bone] = product(*back, set->place);
            ++set;
        }
        scene[bone] = product(above, places[bone]);
    }
    return places;
}

// Each bone's world and skin from its place in its parent's space: `given`, or where that is empty its pose's.
void SceneRenderer::placeBones(PuppetLayer& puppet, std::span<const PuppetMatrix> given)
{
    const Puppet& mesh = *puppet.puppet;
    const Mat4 middle = translationMatrix(puppet.middle[0], puppet.middle[1], 0);
    for (std::size_t bone = 0; bone < mesh.bones.size(); ++bone) {
        const auto parent = mesh.bones[bone].parent;
        const Mat4 local = given.empty() ? poseMatrix(puppet.pose[bone]) : given[bone];
        puppet.world[bone] = parent ? puppet.world[*parent] * local : local;
        puppet.skin[bone] = middle * puppet.world[bone] * mesh.bones[bone].unbound;
    }
    if (puppet.poses) puppet.poses->put(m_seconds, puppet.skin);
}

void SceneRenderer::look(const Moment& at)
{
    const double second = std::floor(m_seconds);
    // One in a frame, or many would hold it up together: lookDue() has the others ask for the next.
    bool drew = false;
    for (Lender& lender : m_lenders) {
        if (lender.text) {
            if (lender.stands() || drew || lender.looked == second) continue;
            lender.looked = second;
            drew = lookAtText(lender, at);
        } else if (!lender.frameEnds.empty()) {
            const std::size_t frame = sheetShowing(lender.frameEnds, second, lender.sheetRun).frame;
            lender.shown = cellsOfFrame(frame, lender.frameEnds.size(), lender.pictures.size());
        }
    }
}

SceneRenderer::LentText SceneRenderer::wantedOf(const Lender& lender, const Moment& at) const
{
    const TextLayer& text = *lender.text;
    LentText out{text.fontNameAt(at), wordsOf(text), text.styleAt(at), text.lookAt(at), std::nullopt};
    const bool box = text.boxShown(at);
    if (box || out.look.outline > 0 || out.look.shadow) {
        out.painted = {text.colorsOf(out.look, valueAt(lender.color, at) * valueAt(lender.brightness, at), at), std::nullopt};
        if (box) out.painted->box = text.boxColor(at);
    }
    return out;
}

bool SceneRenderer::lookAtText(Lender& lender, const Moment& at)
{
    // Finer than a cell of it needs to be, and still quickly drawn.
    constexpr std::uint32_t kMostSide = 1024;
    TextLayer& text = *lender.text;
    try {
        // Of a box as it is laid already, which is right where nothing else differs.
        LentText wanted = wantedOf(lender, at);
        if (lender.made && *lender.made == wanted) return false;
        if (const std::size_t font = fontOf(text); font != text.font || wanted.words != text.laidWords || wanted.style != text.laidStyle) {
            TextLayout laid = m_fonts->lay(font, wanted.style, wanted.words);
            std::string words(wanted.words);
            // Nothing here throws, so that they always go together.
            lender.drawn.reset();
            text.layout = std::move(laid);
            text.laidWords = std::move(words);
            text.laidStyle = wanted.style;
            text.font = font;
        }
        wanted = wantedOf(lender, at);
        const TextLook& look = wanted.look;
        if (!lender.drawn || !look.drawnFrom(lender.drawn->reach)) {
            lender.drawn.reset();
            const std::uint32_t side = std::min(kMostSide, m_maxImageSide);
            // The box, which a styled text's picture leaves out, is looked over with it below.
            const double scale = look.plain() && !look.moves ? 1 : TextFonts::measure(text.layout, 1, side).pixelsPerUnit();
            lender.drawn = m_fonts->draw(text.layout, scale, side, look);
        }
        const TextPicture& drawn = *lender.drawn;
        const TextPictureShape::Painted seen = drawn.painted(text.layout, look);
        const TextBox &rect = seen.rect, &box = text.layout.box;
        const double wide = rect.x1 - rect.x0, high = rect.y1 - rect.y0;
        std::optional<PaintedBox> behind;
        if (wanted.painted && wanted.painted->box && wide > 0 && high > 0) {
            behind = {*wanted.painted->box, {(box.x0 - rect.x0) / wide, (box.x1 - rect.x0) / wide},
                      {(rect.y1 - box.y1) / high, (rect.y1 - box.y0) / high}};
        }
        // White where the layer's colour is not in it.
        const TextPainter painter(drawn, look, wanted.painted ? wanted.painted->words : TextColors{});
        const auto words = [&](std::size_t x, std::size_t y) { return painter.at(std::ptrdiff_t(seen.left) + std::ptrdiff_t(x), std::ptrdiff_t(seen.top) + std::ptrdiff_t(y)); };
        std::vector<ParticlePicture> pictures;
        const auto cells = cellsOf({wide, high}, lender.mostCells);
        const bool thinned = cells != cellsOf({wide, high}, kMostCells);
        pictures.emplace_back(cellColors(std::uint32_t(seen.width), std::uint32_t(seen.height), words, cells, behind), std::array{rect.x0, rect.x1, rect.y0, rect.y1}, nullptr);
        Lender::Made made{std::string(wanted.fontName), std::string(wanted.words), wanted.style, wanted.look, wanted.painted};
        if (!lender.updates || (!wanted.painted && !text.styled)) lender.drawn.reset();
        // Nothing below throws: until then the one before serves, and it is tried again.
        lender.pictures = std::move(pictures);
        lender.made = std::move(made);
        m_thinnedAnew = m_thinnedAnew || thinned != lender.thinned;
        lender.thinned = thinned;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "SceneRenderer: a text that particles are given off by is not drawn, tried again: %s\n", e.what());
    }
    return true;
}

std::optional<double> SceneRenderer::lookDue(const Lender& lender, const Moment& at) const
{
    const double second = std::floor(m_seconds);
    if (!lender.text) {
        // Particles given off have frames of their own; without any, the next frame may be the one that shows something.
        const bool nothing = lender.shown < lender.pictures.size() && lender.pictures[lender.shown].empty();
        const bool waits = nothing && std::ranges::any_of(lender.pictures, [](const ParticlePicture& each) { return !each.empty(); });
        return waits && sheetShowing(lender.frameEnds, second, lender.sheetRun).left ? std::optional(second + 1) : std::nullopt;
    }
    if (lender.stands()) return std::nullopt;
    std::optional<double> due;
    if (!lender.made || !(*lender.made == wantedOf(lender, at))) {
        due = m_seconds;
    } else {
        eachLentField(lender, at, [&](const auto& field) {
            if (const auto change = we::nextChange(field, at); change && !(due && *due <= change->seconds)) due = change->seconds;
        });
    }
    return due && lender.looked == second ? std::max(*due, second + 1) : due;
}

template <class OnLender> void SceneRenderer::eachPictureSeen(OnLender&& with) const
{
    for (const Lender& lender : m_lenders) {
        if (lender.seen) with(lender);
    }
}

void SceneRenderer::lend(ParticleLayer& layer, const PuppetMatrix& toLayer, const Moment& at)
{
    for (std::size_t loan = 0; loan < kParticleLoans; ++loan) {
        if (!layer.lent[loan]) continue;
        const Lender& lender = m_lenders[*layer.lent[loan]];
        const Node& node = m_nodes[lender.node];
        const PuppetPoses* const poses = node.puppet && m_puppets[*node.puppet].poses ? &*m_puppets[*node.puppet].poses : nullptr;
        ParticleLent& lent = layer.space.lent;
        bool there = false;
        switch (ParticleLoan(loan)) {
        case ParticleLoan::Path:
            there = lender.path && !lender.path->empty();
            if (there) lent.path = &*lender.path;
            break;
        case ParticleLoan::Picture:
            there = lender.shown < lender.pictures.size() && !lender.pictures[lender.shown].empty();
            if (!there) break;
            lent.picture = &lender.pictures[lender.shown];
            if (!lender.made || !lender.made->painted) lent.tint = valueAt(lender.color, at) * valueAt(lender.brightness, at);
            if (poses != nullptr && !poses->empty()) lent.bends = poses;
            break;
        case ParticleLoan::Bones:
            there = poses != nullptr && !poses->empty();
            if (there) lent.bones = poses;
            break;
        }
        const Mat4 toOwn = toLayer * node.world.matrix;
        // Past this a place on it is nowhere.
        const bool near = std::ranges::all_of(toOwn, [](double v) { return std::abs(v) < 1e12; });
        if (there && near) layer.points[pointOf(ParticleLoan(loan))] = toOwn;
    }
}

void SceneRenderer::stepParticles(const Moment& at)
{
    m_particleQuads = 0;
    // Of those drawn by the quads they take, of the others by themselves: these take none, and as many again may be run.
    std::vector<double>& drawn = m_particleCounts[0];
    std::vector<double>& unseen = m_particleCounts[1];
    drawn.clear();
    unseen.clear();
    m_copyCounts.clear();
    m_particleRooms.assign(m_particleLayers.size(), {});
    const auto quadsEach = [](const ParticleLayer& layer) { return layer.draws ? double(layer.system->quadsEach()) : 1.0; };
    const auto want = [&](const ParticleLayer& layer, double particles) { (layer.draws ? drawn : unseen).push_back(particles * quadsEach(layer)); };
    for (ParticleOwner& owner : m_particleOwners) {
        if (owner.values) owner.now = owner.values->at(at);
    }
    for (ParticleLayer& layer : m_particleLayers) {
        if (layer.child) continue;
        const ParticleOwner* const owner = layer.owner ? &m_particleOwners[*layer.owner] : nullptr;
        layer.factors = owner != nullptr && owner->values ? owner->now : layer.values.at(at);
        want(layer, layer.running->motion.count(m_seconds, layer.factors));
        if (layer.children.empty()) continue;
        const std::vector<ParticleCopies::Room> wanted = layer.running->copies.wanted(layer.factors);
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            m_particleRooms[layer.children[i]] = wanted[i];
            want(m_particleLayers[layer.children[i]], wanted[i].particles);
            m_copyCounts.push_back(wanted[i].copies);
        }
    }
    const std::array<double, 2> shares{evenShare(drawn, kMaxSceneParticles), evenShare(unseen, kMaxSceneParticles)};
    const auto roomFor = [&](const ParticleLayer& layer) { return std::max(shares[layer.draws ? 0 : 1] / quadsEach(layer), 1.0); };
    const double copies = evenShare(m_copyCounts, kMaxSceneCopies);
    std::vector<ParticleCopies::Room> rooms;
    ParticleLooks looks;
    const auto take = [this](ParticleQuads& quads, std::size_t wanted) {
        quads = {m_particleQuads, std::uint32_t(std::min<std::size_t>(wanted, kMaxSceneParticles - m_particleQuads))};
        m_particleQuads += quads.count;
    };
    ParticleSound sound;
    for (std::size_t band = 0; band < sound.left.size(); ++band) {
        sound.left[band] = SoundLevels::band(m_sound.left, sound.left.size(), band);
        sound.right[band] = SoundLevels::band(m_sound.right, sound.right.size(), band);
    }
    const ParticleScene scene{{double(m_canvasWidth), double(m_canvasHeight)}, m_seconds, shareOfDay()};
    for (ParticleLayer& layer : m_particleLayers) {
        layer.sprites = {};
        for (ParticleRope& rope : layer.ropes) rope.clear();
        const Node& node = m_nodes[layer.node];
        if (layer.child) {
            if (node.shown && layer.draws && layer.ropes.size() < layer.system->sprites.size()) take(layer.sprites, layer.alive());
            continue;
        }
        ParticleMotion& motion = layer.running->motion;
        layer.seen = node.world * layer.place;
        // Particles that stay in the scene as their layer moves move with the camera all the same. Those of a layer that keeps to a side of the
        // screen run as if it did not, being the same ones on screens of other shapes.
        const bool stays = (layer.leaves && (node.shift[0] != 0 || node.shift[1] != 0)) || node.kept[0] != 0 || node.kept[1] != 0;
        const Transform space = stays ? translation(-node.shift[0], -node.shift[1], 0) * layer.seen : layer.seen;
        layer.space = {.toScene = space.matrix, .toLayer = space.inverse, .sound = &sound, .scene = scene};
        const Transform own = layer.seen;
        // A layer squashed flat still shows nothing of them.
        const auto drawIn = [&](ParticleLayer& each, const Transform& seen) {
            each.inScene = each.system->worldSpace && space.inverse;
            each.seen = each.inScene ? translation(node.shift[0], node.shift[1], 0) : seen;
        };
        drawIn(layer, own);
        if (layer.parent) {
            const ParticleLayer& above = m_particleLayers[*layer.parent];
            // Both as they are without the parallax, where particles that stay in the scene are held.
            const Transform still = translation(-node.shift[0], -node.shift[1], 0);
            if (const Transform here = still * own; here.inverse) {
                const Mat4 toOwn = above.system->worldSpace ? *here.inverse : *here.inverse * (still * above.seen).matrix;
                pointsAtParticles(*layer.system, *layer.pointsFrom, std::nullopt, motion, &above.running->motion, toOwn, layer.factors);
            }
        }
        if (layer.running->parent) layer.space.parent = &layer.running->parent->motion;
        if (layer.owner && layer.pointsFrom) m_particleOwners[*layer.owner].now = layer.factors;
        if (!layer.pointed.empty()) {
            layer.points = pointsOf(layer);
            if (own.inverse) lend(layer, *own.inverse, at);
            layer.space.points = &layer.points;
        }
        const double room = roomFor(layer);
        if (layer.children.empty()) {
            motion.advance(m_seconds, layer.factors, layer.space, room, looks.of(layer.draws));
        } else {
            rooms.clear();
            for (const std::size_t child : layer.children) {
                const ParticleCopies::Room& wanted = m_particleRooms[child];
                rooms.push_back({std::min(wanted.particles, roomFor(m_particleLayers[child])), std::min(wanted.copies, copies), wanted.each,
                                 m_particleLayers[child].draws});
            }
            layer.running->copies.advance(motion, layer.draws, m_seconds, layer.factors, layer.space, room, rooms, pointerIn(own.matrix, own.inverse), looks);
            for (std::size_t i = 0; i < layer.children.size(); ++i) {
                ParticleLayer& child = m_particleLayers[layer.children[i]];
                drawIn(child, own * affine(layer.running->copies.linear(i)));
                child.space = layer.space;
                child.space.points = nullptr;
                child.space.sound = nullptr;
            }
        }
        layer.space.sound = nullptr;
        layer.space.parent = nullptr;
        if (node.shown && layer.draws && layer.ropes.size() < layer.system->sprites.size()) take(layer.sprites, motion.alive());
    }
    // Of ropes, undivided, once every sprite has its quad. A system may hold one particle however little its share is, so many of long trails come
    // to more than the scene may draw: no more are laid then.
    double laid = 0;
    for (ParticleLayer& layer : m_particleLayers) {
        if (m_particleQuads + laid >= kMaxSceneParticles) break;
        if (m_nodes[layer.node].shown && !layer.ropes.empty()) laid += layRopes(layer, at);
    }
    // What is left once every rope has its undivided parts is for dividing them: first as much as each system has room for, all its ropes by
    // the same part; and where that is more than the scene has, of each the same part again.
    const auto divided = [](const ParticleLayer& layer) {
        double parts = layer.sprites.count, further = 0;
        for (const ParticleRope& rope : layer.ropes) {
            parts += rope.parts;
            further += rope.further;
        }
        return further > 0 ? std::pair(further, std::min(std::max(kMaxLiveParticles - parts, 0.0) / further, 1.0)) : std::pair(0.0, 0.0);
    };
    double wanted = 0;
    for (const ParticleLayer& layer : m_particleLayers) {
        const auto [further, own] = divided(layer);
        wanted += further * own;
    }
    const double left = wanted > 0 ? std::min(std::max(kMaxSceneParticles - m_particleQuads - laid, 0.0) / wanted, 1.0) : 0;
    for (ParticleLayer& layer : m_particleLayers) {
        const double part = divided(layer).second * left;
        for (ParticleRope& rope : layer.ropes) {
            if (rope.parts == 0) continue;
            std::size_t quads = 0;
            for (ParticleRope::Point& point : rope.points) {
                if (point.pieces > 1) point.pieces = 1 + std::uint32_t((point.pieces - 1) * part);
                quads += point.pieces;
            }
            take(rope.quads, quads);
        }
    }
}

double SceneRenderer::shareOfDay()
{
    std::timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    if (std::exchange(m_zoneAsked, now.tv_sec) != now.tv_sec) {
        // localtime_r() alone stays with the time zone the process first read.
        ::tzset();
        if (std::tm at{}; localtime_r(&now.tv_sec, &at) != nullptr) m_aheadOfUtc = at.tm_gmtoff;
    }
    const double day = (double(now.tv_sec + m_aheadOfUtc) + double(now.tv_nsec) / 1e9) / kDaySeconds;
    return day - std::floor(day);
}

double SceneRenderer::layRopes(ParticleLayer& layer, const Moment& at)
{
    // Seen edge on it shows nothing.
    if (!layer.seen.inverse) return 0;
    double laid = 0;
    const double brightness = layer.values.one(ParticleOverride::Brightness, at);
    const double finest = m_canvasHeight * kRopeFinest;
    for (ParticleRope& rope : layer.ropes) {
        const ParticleSprite::Rope& how = *rope.sprite.rope;
        // Ends the ribbon that began at `begin`; one point alone is none.
        const auto end = [&](std::size_t begin) {
            if (rope.points.size() - begin < 2) return rope.points.resize(begin);
            for (std::size_t i = begin; i + 1 < rope.points.size(); ++i) {
                const ParticleVec way = applied(layer.seen.matrix, rope.points[i + 1].position - rope.points[i].position, 0);
                const double pieces = std::clamp(std::ceil(length(way) / finest), 1.0, double(how.subdivision + 1));
                rope.points[i].pieces = std::uint32_t(pieces);
                rope.further += pieces - 1;
            }
            rope.parts += double(rope.points.size() - begin - 1);
        };
        const auto add = [&](std::size_t begin, const ParticleLook& look, const ParticleVec& position, double along) {
            if (rope.points.size() > begin && length(position - rope.points.back().position) < kRopeApart) return;
            rope.points.push_back({position, look.width, {look.color[0], look.color[1], look.color[2], look.color[3]}, along, 0});
        };
        layer.eachMotion([&](const ParticleMotion& motion, const ParticleSpace& space, const ParticleVec& origin) {
            const std::size_t count = motion.alive();
            if (!how.trail) {
                const std::size_t begin = rope.points.size();
                for (std::size_t i = 0; i < count; ++i) {
                    const ParticleLook look = motion.look(i, space, brightness);
                    add(begin, look, exact(look.position) + origin, how.uvScrolls ? motion.onPicture(i, how.uvScale) : motion.alongRope(i, how.uvSmooth) / how.uvScale);
                }
                return end(begin);
            }
            const ParticleSprite::Rope::Trail& trail = *how.trail;
            for (std::size_t i = 0; i < count; ++i) {
                std::size_t begin = rope.points.size();
                const ParticleLook look = motion.look(i, space, brightness);
                motion.way(i, look, trail, space, m_way);
                const double span = std::max(std::min(motion.age(i), trail.length), 1e-6), cover = std::max(trail.length * how.uvScale, 1e-6);
                const double turns = std::fmod(motion.age(i) / cover, 1.0);
                for (const ParticlePast& past : m_way) {
                    if (past.apart) {
                        end(begin);
                        begin = rope.points.size();
                    }
                    const float there = float(std::sin(std::clamp(past.ago / std::max(trail.length, 1e-6), 0.0, 1.0) * std::numbers::pi));
                    ParticleLook then = look;
                    if (trail.fadesAlpha) then.color[3] *= there;
                    if (trail.fadesSize) then.width *= there;
                    add(begin, then, past.position + origin, how.uvScrolls ? turns - past.ago / cover : past.ago / (span * how.uvScale));
                }
                end(begin);
            }
        });
        laid += rope.parts;
    }
    return laid;
}

// On the scene's plane, where a layer seen so has no depth of its own there.
std::optional<ParticleVec> SceneRenderer::pointerIn(const PuppetMatrix& seen, const std::optional<PuppetMatrix>& inverse) const
{
    if (!m_pointerTold || !(m_pointerScreen[0] > 0) || !inverse) return std::nullopt;
    const Vec2 over = pointerInScene(*m_pointerTold);
    return applied(*inverse, {over[0], over[1], seen[14]}, 1);
}

// Down from the layer's own system, each one's by its parent's. The camera parallax has them all drawn elsewhere together, so the
// pointer is taken to where they are drawn, and a point fixed in the scene goes with it as particles that stay there do.
ParticlePoints SceneRenderer::pointsOf(const ParticleLayer& layer) const
{
    const Node& node = m_nodes[layer.node];
    ParticlePoints out;
    std::optional<Transform> above;
    for (const ParticleLayer::Pointed& each : layer.pointed) {
        const Transform seen = node.world * each.place;
        const Transform still = translation(-node.shift[0], -node.shift[1], 0) * seen;
        const ParticleFactors own = each.owner ? m_particleOwners[*each.owner].now : ParticleFactors{};
        const Mat4 fromAbove = above && seen.inverse ? *seen.inverse * above->matrix : identity();
        out = particlePoints(*each.system, own, {still.matrix, still.inverse}, pointerIn(seen.matrix, seen.inverse), above ? &out : nullptr, fromAbove);
        above = seen;
    }
    return out;
}

void SceneRenderer::makeParticles(Framing& framing, std::uint32_t room)
{
    m_retired.reserve(m_retired.size() + 1);
    Retired old;
    old.readBy.assign(framing.slotUse.begin(), framing.slotUse.end());
    AllocatedBuffer made{};
    if (room > 0) made = m_device->memory().createBuffer(particleBytes(room), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, HostAccess::Write, "scene-particles");
    old.bytes = particleBytes(framing.particleRoom);
    old.particles = std::exchange(framing.particles, made);
    framing.particleRoom = room;
    if (old.particles.buffer) m_retired.push_back(std::move(old));
}

void SceneRenderer::growParticles(Framing& framing, CanvasShortfall shortfall)
{
    std::optional<double>& shortAt = framing.particlesShortAt;
    if (m_particleQuads <= framing.particleRoom) return;
    if (shortAt && shortfall == CanvasShortfall::DrawSmaller && std::abs(m_seconds - *shortAt) < 1) return;
    const auto fellShort = [&](const char* why) {
        if (!shortAt) std::fprintf(stderr, "SceneRenderer: no memory for all of the scene's particles, tried again: %s\n", why);
        shortAt = m_seconds;
    };
    if (fits(shortfall, [&] { makeParticles(framing, particleRoomFor(m_particleQuads)); }, fellShort)) shortAt.reset();
}

void SceneRenderer::fillParticles(const Framing& framing)
{
    if (m_particleQuads == 0) {
        for (ParticleLayer& layer : m_particleLayers) {
            layer.sprites.drawn = 0;
            for (ParticleRope& rope : layer.ropes) rope.quads.drawn = 0;
        }
        return;
    }
    auto* const all = static_cast<ParticleVertex*>(framing.particles.mapped);
    const Moment at = now();
    std::uint32_t written = 0;
    // Where those there is room for go; null for none.
    const auto place = [&](ParticleQuads& quads) -> ParticleVertex* {
        quads.drawn = std::min({quads.count, framing.particleRoom - std::min(quads.first, framing.particleRoom), m_particleIndexQuads});
        if (quads.count > m_particleIndexQuads && !std::exchange(m_saidMiscount, true)) {
            std::fprintf(stderr, "SceneRenderer: a fault of its own: %u particle quads in one draw, counted as %u at most; the rest are not drawn\n", quads.count,
                         m_particleIndexQuads);
        }
        if (quads.drawn == 0) return nullptr;
        written += quads.drawn;
        quads.firstVertex = (framing.slot * framing.particleRoom + quads.first) * kQuadVertices;
        return all + quads.firstVertex;
    };
    for (ParticleLayer& layer : m_particleLayers) {
        for (ParticleRope& rope : layer.ropes) {
            if (ParticleVertex* corner = place(rope.quads)) fillRope(layer, rope, corner);
        }
        ParticleVertex* corner = place(layer.sprites);
        if (corner == nullptr) continue;
        const double brightness = layer.values.one(ParticleOverride::Brightness, at);
        const Mat4& m = layer.seen.matrix;
        const bool trails = std::ranges::any_of(layer.system->sprites, [](const ParticleSprite& sprite) { return sprite.trail.has_value(); });
        std::uint32_t left = layer.sprites.drawn;
        const auto put = [&](ParticleLook look) {
            // Along no way at all a trail has no direction: one that stands stands upright.
            if (trails && look.velocity[0] == 0 && look.velocity[1] == 0) look.velocity[1] = 1e-6f;
            if (layer.system->perspective) {
                const double near = nearFade(m, exact(look.position), m_cameraDistance);
                look.color[3] *= float(near);
                if (near == 0) look.width = 0;
            }
            for (std::uint32_t c = 0; c < kQuadVertices; ++c) {
                *corner++ = {{look.position[0], look.position[1], look.position[2]},
                             {float(c / 2), float(c % 2), look.rotation[2], look.width},
                             {look.color[0], look.color[1], look.color[2], look.color[3]},
                             {look.velocity[0], look.velocity[1], look.velocity[2], look.sheet},
                             {look.rotation[0], look.rotation[1]}};
            }
        };
        layer.eachMotion([&](const ParticleMotion& motion, const ParticleSpace& space, const ParticleVec& origin) {
            for (std::size_t i = 0; i < motion.alive() && left > 0; ++i, --left) {
                ParticleLook look = motion.look(i, space, brightness);
                if (layer.child) look.position = we::kept(exact(look.position) + origin);
                put(look);
            }
        });
        // Those of a copy that lies nowhere: nothing of them shows.
        for (; left > 0; --left) put(ParticleLook{});
    }
    if (written > 0) m_device->memory().flushForHostWrite(framing.particles);
}

// As the install's geometry shader lays one: across it at a point is square to the way from the point before to the one after, and between
// two points it runs on a curve while its width and colour go over evenly.
void SceneRenderer::fillRope(const ParticleLayer& layer, const ParticleRope& rope, void* corners) const
{
    const PuppetMatrix& inverse = *layer.seen.inverse;
    const bool perspective = layer.system->perspective && !rope.sprite.rope->turned;
    const ParticleVec eye = applied(inverse, {m_canvasWidth / 2.0, m_canvasHeight / 2.0, m_cameraDistance}, 1);
    // What the shader makes of forwardOf(), and the same for its own corners.
    const ParticleVec away = applied(inverse, forwardOf(rope.sprite, layer.seen), 0);
    auto* out = static_cast<RopeVertex*>(corners);
    struct Edge {
        ParticleVec middle;
        ParticleVec side;
        std::array<double, 4> color;
        double along;
    };
    const auto put = [&](const Edge& edge) {
        const double wide = length(edge.side);
        // Of a side that is not across what the shader looks along, that much of it is: only which way the frame behind is bent goes by it.
        const ParticleVec aim = wide > 0 ? cross(edge.side * (1 / wide), away) : ParticleVec{};
        const double aimed = length(aim);
        const ParticleVec lead = aimed > 1e-9 ? aim * (1 / aimed) : std::abs(away[0]) < std::abs(away[1]) ? ParticleVec{1, 0, 0} : ParticleVec{0, 1, 0};
        for (const double u : {0.0, 1.0}) {
            const ParticleVec at = edge.middle + edge.side * (2 * u - 1) + ParticleVec{1, 1, 1};
            const ParticleVec to = at + lead * (1 + length(at));
            const std::array<float, 3> start = we::kept(at);
            *out++ = {{start[0], start[1], start[2]}, 1e-5f, {float(to[0]), float(to[1]), float(to[2])}, 2, {start[0], start[1], start[2]}, float(1 - edge.along), float(u),
                      {float(edge.color[0]), float(edge.color[1]), float(edge.color[2]), float(edge.color[3])}};
        }
    };
    std::uint32_t left = rope.quads.drawn;
    std::size_t begin = 0;
    ParticleVec across{};
    // At a point: its middle, and its side.
    const auto edgeAt = [&](std::size_t i) {
        const ParticleRope::Point& point = rope.points[i];
        const bool last = point.pieces == 0;
        ParticleVec way = rope.points[last ? i : i + 1].position - rope.points[i > begin ? i - 1 : i].position;
        if (length(way) < kRopeApart) way = point.position - rope.points[i - 1].position;
        const ParticleVec square = cross(perspective ? point.position - eye : away, way);
        // Coming straight at the eye it goes on as it was.
        if (length(square) > 0) across = normalized(square);
        const double near = layer.system->perspective ? nearFade(layer.seen.matrix, point.position, m_cameraDistance) : 1;
        return Edge{point.position, across * (near > 0 ? point.width : 0), {point.color[0], point.color[1], point.color[2], point.color[3] * near}, point.along};
    };
    while (begin < rope.points.size() && left > 0) {
        Edge from = edgeAt(begin);
        std::size_t i = begin;
        for (; rope.points[i].pieces > 0; ++i) {
            const Edge to = edgeAt(i + 1);
            const ParticleVec before = rope.points[i > begin ? i - 1 : i].position;
            const ParticleVec after = rope.points[rope.points[i + 1].pieces > 0 ? i + 2 : i + 1].position;
            const ParticleVec leaves = from.middle + (to.middle - before) * kRopeBend;
            const ParticleVec arrives = to.middle - (after - from.middle) * kRopeBend;
            Edge last = from;
            const std::uint32_t pieces = rope.points[i].pieces;
            for (std::uint32_t piece = 1; piece <= pieces; ++piece) {
                if (left == 0) return;
                --left;
                Edge next = to;
                if (piece < pieces) {
                    const double t = eased(double(piece) / pieces), s = 1 - t;
                    next.middle = from.middle * (s * s * s) + leaves * (3 * t * s * s) + arrives * (3 * t * t * s) + to.middle * (t * t * t);
                    next.side = mix(from.side, to.side, t);
                    for (std::size_t c = 0; c < next.color.size(); ++c) next.color[c] = std::lerp(from.color[c], to.color[c], t);
                    next.along = std::lerp(from.along, to.along, t);
                }
                put(last);
                put(next);
                last = next;
            }
            from = to;
        }
        begin = i + 1;
    }
}

// The scene onto what stands for the target: the viewport, so x -1..1 is its left to right and y -1..1 its top to bottom. `deep`: the same, but
// with an inverse.
struct SceneRenderer::Onto {
    Transform projection;
    Transform deep;
};

// The canvas, y up from its bottom, onto the region's pixels.
SceneRenderer::Onto SceneRenderer::ontoFrame(const Region* region) const
{
    if (region == nullptr) return {};
    const Area& exact = region->exact;
    return {orthographic(exact.x0, exact.x1, m_canvasHeight - exact.y1, m_canvasHeight - exact.y0),
            orthographic(exact.x0, exact.x1, m_canvasHeight - exact.y1, m_canvasHeight - exact.y0, false)};
}

// The scene as that layer's rectangle holds it, onto the canvas others are drawn into. A layer without a width or height shows nothing of it.
SceneRenderer::Onto SceneRenderer::ontoGroup(std::size_t surface) const
{
    const EffectLayer& in = m_effectLayers[surface];
    const Corners& to = in.group->rect;
    Transform world = m_nodes[in.node].world;
    if (!world.inverse) {
        // It is flat, so that a depth of no size takes nothing from it.
        const Mat4& m = world.matrix;
        const ParticleVec out = cross(ParticleVec{m[0], m[1], m[2]}, ParticleVec{m[4], m[5], m[6]});
        if (length(out) > 0) {
            const ParticleVec unit = normalized(out);
            Mat4 deep = m;
            std::ranges::copy(unit, deep.begin() + 8);
            world = affine(deep);
        }
    }
    const Transform back{world.inverse.value_or(Mat4{}), world.matrix};
    return {ontoCanvas(to) * back, orthographic(to.x0, to.x1, to.y0, to.y1, false) * back};
}

// One frame's uniforms into `blocks`, for the draws pose() left shown.
void SceneRenderer::fillUniforms(const Region* region, const OffscreenTarget& target, std::uint8_t* blocks) const
{
    const Moment at = now();
    const Onto frame = ontoFrame(region);
    // Of the last canvas asked for.
    std::optional<std::size_t> last;
    Onto held;
    const auto ontoSurface = [&](std::size_t surface) -> const Onto& {
        if (last == surface) return held;
        last = surface;
        return held = ontoGroup(surface);
    };
    const double screenWidth = region != nullptr ? region->target.x1 - region->target.x0 : target.width;
    const double screenHeight = region != nullptr ? region->target.y1 - region->target.y0 : target.height;

    const double shaderTime = std::fmod(m_seconds, kShaderTimeWrap);
    const Transform flipped = scaling(1, -1, 1);
    // An effect's own colour parameter, as far as its pass or default sets it, over the white its pass
    // is given (the layer's colour was the picture's).
    const auto overlayEffectColor = [&at](const Draw& draw, std::size_t parameter, Values& values) {
        if (draw.part != Draw::Part::Effect || draw.compiled->program.parameters[parameter].material.empty()) return;
        const Values set = draw.written(parameter, at);
        std::copy_n(set.numbers.begin(), std::min(set.count, values.count), values.numbers.begin());
    };
    // What a glow pass, of no layer, is given for a node's.
    static const Node kNoNode{};
    for (const Draw& draw : m_draws) {
        if (!recorded(draw)) continue;
        const Node& node = draw.part == Draw::Part::Glow ? kNoNode : m_nodes[draw.node];
        std::uint8_t* block = blocks + draw.uniformOffset;
        const std::optional<std::size_t> surface = landing(draw.surface).surface;
        const auto& [projection, deep] = surface ? ontoSurface(*surface) : frame;
        // Where the layer lies on the target, and a Clip draw's quad onto it.
        const ParticleLayer* particles = draw.particles ? &m_particleLayers[*draw.particles] : nullptr;
        Transform onTarget = draw.fullScreen ? Transform{} : projection * node.world;
        if (particles != nullptr) {
            onTarget = particles->seen;
            if (particles->system->perspective) onTarget = Transform{seenFrom(m_canvasWidth / 2.0, m_canvasHeight / 2.0, m_cameraDistance), std::nullopt} * onTarget;
            onTarget = projection * onTarget;
        }
        const TextLayer* text = draw.text ? &m_texts[*draw.text] : nullptr;
        const Corners rect = text != nullptr ? text->area : draw.rect;
        // A particle system's place in its layer is its own.
        const Transform& world = particles != nullptr ? particles->seen : node.world;
        const Transform effectMvp = draw.fullScreen ? Transform{} : onTarget * fromCanvas(rect);
        Transform mvp;
        switch (draw.space) {
        case Draw::Space::Scene:
            mvp = onTarget;
            break;
        case Draw::Space::Layer:
            mvp = ontoCanvas(rect);
            break;
        case Draw::Space::Clip:
            break;
        }
        // From the Clip quad a text layer's draws have instead of one at what they cover, which moves: what is painted of its
        // picture, the box behind the words, or for the laying-in what its effects covered.
        // Of the words on their layer's canvas, which are laid over the box there.
        const bool boxed = text != nullptr && draw.part == Draw::Part::Picture && !draw.behind && text->boxShown(at);
        Corners place = rect;
        if (text != nullptr && draw.space != Draw::Space::Clip) {
            // With a box or a shadow in it the words' draw covers their whole canvas, whose clear part takes the colour of what is
            // nearest: an effect that mixes across an edge then leaves no rim.
            const bool shadowed = draw.part == Draw::Part::Picture && !draw.behind && text->look.shadow;
            const bool whole = draw.part == Draw::Part::Compose || boxed || shadowed;
            if (draw.behind) place = corners(text->layout.box);
            else if (!whole && !text->layout.empty()) place = corners(text->picture.painted(text->layout, text->look).rect);
            mvp = mvp * fromCanvas(place);
        }
        const double alpha = valueAt(draw.alpha, at);
        const double brightness = valueAt(draw.behind ? text->backgroundBrightness : draw.brightness, at);
        const Vec3 color = valueAt(draw.behind ? text->backgroundColor : draw.color, at);
        const TextColors painted = text != nullptr && !draw.behind ? text->colorsOf(text->look, color * brightness, at) : TextColors{};
        const std::uint32_t image = draw.image();
        const auto resolution = [&](std::uint32_t slot) -> Values {
            const Draw::Slot& source = draw.slots[slot];
            // INFERRED: a glow picture reads as the frame's size, not its own smaller one.
            const bool backdrop = source.kind == Draw::Slot::Kind::Frame && surface;
            if ((source.kind == Draw::Slot::Kind::Frame && !surface) || source.kind == Draw::Slot::Kind::Glow) {
                return {screenWidth, screenHeight, screenWidth, screenHeight};
            }
            if (backdrop || source.kind == Draw::Slot::Kind::Canvas) {
                // Both parities' canvases are of one size. In layer units however large it is made, so
                // an offset of a texel or a resolution's ratio to a texture's is a distance on the layer.
                const Canvas& canvas = m_canvases[backdrop ? *m_effectLayers[*surface].group->backdrop : source.index[0]];
                const double w = canvas.nominalWidth;
                const double h = canvas.nominalHeight;
                return {w, h, w, h};
            }
            if (source.kind == Draw::Slot::Kind::Text) {
                const double w = text->picture.rect.x1 - text->picture.rect.x0;
                const double h = text->picture.rect.y1 - text->picture.rect.y0;
                return {w, h, w, h};
            }
            if (source.kind == Draw::Slot::Kind::Album) {
                // There, as the draw is.
                const MediaPicture& album = *(*m_albums)[source.index[0]].of;
                const double w = album.width;
                const double h = album.height;
                return {w, h, w, h};
            }
            const Uploaded& texture = *m_textures[source.index[0]];
            const std::uint32_t shown = slot == 0 && draw.sheet ? image : 0;
            const HeldLevel& held = texture.shape.images.at(shown).levels.front();
            const HeldLevel& stored = texture.stored.at(shown);
            return {double(held.width), double(held.height), double(texture.pictureWidth) * held.width / stored.width,
                    double(texture.pictureHeight) * held.height / stored.height};
        };
        // Slot 0's picture within its texture, or the sprite-sheet frame within its image, as
        // g_Texture0Rotation and g_Texture0Translation take it.
        Values frameRotation{1, 0, 0, 1};
        Values frameTranslation{0, 0};
        if (draw.sheet) {
            const TextureFrame& frame = draw.sheet->frames->frames[draw.frame];
            const HeldLevel& stored = draw.sheet->stored.at(frame.image);
            frameRotation = {frame.ux / stored.width, frame.uy / stored.height, frame.vx / stored.width, frame.vy / stored.height};
            frameTranslation = {frame.x / stored.width, frame.y / stored.height};
        } else if (draw.slots[0].kind == Draw::Slot::Kind::Texture && draw.slots[0].index[0] != 0) {
            const Uploaded& picture = *m_textures[draw.slots[0].index[0]];
            frameRotation = {double(picture.pictureWidth) / picture.stored.front().width, 0, 0,
                             double(picture.pictureHeight) / picture.stored.front().height};
        }
        const auto& parameters = draw.compiled->program.parameters;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            const Parameter& parameter = parameters[i];
            Values values;
            if (particles == nullptr && onlyForParticles(draw.compiled->roles[i])) {
                if (keepsWritten(draw.compiled->roles[i])) values = draw.written(i, at);
                writeParameter(block, parameter, values.span());
                continue;
            }
            switch (draw.compiled->roles[i]) {
            case Role::Material:
                values = draw.written(i, at);
                if (draw.part == Draw::Part::Glow && parameter.material == "bloomthreshold" &&
                    m_postProcessing == PostProcessing::Ultra && m_glow->hdrThreshold && valueAt(m_glow->hdr, at)) {
                    values = {hdrGlowThreshold(valueAt(*m_glow->hdrThreshold, at), valueAt(m_glow->hdrFeather, at))};
                }
                break;
            case Role::Mvp:
                values = Values(mvp.matrix);
                break;
            case Role::MvpInverse:
                values = inverseColumns(mvp);
                break;
            case Role::EffectMvp:
                values = Values(draw.space == Draw::Space::Clip ? effectMvp.matrix : mvp.matrix);
                break;
            case Role::EffectMvpInverse:
                values = inverseColumns(draw.space == Draw::Space::Clip ? effectMvp : mvp);
                break;
            case Role::Model:
                values = Values(world.matrix);
                break;
            case Role::ModelInverse:
                values = inverseColumns(world);
                break;
            case Role::ViewProjection:
                values = Values(projection.matrix);
                break;
            case Role::ViewProjectionInverse:
                values = inverseColumns(projection);
                break;
            case Role::TextureProjection:
            case Role::TextureProjectionInverse: {
                const Transform onto = draw.fullScreen ? Transform{} : flipped * (deep * node.world * fromCanvas(rect)) * flipped;
                values = draw.compiled->roles[i] == Role::TextureProjection ? Values(onto.matrix) : inverseColumns(onto);
                break;
            }
            case Role::NormalModel:
                values = normalMatrix(node.world);
                break;
            case Role::FrameRotation:
                values = frameRotation;
                break;
            case Role::FrameTranslation:
                values = frameTranslation;
                break;
            case Role::Resolution:
                values = resolution(resolutionSlot(parameter.name).value_or(0));
                break;
            case Role::TexelSize:
                // INFERRED: one of the frame's in every pass, whatever slot 0 holds. Shaders multiply it
                // by g_Texture0Resolution for the ratio between the two.
                values = {1 / screenWidth, 1 / screenHeight};
                break;
            case Role::ReductionScale:
                values = {1.0};
                break;
            case Role::Screen:
                values = {screenWidth, screenHeight, screenWidth / screenHeight};
                break;
            case Role::Pointer:
            case Role::PointerLast: {
                // In fractions of the region, which is what the viewport and so the projection cover.
                const Vec2& on = draw.compiled->roles[i] == Role::Pointer ? m_pointer : isTimed(draw) ? m_timedStep.pointer : m_pointerDrawn;
                double x = (on[0] * target.width - (region != nullptr ? region->target.x0 : 0)) / screenWidth;
                double y = (on[1] * target.height - (region != nullptr ? region->target.y0 : 0)) / screenHeight;
                if (surface && frame.deep.inverse) {
                    const Mat4 there = deep.matrix * *frame.deep.inverse;
                    const double cx = 2 * x - 1, cy = 2 * y - 1;
                    x = (there[0] * cx + there[4] * cy + there[12] + 1) / 2;
                    y = (there[1] * cx + there[5] * cy + there[13] + 1) / 2;
                }
                values = {x, y};
                break;
            }
            case Role::PointerState: {
                const Button& button = isTimed(draw) ? m_timedStep.button : m_button;
                const double held = button.held ? 1 : 0;
                values = {held, held, button.pressed ? 1.0 : 0.0, 0};
                break;
            }
            case Role::Parallax: {
                const std::array<double, 2> camera =
                    m_parallax && valueAt(m_parallax->on, at) ? parallaxAt(m_seconds) : std::array{0.0, 0.0};
                values = {0.5 + camera[0] / 2, 0.5 - camera[1] / 2};
                break;
            }
            case Role::Time:
                values = {shaderTime};
                break;
            case Role::FrameTime:
                values = {isTimed(draw) ? m_timedStep.length : frameTime()};
                break;
            case Role::Sound:
                writeSound(block, parameter, m_sound);
                continue;
            case Role::Bones:
                writeBones(block, parameter, draw.puppet ? std::span<const Mat4>(m_puppets[*draw.puppet].skin) : std::span<const Mat4>());
                continue;
            case Role::FacingRight:
            case Role::FacingUp:
            case Role::FacingForward: {
                if (draw.rope) {
                    values = Values(std::span<const double>(forwardOf(draw.facing, world)));
                    break;
                }
                const auto [right, up] = facingIn(draw.facing, world);
                const ParticleVec forward = cross(right, up);
                const Role role = draw.compiled->roles[i];
                values = Values(std::span<const double>(role == Role::FacingRight ? right : role == Role::FacingUp ? up : forward));
                break;
            }
            case Role::SheetFrames: {
                const Uploaded& picture = *m_textures[draw.slots[0].kind == Draw::Slot::Kind::Texture ? draw.slots[0].index[0] : 0];
                if (!picture.frames) break;
                // A frame's width and height as shares of the picture's, how many there are, and a frame's height to its width.
                const TextureFrame& frame = picture.frames->frames.front();
                values = {frame.ux / picture.stored.front().width, frame.vy / picture.stored.front().height,
                          double(picture.frames->frames.size()), double(frame.vy) / frame.ux};
                break;
            }
            case Role::TrailLengths: {
                if (!draw.facing.trail) break;
                const ParticleSprite::Trail& trail = *draw.facing.trail;
                values = {trail.length, trail.most, trail.least, 0};
                break;
            }
            case Role::Eye:
                // Without a camera of its own a flat scene is seen from so far that every way there is the same.
                values = {m_canvasWidth / 2.0, m_canvasHeight / 2.0, particles->system->perspective ? m_cameraDistance : 1e7};
                break;
            case Role::ViewRight:
                values = {1, 0, 0};
                break;
            case Role::ViewUp:
                values = {0, 1, 0};
                break;
            case Role::TextOutline:
                values = {painted.outline[0], painted.outline[1], painted.outline[2], 1};
                break;
            case Role::TextShadow:
                values = {painted.shadow[0], painted.shadow[1], painted.shadow[2], painted.shadow[3]};
                break;
            case Role::TextReaches: {
                const double scale = text->picture.pixelsPerUnit();
                const TextLook& look = text->look;
                values = {look.outline * scale, look.blur * scale, look.shadow ? look.shadow->blur * scale : 0, text->picture.reach.value_or(0) * scale};
                break;
            }
            case Role::TextPlace: {
                const TextBox& over = text->picture.rect;
                const double wide = over.x1 - over.x0, high = over.y1 - over.y0;
                values = {(place.x1 - place.x0) / wide, (place.y1 - place.y0) / high, (place.x0 - over.x0) / wide, (over.y1 - place.y1) / high};
                break;
            }
            case Role::TextShadowPlace: {
                const TextBox& over = text->picture.rect;
                const Vec2 offset = text->look.shadow ? text->look.shadow->offset : Vec2{};
                values = {offset[0] / (over.x1 - over.x0), offset[1] / (over.y1 - over.y0), double(text->picture.width), double(text->picture.height)};
                break;
            }
            case Role::TextBoxPlace: {
                const TextBox &over = text->picture.rect, &lies = text->layout.box;
                const double wide = over.x1 - over.x0, high = over.y1 - over.y0;
                values = {(lies.x0 - over.x0) / wide, (over.y1 - lies.y1) / high, (lies.x1 - over.x0) / wide, (over.y1 - lies.y0) / high};
                break;
            }
            case Role::TextBoxColor: {
                // Beneath it on the target already. Written all the same: the block still holds an earlier frame's.
                if (!boxed) {
                    values = {0, 0, 0, 0};
                    break;
                }
                const Vec3 fill = text->boxColor(at);
                values = {fill[0], fill[1], fill[2], alpha};
                break;
            }
            case Role::Color4:
                values = {color[0] * brightness, color[1] * brightness, color[2] * brightness, alpha};
                overlayEffectColor(draw, i, values);
                break;
            case Role::Color:
                values = {color[0], color[1], color[2]};
                overlayEffectColor(draw, i, values);
                break;
            case Role::Alpha: {
                const Values set = draw.written(i, at);
                values = {(set.count == 0 ? 1.0 : set.numbers[0]) * alpha};
                break;
            }
            case Role::Brightness: {
                const Values set = draw.written(i, at);
                values = {(set.count == 0 ? 1.0 : set.numbers[0]) * brightness};
                break;
            }
            }
            writeParameter(block, parameter, values.span());
        }
    }
}

void SceneRenderer::submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch)
{
    m_inSubmit = true;
    m_recording = nullptr;
    m_stepped.clear();
    m_stillAsked.reset();
    struct Done {
        bool& inSubmit;
        ~Done() { inSubmit = false; }
    } done{m_inSubmit};
    const Device::SubmitTicket ticket = device.submit(recordBatch);
    if (m_recording == nullptr) return;
    m_recording->slotUse[m_recording->slot] = ticket;
    for (Canvas& canvas : m_canvases) canvas.blank = false;
    // What the text pictures were sent from, until the frame is done. Short of memory to list it, they
    // are sent once more.
    try {
        Retired sent;
        sent.readBy.push_back(ticket);
        sent.texts.reserve(m_texts.size());
        m_retired.reserve(m_retired.size() + 1);
        for (TextLayer& text : m_texts) {
            if (text.picture.staging.buffer) sent.texts.emplace_back().staging = std::exchange(text.picture.staging, {});
        }
        sent.albums.reserve(m_albums->size());
        for (AlbumImage& album : *m_albums) {
            if (album.staging.buffer) sent.albums.emplace_back().staging = std::exchange(album.staging, {});
        }
        if (!sent.texts.empty() || !sent.albums.empty()) m_retired.push_back(std::move(sent));
    } catch (const std::bad_alloc&) {
    }
    // Only now, the frame being the GPU's: a frame not submitted has not stepped anything.
    for (const auto& [layer, effect] : m_stepped) {
        EffectLayer::Applied& applied = m_effectLayers[layer].effects[effect];
        applied.newest = applied.drawnInto(m_seconds, m_timedStep);
        applied.steppedTo = m_seconds;
    }
    if (m_lastFrame && !drawnAgain()) m_pressDue = false;
    m_lastFrame = LastFrame{m_seconds, frameTime(), m_button, m_timedStep};
    if (const auto asked = std::exchange(m_stillAsked, std::nullopt)) m_stillQuestions[*asked]->frame = ticket;
}

double SceneRenderer::frameTime() const
{
    if (!m_lastFrame) return 0;
    return drawnAgain() ? m_lastFrame->length : std::clamp(m_seconds - m_lastFrame->at, 0.0, kLongestFrame);
}

SceneRenderer::TimedStep SceneRenderer::timedStep() const
{
    if (!m_lastFrame) return {.from = -std::numeric_limits<double>::infinity(), .length = 0, .pointer = m_pointer, .button = buttonNow()};
    const TimedStep& last = m_lastFrame->step;
    if (drawnAgain()) return last;
    const bool goesOn = m_seconds > m_lastFrame->at && m_lastFrame->at - last.from < kShortestStep;
    TimedStep step = goesOn ? last : TimedStep{.from = m_lastFrame->at, .length = 0, .pointer = m_pointerDrawn, .button = {}};
    step.length = std::clamp(m_seconds - step.from, 0.0, kLongestFrame);
    const Button now = buttonNow();
    step.button.pressed = step.button.pressed || now.pressed;
    step.button.held = step.button.pressed || now.held;
    return step;
}

bool SceneRenderer::isTimed(const Draw& draw) const
{
    return draw.part == Draw::Part::Effect && m_effectLayers[*draw.layer].effects[draw.effect].timed;
}

SceneRenderer::StillFor SceneRenderer::stillFor() const { return {scriptRevision(), m_pointerRevision, m_given}; }

bool SceneRenderer::resting() const
{
    if (m_carried.empty()) return false;
    const StillFor now = stillFor();
    return std::ranges::any_of(m_stillQuestions, [&](const std::optional<StillQuestion>& question) {
        if (!question || question->of != now || (question->until && m_seconds >= *question->until)) return false;
        if (!question->frame || !m_device->hasCompleted(*question->frame)) return false;
        std::uint64_t differ = 1;
        const auto at = std::uint32_t(&question - m_stillQuestions.data());
        return vkGetQueryPoolResults(m_device->device(), m_stillQueries, at, 1, sizeof(differ), &differ, sizeof(differ), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
               differ == 0;
    });
}

void SceneRenderer::makeStill()
{
    for (std::size_t l = 0; l < m_effectLayers.size(); ++l) {
        const EffectLayer& layer = m_effectLayers[l];
        for (std::size_t c = layer.canvasBegin; c < layer.canvasEnd; ++c) {
            if (m_canvases[c].kept && layer.effects[*m_canvases[c].effect].feedback) m_carried.push_back({l, *m_canvases[c].effect, c});
        }
    }
    if (m_carried.empty()) return;
    m_carriedSets = m_descriptorSets;
    m_descriptorSets += std::uint32_t(m_carried.size());
    const VkDevice vk = m_device->device();
    VkQueryPoolCreateInfo queries{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queries.queryType = VK_QUERY_TYPE_OCCLUSION;
    queries.queryCount = std::uint32_t(m_stillQuestions.size());
    if (const VkResult r = vkCreateQueryPool(vk, &queries, nullptr, &m_stillQueries); r != VK_SUCCESS) throwVkFailure("SceneRenderer: vkCreateQueryPool", r);

    // Nothing is drawn into: only how many pixels are not discarded is asked.
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    pass.subpassCount = 1;
    pass.pSubpasses = &subpass;
    if (const VkResult r = vkCreateRenderPass(vk, &pass, nullptr, &m_stillPass); r != VK_SUCCESS) throwVkFailure("SceneRenderer: vkCreateRenderPass (still)", r);
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = m_stillPass;
    framebuffer.width = framebuffer.height = m_maxImageSide;
    framebuffer.layers = 1;
    if (const VkResult r = vkCreateFramebuffer(vk, &framebuffer, nullptr, &m_stillTarget); r != VK_SUCCESS) throwVkFailure("SceneRenderer: vkCreateFramebuffer (still)", r);

    const ShaderModule vertex(vk, std::vector<std::uint32_t>(std::begin(kStillVertex), std::end(kStillVertex)), kComponent);
    const ShaderModule fragment(vk, std::vector<std::uint32_t>(std::begin(kStillFragment), std::end(kStillFragment)), kComponent);
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vertex.get(), "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragment.get(), "main", nullptr};
    const VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    const std::array<VkDynamicState, 2> dynamic{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = std::uint32_t(dynamic.size());
    dynamicState.pDynamicStates = dynamic.data();
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = std::uint32_t(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDynamicState = &dynamicState;
    info.layout = m_pipelineLayout;
    info.renderPass = m_stillPass;
    if (const VkResult r = vkCreateGraphicsPipelines(vk, VK_NULL_HANDLE, 1, &info, nullptr, &m_stillPipeline); r != VK_SUCCESS) {
        throwVkFailure("SceneRenderer: vkCreateGraphicsPipelines (still)", r);
    }
}

void SceneRenderer::askStill(VkCommandBuffer cmd, const Framing& framing)
{
    const auto stepped = [&](const Carried& carried) { return std::ranges::contains(m_stepped, std::pair(carried.layer, carried.effect)); };
    // A step not over yet may be too short to show what it does.
    if (std::ranges::none_of(m_carried, stepped) || frameTime() <= 0) return;
    if (m_seconds - m_timedStep.from < kShortestStep && std::ranges::any_of(m_carried, [&](const Carried& c) { return m_effectLayers[c.layer].effects[c.effect].timed; })) return;
    // Something else asks for the next frame, so whether this has come to rest changes nothing.
    bool carries = false;
    const std::optional<double> other = orSooner(nextMove(carries));
    if (other && *other <= m_seconds) return;
    const std::uint32_t at = m_stillNext;
    std::optional<StillQuestion>& question = m_stillQuestions[at];
    if (question && question->frame && !m_device->hasCompleted(*question->frame)) return;
    m_stillNext = (at + 1) % std::uint32_t(m_stillQuestions.size());
    question = StillQuestion{stillFor(), other, std::nullopt};
    m_stillAsked = at;

    std::array<std::uint32_t, 2> area{};
    for (const Carried& carried : m_carried) {
        if (stepped(carried)) area = {std::max(area[0], m_canvases[carried.canvas].width), std::max(area[1], m_canvases[carried.canvas].height)};
    }
    vkCmdResetQueryPool(cmd, m_stillQueries, at, 1);
    vkCmdBeginQuery(cmd, m_stillQueries, at, 0);
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = m_stillPass;
    begin.framebuffer = m_stillTarget;
    begin.renderArea.extent = {area[0], area[1]};
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_stillPipeline);
    for (std::size_t c = 0; c < m_carried.size(); ++c) {
        if (!stepped(m_carried[c])) continue;
        const Canvas& canvas = m_canvases[m_carried[c].canvas];
        const VkViewport viewport{0.0f, 0.0f, float(canvas.width), float(canvas.height), 0.0f, 1.0f};
        const VkRect2D scissor{{0, 0}, {canvas.width, canvas.height}};
        const std::uint32_t none = 0;
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &framing.sets[m_carriedSets + c], 1, &none);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
    vkCmdEndQuery(cmd, m_stillQueries, at);
}

VkImageLayout SceneRenderer::record(VkCommandBuffer cmd, const OffscreenTarget& target)
{
    if (!m_inSubmit) throw std::logic_error("SceneRenderer: a scene is recorded only through submit()");
    // Before anything is released or built: the first recording's framing has no ticket yet to keep it.
    if (m_recording != nullptr) throw std::logic_error("SceneRenderer: a scene is recorded once in each submit()");
    // Where the canvas lies is this frame's own; what the framing holds does not depend on it.
    const std::optional<Region> region = placedRegion(m_placement, m_canvasWidth, m_canvasHeight, target.width, target.height);
    Framing& framing = framingFor(viewFor(target.width, target.height, m_placement));
    seeSides(target.width, target.height);
    pose();
    growParticles(framing, CanvasShortfall::DrawSmaller);
    // Its place written longest ago is written next. The GPU has all but always finished with it; one
    // that far behind is waited for rather than given a frame over values it is still reading.
    if (const Device::SubmitTicket oldest = framing.slotUse[framing.nextSlot()]; !m_device->hasCompleted(oldest)) {
        m_device->wait(oldest);
    }
    m_recording = &framing;
    framing.slot = framing.nextSlot();
    fillParticles(framing);
    const VkDeviceSize frameOffset = framing.slot * m_frameUniformBytes;
    m_timedStep = timedStep();
    m_button = drawnAgain() ? m_lastFrame->button : buttonNow();
    if (drawnAgain()) m_pointerDrawn = m_pointerBefore;
    if (!m_draws.empty()) {
        fillUniforms(region ? &*region : nullptr, target, static_cast<std::uint8_t*>(framing.uniforms.mapped) + frameOffset);
        m_device->memory().flushForHostWrite(framing.uniforms);
    }
    m_pointerBefore = std::exchange(m_pointerDrawn, m_pointer);

    if (m_canvasMemory.memory.allocation != nullptr) {
        // The canvases lie where other renderers' do, whose frames may still be drawn (ScratchMemory).
        const VkMemoryBarrier others{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                                     VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &others, 0, nullptr, 0,
                             nullptr);
    }
    sendTexts(cmd);
    sendAlbums(cmd);
    clearKept(cmd);

    std::ranges::fill(m_canvasWritten, 0);

    // What the frame is made of, in order. The first pass on the target clears it; it ends for whatever is done aside, and the next begins
    // only once there is something to draw on it, or as the last, which leaves the target as it is handed on.
    struct Step {
        // Copy: the frame drawn so far, for what reads it. Open: the canvas of m_effectLayers[index], for others to be drawn into. Picture: of
        // m_effectLayers[index]. Draw: m_draws[index], with its set.
        enum class Kind { Begin, Copy, Open, Picture, Glow, Draw };
        Kind kind = Kind::Begin;
        std::size_t index = 0;
        std::uint32_t set = 0;
        // Of Begin and Copy, as Draw's: the canvas that stands for the target.
        std::optional<std::size_t> surface;
    };
    std::vector<Step> steps;
    if (region) {
        // A pass has begun, on this.
        bool begun = true;
        std::optional<std::size_t> on;
        // Nothing was drawn since the last copy.
        bool copied = false;
        FrameCopies copies;
        const auto copiedOf = [&](std::optional<std::size_t> surface) -> bool& { return surface ? m_effectLayers[*surface].group->copied : copied; };
        const auto aside = [&](Step step) {
            begun = false;
            steps.push_back(step);
        };
        const auto copy = [&](std::optional<std::size_t> surface) {
            if (surface && !m_effectLayers[*surface].group->backdrop) return;
            if (!std::exchange(copiedOf(surface), true)) aside({.kind = Step::Kind::Copy, .surface = surface});
        };
        const auto onTarget = [&](std::size_t index, std::uint32_t set) {
            const Draw& draw = m_draws[index];
            if (!recorded(draw)) return;
            const std::optional<std::size_t> surface = landing(draw.surface).surface;
            if (copies.before(draw.readsFrame, draw.sharedCopy)) copy(surface);
            if (!std::exchange(begun, true) || on != surface) steps.push_back({.kind = Step::Kind::Begin, .surface = surface});
            on = surface;
            steps.push_back({.kind = Step::Kind::Draw, .index = index, .set = set});
            copiedOf(surface) = false;
        };
        for (const Item& item : m_items) {
            if (item.kind == Item::Kind::Draw) {
                onTarget(item.index, m_draws[item.index].image());
                continue;
            }
            EffectLayer& layer = m_effectLayers[item.index];
            if (item.kind == Item::Kind::Open) {
                if (!layer.made) continue;
                if (layer.readsFrame) copy(landing(layer.surface).surface);
                aside({.kind = Step::Kind::Open, .index = item.index});
                layer.group->copied = false;
                continue;
            }
            if (item.kind == Item::Kind::Picture) {
                if (!layer.made) continue;
                if (layer.readsFrame || std::ranges::any_of(layer.effects, [](const EffectLayer::Applied& e) { return e.shown && e.readsFrame; })) copy(landing(layer.surface).surface);
                aside({.kind = Step::Kind::Picture, .index = item.index});
                continue;
            }
            if (!m_nodes[layer.node].shown) continue;
            if (layer.active) {
                onTarget(layer.compose.value(), layer.endsOn());
            } else {
                for (std::size_t d = layer.plainBegin; d < layer.plainEnd; ++d) onTarget(d, m_draws[d].image());
            }
        }
        // Over the finished frame: its copy brought down through the glow's pictures, then laid back
        // with the glow added.
        if (m_glow && m_glow->shown) {
            copy(std::nullopt);
            aside({.kind = Step::Kind::Glow});
            onTarget(m_glow->firstDraw + kGlowPictures, 0);
        }
        if (!begun || on) steps.push_back({.kind = Step::Kind::Begin});
    }
    std::size_t passesLeft = std::size_t(std::ranges::count_if(steps, [](const Step& step) { return step.kind == Step::Kind::Begin && !step.surface; }));
    const VkClearValue black{{{0.0f, 0.0f, 0.0f, 1.0f}}};
    // All that is drawn on of the target, or of that canvas.
    const auto areaOf = [&](std::optional<std::size_t> surface) -> VkRect2D {
        if (surface) {
            const Canvas& canvas = m_canvases[m_effectLayers[*surface].groupCanvas()];
            return {{0, 0}, {canvas.width, canvas.height}};
        }
        const Crop& to = region->target;
        return {{to.x0, to.y0}, {std::uint32_t(to.x1 - to.x0), std::uint32_t(to.y1 - to.y0)}};
    };
    // Of that what lies in the layers the draw is attached to that have no canvas now: the pixels whose middle does, as on one.
    const auto cutTo = [&](const Draw& draw) {
        const std::optional<std::size_t> on = landing(draw.surface).surface;
        const VkRect2D area = areaOf(on);
        std::array<double, 4> kept{0, 0, double(area.extent.width), double(area.extent.height)};
        const Transform projection = (on ? ontoGroup(*on) : ontoFrame(&*region)).projection;
        for (auto past = draw.surface; past != on; past = m_effectLayers[*past].surface) {
            const EffectLayer& in = m_effectLayers[*past];
            const Corners& rect = in.group->rect;
            const Mat4 m = (projection * m_nodes[in.node].world).matrix;
            for (std::size_t axis = 0; axis < 2; ++axis) {
                const double size = axis == 0 ? area.extent.width : area.extent.height;
                const auto pixel = [&](double at) { return std::ceil((m[axis * 5] * at + m[12 + axis] + 1) / 2 * size - 0.5); };
                const auto [first, last] = std::minmax({pixel(axis == 0 ? rect.x0 : rect.y0), pixel(axis == 0 ? rect.x1 : rect.y1)});
                kept[axis] = std::max(kept[axis], first);
                kept[axis + 2] = std::min(kept[axis + 2], last);
            }
        }
        if (!(kept[0] < kept[2] && kept[1] < kept[3])) return VkRect2D{area.offset, {0, 0}};
        return VkRect2D{{area.offset.x + std::int32_t(kept[0]), area.offset.y + std::int32_t(kept[1])}, {std::uint32_t(kept[2] - kept[0]), std::uint32_t(kept[3] - kept[1])}};
    };
    const auto begin = [&](bool first, bool last) {
        VkRenderPassBeginInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        info.renderPass = renderPass(first, last);
        info.framebuffer = target.framebuffer;
        info.renderArea = {{0, 0}, {target.width, target.height}};
        info.clearValueCount = first ? 1 : 0;
        info.pClearValues = &black;
        vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
        if (!region) return;
        const VkRect2D scissor = areaOf(std::nullopt);
        const VkViewport viewport{float(scissor.offset.x), float(scissor.offset.y), float(scissor.extent.width), float(scissor.extent.height), 0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    };

    begin(true, passesLeft == 0);
    if (region) {
        // The canvas in its clear colour; outside it, black, as every position mode leaves it.
        const Crop& to = region->target;
        const Vec3 color = m_clearColor ? valueAt(*m_clearColor, now()) : Vec3{0, 0, 0};
        VkClearAttachment clear{};
        clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        clear.clearValue.color = {{float(std::clamp(color[0], 0.0, 1.0)), float(std::clamp(color[1], 0.0, 1.0)),
                                   float(std::clamp(color[2], 0.0, 1.0)), 1.0f}};
        const VkClearRect rect{{{to.x0, to.y0}, {std::uint32_t(to.x1 - to.x0), std::uint32_t(to.y1 - to.y0)}}, 0, 1};
        vkCmdClearAttachments(cmd, 1, &clear, 1, &rect);

        // The frame drawn so far into the copy layers read it from; the target's pass is ended.
        const auto copyFrame = [&] {
            const Crop& from = region->target;
            const std::array<VkImageMemoryBarrier, 2> before{
                imageLayoutBarrier(target.image.image, kAttachment, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
                // What it held was read by earlier draws, which the source scope waits out.
                imageLayoutBarrier(framing.frameCopy.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                                   VK_ACCESS_TRANSFER_WRITE_BIT)};
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, std::uint32_t(before.size()),
                                 before.data());
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.srcOffset = {from.x0, from.y0, 0};
            copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.extent = {std::uint32_t(from.x1 - from.x0), std::uint32_t(from.y1 - from.y0), 1};
            vkCmdCopyImage(cmd, target.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, framing.frameCopy.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            const std::array<VkImageMemoryBarrier, 2> after{
                imageLayoutBarrier(target.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kAttachment, VK_ACCESS_TRANSFER_READ_BIT,
                                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
                imageLayoutBarrier(framing.frameCopy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled,
                                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT)};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, std::uint32_t(after.size()), after.data());
        };
        VkDeviceSize zero = 0;
        const auto issue = [&](const Draw& draw, std::uint32_t set) {
            const auto uniforms = std::uint32_t(frameOffset + draw.uniformOffset);
            const Landing on = landing(draw.surface);
            if (draw.landings > 1) set += on.past * draw.sets();
            const Pipeline& pipeline = on.surface && m_effectLayers[*on.surface].group->clear ? draw.covering : draw.pipeline;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.handle);
            if (pipeline.cullsBack) {
                bool over = draw.particles && turnedOver(m_particleLayers[*draw.particles].seen.matrix, draw.facing);
                if (on.surface) {
                    // The canvas holds the scene as its layer does, so that a mirroring of that layer is undone there.
                    const Mat4& in = m_nodes[m_effectLayers[*on.surface].node].world.matrix;
                    over = over != (in[0] * in[5] - in[1] * in[4] < 0);
                }
                vkCmdSetFrontFace(cmd, over ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
            }
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &framing.sets[draw.firstSet + set], 1,
                                    &uniforms);
            if (draw.particles) {
                const ParticleLayer& layer = m_particleLayers[*draw.particles];
                vkCmdBindVertexBuffers(cmd, 0, 1, &framing.particles.buffer, &zero);
                vkCmdBindIndexBuffer(cmd, m_particleIndices.buffer, 0, VK_INDEX_TYPE_UINT16);
                const ParticleQuads& quads = layer.quads(draw.rope);
                vkCmdDrawIndexed(cmd, quads.drawn * std::uint32_t(kQuadIndices.size()), 1, 0, std::int32_t(quads.firstVertex), 0);
                return;
            }
            vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer, &zero);
            vkCmdBindIndexBuffer(cmd, m_indices.buffer, 0, VK_INDEX_TYPE_UINT16);
            const std::uint32_t first = draw.firstVertex + (draw.quadPerFrame ? std::uint32_t(draw.frame) * kQuadVertices : 0);
            vkCmdDrawIndexed(cmd, draw.indexCount, 1, draw.firstIndex, std::int32_t(first), 0);
        };
        const auto beginOwn = [&](VkFramebuffer framebuffer, std::uint32_t width, std::uint32_t height, bool clear, const VkClearValue& to = {}) {
            VkRenderPassBeginInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
            info.renderPass = canvasPass(clear);
            info.framebuffer = framebuffer;
            info.renderArea = {{0, 0}, {width, height}};
            info.clearValueCount = clear ? 1 : 0;
            info.pClearValues = &to;
            vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
            const VkViewport viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
            const VkRect2D scissor{{0, 0}, {width, height}};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
        };
        const auto ownPass = [&](VkFramebuffer framebuffer, std::uint32_t width, std::uint32_t height, bool clear, const auto& drawOn, const VkClearValue& to = {}) {
            beginOwn(framebuffer, width, height, clear, to);
            drawOn();
            vkCmdEndRenderPass(cmd);
        };
        // A render pass of its own on one canvas, which then holds this frame's picture: a kept one's
        // the picture its effect's steps draw into this frame, `drawnInto`.
        const auto onCanvas = [&](std::size_t index, std::uint8_t drawnInto, const auto& drawOn, const VkClearValue& to = {}) {
            const Canvas& canvas = m_canvases[index];
            ownPass(canvasImage(index, drawnInto, true).framebuffer, canvas.width, canvas.height, !m_canvasWritten[index], drawOn, to);
            m_canvasWritten[index] = 1;
        };
        // Clear, as a canvas no pass of this frame has drawn yet holds what another layer left. A kept
        // one not drawn yet this frame is read as it was before, which always holds a picture.
        const auto readable = [&](std::size_t index) {
            if (!m_canvasWritten[index] && !m_canvases[index].kept) onCanvas(index, 0, [] {});
        };
        // Planning leaves out a copy of a canvas onto itself, but for a kept one's picture as it was
        // before this step into the one the step draws.
        const auto copyCanvas = [&](std::size_t from, std::size_t to, std::uint8_t drawnInto, bool stepped) {
            readable(from);
            const VkImage source = canvasImage(from, drawnInto, stepped).image;
            const VkImage target = canvasImage(to, drawnInto, true).image;
            const std::array<VkImageMemoryBarrier, 2> before{
                imageLayoutBarrier(source, kSampled, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
                imageLayoutBarrier(target, m_canvasWritten[to] ? kSampled : VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT)};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                                 std::uint32_t(before.size()), before.data());
            // Of one size in the layer's units, but a kept canvas is made at that size and the other
            // may be made smaller.
            const Canvas& a = m_canvases[from];
            const Canvas& b = m_canvases[to];
            if (a.width == b.width && a.height == b.height) {
                VkImageCopy copy{};
                copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.extent = {a.width, a.height, 1};
                vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            } else {
                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.srcOffsets[1] = {std::int32_t(a.width), std::int32_t(a.height), 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.dstOffsets[1] = {std::int32_t(b.width), std::int32_t(b.height), 1};
                vkCmdBlitImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                               VK_FILTER_LINEAR);
            }
            const std::array<VkImageMemoryBarrier, 2> after{
                // It may be drawn on further.
                imageLayoutBarrier(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kSampled, VK_ACCESS_TRANSFER_READ_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT),
                imageLayoutBarrier(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled, VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT)};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                 std::uint32_t(after.size()), after.data());
            m_canvasWritten[to] = 1;
        };
        // The layer into the picture it begins on, and each effect shown over it in turn.
        // An effect's steps run whole on every frame, so a kept canvas a setting changes shows the
        // change at once; one that reads its own picture reads it as it was before this time's step.
        const auto ownPicture = [&](const EffectLayer& layer, std::size_t canvas) {
            for (const Draw& draw : std::span(m_draws).subspan(layer.pictureBegin, layer.pictureEnd - layer.pictureBegin)) {
                for (const Draw::Slot& slot : draw.slots) {
                    if (slot.kind == Draw::Slot::Kind::Canvas) readable(slot.index[0]);
                }
            }
            VkClearValue clear{};
            if (layer.text) {
                const Moment at = now();
                // The words' draw, which comes after the box's.
                const Draw& words = m_draws[layer.pictureEnd - 1];
                const auto color = m_texts[*layer.text].clearColor(valueAt(words.color, at) * valueAt(words.brightness, at), at);
                std::ranges::transform(color, clear.color.float32, [](double part) { return float(part); });
            }
            onCanvas(canvas, 0, [&] {
                for (std::size_t d = layer.pictureBegin; d < layer.pictureEnd; ++d) {
                    if (drawn(m_draws[d])) issue(m_draws[d], m_draws[d].image());
                }
            }, clear);
        };
        const auto makePicture = [&](std::size_t index) {
            const EffectLayer& layer = m_effectLayers[index];
            std::uint32_t parity = layer.beginsOn();
            if (!layer.group) ownPicture(layer, layer.pictures[parity]);
            if (layer.settled) {
                onCanvas(layer.pictures[1 - parity], 0, [&] { issue(m_draws[*layer.settle], parity); });
                parity ^= 1;
            }
            for (std::size_t e = 0; e < layer.effects.size(); ++e) {
                const EffectLayer::Applied& effect = layer.effects[e];
                if (!effect.shown) continue;
                const std::uint8_t drawnInto = effect.drawnInto(m_seconds, m_timedStep);
                if (effect.keeps) m_stepped.emplace_back(index, e);
                for (const EffectLayer::Step& step : effect.steps) {
                    if (const auto* copy = std::get_if<EffectLayer::Copy>(&step.what)) {
                        copyCanvas(copy->source[parity], copy->target[parity], drawnInto, copy->stepped);
                        continue;
                    }
                    const Draw& draw = m_draws[std::get<std::size_t>(step.what)];
                    if (!drawn(draw)) continue;
                    for (const Draw::Slot& slot : draw.slots) {
                        if (slot.kind == Draw::Slot::Kind::Canvas) readable(slot.index[parity]);
                    }
                    onCanvas(draw.target[parity], drawnInto, [&] { issue(draw, draw.effectSet(parity, drawnInto)); });
                }
                if (effect.flips) parity ^= 1;
            }
            if (parity != layer.endsOn()) copyCanvas(layer.pictures[parity], layer.pictures[layer.endsOn()], 0, false);
        };

        bool begun = true;
        // The scissor is a draw's own.
        bool cut = false;
        for (const Step& step : steps) {
            const bool onTarget = step.kind == Step::Kind::Begin || step.kind == Step::Kind::Draw;
            if (!onTarget && std::exchange(begun, false)) vkCmdEndRenderPass(cmd);
            switch (step.kind) {
            case Step::Kind::Begin:
                if (std::exchange(begun, true)) vkCmdEndRenderPass(cmd);
                cut = false;
                if (step.surface) {
                    const std::size_t on = m_effectLayers[*step.surface].groupCanvas();
                    beginOwn(canvasImage(on, 0, true).framebuffer, m_canvases[on].width, m_canvases[on].height, false);
                } else {
                    begin(false, --passesLeft == 0);
                }
                break;
            case Step::Kind::Copy:
                if (step.surface) copyCanvas(m_effectLayers[*step.surface].groupCanvas(), *m_effectLayers[*step.surface].group->backdrop, 0, false);
                else copyFrame();
                break;
            case Step::Kind::Open:
                ownPicture(m_effectLayers[step.index], m_effectLayers[step.index].groupCanvas());
                break;
            case Step::Kind::Picture:
                makePicture(step.index);
                break;
            case Step::Kind::Glow:
                for (std::size_t p = 0; p < kGlowPictures; ++p) {
                    const Framing::GlowPicture& picture = framing.glow[p];
                    const Draw& draw = m_draws[m_glow->firstDraw + p];
                    ownPass(picture.image.framebuffer, picture.width, picture.height, true, [&] { issue(draw, 0); });
                }
                break;
            case Step::Kind::Draw: {
                const Draw& draw = m_draws[step.index];
                const bool cuts = landing(draw.surface).past > 0;
                if (cuts || cut) {
                    const VkRect2D scissor = cutTo(draw);
                    vkCmdSetScissor(cmd, 0, 1, &scissor);
                }
                cut = cuts;
                issue(draw, step.set);
                break;
            }
            }
        }
    }
    vkCmdEndRenderPass(cmd);
    askStill(cmd, framing);
    return kRenderedLayout;
}

} // namespace wallpaperx::we
