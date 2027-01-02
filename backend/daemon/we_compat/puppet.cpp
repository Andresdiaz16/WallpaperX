// SPDX-License-Identifier: GPL-3.0-or-later

#include "puppet.h"

#include "byte_cursor.h"
#include "puppet_swing.h"
#include "scene.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <limits>

namespace wallpaperx::we {

namespace {

using Fail = std::unexpected<std::string>;

// Where a vertex's parts lie in it, by the format number the file gives (spec_models.md, "Vertex layouts").
struct Layout {
    std::size_t stride = 0;
    // The bone indices, and the weights after them; nothing for a mesh without.
    std::optional<std::size_t> skin;
};

std::optional<Layout> layoutOf(std::uint32_t format)
{
    switch (format) {
    case 0x00000009: return Layout{20, std::nullopt};
    case 0x0000000F: return Layout{48, std::nullopt};
    case 0x01800009: return Layout{52, 12};
    case 0x0180000F: return Layout{80, 40};
    case 0x0181000E: return Layout{84, 44};
    default: return std::nullopt;
    }
}

std::optional<std::uint8_t> u8(ByteCursor& read)
{
    const auto byte = read.take(1);
    return byte ? std::optional(std::uint8_t(byte->front())) : std::nullopt;
}

std::optional<std::uint16_t> u16(ByteCursor& read)
{
    const auto bytes = read.take(2);
    if (!bytes) return std::nullopt;
    return std::uint16_t(std::uint8_t((*bytes)[0]) | std::uint8_t((*bytes)[1]) << 8);
}

std::optional<PuppetMatrix> matrix(ByteCursor& read)
{
    PuppetMatrix out{};
    for (double& number : out) {
        const auto value = read.f32();
        if (!value || !std::isfinite(*value)) return std::nullopt;
        number = *value;
    }
    return out;
}

// A place in a parent's space: a last row of 0, 0, 0, 1, made exact. Nothing draws with that row (a bone reaches the
// shader as a mat4x3), so the margin only has to tell rounding from a matrix that is no place at all.
std::optional<PuppetMatrix> place(ByteCursor& read)
{
    auto out = matrix(read);
    if (!out) return std::nullopt;
    for (const int at : {3, 7, 11, 15}) {
        const double exact = at == 15 ? 1 : 0;
        if (!(std::abs((*out)[at] - exact) <= 1e-3)) return std::nullopt;
        (*out)[at] = exact;
    }
    return out;
}

bool anySet(std::optional<std::string_view> bytes)
{
    return bytes && std::ranges::any_of(*bytes, [](char c) { return c != 0; });
}

// INFERRED: zeros in every file seen, and the only room in them for blend rules and inverse kinematics.
void tellOfReaching(UnmetList& unmet, std::string_view what)
{
    unmet.add(Unmet::Kind::Key, Unmet::Shows::Seen, what, {}, NotDrawnKind::Reaching);
}

// `version` is the section's: from 2 on, the bones may be followed by the pose they stand in (spec_models.md, "Skeleton
// section").
std::expected<std::vector<PuppetBone>, std::string> skeleton(std::string_view body, unsigned version, UnmetList& unmet)
{
    ByteCursor read(body);
    const auto count = read.u32();
    if (!count || *count == 0 || *count > kMaxPuppetBones) return Fail(std::format("its skeleton has no bones or more than {}", kMaxPuppetBones));
    std::vector<PuppetBone> out;
    // Each bone's place at rest in the mesh's space.
    std::vector<PuppetMatrix> world;
    bool leftOut = false, reaches = false;
    for (std::uint32_t i = 0; i < *count; ++i) {
        const auto name = read.text();
        if (!name) return Fail(std::format("bone {} has no name", i));
        read.u32();
        const auto parent = read.i32();
        const auto bytes = read.u32();
        if (!parent || *parent < -1 || *parent >= std::int32_t(i)) return Fail(std::format("bone {}'s parent is not an earlier bone", i));
        if (bytes != 64u) return Fail(std::format("bone {}'s matrix is not 64 bytes", i));
        const auto bind = place(read);
        if (!bind) return Fail(std::format("bone {}'s matrix is not a place: 16 numbers, the last row 0, 0, 0, 1", i));
        const auto settings = read.text();
        if (!settings) return Fail(std::format("bone {}'s settings do not end", i));
        BoneSettings swings = readBoneSettings(*settings);
        leftOut = leftOut || swings.leftOut;
        reaches = reaches || swings.reaches;
        const std::optional<std::size_t> above = *parent < 0 ? std::nullopt : std::optional(std::size_t(*parent));
        world.push_back(above ? product(world[*above], *bind) : *bind);
        const auto unbound = affineInverse(world.back());
        if (!unbound) return Fail(std::format("bone {}'s place at rest cannot be undone, which bending its mesh takes", i));
        out.push_back({above, *bind, *bind, *unbound, std::move(swings.swing), std::string(*name)});
    }
    if (leftOut || swingPlan(out).leftOut) unmet.add(Unmet::Kind::Key, Unmet::Shows::Seen, "bone physics", {}, NotDrawnKind::Swinging);
    if (reaches) tellOfReaching(unmet, "inverse kinematics");
    if (version < 2) return out;
    const bool before = anySet(read.take(2));
    if (u8(read).value_or(0) != 0) {
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto posed = place(read);
            if (!posed) return Fail(std::format("bone {}'s pose is not a place: 16 numbers, the last row 0, 0, 0, 1", i));
            out[i].posed = *posed;
        }
    }
    if (anySet(read.take(8)) || before) tellOfReaching(unmet, "unread bytes after its bones");
    return out;
}

std::expected<std::vector<PuppetAttachment>, std::string> attachments(std::string_view body, std::size_t bones)
{
    ByteCursor read(body);
    const auto count = u16(read);
    if (!count || *count > kMaxPuppetAttachments) return Fail(std::format("it has more than {} attachments", kMaxPuppetAttachments));
    std::vector<PuppetAttachment> out;
    for (std::uint16_t i = 0; i < *count; ++i) {
        const auto bone = u16(read);
        const auto name = read.text();
        const auto place = matrix(read);
        if (!place || !name || !bone) return Fail(std::format("attachment {} does not read", i));
        if (*bone >= bones) return Fail(std::format("attachment {} names a bone it does not have", i));
        out.push_back({std::string(*name), *bone, *place});
    }
    return out;
}

// A second pose of the skeleton: its byte count, then a matrix for each bone.
bool editorPose(std::string_view body, std::size_t bones)
{
    ByteCursor read(body);
    return bones > 0 && read.u32() == bones * 64 && body.size() == 4 + bones * 64;
}

// `version` is the section's: the later, the more follows each animation. `wholeFps`: their frames a second are whole numbers, as version 12 has them.
std::expected<std::vector<PuppetAnimation>, std::string> animations(std::string_view body, unsigned version, bool wholeFps, std::size_t bones, bool& morphs, UnmetList& unmet)
{
    if (bones == 0) return Fail("it has animations but no skeleton");
    ByteCursor read(body);
    const auto count = read.u32();
    if (!count || *count > kMaxPuppetAnimations) return Fail(std::format("it has more than {} animations", kMaxPuppetAnimations));
    std::vector<PuppetAnimation> out;
    // Those read whole, and whether one has bytes that are not understood: where the next starts is then a guess.
    std::size_t whole = 0;
    bool unread = false;
    for (std::uint32_t a = 0; a < *count; ++a) {
        if (version != 1 && (version < 3 || version > 6)) return Fail(std::format("its animations are of version {}, which WallpaperX does not read", version));
        const auto refuse = [&](std::string_view what) -> std::expected<std::vector<PuppetAnimation>, std::string> {
            if (!unread) return Fail(std::format("animation {} {}", a, what));
            out.resize(whole);
            return std::move(out);
        };
        const auto skip = [&](std::size_t bytes) {
            if (!anySet(read.take(bytes))) return;
            if (!unread) tellOfReaching(unmet, "unread bytes of an animation");
            unread = true;
        };
        PuppetAnimation& made = out.emplace_back();
        const auto id = read.u32();
        skip(4);
        const auto name = read.text();
        const auto mode = read.text();
        const auto fps = wholeFps ? read.u32().transform([](std::uint32_t n) { return float(n); }) : read.f32();
        const auto frames = read.u32();
        skip(4);
        const auto tracks = read.u32();
        if (!id || !fps || !frames || !tracks || !name || !mode) return refuse("does not read");
        if (*tracks != bones) return refuse(std::format("has {} tracks for {} bones", *tracks, bones));
        if (!(*fps >= kMinAnimationFps && *fps <= kMaxAnimationFps)) return refuse(std::format("plays outside {} to {} frames a second", kMinAnimationFps, kMaxAnimationFps));
        made.id = *id;
        made.name = std::string(*name);
        if (*mode != "single" && *mode != "loop") unmet.add(Unmet::Kind::Word, Unmet::Shows::Seen, std::format("puppet animation mode {}", *mode), {}, NotDrawnKind::Puppet);
        made.mode = *mode == "single" ? PlayMode::Single : PlayMode::Loop;
        made.fps = *fps;
        made.frames = *frames;
        const std::size_t keys = std::size_t(*frames) + 1;
        // Each track is 8 bytes and 36 a key, so this many cannot be there.
        if (8 + keys * 36 > read.remaining() / bones) return refuse("has more frames than its bytes hold");
        made.keys.resize(keys * bones);
        for (std::size_t bone = 0; bone < bones; ++bone) {
            if (read.u32() == 0u) made.moves.push_back(bone);
            if (read.u32() != std::uint32_t(keys * 36)) return refuse(std::format("track {} is not of its {} frames", bone, keys));
            for (std::size_t frame = 0; frame < keys; ++frame) {
                BonePose& pose = made.keys[frame * bones + bone];
                for (auto* part : {&pose.position, &pose.angles, &pose.scale}) {
                    for (double& number : *part) {
                        const auto value = read.f32();
                        if (!value || !std::isfinite(*value)) return refuse(std::format("track {} holds a number that is not one", bone));
                        number = *value;
                    }
                }
            }
        }
        whole = out.size();
        // What follows each animation (spec_models.md, "Animation section").
        if (version >= 3) skip(5);
        if (version == 4 || version == 5) skip(1);
        if (version == 6 && u8(read).value_or(0) != 0) {
            morphs = true;
            const auto groups = read.u32();
            if (!groups || *groups > body.size()) return refuse("has morph tracks that do not read");
            for (std::uint32_t g = 0; g < *groups; ++g) {
                read.take(8);
                const auto bytes = read.u32();
                if (!bytes || !read.take(*bytes)) return refuse("has morph tracks that do not read");
            }
        }
        // INFERRED: the least and the most of where it takes the mesh, as the one file that has them reads.
        if (version >= 5) read.take(24);
        if (version == 6) skip(1);
        // The rest of it only leads to the next.
        if (a + 1 == *count) break;
        const auto events = read.u32();
        if (!events) return refuse("does not end");
        // Each a time and its JSON, for scripts, which are not told of them.
        for (std::uint32_t e = 0; e < *events; ++e) {
            if (!read.u32() || !read.text()) return refuse("has events that do not read");
        }
    }
    return out;
}

} // namespace

