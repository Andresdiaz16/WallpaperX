// SPDX-License-Identifier: GPL-2.0-or-later

#include "scene_renderer.h"

#include "daemon/log_escape.h"
#include "daemon/we_compat/scene_values.h"

#include "renderers/cover_crop.h"
#include "vulkan/gpu_fault.h"
#include "vulkan/image_barrier.h"
#include "vulkan/offscreen.h"
#include "vulkan/shader_module.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace wallpaperx::we {

namespace {

constexpr const char* kComponent = "SceneRenderer";
constexpr VkImageLayout kSampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkImageLayout kAttachment = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr const char* kFrameTarget = "_rt_FullFrameBuffer";
constexpr std::uint32_t kSlots = shader_layout::kTextureSlots;

// The vertex inputs every quad supplies, by the names shaders bind them by.
struct Vertex {
    float position[3];
    float texCoord[2];
    float color[4];
};
struct Input {
    const char* name;
    std::uint32_t offset;
    std::uint8_t components;
};
constexpr Input kInputs[] = {
    {"a_Position", offsetof(Vertex, position), 3},
    {"a_TexCoord", offsetof(Vertex, texCoord), 2},
    {"a_Color", offsetof(Vertex, color), 4},
};
constexpr std::uint32_t kQuadVertices = 4;

// Column-major, as GLSL holds a mat4.
using Mat4 = std::array<double, 16>;

Mat4 identity() { return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; }

Mat4 operator*(const Mat4& a, const Mat4& b)
{
    Mat4 out{};
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            double sum = 0;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = sum;
        }
    }
    return out;
}

Mat4 translationMatrix(double x, double y, double z)
{
    Mat4 m = identity();
    m[12] = x;
    m[13] = y;
    m[14] = z;
    return m;
}

Mat4 scalingMatrix(double x, double y, double z)
{
    Mat4 m = identity();
    m[0] = x;
    m[5] = y;
    m[10] = z;
    return m;
}

Mat4 rotationMatrix(int axis, double radians)
{
    Mat4 m = identity();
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

// About axis 0 (x), 1 (y) or 2 (z), counter-clockwise looking down the axis.
Transform rotation(int axis, double radians) { return {rotationMatrix(axis, radians), rotationMatrix(axis, -radians)}; }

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
    Model,
    ModelInverse,
    ViewProjection,
    ViewProjectionInverse,
    Identity,
    NormalModel,
    FrameRotation,
    FrameTranslation,
    Resolution,
    TexelSize,
    Screen,
    Pointer,
    Time,
    Color4,
    Color,
    Alpha,
    Brightness,
};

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
    if (name == "g_ModelViewProjectionMatrix" || name == "g_EffectModelViewProjectionMatrix") return Role::Mvp;
    if (name == "g_ModelViewProjectionMatrixInverse" || name == "g_EffectModelViewProjectionMatrixInverse") return Role::MvpInverse;
    if (name == "g_ModelMatrix" || name == "g_AltModelMatrix") return Role::Model;
    if (name == "g_ModelMatrixInverse") return Role::ModelInverse;
    if (name == "g_ViewProjectionMatrix" || name == "g_AltViewProjectionMatrix") return Role::ViewProjection;
    if (name == "g_ViewProjectionMatrixInverse") return Role::ViewProjectionInverse;
    if (name == "g_EffectTextureProjectionMatrix" || name == "g_EffectTextureProjectionMatrixInverse") return Role::Identity;
    if (name == "g_NormalModelMatrix" || name == "g_AltNormalModelMatrix") return Role::NormalModel;
    if (name == "g_Texture0Rotation") return Role::FrameRotation;
    if (name == "g_Texture0Translation") return Role::FrameTranslation;
    if (resolutionSlot(name)) return Role::Resolution;
    if (name == "g_TexelSize") return Role::TexelSize;
    if (name == "g_Screen") return Role::Screen;
    if (name == "g_PointerPosition" || name == "g_ParallaxPosition") return Role::Pointer;
    if (name == "g_Time") return Role::Time;
    if (name == "g_Color4") return Role::Color4;
    if (name == "g_Color") return Role::Color;
    if (name == "g_UserAlpha" || name == "g_Alpha") return Role::Alpha;
    if (name == "g_Brightness") return Role::Brightness;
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

std::string shown(std::string_view name) { return sanitizeForLog(name, 256); }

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
};
Corners corners(Alignment alignment, double w, double h)
{
    double x0 = -w / 2;
    double y0 = -h / 2;
    switch (alignment) {
    case Alignment::Left:
    case Alignment::TopLeft:
    case Alignment::BottomLeft:
        x0 = 0;
        break;
    case Alignment::Right:
    case Alignment::TopRight:
    case Alignment::BottomRight:
        x0 = -w;
        break;
    case Alignment::Center:
    case Alignment::Top:
    case Alignment::Bottom:
        break;
    }
    switch (alignment) {
    case Alignment::Top:
    case Alignment::TopLeft:
    case Alignment::TopRight:
        y0 = -h;
        break;
    case Alignment::Bottom:
    case Alignment::BottomLeft:
    case Alignment::BottomRight:
        y0 = 0;
        break;
    case Alignment::Center:
    case Alignment::Left:
    case Alignment::Right:
        break;
    }
    return {x0, y0, x0 + w, y0 + h};
}

struct BufferGuard {
    Device& device;
    AllocatedBuffer& buffer;
    ~BufferGuard()
    {
        if (device.safeToFree("a scene texture's staging buffer", device.lastSubmission())) device.memory().destroyBuffer(buffer);
    }
};

} // namespace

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
    // When each frame of a timed table of several frames ends, from the table's start; empty for any
    // other texture, which shows its first frame throughout.
    std::vector<double> frameEnds;

    // The frame shown at `seconds`, and how long it still is.
    struct Showing {
        std::size_t frame = 0;
        double left = 0;
    };
    // Only with frameEnds.
    Showing showing(double seconds) const
    {
        const double inLoop = std::fmod(seconds, frameEnds.back());
        const auto next = std::ranges::upper_bound(frameEnds, inLoop);
        const std::size_t frame = std::min(std::size_t(next - frameEnds.begin()), frameEnds.size() - 1);
        return {frame, frameEnds[frame] - inLoop};
    }
    std::size_t frameAt(double seconds) const { return frameEnds.empty() ? 0 : showing(seconds).frame; }
    // When the frame shown at `seconds` gives way to the next.
    std::optional<double> nextFrame(double seconds) const
    {
        if (frameEnds.empty()) return std::nullopt;
        return seconds + std::max(showing(seconds).left, 1e-6);
    }
};

