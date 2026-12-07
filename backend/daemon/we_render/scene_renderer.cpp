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

std::vector<double> columns(const Mat4& m) { return {m.begin(), m.end()}; }
std::vector<double> inverseColumns(const Transform& t) { return t.inverse ? columns(*t.inverse) : std::vector<double>(16, 0.0); }

// The inverse transpose of the upper 3x3, column-major. The matrix is affine, so its inverse's upper
// 3x3 is the upper 3x3's inverse.
std::vector<double> normalMatrix(const Transform& t)
{
    std::vector<double> out(9, 0.0);
    if (!t.inverse) return out;
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) out[c * 3 + r] = (*t.inverse)[r * 4 + c];
    }
    return out;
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
};

struct SceneRenderer::Compiled {
    we::Program program;
    bool spriteSheet = false;
    std::vector<std::pair<Blend, VkPipeline>> pipelines;
};

struct SceneRenderer::Draw {
    struct Slot {
        // Nothing: the frame drawn so far.
        std::optional<std::size_t> texture;
        std::uint32_t image = 0;
    };
    Compiled* compiled = nullptr;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::uint32_t firstVertex = 0;
    bool readsFrame = false;
    std::array<Slot, kSlots> slots{};
    Transform model;
    // By material name; each a constant the pass sets.
    std::map<std::string, Constant> constants;
    double alpha = 1;
    double brightness = 1;
    Vec3 color{1, 1, 1};
    // The sprite-sheet frame shown, as g_Texture0Rotation and g_Texture0Translation take it.
    std::array<double, 4> frameRotation{1, 0, 0, 1};
    std::array<double, 2> frameTranslation{0, 0};
    VkDeviceSize uniformOffset = 0;
};

struct SceneRenderer::Framing {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    Placement placement;
    std::optional<Region> region;
    AllocatedBuffer uniforms;
    AllocatedImage frameCopy;
    VkImageView frameCopyView = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;
    Device::SubmitTicket lastUse;
};

// The constructor's work: what to draw, read, compiled, budgeted and uploaded.
class SceneRenderer::Builder {
public:
    Builder(SceneRenderer& r, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
            std::span<const Setting> settings)
        : r(r), m_scene(scene), m_files(files), m_compiler(compiler), m_settings(settings)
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

    // Parents first; the scene reader refuses loops.
    const Transform& world(const SceneObject& object)
    {
        if (const auto known = m_world.find(object.id); known != m_world.end()) return known->second;
        const Vec3 origin = stillValue(object.origin, m_settings);
        const Vec3 scale = stillValue(object.scale, m_settings);
        const Vec3 angles = stillValue(object.angles, m_settings);
        Transform local = translation(origin[0], origin[1], origin[2]) * rotation(2, angles[2]) * rotation(1, angles[1]) *
                          rotation(0, angles[0]) * scaling(scale[0], scale[1], scale[2]);
        if (object.parent) local = world(*m_byId.at(*object.parent)) * local;
        return m_world.emplace(object.id, local).first->second;
    }