const PuppetAnimation* Puppet::animation(std::uint32_t id) const
{
    const auto found = std::ranges::find(animations, id, &PuppetAnimation::id);
    return found == animations.end() ? nullptr : &*found;
}

const PuppetAttachment* Puppet::attachment(std::string_view name) const
{
    const auto found = std::ranges::find(attachments, name, &PuppetAttachment::name);
    return found == attachments.end() ? nullptr : &*found;
}

std::expected<Puppet, std::string> readPuppet(std::string_view mdl)
{
    ByteCursor read(mdl);
    const std::optional<unsigned> magic = versionTag(read, "MDLV");
    if (!magic) return Fail("it is not a puppet mesh");
    const unsigned version = *magic;
    if (version < 12 || version > 23) return Fail(std::format("it is of version {}, which WallpaperX does not read", version));
    std::optional<std::uint32_t> format = read.u32();
    read.take(8);
    if (!read.text() || !read.take(version >= 17 ? 28 : 4)) return Fail("its header does not read");
    if (version >= 16) format = read.u32();
    const auto layout = layoutOf(format.value_or(0));
    if (!layout) return Fail(std::format("its vertices are of a layout WallpaperX does not read ({:#x})", format.value_or(0)));
    const auto vertexBytes = read.u32();
    const auto vertices = read.take(vertexBytes.value_or(0));
    const auto indexBytes = read.u32();
    const auto indices = read.take(indexBytes.value_or(0));
    if (!vertices || !indices) return Fail("its mesh is cut short");
    const std::size_t count = vertices->size() / layout->stride;
    if (vertices->size() % layout->stride != 0 || count == 0 || count > std::size_t(std::numeric_limits<std::uint16_t>::max()) + 1) {
        return Fail("its vertices are not a whole number of them, or too many");
    }
    if (indices->size() % 6 != 0 || indices->empty()) return Fail("its indices are not a list of triangles");
    if (version >= 23) {
        // Lists of the editor's own (spec_models.md, "Version-23 index ranges"), which the drawing does not need.
        if (u8(read).value_or(0) != 0) {
            const auto lists = read.u32();
            if (!lists) return Fail("its mesh's extra lists are cut short");
            for (std::uint32_t i = 0; i < *lists; ++i) {
                const auto bytes = read.u32();
                if (!bytes || !read.take(*bytes)) return Fail("its mesh's extra lists are cut short");
            }
        }
        if (u8(read).value_or(0) != 0) {
            const auto bytes = read.u32();
            if (!bytes || !read.take(*bytes)) return Fail("its index ranges are cut short");
        }
        if (!read.take(4)) return Fail("its mesh is cut short");
    }

    Puppet out;
    out.vertices.resize(count);
    for (std::size_t v = 0; v < count; ++v) {
        ByteCursor at(vertices->substr(v * layout->stride, layout->stride));
        PuppetVertex& made = out.vertices[v];
        for (float& number : made.position) number = at.f32().value_or(0);
        ByteCursor uv(vertices->substr(v * layout->stride + layout->stride - 8, 8));
        for (float& number : made.texCoord) number = uv.f32().value_or(0);
        if (layout->skin) {
            ByteCursor skin(vertices->substr(v * layout->stride + *layout->skin, 32));
            for (std::uint32_t& bone : made.bones) bone = skin.u32().value_or(0);
            for (float& weight : made.weights) weight = skin.f32().value_or(0);
        }
        const auto finite = [](const auto& numbers) { return std::ranges::all_of(numbers, [](float n) { return std::isfinite(n); }); };
        if (!finite(made.position) || !finite(made.texCoord) || !finite(made.weights)) return Fail(std::format("vertex {} holds a number that is not one", v));
    }
    ByteCursor triangles(*indices);
    out.indices.resize(indices->size() / 2);
    for (std::uint16_t& index : out.indices) {
        index = u16(triangles).value_or(0);
        if (index >= count) return Fail("a triangle names a vertex it does not have");
    }

    // The sections, each giving where it ends; what follows the last is zeros. They are found first and read after, as one
    // refers to another that may come after it.
    struct Section {
        // Its tag's eight characters.
        std::string_view name;
        unsigned version = 0;
        std::string_view body;
    };
    std::optional<Section> bonesSection, attachmentsSection, animationsSection;
    std::vector<Section> editorPoses;
    bool morphs = false;
    const auto named = [](const Section& section) {
        std::string name(section.name);
        std::ranges::replace_if(name, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)); }, '?');
        return std::format("its section {}", name);
    };
    while (read.remaining() >= 13 && mdl.substr(read.position(), 2) == "MD") {
        const std::size_t start = read.position();
        const auto raw = read.take(9);
        const auto end = read.u32();
        if (!raw || raw->back() != '\0' || !end || *end <= start + 13 || *end > mdl.size()) return Fail("a section of it does not read");
        read.take(*end - read.position());
        const std::string_view kind = raw->substr(0, 4);
        Section section{raw->substr(0, 8), 0, mdl.substr(start + 13, *end - start - 13)};
        const bool skeletal = kind == "MDLS" || kind == "MDAT" || kind == "MDLA" || kind == "MDLE";
        // Those of a mesh without bone weights are not read (below), so nothing in them refuses it.
        if (skeletal && !layout->skin) continue;
        if (skeletal || kind == "MDMP") {
            ByteCursor tag(*raw);
            const auto version = versionTag(tag, kind);
            if (!version) return Fail(std::format("its {} section's tag does not read", kind));
            section.version = *version;
        } else {
            out.leftOut.push_back(named(section));
            continue;
        }
        std::optional<Section>* single = kind == "MDLS"   ? &bonesSection
                                         : kind == "MDAT" ? &attachmentsSection
                                         : kind == "MDLA" ? &animationsSection
                                                          : nullptr;
        if (single != nullptr) {
            if (*single) return Fail(std::format("it has two {} sections", kind));
            *single = section;
        } else if (kind == "MDMP") {
            morphs = true;
        } else {
            editorPoses.push_back(section);
        }
    }
    if (bonesSection) {
        auto bones = skeleton(bonesSection->body, bonesSection->version, out.unmet);
        if (!bones) return Fail(std::move(bones.error()));
        out.bones = std::move(*bones);
    }
    if (attachmentsSection) {
        auto places = attachments(attachmentsSection->body, out.bones.size());
        if (!places) return Fail(std::move(places.error()));
        out.attachments = std::move(*places);
    }
    if (animationsSection) {
        auto played = animations(animationsSection->body, animationsSection->version, version < 13, out.bones.size(), morphs, out.unmet);
        if (!played) return Fail(std::move(played.error()));
        out.animations = std::move(*played);
    }
    for (const Section& pose : editorPoses) {
        // Not drawn, and nothing drawn misses it (spec_models.md, "Editor pose section").
        if (!editorPose(pose.body, out.bones.size())) out.leftOut.push_back(named(pose));
    }
    if (morphs) out.leftOut.insert(out.leftOut.begin(), "morph shapes");

    for (PuppetVertex& vertex : out.vertices) {
        if (out.bones.empty()) {
            vertex.bones = {};
            vertex.weights = {1, 0, 0, 0};
            continue;
        }
        if (std::ranges::any_of(vertex.bones, [&](std::uint32_t bone) { return bone >= out.bones.size(); })) {
            return Fail("a vertex names a bone it does not have");
        }
        // One weighted to no bone would collapse onto the middle of the mesh: it keeps to its first bone instead.
        float sum = 0;
        for (float weight : vertex.weights) sum += weight;
        if (!(sum > 0)) vertex.weights = {1, 0, 0, 0};
    }
    return out;
}