struct SceneRenderer::Compiled {
    we::Program program;
    // Per parameter of the program.
    std::vector<Role> roles;
    bool readsTime = false;
    // It scales texture coordinates to slot 0's picture within its texture itself: it is a sprite-sheet
    // program with g_Texture0Rotation. The built-in shaders declare that always and apply it only
    // as sprite sheets, so having it is not enough.
    bool placesPicture = false;
    // The parameters whose all being 0 leaves g_Time without effect; nothing when it always has one.
    std::optional<std::vector<std::uint32_t>> timeFactors;
    std::vector<std::pair<Blend, VkPipeline>> pipelines;
};

// A scene object a drawn layer is, or descends from.
struct SceneRenderer::Node {
    Resolved<Vec3> origin;
    Resolved<Vec3> scale;
    Resolved<Vec3> angles;
    Resolved<bool> visible;
    // An earlier node.
    std::optional<std::size_t> parent;
    // As pose() left it: its transform with its ancestors'.
    Transform world;
    // As showNodes() left it: whether it and its ancestors are all visible.
    mutable bool shown = true;
};

struct SceneRenderer::Draw {
    struct Slot {
        // Nothing: the frame drawn so far.
        std::optional<std::size_t> texture;
    };
    Compiled* compiled = nullptr;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::size_t node = 0;
    // Its quad; a sprite sheet with a frame reaching past its picture has one per frame instead, each
    // cut to the part inside.
    std::uint32_t firstVertex = 0;
    bool quadPerFrame = false;
    bool readsFrame = false;
    std::array<Slot, kSlots> slots{};
    // The sprite sheet in slot 0, whose frame the shader is given; nothing for a plain picture.
    const Uploaded* sheet = nullptr;
    Resolved<double> alpha;
    Resolved<double> brightness;
    Resolved<Vec3> color;
    // Per parameter of the program: which of `constants` the pass sets it by, or -1.
    std::vector<std::int32_t> constantOf;
    std::vector<Resolved<Constant>> constants;
    // Its block within one frame's uniforms, and its first descriptor set: a sprite sheet has one per
    // image of the sheet, in order.
    VkDeviceSize uniformOffset = 0;
    std::uint32_t firstSet = 0;
    // The sheet's frame, as pose() left it.
    std::size_t frame = 0;

