// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Draws a Wallpaper Engine scene onto offscreen targets (docs/phase4/spec_*.md): its image layers
// back to front, each material pass with its own compiled program, the scene's canvas laid onto the
// target as place() says, as the scene stands at the time setTime() gave and with the settings
// apply() gave: keyframe animations, sprite sheets and the shaders' g_Time move with the time, bound
// values with the settings. What stage 2 does not draw -- effects, particles, text, sound, scripts,
// puppet warps -- is skipped and listed by notDrawn(), and so is a layer this renderer refuses;
// neither fails the scene.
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
#include <vector>

namespace wallpaperx {
struct Region;
}

namespace wallpaperx::we {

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
        // Layers whose shader moves with g_Time: continuously, so at whatever rate frames are drawn.
        std::size_t timeShaders = 0;

        bool still() const { return keyframed == 0 && spriteSheets == 0 && timeShaders == 0; }
    };

    // Reads, compiles and uploads everything a frame can draw, blocking on the shader compiler and the
    // uploads: every layer but one hidden by a value no setting changes, so that a setting shows a
    // layer without building anything. Throws WallpaperContentError for a scene it cannot draw at
    // all -- no canvas size, or textures past kSceneTextureBudgetBytes however far they are halved --
    // and what the Device and memory throw. `settings` are the item's settings at their current
    // values, which bound values take; the scene starts at time 0. `scene` is not kept.
    SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                  std::span<const Setting> settings);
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

    // When the picture next differs from one drawn at time(), with the settings as they stand; ask
    // again after apply(). Nothing: never, so no frame is due until a setting, the placement or the
    // target changes. A time after time(): a keyframe animation's next whole frame on its own fps,
    // until which its values hold, or a sprite sheet's next frame. time() itself: a shader moves with
    // g_Time (or kKeyframeTiming is Continuous and an animation plays), so every frame the caller's
    // frame-rate cap allows differs.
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
    struct View {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t copyWidth = 0;
        std::uint32_t copyHeight = 0;
        bool operator==(const View&) const = default;
    };
    View viewFor(std::uint32_t width, std::uint32_t height, const Placement& placement) const;
    // The most views kept at once.
    static constexpr std::size_t kMaxViews = 32;

    // The views later record()s alternate between, each of which keeps what was built for it. What
    // was built for any other is freed here, after the GPU has finished with it, which this waits
    // for as Device::wait(). None until called. Throws std::invalid_argument past kMaxViews.
    void keep(std::span<const View> views);

    // Builds what a record() onto a target of this size would, with the placement as place() left
    // it, unless it is there already. A throw leaves the renderer drawing every other view as
    // before: what failed was this view's alone. Does not wait for the GPU.
    void prepare(std::uint32_t width, std::uint32_t height);

    // Only inside submit(), which is what OffscreenTargetManager::render() calls it from. What it
    // builds for a view stays while keep() names that view, so drawing a kept view again allocates
    // nothing. A view not kept is built when drawn and frees what the GPU has finished with of
    // every other view not kept, so alternating two of those rebuilds on every record(). Once in
    // each submit(); a second throws std::logic_error and changes nothing. Does not wait for the
    // GPU, unless it is still drawing the frame kUniformSlots frames back on this view; then as
    // Device::wait().
    [[nodiscard]] VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override;
    void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override;

    // Frames whose values the GPU may be reading at once: each frame's uniforms are written to the
    // next of this many places in turn.
    static constexpr std::uint32_t kUniformSlots = 3;

    // notDrawn(scene), then the layers refused here.
    const std::vector<NotDrawn>& notDrawn() const { return m_notDrawn; }
    const TextureMemory& textureMemory() const { return m_textureMemory; }
    // The copy of the frame drawn so far that blend modes read, for a target of this size with the
    // placement as place() left it: 0 when no layer reads one. Besides the target itself.
    std::uint64_t frameCopyBytes(std::uint32_t width, std::uint32_t height) const;
    // In canvas units.
    std::uint32_t canvasWidth() const { return m_canvasWidth; }
    std::uint32_t canvasHeight() const { return m_canvasHeight; }

private:
    struct Uploaded;
    struct Compiled;
    struct Node;
    struct Draw;
    struct Framing;
    class Builder;

    // What a pipeline's colour attachment does with the fragment colour.
    enum class Blend { Replace, Alpha, Add };

    void createLayouts();
    VkPipeline pipelineFor(Compiled& compiled, Blend blend);
    VkRenderPass renderPass(bool first, bool last);
    Framing& framingFor(const View& view);
    Moment now() const { return {m_settings, m_seconds}; }
    void showNodes() const;
    void pose();
    template <class OnField, class OnSheet, class OnTime> void eachSource(OnField&& field, OnSheet&& sheet, OnTime&& time) const;
    void fillUniforms(const Region* region, const OffscreenTarget& target, std::uint8_t* blocks) const;
    void releaseFraming(Framing& framing) noexcept;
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