PuppetMatrix product(const PuppetMatrix& a, const PuppetMatrix& b)
{
    PuppetMatrix out{};
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            double sum = 0;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = sum;
        }
    }
    return out;
}

PuppetMatrix translationMatrix(double x, double y, double z) { return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1}; }

PuppetMatrix scalingMatrix(double x, double y, double z) { return {x, 0, 0, 0, 0, y, 0, 0, 0, 0, z, 0, 0, 0, 0, 1}; }

PuppetMatrix rotationMatrix(int axis, double radians)
{
    PuppetMatrix m = scalingMatrix(1, 1, 1);
    const int a = (axis + 1) % 3;
    const int b = (axis + 2) % 3;
    const double c = std::cos(radians);
    const double s = std::sin(radians);
    m[a * 4 + a] = c;
    m[a * 4 + b] = s;
    m[b * 4 + a] = -s;
    m[b * 4 + b] = c;
    return m;
}

PuppetMatrix poseMatrix(const Pose& pose)
{
    PuppetMatrix m = translationMatrix(pose.position[0], pose.position[1], pose.position[2]);
    for (const int axis : {2, 1, 0}) m = product(m, rotationMatrix(axis, pose.angles[std::size_t(axis)]));
    return product(m, scalingMatrix(pose.scale[0], pose.scale[1], pose.scale[2]));
}