    VkDeviceSize uniformBytes() const { return std::max<VkDeviceSize>(compiled->program.uniformBytes, 16); }
    std::uint32_t sets() const { return sheet ? std::uint32_t(sheet->views.size()) : 1; }
    // The image of slot 0's texture being shown.
    std::uint32_t image() const { return sheet ? sheet->frames->frames[frame].image : 0; }
    // The parameter's value from the pass or the shader's default; `at` for a bound or animated one.
    Values written(std::size_t parameter, const Moment& at) const
    {
        if (constantOf[parameter] >= 0) {
            const Numbers set = valueAt(constants[std::size_t(constantOf[parameter])], at);
            return set.span();
        }
        return std::span<const double>(compiled->program.parameters[parameter].defaultValue);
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

struct SceneRenderer::Framing {
    View view;
    // kUniformSlots frames' worth, each frame written to the place after the one before's.
    AllocatedBuffer uniforms;
    // The place the latest frame was written to, and the batch that last read each place.
    std::uint32_t slot = 0;
    std::array<Device::SubmitTicket, kUniformSlots> slotUse{};
    AllocatedImage frameCopy;
    VkImageView frameCopyView = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;

    std::uint32_t nextSlot() const { return (slot + 1) % kUniformSlots; }
};

// The constructor's work: what to draw, read, compiled, budgeted and uploaded.
class SceneRenderer::Builder {
public:
    Builder(SceneRenderer& r, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler)
        : r(r), m_scene(scene), m_files(files), m_compiler(compiler)
    {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(r.m_device.physicalDevice(), &properties);
        m_limits = properties.limits;
    }

    void build()
    {
        resolveObjects();
        canvas();
        for (const SceneObject& object : m_scene.objects) layer(object);
        upload();
        geometry();
        report();
    }

private:
    struct Parsed {
        std::optional<TextureFile> file;
        std::string error;
    };
    // One pass of a layer that will be drawn, before its textures are uploaded.
    struct Pending {
        const SceneObject* object = nullptr;
        const ImageObject* image = nullptr;
        const Model* model = nullptr;
        const MaterialPass* pass = nullptr;
        Compiled* compiled = nullptr;
        Blend blend = Blend::Replace;
        // Per slot: an index into m_parsed, the frame, or the placeholder.
        std::array<std::optional<std::size_t>, kSlots> parsed{};
        std::array<bool, kSlots> frame{};
    };

    void refuse(const SceneObject& object, std::string reason)
    {
        r.m_notDrawn.push_back({NotDrawn::Kind::Layer, object.id, std::move(reason)});
    }

    void resolveObjects()
    {
        for (const SceneObject& object : m_scene.objects) m_byId.emplace(object.id, &object);
    }

    // The settings as constructed, at the scene's start: for what is decided once.
    Moment start() const { return {r.m_settings, 0}; }

    // Parents first; the scene reader refuses loops.
    std::size_t node(const SceneObject& object)
    {
        if (const auto known = m_node.find(object.id); known != m_node.end()) return known->second;
        std::optional<std::size_t> parent;
        if (object.parent) parent = node(*m_byId.at(*object.parent));
        r.m_nodes.push_back({{object.origin, r.m_settings}, {object.scale, r.m_settings}, {object.angles, r.m_settings},
                             {object.visible, r.m_settings}, parent, {}, true});
        return m_node.emplace(object.id, r.m_nodes.size() - 1).first->second;
    }

    // Whether any setting or moment shows the object: it and its ancestors are not plainly hidden.
    bool canShow(const SceneObject& object)
    {
        for (const SceneObject* at = &object; at != nullptr; at = at->parent ? m_byId.at(*at->parent) : nullptr) {
            if (fixed(at->visible) && !at->visible.value) return false;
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
        auto bytes = m_files.read(*file, kMaxTextureFileBytes);
        if (!bytes) {
            parsed.error = bytes.error().reason;
        } else if (auto texture = TextureFile::parse(std::move(bytes->bytes)); !texture) {
            parsed.error = std::format("{} is not a texture it can read: {}", shown(*file), texture.error());
        } else {
            parsed.file = std::move(*texture);
        }
        m_parsed.push_back(std::move(parsed));
        m_parsedName.push_back(*file);
        m_parsedByName.emplace(name, m_parsed.size() - 1);
        return m_parsed.size() - 1;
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
        if (m_scene.clearEnabled) r.m_clearColor.emplace(m_scene.clearColor, r.m_settings);
    }

    // The layer's own size, its model's, or that of the picture its first pass draws in slot 0.
    std::optional<Vec2> layerSize(const ImageObject& image)
    {
        if (image.size) return valueAt(Resolved<Vec2>(*image.size, r.m_settings), start());
        const Model* model = modelOf(image);
        if (model == nullptr) return std::nullopt;
        if (model->size) return model->size;
        const auto material = m_scene.materials.find(model->material);
        if (material == m_scene.materials.end() || material->second.passes.empty()) return std::nullopt;
        const auto name = slotTexture(image, material->second.passes.front(), 0);
        const we::Texture* picture = name ? parsedTexture(parse(*name)) : nullptr;
        if (picture == nullptr) return std::nullopt;
        return Vec2{double(picture->pictureWidth), double(picture->pictureHeight)};
    }

    void layer(const SceneObject& object)
    {
        const auto* image = std::get_if<ImageObject>(&object.content);
        if (image == nullptr || !canShow(object)) return;
        const Model* model = modelOf(*image);
        if (model == nullptr) return;
        // A helper layer that passes on what is behind it, which only its effects change.
        if (model->passthrough || model->fullscreen) return;
        const auto material = m_scene.materials.find(model->material);
        if (material == m_scene.materials.end()) return;
        std::vector<Pending> passes;
        for (const MaterialPass& pass : material->second.passes) {
            auto pending = preparePass(object, *image, *model, pass);
            if (!pending) {
                refuse(object, std::move(pending.error()));
                return;
            }
            passes.push_back(*pending);
        }
        for (const Pending& pending : passes) m_pending.push_back(pending);
    }

    std::expected<Pending, std::string> preparePass(const SceneObject& object, const ImageObject& image, const Model& model,
                                                     const MaterialPass& pass)
    {
        Pending out{&object, &image, &model, &pass};
        std::array<std::optional<std::string>, kSlots> names{};
        std::array<bool, kSlots> userTexture{};
        for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
            names[slot] = slotTexture(image, pass, slot);
            userTexture[slot] = slot < pass.userTextures.size() && !std::holds_alternative<std::monostate>(pass.userTextures[slot]);
        }

        ProgramRequest request;
        request.shader = pass.shader;
        addCombos(request.combos, pass.combos, &request.spellings);
        if (image.instance) addCombos(request.combos, image.instance->combos, &request.spellings);
        request.symbols.blendMode = image.blendMode;
        for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
            request.boundTextures[slot] = names[slot].has_value() || userTexture[slot];
            if (!names[slot]) continue;
            if (const we::Texture* texture = parsedTexture(parse(*names[slot]))) {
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
            if (names[sampler.slot] || userTexture[sampler.slot] || sampler.defaultTexture.empty()) continue;
            if (const we::Texture* texture = parsedTexture(parse(sampler.defaultTexture))) {
                defaultFormats = defaultFormats || request.symbols.textureFormats[sampler.slot] != texture->format;
                request.symbols.textureFormats[sampler.slot] = texture->format;
            }
        }
        if (defaultFormats) {
            compiled = compile(request);
            if (!compiled) return std::unexpected(std::move(compiled.error()));
        }
        out.compiled = *compiled;
        const we::Program& program = out.compiled->program;
        if (auto why = unsupported(program)) return std::unexpected(std::move(*why));

        for (const Sampler& sampler : program.samplers) {
            const std::uint32_t slot = sampler.slot;
            std::string name;
            if (names[slot]) {
                name = *names[slot];
            } else if (userTexture[slot]) {
                return std::unexpected(std::format("its texture {} is the user's own picture or album art, not shown yet", slot));
            } else {
                name = sampler.defaultTexture;
            }
            if (name.empty()) continue;
            if (name == kFrameTarget) {
                out.frame[slot] = true;
                continue;
            }
            const auto index = parse(name);
            if (!index) {
                return std::unexpected(std::format("it reads {}, which effects draw (not drawn yet)", shown(name)));
            }
            const Parsed& parsed = m_parsed[*index];
            if (!parsed.file) return std::unexpected(parsed.error);
            const we::Texture& texture = parsed.file->texture();
            if (texture.volume()) return std::unexpected(std::format("its texture {} is a volume", shown(name)));
            for (const TextureImage& held : texture.images) {
                if (held.levels.front().width > m_limits.maxImageDimension2D ||
                    held.levels.front().height > m_limits.maxImageDimension2D) {
                    return std::unexpected(std::format("its texture {} is larger than this GPU holds", shown(name)));
                }
            }
            out.parsed[slot] = index;
        }

        const bool readsFrame = std::ranges::any_of(out.frame, [](bool f) { return f; });
        // The shader blends with the frame itself and writes the frame's own alpha back.
        out.blend = readsFrame                                  ? Blend::Replace
                    : pass.blending == Blending::Translucent ? Blend::Alpha
                    : pass.blending == Blending::Additive    ? Blend::Add
                                                             : Blend::Replace;
        return out;
    }

    std::expected<Compiled*, std::string> compile(const ProgramRequest& request)
    {
        std::string key = we::requestIdentity(request);
        if (const auto known = m_compiled.find(key); known != m_compiled.end()) return known->second;

        // Gathered here, not by the compiler, for the files the program was read from.
        const auto input = we::gatherProgramInput(m_files, request);
        auto program = input ? m_compiler.compile(*input) : std::expected<we::Program, CompileFailure>(std::unexpected(input.error()));
        std::expected<Compiled*, std::string> result;
        if (!program) {
            result = std::unexpected(
                std::format("its shader {} does not compile: {}", shown(request.shader), shown(program.error().reason)));
        } else {
            auto compiled = std::make_unique<Compiled>();
            const auto sheet = program->defines.find("SPRITESHEET");
            const bool spriteSheet = sheet != program->defines.end() && sheet->second != 0;
            compiled->program = std::move(*program);
            const auto& parameters = compiled->program.parameters;
            for (const Parameter& parameter : parameters) compiled->roles.push_back(roleOf(parameter.name));
            compiled->readsTime = std::ranges::find(compiled->roles, Role::Time) != compiled->roles.end();
            compiled->placesPicture =
                spriteSheet && std::ranges::find(compiled->roles, Role::FrameRotation) != compiled->roles.end();
            const auto installed = [&](const std::string& file) { return m_files.locate(file) == SceneFiles::Origin::Assets; };
            const bool builtIn =
                request.shader == kScrollShader && installed(input->vertex.name) && installed(input->fragment.name) &&
                std::ranges::all_of(input->includes, [&](const ProgramInput::File& include) { return installed(includeFile(include.name)); });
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

    // What this device or this stage cannot give the program.
    std::optional<std::string> unsupported(const we::Program& program) const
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
            const bool supplied = std::ranges::any_of(kInputs, [&](const Input& input) {
                return attribute.name == input.name && attribute.type.base == GlslType::Base::Float &&
                       attribute.type.columns == 1;
            });
            if (!supplied) {
                return std::format("its shader takes the vertex input {}, which only puppets and particles supply",
                                   shown(attribute.name));
            }
        }
        for (const Sampler& sampler : program.samplers) {
            if (sampler.kind != Sampler::Kind::Texture2D) {
                return std::format("its shader samples texture {} as a 3D or shadow texture, which is not drawn yet", sampler.slot);
            }
        }
        return std::nullopt;
    }

    // Budgets, then uploads every texture a pending pass samples, once each.
    void upload()
    {
        placeholder();
        std::vector<std::size_t> used;
        for (const Pending& pending : m_pending) {
            for (const auto& index : pending.parsed) {
                if (index && std::ranges::find(used, *index) == used.end()) used.push_back(*index);
            }
        }
        std::vector<const we::Texture*> textures;
        for (std::size_t index : used) textures.push_back(&m_parsed[index].file->texture());
        const bool blocks = r.m_device.textureCompressionBC();
        const BudgetPlan plan = planBudget(textures, blocks, kSceneTextureBudgetBytes);
        r.m_textureMemory.before = plan.bytesBefore;
        r.m_textureMemory.held = plan.bytes;
        if (!plan.fits) {
            throw WallpaperContentError(std::format("SceneRenderer: the scene's textures take {} even halved, more than the {} budget",
                                                    mebibytes(plan.bytes), mebibytes(kSceneTextureBudgetBytes)));
        }
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (plan.shapes[i].halvings > 0) {
                r.m_textureMemory.shrunk.push_back({shown(m_parsedName[used[i]]), plan.shapes[i].halvings,
                                                    textureShape(*textures[i], blocks, 0).bytes, plan.shapes[i].bytes});
            }
        }
        if (!r.m_textureMemory.shrunk.empty()) {
            std::string list;
            for (const Shrunk& shrunk : r.m_textureMemory.shrunk) {
                list += std::format("{}{} halved {} time{} ({} -> {})", list.empty() ? "" : ", ", shrunk.file,
                                    shrunk.halvings, shrunk.halvings == 1 ? "" : "s", mebibytes(shrunk.bytesBefore),
                                    mebibytes(shrunk.bytes));
            }
            std::fprintf(stderr, "SceneRenderer: the scene's textures take %s, more than the %s budget, so the largest "
                                 "were halved to %s: %s\n",
                         mebibytes(plan.bytesBefore).c_str(), mebibytes(kSceneTextureBudgetBytes).c_str(),
                         mebibytes(plan.bytes).c_str(), list.c_str());
        }

        std::unordered_map<std::size_t, std::size_t> uploadedIndex;
        for (std::size_t i = 0; i < used.size(); ++i) {
            uploadTexture(*m_parsed[used[i]].file, plan.shapes[i], m_parsedName[used[i]]);
            uploadedIndex.emplace(used[i], r.m_textures.size() - 1);
        }
        for (const Pending& pending : m_pending) {
            Draw draw;
            draw.compiled = pending.compiled;
            for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                if (pending.frame[slot]) {
                    draw.slots[slot].texture = std::nullopt;
                    draw.readsFrame = true;
                } else {
                    draw.slots[slot].texture = pending.parsed[slot] ? uploadedIndex.at(*pending.parsed[slot]) : 0;
                }
            }
            draw.pipeline = r.pipelineFor(*pending.compiled, pending.blend);
            r.m_readsFrame = r.m_readsFrame || draw.readsFrame;
            r.m_draws.push_back(draw);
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

    void placeholder()
    {
        TextureShape shape;
        shape.format = TextureFormat::Rgba8;
        shape.images.push_back({0, 0, {{1, 1}}});
        Uploaded& held = emplaceTexture("placeholder", std::move(shape));
        held.stored.push_back({1, 1});
        held.sampler = r.m_samplers[1];
        held.images.push_back(createImage(held.shape, 0));
        copyLevels(held.images[0].image, held.name, held.shape.format, held.shape.images[0].levels,
                   [](std::size_t) { return std::vector<std::uint8_t>(4, 0xff); });
        held.views.push_back(createView(held.images[0].image, TextureFormat::Rgba8, 1));
    }

    AllocatedImage createImage(const TextureShape& shape, std::size_t image)
    {
        const auto& levels = shape.images[image].levels;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = vkFormat(shape.format);
        info.extent = {levels.front().width, levels.front().height, 1};
        info.mipLevels = std::uint32_t(levels.size());
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        return r.m_device.memory().createImage(info, "scene-texture");
    }

    VkImageView createView(VkImage image, TextureFormat format, std::uint32_t levels)
    {
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image = image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        info.format = vkFormat(format);
        info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (const VkResult result = vkCreateImageView(r.m_device.device(), &info, nullptr, &view); result != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkCreateImageView", result);
        }
        return view;
    }

    // Every level of `image` through one staging buffer, left ready to sample. `level(i)` gives level i
    // in `format`, as textureLevelBytes() sizes it; each is copied in and dropped before the next. The
    // buffer is made only once level 0, the largest, is decoded, so the buffer and that decode's own
    // working memory (a whole picture, or a level before halving) are never held together.
    void copyLevels(VkImage image, std::string_view name, TextureFormat format, const std::vector<HeldLevel>& sizes,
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
            total += textureLevelBytes(format, sizes[i].width, sizes[i].height);
        }
        std::vector<std::uint8_t> first = level(0);
        AllocatedBuffer staging = r.m_device.memory().createBuffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, HostAccess::Write,
                                                                   "scene-texture-staging");
        BufferGuard guard{r.m_device, staging};
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            const std::vector<std::uint8_t> bytes = i == 0 ? std::move(first) : level(i);
            const VkDeviceSize end = i + 1 < copies.size() ? copies[i + 1].bufferOffset : total;
            if (bytes.size() != end - copies[i].bufferOffset) {
                throw WallpaperContentError(std::format("SceneRenderer: the texture {} decodes level {} to {} bytes, not {}",
                                                        shown(name), i, bytes.size(), end - copies[i].bufferOffset));
            }
            std::memcpy(static_cast<std::uint8_t*>(staging.mapped) + copies[i].bufferOffset, bytes.data(), bytes.size());
        }
        r.m_device.memory().flushForHostWrite(staging);
        const auto count = std::uint32_t(sizes.size());
        r.m_device.immediateSubmit([&](VkCommandBuffer cmd) {
            VkImageMemoryBarrier toCopy = imageLayoutBarrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                             0, VK_ACCESS_TRANSFER_WRITE_BIT);
            toCopy.subresourceRange.levelCount = count;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &toCopy);
            vkCmdCopyBufferToImage(cmd, staging.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, copies.data());
            VkImageMemoryBarrier toSample = imageLayoutBarrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled,
                                                               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            toSample.subresourceRange.levelCount = count;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &toSample);
        });
    }

    void uploadTexture(const TextureFile& file, const TextureShape& shape, const std::string& name)
    {
        const we::Texture& texture = file.texture();
        Uploaded& held = emplaceTexture(name, shape);
        held.pictureWidth = texture.pictureWidth;
        held.pictureHeight = texture.pictureHeight;
        held.frames = texture.frames;
        // An untimed table is a particle sheet's, which particles step through themselves; an image
        // layer has nothing to time it by.
        if (texture.frames && texture.frames->timed() && texture.frames->frames.size() > 1) {
            double end = 0;
            for (const TextureFrame& frame : texture.frames->frames) held.frameEnds.push_back(end += frame.seconds);
        }
        held.sampler = r.m_samplers[(texture.nearestFilter() ? 2 : 0) + (texture.clampToEdge() ? 1 : 0)];
        for (const TextureImage& image : texture.images) held.stored.push_back({image.levels.front().width, image.levels.front().height});
        for (std::size_t i = 0; i < texture.images.size(); ++i) {
            const auto& levels = shape.images[i].levels;
            held.images.push_back(createImage(shape, i));
            copyLevels(held.images.back().image, name, shape.format, levels, [&](std::size_t level) {
                auto decoded = heldLevel(file, shape, i, level);
                if (!decoded) {
                    throw WallpaperContentError(
                        std::format("SceneRenderer: the texture {} does not decode: {}", shown(name), decoded.error()));
                }
                return std::move(*decoded);
            });
            held.views.push_back(createView(held.images.back().image, shape.format, std::uint32_t(levels.size())));
        }
    }

    // Each pass's quads, the fields its uniforms are filled from each frame, and its place among the
    // uniforms and descriptor sets.
    void geometry()
    {
        std::vector<Vertex> vertices;
        for (std::size_t i = 0; i < m_pending.size(); ++i) {
            const Pending& pending = m_pending[i];
            Draw& draw = r.m_draws[i];
            const Uploaded* picture = draw.slots[0].texture ? r.m_textures[*draw.slots[0].texture].get() : nullptr;
            const bool hasPicture = picture != nullptr && *draw.slots[0].texture != 0;
            if (pending.image->size && !fixed(*pending.image->size)) ++m_movingSizes;
            const auto size = layerSize(*pending.image).value_or(Vec2{double(r.m_canvasWidth), double(r.m_canvasHeight)});
            const Corners at = corners(pending.image->alignment, size[0], size[1]);
            // A frame table on a program that cannot place a frame is no sheet: the program samples the
            // layer's 0..1 over the whole first image, so that is drawn, still, as any plain picture.
            if (hasPicture && pending.compiled->placesPicture && picture->frames) draw.sheet = picture;

            // The part `part` of the layer, its texture coordinates running to (u1, v1) over the whole.
            const auto quad = [&](const FramePart& part, double u1, double v1) {
                const auto vertex = [&](double u, double v) {
                    vertices.push_back({{float(at.x0 + u * (at.x1 - at.x0)), float(at.y1 - v * (at.y1 - at.y0)), 0.0f},
                                        {float(u * u1), float(v * v1)},
                                        {1.0f, 1.0f, 1.0f, 1.0f}});
                };
                vertex(part.u0, part.v0);
                vertex(part.u0, part.v1);
                vertex(part.u1, part.v0);
                vertex(part.u1, part.v1);
            };
            draw.firstVertex = std::uint32_t(vertices.size());
            if (draw.sheet) {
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

            draw.node = node(*pending.object);
            draw.alpha = {pending.image->alpha, r.m_settings};
            draw.brightness = {pending.image->brightness, r.m_settings};
            draw.color = {pending.image->color, r.m_settings};
            for (const Parameter& parameter : pending.compiled->program.parameters) {
                const auto set = parameter.material.empty() ? pending.pass->constants.end() : pending.pass->constants.find(parameter.material);
                draw.constantOf.push_back(set == pending.pass->constants.end() ? -1 : std::int32_t(draw.constants.size()));
                if (set != pending.pass->constants.end()) draw.constants.emplace_back(set->second, r.m_settings);
            }

            draw.uniformOffset = r.m_frameUniformBytes;
            r.m_frameUniformBytes += (draw.uniformBytes() + r.m_uniformAlignment - 1) / r.m_uniformAlignment * r.m_uniformAlignment;
            draw.firstSet = r.m_descriptorSets;
            r.m_descriptorSets += draw.sets();
        }
        if (vertices.empty()) return;
        const VkDeviceSize bytes = vertices.size() * sizeof(Vertex);
        r.m_vertices = r.m_device.memory().createBuffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, HostAccess::Write, "scene-quads");
        std::memcpy(r.m_vertices.mapped, vertices.data(), bytes);
        r.m_device.memory().flushForHostWrite(r.m_vertices);
    }

    // What a reader of the log would otherwise take for a fault in the drawing.
    void report() const
    {
        const auto both = [](const auto& resolved) -> std::size_t { return boundAndAnimated(resolved.field()); };
        std::size_t count = r.m_clearColor ? both(*r.m_clearColor) : 0;
        for (const Node& node : r.m_nodes) count += both(node.origin) + both(node.scale) + both(node.angles) + both(node.visible);
        for (const Draw& draw : r.m_draws) {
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

    SceneRenderer& r;
    const Scene& m_scene;
    const SceneFiles& m_files;
    const ShaderCompiler& m_compiler;
    VkPhysicalDeviceLimits m_limits{};
    std::unordered_map<std::int64_t, const SceneObject*> m_byId;
    // Each object's place in the renderer's nodes.
    std::unordered_map<std::int64_t, std::size_t> m_node;
    std::size_t m_movingSizes = 0;
    std::vector<Parsed> m_parsed;
    // The file each was read from, by index.
    std::vector<std::string> m_parsedName;
    std::unordered_map<std::string, std::size_t> m_parsedByName;
    std::unordered_map<std::string, std::expected<Compiled*, std::string>> m_compiled;
    std::vector<Pending> m_pending;
};

SceneRenderer::SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                             std::span<const Setting> settings)
    : m_device(device), m_notDrawn(we::notDrawn(scene)), m_settings(settings)
{
    m_device.assertGpuThread("SceneRenderer::SceneRenderer");
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(m_device.physicalDevice(), &properties);
    m_uniformAlignment = std::max<VkDeviceSize>(properties.limits.minUniformBufferOffsetAlignment, 16);
    try {
        createLayouts();
        Builder(*this, scene, files, compiler).build();
    } catch (...) {
        // Only uploads were submitted, and each was waited for.
        if (m_device.safeToFree("a scene's textures, pipelines and layouts, built part way")) releaseObjects();
        throw;
    }
}

