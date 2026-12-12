// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Draws a Wallpaper Engine scene onto offscreen targets (docs/phase4/spec_*.md): its image layers
// back to front, each material pass with its own compiled program, then the scene-wide glow over them
// with the install's built-in glow materials, the scene's canvas laid onto the target as place() says, as the scene stands at the time setTime() gave and with the settings
// apply() gave: keyframe animations, sprite sheets and the shaders' g_Time move with the time, bound
// values with the settings. What it does not draw yet -- particles, text, sound, scripts, puppet
// warps -- is skipped and listed by notDrawn(), and so is a layer or an effect this renderer refuses;
// neither fails the scene.
//
// A layer with effects shown is drawn into a canvas, each effect's passes run over that picture in
// turn, and the result is laid into the scene with the layer's blend mode. A canvas has about as many
// pixels as the layer covers on the largest target its views place it on (prepare(), keep()), never more
// than the layer's own size, which one kept from frame to frame always has; the effects' shaders are
// told its size in the layer's own units all the same, so an offset they work out from it is the
// same distance on the layer at any size. The canvases are reused from layer to layer: their memory
// is one block, sized for the layer that needs most, which every layer's canvases take in turn; only
// a canvas an effect keeps from frame to frame has its own,
// which moves on once for each new scene time drawn, whatever the view. So a renderer that
// keepsCanvases() is drawn for one screen: screens drawn at their own moments would step it at their
// combined rate, and one reading the frame behind it would carry its picture into another's.
//
// It draws only when asked: nextChange() says when the picture next differs, so a scene with
// nothing moving is drawn once.
//
// Descriptor sets of its own on every descriptor tier, with the binding layout shader_layout.h gives.
// GPU thread only, destruction included; must be destroyed before the Device.

#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_files.h"
#include "daemon/we_compat/scene_values.h"
#include "daemon/we_compat/shader_compiler.h"
#include "daemon/we_compat/shader_program.h"
#include "daemon/we_compat/texture_plan.h"
#include "we_project.h"

#include "renderers/renderer_base.h"
#include "vulkan/device.h"
#include "vulkan/memory.h"

#include "wallpaper_position.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace wallpaperx {
struct Region;
}

namespace wallpaperx::we {

// What SceneRenderer::prepare() does when there is no memory to make the effects' canvases as large
// as its view asks (ResourceExhausted, or std::bad_alloc): throw it, or leave them as they are --
// logged once until they are made again -- and draw with them. A DrawSmaller prepare() tries a growth
// that fell short again only once its view asks another size or the room left has grown; a Throw one,
// and the first after a keep(), always. Declared outside the class so a header can name it without
// this one.
enum class CanvasShortfall { Throw, DrawSmaller };

class SceneRenderer final : public IRenderer {
public:
    // A texture the budget halved.
    struct Shrunk {
        // Its file, sanitised for a log.
        std::string file;
        std::uint32_t halvings = 0;
        std::uint64_t bytesBefore = 0;
        std::uint64_t bytes = 0;
    };
    struct TextureMemory {
        // What the scene's textures would take unhalved, and take as uploaded.
        std::uint64_t before = 0;
        std::uint64_t held = 0;
        std::vector<Shrunk> shrunk;
    };

    // What moves in the scene as it stands, for a log or a tally.
    struct Motion {
        // Values following a keyframe animation that is still playing, and the highest fps among
        // those animations: the rate they need frames at only while kKeyframeTiming is Stepped.
        std::size_t keyframed = 0;
        double keyframeFps = 0;
        // Layers showing a timed sprite sheet of more than one frame, and the most frames per second
        // any of them averages.
        std::size_t spriteSheets = 0;
        double spriteFps = 0;
        // Draws whose shader moves with g_Time, and layers whose effects carry their picture over from
        // frame to frame: continuously, so at whatever rate frames are drawn.
        std::size_t timeShaders = 0;

        bool still() const { return keyframed == 0 && spriteSheets == 0 && timeShaders == 0; }
    };

