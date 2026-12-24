// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How a scene's textures are held on the GPU, and the limit on what one scene holds. To fit in it the largest
// are halved, width and height, each once at most and no more than it takes. A halving drops the top stored
// level while a lower one is stored, and halves the only level on the processor.

#include "texture.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace wallpaperx::we {

// What one scene may hold on a card with `cardBytes` of memory of its own; nothing: graphics that share the
// computer's memory. A ceiling, not a reservation, whatever is free now. The basis is in
// PLAN.md, "Scene memory limit approved".
constexpr std::uint64_t sceneMemoryLimit(std::optional<std::uint64_t> cardBytes)
{
    constexpr std::uint64_t kMiB = 1ull << 20;
    if (!cardBytes) return 384 * kMiB;
    return std::clamp(*cardBytes / 16, 320 * kMiB, 768 * kMiB);
}

struct HeldLevel {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// One texture as uploaded, whole or `halved`.
struct TextureShape {
    // Rgba8 where block formats are decoded: when the device cannot sample them, or the processor halves
    // an image.
    TextureFormat format = TextureFormat::Rgba8;
    // Held as its compressed copy (picture_copy.h), in BC7 blocks, where `format` is the picture's own. Halved
    // only by dropping its top stored level: one with a single level is held whole.
    bool copied = false;
    bool halved = false;
    // Per image: the stored level the upload starts from, and whether the processor halves it, the only
    // one stored.
    struct Image {
        std::uint32_t firstLevel = 0;
        bool onProcessor = false;
        std::vector<HeldLevel> levels;
    };
    std::vector<Image> images;
    std::uint64_t bytes = 0;
};

// `copied` only for a compressible() texture on a device that samples block formats.
TextureShape textureShape(const Texture& texture, bool blocksSampled, bool halved, bool copied = false);

// The bytes one level of this size takes as `shape` holds it.
std::uint64_t heldLevelBytes(const TextureShape& shape, std::uint32_t width, std::uint32_t height);

// One level of one image as `shape` holds it, in shape.format, tightly packed. Not for a copied shape.
std::expected<std::vector<std::uint8_t>, std::string> heldLevel(const TextureFile& file, const TextureShape& shape,
                                                                std::size_t image, std::size_t level);

struct BudgetPlan {
    // In the order the textures were given.
    std::vector<TextureShape> shapes;
    std::uint64_t bytesBefore = 0;
    std::uint64_t bytes = 0;
};

// Halves the largest textures, each once, until the total is within `budget` or none is left: the caller
// asks whether it is. A block texture with a single stored level is left whole: its half, decoded, takes
// no fewer bytes than its blocks. `copied`, empty or one per texture, says which are held as their copies.
BudgetPlan planBudget(std::span<const Texture* const> textures, bool blocksSampled, std::uint64_t budget,
                      const std::vector<bool>& copied = {});

// The 16 pixels of one 4x4 block, rows from the top, each R, G, B, A.
std::array<std::array<std::uint8_t, 4>, 16> decodeBlock(TextureFormat format, const std::uint8_t* block);
// 4x4-block pictures to R, G, B, A bytes, `width` x `height`. `blocks` must hold every block.
std::vector<std::uint8_t> decodeBlocks(TextureFormat format, std::span<const std::uint8_t> blocks, std::uint32_t width,
                                       std::uint32_t height);

} // namespace wallpaperx::we