SceneRenderer::~SceneRenderer()
{
    if (m_device.safeToFree("a scene's textures, pipelines, quads, uniforms and frame copies")) releaseObjects();
}

void SceneRenderer::releaseObjects() noexcept
{
    const VkDevice vk = m_device.device();
    for (auto& framing : m_framings) releaseFraming(*framing);
    m_framings.clear();
    for (auto& texture : m_textures) {
        for (VkImageView view : texture->views) {
            if (view) vkDestroyImageView(vk, view, nullptr);
        }
        for (AllocatedImage& image : texture->images) m_device.memory().destroyImage(image);
    }
    m_textures.clear();
    for (auto& compiled : m_programs) {
        for (auto& [blend, pipeline] : compiled->pipelines) vkDestroyPipeline(vk, pipeline, nullptr);
    }
    m_programs.clear();
    m_draws.clear();
    m_nodes.clear();
    m_device.memory().destroyBuffer(m_vertices);
    for (VkRenderPass& pass : m_renderPasses) {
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

void SceneRenderer::releaseFraming(Framing& framing) noexcept
{
    const VkDevice vk = m_device.device();
    if (framing.pool) vkDestroyDescriptorPool(vk, framing.pool, nullptr);
    framing.pool = VK_NULL_HANDLE;
    framing.sets.clear();
    if (framing.frameCopyView) vkDestroyImageView(vk, framing.frameCopyView, nullptr);
    framing.frameCopyView = VK_NULL_HANDLE;
    m_device.memory().destroyImage(framing.frameCopy);
    m_device.memory().destroyBuffer(framing.uniforms);
}

void SceneRenderer::createLayouts()
{
    const VkDevice vk = m_device.device();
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
    // Dynamic: a set is written once, and each frame's draw names where in the buffer its block is.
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
        pass = createOffscreenRenderPass(m_device.device(), first ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                         first ? VK_IMAGE_LAYOUT_UNDEFINED : kAttachment, last ? kRenderedLayout : kAttachment,
                                         kComponent);
    }
    return pass;
}

VkPipeline SceneRenderer::pipelineFor(Compiled& compiled, Blend blend)
{
    for (const auto& [made, pipeline] : compiled.pipelines) {
        if (made == blend) return pipeline;
    }
    const we::Program& program = compiled.program;
    const VkDevice vk = m_device.device();
    const ShaderModule vertex(vk, program.vertex, kComponent);
    const ShaderModule fragment(vk, program.fragment, kComponent);

    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vertex.get(),
                 "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragment.get(),
                 "main", nullptr};

    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    std::vector<VkVertexInputAttributeDescription> attributes;
    for (const Attribute& attribute : program.attributes) {
        for (const Input& input : kInputs) {
            if (attribute.name != input.name) continue;
            const VkFormat format = input.components == 2   ? VK_FORMAT_R32G32_SFLOAT
                                    : input.components == 3 ? VK_FORMAT_R32G32B32_SFLOAT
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
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    // Colour only: the target's alpha stays the clear's 1, so the frame shown is opaque.
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    if (blend != Blend::Replace) {
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = blend == Blend::Alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
        attachment.colorBlendOp = VK_BLEND_OP_ADD;
        attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &attachment;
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
    info.pColorBlendState = &colorBlend;
    info.pDynamicState = &dynamicState;
    info.layout = m_pipelineLayout;
    // Every split of the pass is compatible with every other: one format, one subpass.
    info.renderPass = renderPass(true, true);
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (const VkResult r = vkCreateGraphicsPipelines(vk, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline); r != VK_SUCCESS) {
        throwVkRejection("SceneRenderer: vkCreateGraphicsPipelines", r);
    }
    compiled.pipelines.emplace_back(blend, pipeline);
    return pipeline;
}

void SceneRenderer::place(const Placement& placement)
{
    if (placement.mode == PositionMode::Tile) throw std::invalid_argument("SceneRenderer: a scene cannot be tiled");
    if (!placementAllowed(placement)) throw std::invalid_argument("SceneRenderer: a zoom or offset outside what Free mode allows");
    m_placement = placement;
}

SceneRenderer::View SceneRenderer::viewFor(std::uint32_t width, std::uint32_t height, const Placement& placement) const
{
    View view{width, height};
    if (!m_readsFrame) return view;
    if (const auto region = placedRegion(placement, m_canvasWidth, m_canvasHeight, width, height)) {
        view.copyWidth = std::uint32_t(region->target.x1 - region->target.x0);
        view.copyHeight = std::uint32_t(region->target.y1 - region->target.y0);
    }
    return view;
}

std::uint64_t SceneRenderer::frameCopyBytes(std::uint32_t width, std::uint32_t height) const
{
    const View view = viewFor(width, height, m_placement);
    return std::uint64_t(view.copyWidth) * view.copyHeight * 4;
}

bool SceneRenderer::kept(const Framing& framing) const { return std::ranges::contains(m_kept, framing.view); }

void SceneRenderer::prepare(std::uint32_t width, std::uint32_t height)
{
    m_device.assertGpuThread("SceneRenderer::prepare");
    framingFor(viewFor(width, height, m_placement));
}

void SceneRenderer::keep(std::span<const View> views)
{
    m_device.assertGpuThread("SceneRenderer::keep");
    if (views.size() > kMaxViews) throw std::invalid_argument("SceneRenderer: more views than it keeps at once");
    m_kept.assign(views.begin(), views.end());
    // Waited for first, so a failed wait frees nothing the GPU may still read.
    for (const auto& framing : m_framings) {
        if (kept(*framing)) continue;
        for (const Device::SubmitTicket use : framing->slotUse) {
            if (!m_device.hasCompleted(use)) m_device.wait(use);
        }
    }
    std::erase_if(m_framings, [&](std::unique_ptr<Framing>& framing) {
        if (kept(*framing)) return false;
        releaseFraming(*framing);
        return true;
    });
}

SceneRenderer::Framing& SceneRenderer::framingFor(const View& view)
{
    for (auto& framing : m_framings) {
        if (framing->view == view) return *framing;
    }
    // Any other not kept that the GPU has finished with goes; one a pending batch still reads stays
    // until it has.
    std::erase_if(m_framings, [&](std::unique_ptr<Framing>& framing) {
        const auto done = [&](Device::SubmitTicket use) { return m_device.hasCompleted(use); };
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

    const VkDevice vk = m_device.device();
    if (!m_draws.empty()) {
        const VkDeviceSize bytes = m_frameUniformBytes * kUniformSlots;
        framing->uniforms =
            m_device.memory().createBuffer(bytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, HostAccess::Write, "scene-uniforms");
        std::memset(framing->uniforms.mapped, 0, bytes);
    }
    if (view.copyWidth != 0 && view.copyHeight != 0) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = OffscreenTargetManager::kFormat;
        info.extent = {view.copyWidth, view.copyHeight, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        framing->frameCopy = m_device.memory().createImage(info, "scene-frame-copy");
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = framing->frameCopy.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = info.format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (const VkResult r = vkCreateImageView(vk, &view, nullptr, &framing->frameCopyView); r != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkCreateImageView (frame copy)", r);
        }
    }
    if (!m_draws.empty()) {
        const std::array<VkDescriptorPoolSize, 2> sizes{
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, m_descriptorSets},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, m_descriptorSets * kSlots}};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = m_descriptorSets;
        pool.poolSizeCount = std::uint32_t(sizes.size());
        pool.pPoolSizes = sizes.data();
        if (const VkResult r = vkCreateDescriptorPool(vk, &pool, nullptr, &framing->pool); r != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkCreateDescriptorPool", r);
        }
        const std::vector<VkDescriptorSetLayout> layouts(m_descriptorSets, m_setLayout);
        framing->sets.resize(m_descriptorSets);
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = framing->pool;
        allocate.descriptorSetCount = std::uint32_t(layouts.size());
        allocate.pSetLayouts = layouts.data();
        if (const VkResult r = vkAllocateDescriptorSets(vk, &allocate, framing->sets.data()); r != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkAllocateDescriptorSets", r);
        }
        // Written once and never again, so no set the GPU is reading is ever changed: what differs
        // from frame to frame is which set a draw binds and where in the buffer its block is.
        for (const Draw& draw : m_draws) {
            for (std::uint32_t image = 0; image < draw.sets(); ++image) {
                const VkDescriptorSet set = framing->sets[draw.firstSet + image];
                const VkDescriptorBufferInfo buffer{framing->uniforms.buffer, 0, draw.uniformBytes()};
                std::array<VkDescriptorImageInfo, kSlots> images{};
                std::array<VkWriteDescriptorSet, 1 + kSlots> writes{};
                writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, shader_layout::kUniformBinding, 0, 1,
                             VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &buffer, nullptr};
                for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                    const Draw::Slot& source = draw.slots[slot];
                    if (!source.texture && framing->frameCopyView) {
                        images[slot] = {m_samplers[1], framing->frameCopyView, kSampled};
                    } else {
                        const Uploaded& texture = *m_textures[source.texture.value_or(0)];
                        images[slot] = {texture.sampler, texture.views.at(slot == 0 ? image : 0), kSampled};
                    }
                    writes[1 + slot] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, shader_layout::textureBinding(slot), 0,
                                        1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[slot], nullptr, nullptr};
                }
                vkUpdateDescriptorSets(vk, std::uint32_t(writes.size()), writes.data(), 0, nullptr);
            }
        }
    }
    m_framings.push_back(std::move(framing));
    return *m_framings.back();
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

} // namespace

