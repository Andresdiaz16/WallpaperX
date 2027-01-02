// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// A made-up skinned puppet's .mdl, and the shader stage and the figure the tests draw it with.

#include "tests/we_item_fixture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx::testing::puppet_file {

using we_item::u32;

// A made-up skinned puppet (docs/phase4/spec_models.md: MDLV0013, 52-byte vertices, MDLS0002, MDAT0001, MDLA0001).
// Every bone place is a move in its parent's space; a key is that move and a turn about z.
struct MdlBone {
    int parent = -1;
    std::array<float, 2> bind{};
    // The skeleton's second matrix set (the pose it starts in); when any bone has one, every bone is given one.
    std::optional<std::array<float, 2>> posed;
    // JSON, how it swings.
    std::string settings = "";
    // Mostly none has one.
    std::string name = "";
};
// A square whose middle samples the picture at (u, v), and its edges that much to either side: of one colour where that is 0.
struct MdlSquare {
    std::uint32_t bone = 0;
    float x0, y0, x1, y1, u, v;
    float du = 0, dv = 0;
};
struct MdlKey {
    float x, y, angle;
};
struct MdlAnimation {
    std::uint32_t id;
    float fps;
    std::uint32_t frames;
    // Of frame, bone.
    std::function<MdlKey(std::uint32_t, std::size_t)> key;
    // The bones it leaves to the animations beside it.
    std::vector<std::size_t> leaves = {};
    // What follows it: no events.
    std::string after = std::string(4, '\0');
    // The two numbers that are zero in every file seen: after its id, and after how many frames it has.
    std::array<std::uint32_t, 2> zeros = {0, 0};
};
// The versions of the file and its animations; `always`: with a section of animations though there are none.
struct MdlForm {
    std::string mesh = "MDLV0013", animations = "MDLA0001";
    bool always = false;
    // What is zero in every file seen on either side of the pose the bones stand in.
    std::string beforePose = std::string(2, '\0'), afterPose = std::string(10, '\0');
};
struct MdlAttachment {
    std::string name;
    std::uint16_t bone;
    std::array<float, 2> place;
};

inline void putFloat(std::string& out, float v) { u32(out, std::bit_cast<std::uint32_t>(v)); }

inline void putMove(std::string& out, std::array<float, 2> move)
{
    for (int i = 0; i < 16; ++i) putFloat(out, i == 12 ? move[0] : i == 13 ? move[1] : (i % 5 == 0 ? 1.f : 0.f));
}