    // The target the renderer will be drawn on first, laid out as it will be, which the effects'
    // canvases are made for; and the size of every screen it may be drawn on later, which the budget
    // leaves the canvases room for at that placement.
    struct FirstTarget {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        Placement placement;
        std::vector<std::array<std::uint32_t, 2>> screens;
    };

    // Reads, compiles and uploads everything a frame can draw, blocking on the shader compiler and the
    // uploads: every layer but one hidden by a value no setting changes, so that a setting shows a
    // layer without building anything. The textures and the effects' canvases share
    // kSceneTextureBudgetBytes: past it the largest textures are halved, and where the canvases leave
    // the textures too little even so, the effects of the layer whose canvases take most are dropped,
    // again and again. The canvases are counted at the size the largest of `first`'s target and
    // screens needs (centred at its zoom where it lies off all of them), or at the layers' own without
    // it, a canvas kept from frame to frame always at its layer's; what the textures leave of the budget then bounds the canvases for every later
    // view, one needing more getting fewer pixels than it covers. Throws WallpaperContentError for a scene
    // it cannot draw at all -- no canvas size, or textures past the budget however far they are halved
    // with no effect left to drop -- and what the Device and memory throw. `settings` are the item's
    // settings at their current values, which bound values take; the scene starts at time 0. `scene`
    // is not kept.
    SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                  std::span<const Setting> settings, std::optional<FirstTarget> first = std::nullopt);
    ~SceneRenderer() override;

    SceneRenderer(const SceneRenderer&) = delete;
    SceneRenderer& operator=(const SceneRenderer&) = delete;

    // Gives each setting named the value given (adding one the renderer was not told of), for every
    // later record(). True when a value changed, so the picture may have and a frame is due now.
    // Nothing is rebuilt: no setting changes a compiled program or a texture, the scene reader
    // refusing a scene whose compile switch is bound to one. A layer's size is the exception to
    // "live": one bound to a setting stays as constructed (logged then).
    bool apply(std::span<const Setting> settings);

    // The scene's own clock for every later record(), in seconds since it started; the caller keeps
    // it, so stopping it pauses the scene. Negative or not finite reads as 0.
    void setTime(double seconds);
    double time() const { return m_seconds; }
    // g_Time, the only clock a shader is given, is time() wrapped back to 0 every this many seconds:
    // the 32-bit float it is read as keeps a step under 8 ms, where a scene left running for weeks
    // would step visibly. The wrap is a jump once a day for a shader whose motion has another period.
    // Keyframes and sprite sheets follow time() itself.
    static constexpr double kShaderTimeWrap = 86400;

    // When the picture next differs from one drawn at time(), with the settings as they stand; ask
    // again after apply(). Nothing: never, so no frame is due until a setting, the placement or the
    // target changes. A time after time(): a keyframe animation's next whole frame on its own fps,
    // until which its values hold, or a sprite sheet's next frame. time() itself: a shader moves with
    // g_Time, an effect shown carries its picture over from frame to frame (or kKeyframeTiming is
    // Continuous and an animation plays), so every frame the caller's frame-rate cap allows differs.
    std::optional<double> nextChange() const;
    Motion motion() const;

    // How every later record() lays the canvas on its target; Cover until called. Throws
    // std::invalid_argument for Tile, and for a placement placementAllowed() refuses.
    void place(const Placement& placement);

    // What is built for a screen showing the scene and outlives its frames (uniforms, descriptor
    // sets, the frame copy), named by all it depends on: the target's size and, when a layer reads
    // the frame drawn so far, the size of the copy it reads -- the part of the target the placed
    // canvas covers, 0 by 0 otherwise. Not the placement: where the canvas lies is each frame's own,
    // so moving it, or zooming it while it still covers the target, builds nothing.
    //
    // Besides, and not part of its name: what it asks of the effects' canvases, the target pixels a
    // scene unit covers across and down, rounded up to a sixteenth of a doubling (a power of two,
    // times 16); nothing when no layer has effects or the scene lies wholly off the target.
    struct View {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t copyWidth = 0;
        std::uint32_t copyHeight = 0;
        std::optional<std::array<std::int16_t, 2>> canvasScale;
        bool operator==(const View& other) const
        {
            return width == other.width && height == other.height && copyWidth == other.copyWidth &&
                   copyHeight == other.copyHeight;
        }
    };
    View viewFor(std::uint32_t width, std::uint32_t height, const Placement& placement) const;
    // The most views kept at once.
    static constexpr std::size_t kMaxViews = 32;