bool SceneRenderer::apply(std::span<const Setting> settings)
{
    bool changed = false;
    for (const Setting& setting : settings) changed = m_settings.set(setting) || changed;
    return changed;
}

void SceneRenderer::setTime(double seconds) { m_seconds = std::isfinite(seconds) && seconds > 0 ? seconds : 0; }

// Every node's `shown` at the time and settings held: the one place that rule is, each node coming
// after its parent.
void SceneRenderer::showNodes() const
{
    const Moment at = now();
    for (const Node& node : m_nodes) node.shown = valueAt(node.visible, at) && (!node.parent || m_nodes[*node.parent].shown);
}

// Calls `field` for every value the picture is made from as the scene stands, `sheet` for every
// sprite sheet shown and `time` for every layer shown whose shader moves with g_Time. A hidden
// layer's own values are left out; what could show it is not.
template <class OnField, class OnSheet, class OnTime>
void SceneRenderer::eachSource(OnField&& field, OnSheet&& sheet, OnTime&& time) const
{
    const Moment at = now();
    showNodes();
    if (m_clearColor) field(*m_clearColor);
    for (const Node& node : m_nodes) {
        if (node.parent && !m_nodes[*node.parent].shown) continue;
        field(node.visible);
        if (!node.shown) continue;
        field(node.origin);
        field(node.scale);
        field(node.angles);
    }
    for (const Draw& draw : m_draws) {
        if (!m_nodes[draw.node].shown) continue;
        field(draw.alpha);
        field(draw.brightness);
        field(draw.color);
        for (const Resolved<Constant>& constant : draw.constants) field(constant);
        if (draw.sheet) sheet(*draw.sheet);
        if (draw.movesWithTime(at)) time();
    }
}