    bool visible(const SceneObject& object)
    {
        for (const SceneObject* at = &object; at != nullptr; at = at->parent ? m_byId.at(*at->parent) : nullptr) {
            if (!stillValue(at->visible, m_settings)) return false;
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
        const Vec3 clear = m_scene.clearEnabled ? stillValue(m_scene.clearColor, m_settings) : Vec3{0, 0, 0};
        for (int i = 0; i < 3; ++i) r.m_clearColor[i] = float(std::clamp(clear[i], 0.0, 1.0));
    }

    // The layer's own size, its model's, or that of the picture its first pass draws in slot 0.
    std::optional<Vec2> layerSize(const ImageObject& image)
    {
        if (image.size) return stillValue(*image.size, m_settings);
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
        if (image == nullptr || !visible(object)) return;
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

        auto program = m_compiler.compile(m_files, request);
        std::expected<Compiled*, std::string> result;
        if (!program) {
            result = std::unexpected(
                std::format("its shader {} does not compile: {}", shown(request.shader), shown(program.error().reason)));
        } else {
            auto compiled = std::make_unique<Compiled>();
            const auto sheet = program->defines.find("SPRITESHEET");
            compiled->spriteSheet = sheet != program->defines.end() && sheet->second != 0;
            compiled->program = std::move(*program);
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

    // Each pass's quad and the values its uniforms take besides the framing.
    void geometry()
    {
        std::vector<Vertex> vertices;
        for (std::size_t i = 0; i < m_pending.size(); ++i) {
            const Pending& pending = m_pending[i];
            Draw& draw = r.m_draws[i];
            const Uploaded* picture = draw.slots[0].texture ? r.m_textures[*draw.slots[0].texture].get() : nullptr;
            const bool hasPicture = picture != nullptr && *draw.slots[0].texture != 0;
            const auto size = layerSize(*pending.image).value_or(Vec2{double(r.m_canvasWidth), double(r.m_canvasHeight)});
            const Corners at = corners(pending.image->alignment, size[0], size[1]);

            // Texture coordinates reach the picture's corner within a padded texture; a sprite sheet's run
            // over the frame, which g_Texture0Rotation and g_Texture0Translation place in the atlas.
            double u1 = 1;
            double v1 = 1;
            if (hasPicture && !pending.compiled->spriteSheet) {
                u1 = std::min(1.0, double(picture->pictureWidth) / picture->stored.front().width);
                v1 = std::min(1.0, double(picture->pictureHeight) / picture->stored.front().height);
            }
            if (hasPicture && pending.compiled->spriteSheet && picture->frames) {
                const TextureFrame& frame = picture->frames->frames.front();
                const HeldLevel& atlas = picture->stored.at(frame.image);
                draw.slots[0].image = frame.image;
                draw.frameRotation = {frame.ux / atlas.width, frame.uy / atlas.height, frame.vx / atlas.width,
                                      frame.vy / atlas.height};
                draw.frameTranslation = {frame.x / atlas.width, frame.y / atlas.height};
            } else if (hasPicture) {
                draw.frameRotation = {double(picture->pictureWidth) / picture->stored.front().width, 0, 0,
                                      double(picture->pictureHeight) / picture->stored.front().height};
            }

            draw.firstVertex = std::uint32_t(vertices.size());
            const auto vertex = [&](double x, double y, double u, double v) {
                vertices.push_back({{float(x), float(y), 0.0f}, {float(u), float(v)}, {1.0f, 1.0f, 1.0f, 1.0f}});
            };
            vertex(at.x0, at.y1, 0, 0);
            vertex(at.x0, at.y0, 0, v1);
            vertex(at.x1, at.y1, u1, 0);
            vertex(at.x1, at.y0, u1, v1);

            draw.model = world(*pending.object);
            draw.alpha = stillValue(pending.image->alpha, m_settings);
            draw.brightness = stillValue(pending.image->brightness, m_settings);
            draw.color = stillValue(pending.image->color, m_settings);
            for (const auto& [name, constant] : pending.pass->constants) draw.constants.emplace(name, stillValue(constant, m_settings));
        }
        if (vertices.empty()) return;
        const VkDeviceSize bytes = vertices.size() * sizeof(Vertex);
        r.m_vertices = r.m_device.memory().createBuffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, HostAccess::Write, "scene-quads");
        std::memcpy(r.m_vertices.mapped, vertices.data(), bytes);
        r.m_device.memory().flushForHostWrite(r.m_vertices);
    }

    SceneRenderer& r;
    const Scene& m_scene;
    const SceneFiles& m_files;
    const ShaderCompiler& m_compiler;
    std::span<const Setting> m_settings;
    VkPhysicalDeviceLimits m_limits{};
    std::unordered_map<std::int64_t, const SceneObject*> m_byId;
    std::unordered_map<std::int64_t, Transform> m_world;
    std::vector<Parsed> m_parsed;
    // The file each was read from, by index.
    std::vector<std::string> m_parsedName;
    std::unordered_map<std::string, std::size_t> m_parsedByName;
    std::unordered_map<std::string, std::expected<Compiled*, std::string>> m_compiled;
    std::vector<Pending> m_pending;
};

SceneRenderer::SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                             std::span<const Setting> settings)
    : m_device(device), m_notDrawn(we::notDrawn(scene))
{
    m_device.assertGpuThread("SceneRenderer::SceneRenderer");
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(m_device.physicalDevice(), &properties);
    m_uniformAlignment = std::max<VkDeviceSize>(properties.limits.minUniformBufferOffsetAlignment, 16);
    try {
        createLayouts();
        Builder(*this, scene, files, compiler, settings).build();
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
    bindings[0] = {shader_layout::kUniformBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, kStages, nullptr};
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

std::uint64_t SceneRenderer::frameCopyBytes(std::uint32_t width, std::uint32_t height) const
{
    if (!m_readsFrame) return 0;
    const auto region = placedRegion(m_placement, m_canvasWidth, m_canvasHeight, width, height);
    if (!region) return 0;
    return std::uint64_t(region->target.x1 - region->target.x0) * std::uint64_t(region->target.y1 - region->target.y0) * 4;
}

SceneRenderer::Framing& SceneRenderer::framingFor(const OffscreenTarget& target)
{
    for (auto& framing : m_framings) {
        if (framing->width == target.width && framing->height == target.height && framing->placement == m_placement) {
            return *framing;
        }
    }
    // Any other the GPU has finished with goes; one a pending batch still reads stays until it has.
    std::erase_if(m_framings, [&](std::unique_ptr<Framing>& framing) {
        if (!m_device.hasCompleted(framing->lastUse)) return false;
        releaseFraming(*framing);
        return true;
    });

    auto framing = std::make_unique<Framing>();
    framing->width = target.width;
    framing->height = target.height;
    framing->placement = m_placement;
    framing->region = placedRegion(m_placement, m_canvasWidth, m_canvasHeight, target.width, target.height);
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
        VkDeviceSize offset = 0;
        for (Draw& draw : m_draws) {
            draw.uniformOffset = offset;
            const VkDeviceSize bytes = std::max<VkDeviceSize>(draw.compiled->program.uniformBytes, 16);
            offset += (bytes + m_uniformAlignment - 1) / m_uniformAlignment * m_uniformAlignment;
        }
        framing->uniforms =
            m_device.memory().createBuffer(offset, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, HostAccess::Write, "scene-uniforms");
        std::memset(framing->uniforms.mapped, 0, offset);
    }
    if (m_readsFrame && framing->region) {
        const Crop& to = framing->region->target;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = OffscreenTargetManager::kFormat;
        info.extent = {std::uint32_t(to.x1 - to.x0), std::uint32_t(to.y1 - to.y0), 1};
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
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::uint32_t(m_draws.size())},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, std::uint32_t(m_draws.size() * kSlots)}};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = std::uint32_t(m_draws.size());
        pool.poolSizeCount = std::uint32_t(sizes.size());
        pool.pPoolSizes = sizes.data();
        if (const VkResult r = vkCreateDescriptorPool(vk, &pool, nullptr, &framing->pool); r != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkCreateDescriptorPool", r);
        }
        const std::vector<VkDescriptorSetLayout> layouts(m_draws.size(), m_setLayout);
        framing->sets.resize(m_draws.size());
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = framing->pool;
        allocate.descriptorSetCount = std::uint32_t(layouts.size());
        allocate.pSetLayouts = layouts.data();
        if (const VkResult r = vkAllocateDescriptorSets(vk, &allocate, framing->sets.data()); r != VK_SUCCESS) {
            throwVkFailure("SceneRenderer: vkAllocateDescriptorSets", r);
        }
        for (std::size_t i = 0; i < m_draws.size(); ++i) {
            const Draw& draw = m_draws[i];
            const VkDescriptorBufferInfo buffer{framing->uniforms.buffer, draw.uniformOffset,
                                                std::max<VkDeviceSize>(draw.compiled->program.uniformBytes, 16)};
            std::array<VkDescriptorImageInfo, kSlots> images{};
            std::array<VkWriteDescriptorSet, 1 + kSlots> writes{};
            writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, framing->sets[i], shader_layout::kUniformBinding, 0, 1,
                         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &buffer, nullptr};
            for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
                const Draw::Slot& source = draw.slots[slot];
                if (!source.texture && framing->frameCopyView) {
                    images[slot] = {m_samplers[1], framing->frameCopyView, kSampled};
                } else {
                    const Uploaded& texture = *m_textures[source.texture.value_or(0)];
                    images[slot] = {texture.sampler, texture.views.at(source.image), kSampled};
                }
                writes[1 + slot] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, framing->sets[i],
                                    shader_layout::textureBinding(slot), 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                    &images[slot], nullptr, nullptr};
            }
            vkUpdateDescriptorSets(vk, std::uint32_t(writes.size()), writes.data(), 0, nullptr);
        }
        fillUniforms(*framing);
        m_device.memory().flushForHostWrite(framing->uniforms);
    }
    m_framings.push_back(std::move(framing));
    return *m_framings.back();
}