    // The views later record()s alternate between, each of which keeps what was built for it. What
    // was built for any other is freed here, after the GPU has finished with it, which this waits
    // for as Device::wait(). Then the effects' canvases not kept from frame to frame are made smaller,
    // to exactly what is asked, when they were made for more than twice what every one of `views`
    // asks (a view asking nothing does not count); never larger, which is prepare()'s. Every canvas
    // block made again, here or by a prepare() since the last keep(), is freed once the frames drawn
    // with it are done, which this waits for: none is held past a keep() that returns. None until
    // called. Throws std::invalid_argument past kMaxViews; what Device::wait() throws, before or after
    // freeing; and what making the canvases throws, which leaves them as they were, the freeing done.
    void keep(std::span<const View> views);

    // Builds what a record() onto a target of this size would, with the placement as place() left
    // it, unless it is there already. First the effects' canvases not kept from frame to frame are
    // made larger, with some headroom over what is asked (construction's first set has none), when
    // the view asks for more than they were made for, as far as the room left allows; `shortfall`
    // says what a growth memory cannot hold does. Allocates, never waits: the old block is held until
    // the frames drawn with it are done, freed by a later prepare() that finds them done or by keep().
    // A throw leaves the renderer drawing every other view as before: what failed was this view's alone.
    void prepare(std::uint32_t width, std::uint32_t height, CanvasShortfall shortfall);
    // A canvas block made again is still held for frames that drew with it: a keep() frees it.
    bool holdsRetired() const { return !m_retired.empty(); }

    // Only inside submit(), which is what OffscreenTargetManager::render() calls it from. What it
    // builds for a view stays while keep() names that view, so drawing a kept view again allocates
    // nothing. A view not kept is built when drawn and frees what the GPU has finished with of
    // every other view not kept, so alternating two of those rebuilds on every record(). It draws
    // with the canvases as construction, prepare() and keep() left them. Once in each submit(); a
    // second throws std::logic_error and changes nothing. Does not wait for the GPU, unless it is
    // still drawing the frame kUniformSlots frames back on this view; then as Device::wait().
    [[nodiscard]] VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override;
    void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override;

    // Frames whose values the GPU may be reading at once: each frame's uniforms are written to the
    // next of this many places in turn.
    static constexpr std::uint32_t kUniformSlots = 3;

    // notDrawn(scene), then the layers and effects refused here.
    const std::vector<NotDrawn>& notDrawn() const { return m_notDrawn; }
    const TextureMemory& textureMemory() const { return m_textureMemory; }
    // The effects it draws when shown, over every layer.
    std::size_t effectsDrawn() const;
    // The memory the effects' canvases take as made now: the block every layer's take in turn.
    // Besides it, keptCanvasBytes().
    std::uint64_t canvasBytes() const { return m_canvasBytes; }
    // The canvases effects keep from frame to frame, at four bytes a pixel, two pictures each: at
    // their layer's own size, so fixed from construction.
    std::uint64_t keptCanvasBytes() const { return m_keptCanvasBytes; }
    // Some effect keeps a canvas from frame to frame, shown or not: fixed from construction.
    bool keepsCanvases() const;
    // The copy of the frame drawn so far that blend modes and the glow read, and the glow's pictures,
    // for a target of this size with the placement as place() left it: 0 when nothing reads one.
    // Besides the target itself.
    std::uint64_t frameCopyBytes(std::uint32_t width, std::uint32_t height) const;
    // In canvas units.
    std::uint32_t canvasWidth() const { return m_canvasWidth; }
    std::uint32_t canvasHeight() const { return m_canvasHeight; }

private:
    struct Uploaded;
    struct Compiled;
    struct Node;
    struct Draw;
    struct Canvas;
    struct CanvasImage;
    struct EffectLayer;
    struct Glow;
    struct Framing;
    struct Retired;
    class Builder;

