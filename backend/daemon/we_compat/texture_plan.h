// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// How a scene's textures are held on the GPU, and the budget that bounds them: when a scene's
// textures together would take more than kSceneTextureBudgetBytes, the largest are halved, width and
// height, until they fit. A halving drops the top stored level while a lower one is stored, and past
// the last stored level halves that one on the processor.

#include "texture.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace wallpaperx::we {

// The basis is in PLAN.md, "Stage 2d-1 measurements".
inline constexpr std::uint64_t kSceneTextureBudgetBytes = 384ull << 20;

struct HeldLevel {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// One texture as uploaded after `halvings`.
struct TextureShape {
    // Rgba8 where block formats are decoded: when the device cannot sample them, or a level is halved
    // past the stored chain.
    TextureFormat format = TextureFormat::Rgba8;
    std::uint32_t halvings = 0;
    // Per image: the stored level the upload starts from, and how many more times the processor
    // halves it (then it is the only level).
    struct Image {
        std::uint32_t firstLevel = 0;
        std::uint32_t extraHalvings = 0;
        std::vector<HeldLevel> levels;
    };
    std::vector<Image> images;
    std::uint64_t bytes = 0;
};

TextureShape textureShape(const Texture& texture, bool blocksSampled, std::uint32_t halvings);

// One level of one image as `shape` holds it, in shape.format, tightly packed.
std::expected<std::vector<std::uint8_t>, std::string> heldLevel(const TextureFile& file, const TextureShape& shape,
                                                                std::size_t image, std::size_t level);

struct BudgetPlan {
    // In the order the textures were given.
    std::vector<TextureShape> shapes;
    std::uint64_t bytesBefore = 0;
    std::uint64_t bytes = 0;
    bool fits = false;
};

// Halves the largest texture that can still shrink, again and again, until the total is within
// `budget` or nothing can. A block texture with no stored level left is halved twice at once: once
// only decodes it to as many bytes as its blocks took.
BudgetPlan planBudget(std::span<const Texture* const> textures, bool blocksSampled, std::uint64_t budget);

// 4x4-block pictures to R, G, B, A bytes, `width` x `height`. `blocks` must hold every block.
std::vector<std::uint8_t> decodeBlocks(TextureFormat format, std::span<const std::uint8_t> blocks, std::uint32_t width,
                                       std::uint32_t height);

} // namespace wallpaperx::we