namespace {

void writeParameter(std::uint8_t* block, const Parameter& parameter, const std::vector<double>& values)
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

} // namespace

void SceneRenderer::fillUniforms(Framing& framing) const
{
    // The canvas, y up from its bottom, onto the region's pixels: the viewport, so x -1..1 is the
    // region's left to right and y -1..1 its top to bottom, as Vulkan's clip space runs.
    // Depth is flattened to 0.5, so the projection has no inverse.
    Transform projection;
    if (framing.region) {
        const Area& exact = framing.region->exact;
        const double left = exact.x0;
        const double right = exact.x1;
        const double top = m_canvasHeight - exact.y0;
        const double bottom = m_canvasHeight - exact.y1;
        projection = translation(-(right + left) / (right - left), (top + bottom) / (top - bottom), 0.5) *
                     scaling(2 / (right - left), -2 / (top - bottom), 0);
    }
    const double screenWidth = framing.region ? framing.region->target.x1 - framing.region->target.x0 : framing.width;
    const double screenHeight = framing.region ? framing.region->target.y1 - framing.region->target.y0 : framing.height;

    auto* block0 = static_cast<std::uint8_t*>(framing.uniforms.mapped);
    for (const Draw& draw : m_draws) {
        std::uint8_t* block = block0 + draw.uniformOffset;
        const Transform mvp = projection * draw.model;
        const auto resolution = [&](std::uint32_t slot) -> std::vector<double> {
            const Draw::Slot& source = draw.slots[slot];
            if (!source.texture) return {screenWidth, screenHeight, screenWidth, screenHeight};
            const Uploaded& texture = *m_textures[*source.texture];
            const HeldLevel& held = texture.shape.images.at(source.image).levels.front();
            const HeldLevel& stored = texture.stored.at(source.image);
            return {double(held.width), double(held.height), double(texture.pictureWidth) * held.width / stored.width,
                    double(texture.pictureHeight) * held.height / stored.height};
        };
        for (const Parameter& parameter : draw.compiled->program.parameters) {
            std::vector<double> values = parameter.defaultValue;
            if (!parameter.material.empty()) {
                if (const auto set = draw.constants.find(parameter.material); set != draw.constants.end()) values = set->second;
            }
            const std::string& name = parameter.name;
            if (name == "g_ModelViewProjectionMatrix" || name == "g_EffectModelViewProjectionMatrix") {
                values = columns(mvp.matrix);
            } else if (name == "g_ModelViewProjectionMatrixInverse" || name == "g_EffectModelViewProjectionMatrixInverse") {
                values = inverseColumns(mvp);
            } else if (name == "g_ModelMatrix" || name == "g_AltModelMatrix") {
                values = columns(draw.model.matrix);
            } else if (name == "g_ModelMatrixInverse") {
                values = inverseColumns(draw.model);
            } else if (name == "g_ViewProjectionMatrix" || name == "g_AltViewProjectionMatrix") {
                values = columns(projection.matrix);
            } else if (name == "g_ViewProjectionMatrixInverse") {
                values = inverseColumns(projection);
            } else if (name == "g_EffectTextureProjectionMatrix" || name == "g_EffectTextureProjectionMatrixInverse") {
                values = columns(identity());
            } else if (name == "g_NormalModelMatrix" || name == "g_AltNormalModelMatrix") {
                values = normalMatrix(draw.model);
            } else if (name == "g_Texture0Rotation") {
                values = {draw.frameRotation.begin(), draw.frameRotation.end()};
            } else if (name == "g_Texture0Translation") {
                values = {draw.frameTranslation.begin(), draw.frameTranslation.end()};
            } else if (const auto slot = resolutionSlot(name)) {
                values = resolution(*slot);
            } else if (name == "g_TexelSize") {
                const auto size = resolution(0);
                values = {1 / size[0], 1 / size[1]};
            } else if (name == "g_Screen") {
                values = {screenWidth, screenHeight, screenWidth / screenHeight};
            } else if (name == "g_PointerPosition" || name == "g_ParallaxPosition") {
                values = {0.5, 0.5};
            } else if (name == "g_Time") {
                values = {0.0};
            } else if (name == "g_Color4") {
                values = {draw.color[0] * draw.brightness, draw.color[1] * draw.brightness, draw.color[2] * draw.brightness,
                          draw.alpha};
            } else if (name == "g_Color") {
                values = {draw.color[0], draw.color[1], draw.color[2]};
            } else if (name == "g_UserAlpha" || name == "g_Alpha") {
                values = {(values.empty() ? 1.0 : values[0]) * draw.alpha};
            } else if (name == "g_Brightness") {
                values = {(values.empty() ? 1.0 : values[0]) * draw.brightness};
            }
            writeParameter(block, parameter, values);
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
    if (m_recording != nullptr) m_recording->lastUse = ticket;
}

VkImageLayout SceneRenderer::record(VkCommandBuffer cmd, const OffscreenTarget& target)
{
    if (!m_inSubmit) throw std::logic_error("SceneRenderer: a scene is recorded only through submit()");
    Framing& framing = framingFor(target);
    m_recording = &framing;

    // Each pass but the last ends where a layer reads the frame drawn so far.
    std::vector<std::size_t> splits;
    if (framing.region) {
        for (std::size_t i = 0; i < m_draws.size(); ++i) {
            if (m_draws[i].readsFrame) splits.push_back(i);
        }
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
        if (!framing.region) return;
        const Crop& to = framing.region->target;
        const VkViewport viewport{float(to.x0), float(to.y0), float(to.x1 - to.x0), float(to.y1 - to.y0), 0.0f, 1.0f};
        const VkRect2D scissor{{to.x0, to.y0}, {std::uint32_t(to.x1 - to.x0), std::uint32_t(to.y1 - to.y0)}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    };

    std::size_t nextSplit = 0;
    begin(true, splits.empty());
    if (framing.region) {
        // The canvas in its clear colour; outside it, black, as every position mode leaves it.
        const Crop& to = framing.region->target;
        VkClearAttachment clear{};
        clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        clear.clearValue.color = {{m_clearColor[0], m_clearColor[1], m_clearColor[2], 1.0f}};
        const VkClearRect rect{{{to.x0, to.y0}, {std::uint32_t(to.x1 - to.x0), std::uint32_t(to.y1 - to.y0)}}, 0, 1};
        vkCmdClearAttachments(cmd, 1, &clear, 1, &rect);

        VkDeviceSize zero = 0;
        for (std::size_t i = 0; i < m_draws.size(); ++i) {
            const Draw& draw = m_draws[i];
            if (nextSplit < splits.size() && splits[nextSplit] == i) {
                ++nextSplit;
                vkCmdEndRenderPass(cmd);
                const Crop& from = framing.region->target;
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
                begin(false, nextSplit == splits.size());
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &framing.sets[i], 0, nullptr);
            vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer, &zero);
            vkCmdDraw(cmd, kQuadVertices, 1, draw.firstVertex, 0);
        }
    }
    vkCmdEndRenderPass(cmd);
    return kRenderedLayout;
}

} // namespace wallpaperx::we