inline std::string puppetFile(const std::vector<MdlBone>& bones, const std::vector<MdlSquare>& squares,
                       const std::vector<MdlAnimation>& animations, const std::vector<MdlAttachment>& attachments, const MdlForm& form = {})
{
    const auto u16 = [](std::string& out, std::uint16_t v) { out += {char(v & 0xff), char(v >> 8)}; };
    const auto section = [](std::string& out, const std::string& tag, const std::string& body) {
        out += tag;
        out += '\0';
        u32(out, std::uint32_t(out.size() + 4 + body.size()));
        out += body;
    };
    std::string out = form.mesh + '\0';
    for (const std::uint32_t head : {0x01800009u, 1u, 1u}) u32(out, head);
    out += std::string("m") + '\0';
    u32(out, 0);
    std::string vertices, indices;
    std::uint16_t base = 0;
    for (const MdlSquare& s : squares) {
        for (const auto& [x, y] : {std::pair{s.x0, s.y0}, std::pair{s.x1, s.y0}, std::pair{s.x1, s.y1}, std::pair{s.x0, s.y1}}) {
            for (const float n : {x, y, 0.f}) putFloat(vertices, n);
            for (const std::uint32_t b : {s.bone, 0u, 0u, 0u}) u32(vertices, b);
            for (const float w : {1.f, 0.f, 0.f, 0.f}) putFloat(vertices, w);
            for (const float n : {x == s.x0 ? s.u - s.du : s.u + s.du, y == s.y0 ? s.v + s.dv : s.v - s.dv}) putFloat(vertices, n);
        }
        for (const int i : {0, 1, 2, 0, 2, 3}) u16(indices, std::uint16_t(base + i));
        base = std::uint16_t(base + 4);
    }
    u32(out, std::uint32_t(vertices.size()));
    out += vertices;
    u32(out, std::uint32_t(indices.size()));
    out += indices;

    std::string skeleton;
    u32(skeleton, std::uint32_t(bones.size()));
    for (const MdlBone& bone : bones) {
        skeleton += bone.name + '\0';
        u32(skeleton, 1);
        u32(skeleton, std::uint32_t(bone.parent));
        u32(skeleton, 64);
        putMove(skeleton, bone.bind);
        skeleton += bone.settings + '\0';
    }
    const bool posed = std::ranges::any_of(bones, [](const MdlBone& b) { return b.posed.has_value(); });
    skeleton += form.beforePose + char(posed ? 1 : 0);
    if (posed) {
        for (const MdlBone& bone : bones) putMove(skeleton, bone.posed.value_or(bone.bind));
    }
    skeleton += form.afterPose;
    section(out, "MDLS0002", skeleton);

    if (!attachments.empty()) {
        std::string body;
        u16(body, std::uint16_t(attachments.size()));
        for (const MdlAttachment& a : attachments) {
            u16(body, a.bone);
            body += a.name + '\0';
            putMove(body, a.place);
        }
        section(out, "MDAT0001", body);
    }
    if (!animations.empty() || form.always) {
        std::string body;
        u32(body, std::uint32_t(animations.size()));
        for (const MdlAnimation& a : animations) {
            u32(body, a.id);
            u32(body, a.zeros[0]);
            body += std::string("a\0loop\0", 7);
            if (form.mesh < "MDLV0013") u32(body, std::uint32_t(a.fps));
            else putFloat(body, a.fps);
            for (const std::uint32_t n : {a.frames, a.zeros[1], std::uint32_t(bones.size())}) u32(body, n);
            for (std::size_t bone = 0; bone < bones.size(); ++bone) {
                u32(body, std::ranges::contains(a.leaves, bone) ? 1 : 0);
                u32(body, (a.frames + 1) * 36);
                for (std::uint32_t frame = 0; frame <= a.frames; ++frame) {
                    const MdlKey k = a.key(frame, bone);
                    for (const float n : {k.x, k.y, 0.f, 0.f, 0.f, k.angle, 1.f, 1.f, 1.f}) putFloat(body, n);
                }
            }
            body += a.after;
        }
        section(out, form.animations, body);
    }
    return out + '\0';
}

// Bends the mesh by its bones, one weight a vertex, as the install's image shaders do under SKINNING.
inline constexpr const char* kSkinnedVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
#if SKINNING
uniform mat4x3 g_Bones[BONECOUNT];
attribute uvec4 a_BlendIndices;
attribute vec4 a_BlendWeights;
#endif
varying vec2 v_TexCoord;
void main() {
#if SKINNING
    vec3 position = mul(vec4(a_Position, 1.0), g_Bones[a_BlendIndices.x]) * a_BlendWeights.x;
#else
    vec3 position = a_Position;
#endif
    gl_Position = mul(vec4(position, 1.0), g_ModelViewProjectionMatrix);
    v_TexCoord = a_TexCoord;
}
)";

// Part A on bone 0, units x -20..-10; part B on bone 1, x 10..20; both y -5..5. Bone 0 stands at x -15 and bone 1 at x 15
// from it, so bone 1 turns B about the layer's middle.
inline std::vector<MdlSquare> figureSquares(float bx0 = 10, float bx1 = 20)
{
    return {{0, -20, -5, -10, 5, 0.25f, 0.25f}, {1, bx0, -5, bx1, 5, 0.75f, 0.25f}};
}

// Bone 1 turned by `angle(frame)`, bone 0 at its bind place.
inline MdlAnimation turning(std::uint32_t id, float fps, std::uint32_t frames, std::function<float(std::uint32_t)> angle)
{
    return {id, fps, frames, [angle](std::uint32_t frame, std::size_t bone) {
                return bone == 0 ? MdlKey{-15, 0, 0} : MdlKey{15, 0, angle(frame)};
            }};
}

inline const std::vector<MdlBone> kFigureBones = {{-1, {-15, 0}, {}}, {0, {15, 0}, {}}};

}  // namespace wallpaperx::testing::puppet_file