    // What a pipeline's colour attachment does with the fragment colour.
    enum class Blend { Replace, Alpha, Add };
    // What a pipeline draws into: the target, whose alpha stays opaque, or a canvas, whose alpha the
    // effects and the layer's blending read.
    enum class Attachment { Target, Canvas };
    // In record()'s order: one draw, or a layer with effects, which draws its own when none is shown.
    struct Item {
        enum class Kind { Draw, EffectLayer };
        Kind kind = Kind::Draw;
        std::size_t index = 0;
    };

    void createLayouts();
    VkPipeline pipelineFor(Compiled& compiled, Blend blend, Attachment attachment);
    VkRenderPass renderPass(bool first, bool last);
    // Clearing a canvas first, or drawing over its picture; either leaves it ready to sample.
    VkRenderPass canvasPass(bool clear);
    Framing& framingFor(const View& view);
    // m_canvases[index]'s image. A kept one's: the picture its effect's steps draw into, `drawnInto`,
    // when `stepped`, the other (as it was before them) otherwise.
    const CanvasImage& canvasImage(std::size_t index, std::uint8_t drawnInto, bool stepped) const;
    // The view and framebuffer of a canvas whose image is made and bound.
    void finishCanvas(CanvasImage& canvas, std::uint32_t width, std::uint32_t height);
    void releaseCanvas(CanvasImage& canvas) noexcept;
    // A canvas not kept: its view, framebuffer and image, not the memory it is bound to.
    void releaseShared(CanvasImage& canvas) noexcept;
    // m_canvasRoom less every block m_retired holds.
    std::uint64_t canvasRoomLeft() const;
    // Each canvas's size for views needing `scale`, as far as canvasRoomLeft() allows, `scale` stepped
    // down to what it allows.
    std::vector<std::array<std::uint32_t, 2>> canvasSizes(std::array<std::int16_t, 2>& scale) const;
    // The canvases made again for views needing `wanted`, unless they are that size already or the
    // room left allows less than `least` on either axis; m_canvasScale becomes what it allowed.
    void fitCanvases(std::array<std::int16_t, 2> wanted, std::array<std::int16_t, 2> least);
    // fitCanvases() with headroom, for a view needing `need`, when they were made for less.
    void growCanvases(std::array<std::int16_t, 2> need, CanvasShortfall shortfall);
    // Every canvas not kept made at `sizes`, and every view given descriptor sets naming them; the
    // old ones go to m_retired. A throw leaves all as it was.
    void remakeCanvases(const std::vector<std::array<std::uint32_t, 2>>& sizes);
    // A pool and m_descriptorSets sets from it, not written.
    void allocateSets(VkDescriptorPool& pool, std::vector<VkDescriptorSet>& sets);
    // What m_retired holds that the GPU has finished with.
    void freeRetired() noexcept;
    // All m_retired holds, waiting for the GPU as Device::wait(); a failed wait frees none of it.
    void dropRetired();
    void releaseRetired(Retired& retired) noexcept;
    // The images of those not kept into `memory`, at the sizes they hold; the block's size.
    VkDeviceSize makeSharedCanvases(std::vector<Canvas>& canvases, AllocatedMemory& memory);
    // Every one of the framing's sets, with the canvases as they are now.
    void writeSets(Framing& framing);
    Moment now() const { return {m_settings, m_seconds}; }
    void showNodes() const;
    bool drawn(const Draw& draw) const;
    void pose();
    template <class OnField, class OnSheet, class OnTime> void eachSource(OnField&& field, OnSheet&& sheet, OnTime&& time) const;
    void fillUniforms(const Region* region, const OffscreenTarget& target, std::uint8_t* blocks) const;
    void releaseFraming(Framing& framing) noexcept;
    void releaseCanvases(std::vector<Canvas>& canvases, AllocatedMemory& memory) noexcept;
    void releaseObjects() noexcept;