std::optional<double> SceneRenderer::nextChange() const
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
        [&](const Uploaded& sheet) {
            if (const auto frame = sheet.nextFrame(m_seconds)) take(*frame);
        },
        [&] { take(m_seconds); });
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
        [&](const Uploaded& sheet) {
            if (sheet.frameEnds.empty()) return;
            ++motion.spriteSheets;
            motion.spriteFps = std::max(motion.spriteFps, double(sheet.frameEnds.size()) / sheet.frameEnds.back());
        },
        [&] { ++motion.timeShaders; });
    return motion;
}

// Every node's transform and visibility, and every sprite sheet's frame, at the time and settings held.
void SceneRenderer::pose()
{
    const Moment at = now();
    showNodes();
    for (Node& node : m_nodes) {
        const Vec3 origin = valueAt(node.origin, at);
        const Vec3 scale = valueAt(node.scale, at);
        const Vec3 angles = valueAt(node.angles, at);
        node.world = translation(origin[0], origin[1], origin[2]) * rotation(2, angles[2]) * rotation(1, angles[1]) *
                     rotation(0, angles[0]) * scaling(scale[0], scale[1], scale[2]);
        if (node.parent) node.world = m_nodes[*node.parent].world * node.world;
    }
    for (Draw& draw : m_draws) draw.frame = draw.sheet ? draw.sheet->frameAt(m_seconds) : 0;
}