std::optional<PuppetMatrix> affineInverse(const PuppetMatrix& m)
{
    const auto at = [&](int r, int c) { return m[c * 4 + r]; };
    const double c00 = at(1, 1) * at(2, 2) - at(1, 2) * at(2, 1);
    const double c01 = at(1, 2) * at(2, 0) - at(1, 0) * at(2, 2);
    const double c02 = at(1, 0) * at(2, 1) - at(1, 1) * at(2, 0);
    const double det = at(0, 0) * c00 + at(0, 1) * c01 + at(0, 2) * c02;
    if (!(std::abs(det) > 1e-12) || !std::isfinite(det)) return std::nullopt;
    PuppetMatrix out{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const auto set = [&](int r, int c, double value) { out[c * 4 + r] = value / det; };
    set(0, 0, c00);
    set(1, 0, c01);
    set(2, 0, c02);
    set(0, 1, at(0, 2) * at(2, 1) - at(0, 1) * at(2, 2));
    set(1, 1, at(0, 0) * at(2, 2) - at(0, 2) * at(2, 0));
    set(2, 1, at(0, 1) * at(2, 0) - at(0, 0) * at(2, 1));
    set(0, 2, at(0, 1) * at(1, 2) - at(0, 2) * at(1, 1));
    set(1, 2, at(0, 2) * at(1, 0) - at(0, 0) * at(1, 2));
    set(2, 2, at(0, 0) * at(1, 1) - at(0, 1) * at(1, 0));
    for (int r = 0; r < 3; ++r) out[12 + r] = -(out[r] * m[12] + out[4 + r] * m[13] + out[8 + r] * m[14]);
    // A finite determinant can still leave a cofactor past the double range.
    if (!std::ranges::all_of(out, [](double v) { return std::isfinite(v); })) return std::nullopt;
    return out;
}

} // namespace wallpaperx::we