    Device& m_device;
    std::vector<NotDrawn> m_notDrawn;
    TextureMemory m_textureMemory;
    std::uint32_t m_canvasWidth = 0;
    std::uint32_t m_canvasHeight = 0;
    // Nothing: the scene does not clear, which draws as black.
    std::optional<Resolved<Vec3>> m_clearColor;
    Placement m_placement;
    SettingValues m_settings;
    double m_seconds = 0;

    // The first is a 1x1 white placeholder, for a slot nothing else fills.
    std::vector<std::unique_ptr<Uploaded>> m_textures;
    std::vector<std::unique_ptr<Compiled>> m_programs;
    // The objects the draws hang from, each after its parent.
    std::vector<Node> m_nodes;
    std::vector<Draw> m_draws;
    std::vector<Item> m_items;
    std::vector<EffectLayer> m_effectLayers;
    // The scene-wide glow, drawn over the finished frame; nothing without one.
    std::unique_ptr<Glow> m_glow;
    std::vector<Canvas> m_canvases;
    // The block the canvases not kept are bound into, overlapping from layer to layer.
    AllocatedMemory m_canvasMemory;
    std::uint64_t m_canvasBytes = 0;
    std::uint64_t m_keptCanvasBytes = 0;
    // What the canvases not kept were last made for, View::canvasScale's units, as far as the room
    // left allowed.
    std::array<std::int16_t, 2> m_canvasScale{};
    // What the textures leave of kSceneTextureBudgetBytes, counted as the budget counts canvases.
    // Blocks m_retired holds count against it (canvasRoomLeft()); the one a remake replaces is held
    // beside the new one, uncounted, until the remake puts it there.
    std::uint64_t m_canvasRoom = 0;
    // A growth that fell short of what its view asks, from the room left or from memory, with that
    // view's need and the room left then. Cleared by keep() and by a growth that reaches its need.
    struct Shortfall {
        std::array<std::int16_t, 2> need{};
        std::uint64_t room = 0;
    };
    std::optional<Shortfall> m_shortfall;
    // A CanvasShortfall::DrawSmaller growth failed and was logged since the canvases were last made.
    bool m_shortfallLogged = false;
    // Canvases made again, and the descriptor sets that named them, until the GPU is done with them.
    std::vector<Retired> m_retired;
    // record()'s own, per canvas: whether it holds this frame's picture of the layer being drawn.
    std::vector<std::uint8_t> m_canvasWritten;
    // record()'s: the effects with kept canvases it ran, by layer and effect, whose step submit()
    // takes as done once the frame is the GPU's.
    std::vector<std::pair<std::size_t, std::size_t>> m_stepped;
    bool m_readsFrame = false;
    // One frame's uniforms, every draw's block in turn.
    VkDeviceSize m_frameUniformBytes = 0;
    std::uint32_t m_descriptorSets = 0;

    // Indexed by nearest filter * 2 + clamp.
    std::array<VkSampler, 4> m_samplers{};
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    // Indexed by first * 2 + last: whether the pass clears, and whether it leaves the target as render()
    // expects or ready for a copy.
    std::array<VkRenderPass, 4> m_renderPasses{};
    // Indexed by clear.
    std::array<VkRenderPass, 2> m_canvasPasses{};
    AllocatedBuffer m_vertices;
    VkDeviceSize m_uniformAlignment = 256;

    std::vector<std::unique_ptr<Framing>> m_framings;
    std::vector<View> m_kept;
    bool kept(const Framing& framing) const;
    // The framing record() drew with, while submit() runs.
    Framing* m_recording = nullptr;
    bool m_inSubmit = false;
};

} // namespace wallpaperx::we