// One frame's uniforms into `blocks`, for the draws pose() left shown.
void SceneRenderer::fillUniforms(const Region* region, const OffscreenTarget& target, std::uint8_t* blocks) const
{
    const Moment at = now();
    // The canvas, y up from its bottom, onto the region's pixels: the viewport, so x -1..1 is the
    // region's left to right and y -1..1 its top to bottom, as Vulkan's clip space runs.
    // Depth is flattened to 0.5, so the projection has no inverse.
    Transform projection;
    if (region != nullptr) {
        const Area& exact = region->exact;
        const double left = exact.x0;
        const double right = exact.x1;
        const double top = m_canvasHeight - exact.y0;
        const double bottom = m_canvasHeight - exact.y1;
        projection = translation(-(right + left) / (right - left), (top + bottom) / (top - bottom), 0.5) *
                     scaling(2 / (right - left), -2 / (top - bottom), 0);
    }
    const double screenWidth = region != nullptr ? region->target.x1 - region->target.x0 : target.width;
    const double screenHeight = region != nullptr ? region->target.y1 - region->target.y0 : target.height;

    for (const Draw& draw : m_draws) {
        const Node& node = m_nodes[draw.node];
        if (!node.shown) continue;
        std::uint8_t* block = blocks + draw.uniformOffset;
        const Transform mvp = projection * node.world;
        const double alpha = valueAt(draw.alpha, at);
        const double brightness = valueAt(draw.brightness, at);
        const Vec3 color = valueAt(draw.color, at);
        const std::uint32_t image = draw.image();
        const auto resolution = [&](std::uint32_t slot) -> Values {
            const Draw::Slot& source = draw.slots[slot];
            if (!source.texture) return {screenWidth, screenHeight, screenWidth, screenHeight};
            const Uploaded& texture = *m_textures[*source.texture];
            const HeldLevel& held = texture.shape.images.at(slot == 0 ? image : 0).levels.front();
            const HeldLevel& stored = texture.stored.at(slot == 0 ? image : 0);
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
        } else if (draw.slots[0].texture.value_or(0) != 0) {
            const Uploaded& picture = *m_textures[*draw.slots[0].texture];
            frameRotation = {double(picture.pictureWidth) / picture.stored.front().width, 0, 0,
                             double(picture.pictureHeight) / picture.stored.front().height};
        }
        const auto& parameters = draw.compiled->program.parameters;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            const Parameter& parameter = parameters[i];
            Values values;
            switch (draw.compiled->roles[i]) {
            case Role::Material:
                values = draw.written(i, at);
                break;
            case Role::Mvp:
                values = Values(mvp.matrix);
                break;
            case Role::MvpInverse:
                values = inverseColumns(mvp);
                break;
            case Role::Model:
                values = Values(node.world.matrix);
                break;
            case Role::ModelInverse:
                values = inverseColumns(node.world);
                break;
            case Role::ViewProjection:
                values = Values(projection.matrix);
                break;
            case Role::ViewProjectionInverse:
                values = inverseColumns(projection);
                break;
            case Role::Identity:
                values = Values(identity());
                break;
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
            case Role::TexelSize: {
                const Values size = resolution(0);
                values = {1 / size.numbers[0], 1 / size.numbers[1]};
                break;
            }
            case Role::Screen:
                values = {screenWidth, screenHeight, screenWidth / screenHeight};
                break;
            case Role::Pointer:
                values = {0.5, 0.5};
                break;
            case Role::Time:
                values = {m_seconds};
                break;
            case Role::Color4:
                values = {color[0] * brightness, color[1] * brightness, color[2] * brightness, alpha};
                break;
            case Role::Color:
                values = {color[0], color[1], color[2]};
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
    struct Done {
        bool& inSubmit;
        ~Done() { inSubmit = false; }
    } done{m_inSubmit};
    const Device::SubmitTicket ticket = device.submit(recordBatch);
    if (m_recording != nullptr) m_recording->slotUse[m_recording->slot] = ticket;
}

VkImageLayout SceneRenderer::record(VkCommandBuffer cmd, const OffscreenTarget& target)
{
    if (!m_inSubmit) throw std::logic_error("SceneRenderer: a scene is recorded only through submit()");
    // Before anything is released or built: the first recording's framing has no ticket yet to keep it.
    if (m_recording != nullptr) throw std::logic_error("SceneRenderer: a scene is recorded once in each submit()");
    // Where the canvas lies is this frame's own; what the framing holds does not depend on it.
    const std::optional<Region> region = placedRegion(m_placement, m_canvasWidth, m_canvasHeight, target.width, target.height);
    Framing& framing = framingFor(viewFor(target.width, target.height, m_placement));
    // Its place written longest ago is written next. The GPU has all but always finished with it; one
    // that far behind is waited for rather than given a frame over values it is still reading.
    if (const Device::SubmitTicket oldest = framing.slotUse[framing.nextSlot()]; !m_device.hasCompleted(oldest)) {
        m_device.wait(oldest);
    }
    m_recording = &framing;
    framing.slot = framing.nextSlot();
    pose();
    const VkDeviceSize frameOffset = framing.slot * m_frameUniformBytes;
    if (!m_draws.empty()) {
        fillUniforms(region ? &*region : nullptr, target, static_cast<std::uint8_t*>(framing.uniforms.mapped) + frameOffset);
        m_device.memory().flushForHostWrite(framing.uniforms);
    }

    // Each pass but the last ends where a layer that is shown reads the frame drawn so far.
    std::size_t splitsLeft = 0;
    if (region) {
        for (const Draw& draw : m_draws) splitsLeft += draw.readsFrame && m_nodes[draw.node].shown;
    }
    const VkClearValue black{{{0.0f, 0.0f, 0.0f, 1.0f}}};
    const auto begin = [&](bool first, bool last) {
        VkRenderPassBeginInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        info.renderPass = renderPass(first, last);
        info.framebuffer = target.framebuffer;
        info.renderArea = {{0, 0}, {target.width, target.height}};
        info.clearValueCount = first ? 1 : 0;
        info.pClearValues = &black;
        vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
        if (!region) return;
        const Crop& to = region->target;
        const VkViewport viewport{float(to.x0), float(to.y0), float(to.x1 - to.x0), float(to.y1 - to.y0), 0.0f, 1.0f};
        const VkRect2D scissor{{to.x0, to.y0}, {std::uint32_t(to.x1 - to.x0), std::uint32_t(to.y1 - to.y0)}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    };

    begin(true, splitsLeft == 0);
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

        VkDeviceSize zero = 0;
        for (const Draw& draw : m_draws) {
            if (!m_nodes[draw.node].shown) continue;
            if (draw.readsFrame) {
                --splitsLeft;
                vkCmdEndRenderPass(cmd);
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
                    imageLayoutBarrier(target.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kAttachment,
                                       VK_ACCESS_TRANSFER_READ_BIT,
                                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
                    imageLayoutBarrier(framing.frameCopy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kSampled,
                                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT)};
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, std::uint32_t(after.size()), after.data());
                begin(false, splitsLeft == 0);
            }
            const auto uniforms = std::uint32_t(frameOffset + draw.uniformOffset);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1,
                                    &framing.sets[draw.firstSet + draw.image()], 1, &uniforms);
            vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer, &zero);
            vkCmdDraw(cmd, kQuadVertices, 1, draw.firstVertex + (draw.quadPerFrame ? std::uint32_t(draw.frame) * kQuadVertices : 0), 0);
        }
    }
    vkCmdEndRenderPass(cmd);
    return kRenderedLayout;
}

} // namespace wallpaperx::we
