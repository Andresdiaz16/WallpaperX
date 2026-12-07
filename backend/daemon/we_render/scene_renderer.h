// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Draws a Wallpaper Engine scene as a still frame onto offscreen targets (docs/phase4/spec_*.md):
// its image layers back to front, each material pass with its own compiled program, the scene's
// canvas laid onto the target as place() says, every setting at its project.json value and nothing
// moving. What stage 2 does not draw -- effects, particles, text, sound, scripts, puppet warps -- is
// skipped and listed by notDrawn(), and so is a layer this renderer refuses; neither fails the scene.
//
// Descriptor sets of its own on every descriptor tier, with the binding layout shader_layout.h gives.
// GPU thread only, destruction included; must be destroyed before the Device.

#include "daemon/we_compat/scene.h"
#include "daemon/we_compat/scene_files.h"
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

    // Reads, compiles and uploads everything the frame draws, blocking on the shader compiler and the
    // uploads. Throws WallpaperContentError for a scene it cannot draw at all -- no canvas size, or
    // textures past kSceneTextureBudgetBytes however far they are halved -- and what the Device and
    // memory throw. `settings` are the item's project.json settings, which bound values take.
    SceneRenderer(Device& device, const Scene& scene, const SceneFiles& files, const ShaderCompiler& compiler,
                  std::span<const Setting> settings);
    ~SceneRenderer() override;

    SceneRenderer(const SceneRenderer&) = delete;
    SceneRenderer& operator=(const SceneRenderer&) = delete;

    // How every later record() lays the canvas on its target; Cover until called. Throws
    // std::invalid_argument for Tile, and for a placement placementAllowed() refuses.
    void place(const Placement& placement);

    // Only inside submit(), which is what OffscreenTargetManager::render() calls it from. A renderer
    // serves one target size at a time: what it builds for a size and placement (uniforms, descriptor
    // sets, the frame copy) is kept for the latest one only, so alternating two sizes rebuilds it on
    // every record().
    [[nodiscard]] VkImageLayout record(VkCommandBuffer cmd, const OffscreenTarget& target) override;
    void submit(Device& device, const std::function<void(VkCommandBuffer)>& recordBatch) override;

    // notDrawn(scene), then the layers refused here.
    const std::vector<NotDrawn>& notDrawn() const { return m_notDrawn; }
    const TextureMemory& textureMemory() const { return m_textureMemory; }
    // The copy of the frame drawn so far that blend modes read, for a target of this size: 0 when no
    // layer reads one. Besides the target itself.
    std::uint64_t frameCopyBytes(std::uint32_t width, std::uint32_t height) const;
    // In canvas units.
    std::uint32_t canvasWidth() const { return m_canvasWidth; }
    std::uint32_t canvasHeight() const { return m_canvasHeight; }

private:
    struct Uploaded;
    struct Compiled;
    struct Draw;
    struct Framing;
    class Builder;

    // What a pipeline's colour attachment does with the fragment colour.
    enum class Blend { Replace, Alpha, Add };

    void createLayouts();
    VkPipeline pipelineFor(Compiled& compiled, Blend blend);
    VkRenderPass renderPass(bool first, bool last);
    Framing& framingFor(const OffscreenTarget& target);
    void fillUniforms(Framing& framing) const;
    void releaseFraming(Framing& framing) noexcept;
    void releaseObjects() noexcept;

    Device& m_device;
    std::vector<NotDrawn> m_notDrawn;
    TextureMemory m_textureMemory;
    std::uint32_t m_canvasWidth = 0;
    std::uint32_t m_canvasHeight = 0;
    std::array<float, 3> m_clearColor{};
    Placement m_placement;

    // The first is a 1x1 white placeholder, for a slot nothing else fills.
    std::vector<std::unique_ptr<Uploaded>> m_textures;
    std::vector<std::unique_ptr<Compiled>> m_programs;
    std::vector<Draw> m_draws;
    bool m_readsFrame = false;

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
    // The framing record() drew with, while submit() runs.
    Framing* m_recording = nullptr;
    bool m_inSubmit = false;
};

} // namespace wallpaperx::we
