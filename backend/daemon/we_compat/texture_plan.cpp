// SPDX-License-Identifier: GPL-3.0-or-later

#include "texture_plan.h"

#include "picture_copy.h"

#include <algorithm>
#include <array>
#include <functional>
#include <numeric>

namespace wallpaperx::we {

namespace {

// Source pixels [first, end) along one side that output pixel `i` of `out` covers, when `in` pixels
// are halved to `out`: two each, three for the last when `in` is odd, one when `in` is 1.
struct Span {
    std::uint32_t first, end;
};
Span span(std::uint32_t i, std::uint32_t in, std::uint32_t out)
{
    const auto first = std::uint32_t(std::uint64_t(i) * in / out);
    const auto end = std::uint32_t(std::uint64_t(i + 1) * in / out);
    return {first, std::max(end, first + 1)};
}

// A box filter in which every source pixel counts once. Only for formats held per pixel.
std::vector<std::uint8_t> halve(const std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t height,
                                TextureFormat format)
{
    const auto perPixel = std::uint32_t(textureLevelBytes(format, 1, 1));
    const std::uint32_t w = std::max(width / 2, 1u);
    const std::uint32_t h = std::max(height / 2, 1u);
    std::vector<std::uint8_t> out(std::size_t(w) * h * perPixel);
    for (std::uint32_t y = 0; y < h; ++y) {
        const Span rows = span(y, height, h);
        for (std::uint32_t x = 0; x < w; ++x) {
            const Span cols = span(x, width, w);
            const unsigned count = (rows.end - rows.first) * (cols.end - cols.first);
            for (std::uint32_t c = 0; c < perPixel; ++c) {
                unsigned sum = 0;
                for (std::uint32_t py = rows.first; py < rows.end; ++py) {
                    for (std::uint32_t px = cols.first; px < cols.end; ++px) {
                        sum += pixels[(std::size_t(py) * width + px) * perPixel + c];
                    }
                }
                out[(std::size_t(y) * w + x) * perPixel + c] = std::uint8_t((sum + count / 2) / count);
            }
        }
    }
    return out;
}

std::array<std::array<std::uint8_t, 4>, 4> colourPalette(const std::uint8_t* block, bool oneBitAlpha)
{
    const unsigned c0 = block[0] | (block[1] << 8);
    const unsigned c1 = block[2] | (block[3] << 8);
    const auto expand = [](unsigned c) {
        const unsigned r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
        return std::array<unsigned, 3>{(r * 255 + 15) / 31, (g * 255 + 31) / 63, (b * 255 + 15) / 31};
    };
    const auto a = expand(c0);
    const auto b = expand(c1);
    std::array<std::array<std::uint8_t, 4>, 4> palette{};
    for (int i = 0; i < 3; ++i) {
        palette[0][i] = std::uint8_t(a[i]);
        palette[1][i] = std::uint8_t(b[i]);
        if (!oneBitAlpha || c0 > c1) {
            palette[2][i] = std::uint8_t((2 * a[i] + b[i] + 1) / 3);
            palette[3][i] = std::uint8_t((a[i] + 2 * b[i] + 1) / 3);
        } else {
            palette[2][i] = std::uint8_t((a[i] + b[i]) / 2);
            palette[3][i] = 0;
        }
    }
    palette[0][3] = palette[1][3] = palette[2][3] = 255;
    palette[3][3] = oneBitAlpha && c0 <= c1 ? 0 : 255;
    return palette;
}

} // namespace

TextureShape textureShape(const Texture& texture, bool blocksSampled, bool halved, bool copied)
{
    TextureShape shape;
    shape.copied = copied;
    if (copied) {
        // Halved only where a lower level is stored: halving one on the processor would mean encoding again.
        shape.format = texture.format;
        shape.halved = halved && std::ranges::all_of(texture.images, [](const TextureImage& i) { return i.levels.size() > 1; });
        for (const TextureImage& image : texture.images) {
            TextureShape::Image held;
            held.firstLevel = shape.halved ? 1 : 0;
            for (std::uint32_t i = held.firstLevel; i < image.levels.size(); ++i) {
                held.levels.push_back({image.levels[i].width, image.levels[i].height});
                shape.bytes += heldLevelBytes(shape, image.levels[i].width, image.levels[i].height);
            }
            shape.images.push_back(std::move(held));
        }
        return shape;
    }
    shape.halved = halved;
    bool processorHalved = false;
    for (const TextureImage& image : texture.images) {
        TextureShape::Image held;
        const auto stored = std::uint32_t(image.levels.size());
        held.firstLevel = halved && stored > 1 ? 1 : 0;
        held.onProcessor = halved && stored == 1;
        processorHalved = processorHalved || held.onProcessor;
        if (held.onProcessor) {
            const TextureLevel& only = image.levels.front();
            held.levels.push_back({std::max(only.width / 2, 1u), std::max(only.height / 2, 1u)});
        } else {
            for (std::uint32_t i = held.firstLevel; i < stored; ++i) {
                held.levels.push_back({image.levels[i].width, image.levels[i].height});
            }
        }
        shape.images.push_back(std::move(held));
    }
    const bool decodeBlocks = isBlockFormat(texture.format) && (!blocksSampled || processorHalved);
    shape.format = decodeBlocks ? TextureFormat::Rgba8 : texture.format;
    for (const TextureShape::Image& image : shape.images) {
        for (const HeldLevel& level : image.levels) shape.bytes += textureLevelBytes(shape.format, level.width, level.height);
    }
    return shape;
}

std::uint64_t heldLevelBytes(const TextureShape& shape, std::uint32_t width, std::uint32_t height)
{
    return shape.copied ? bc7LevelBytes(width, height) : textureLevelBytes(shape.format, width, height);
}

std::expected<std::vector<std::uint8_t>, std::string> heldLevel(const TextureFile& file, const TextureShape& shape,
                                                                std::size_t image, std::size_t level)
{
    const Texture& texture = file.texture();
    const TextureShape::Image& held = shape.images.at(image);
    const std::size_t stored = held.firstLevel + level;
    auto bytes = file.decode(image, stored);
    if (!bytes) return bytes;
    const std::uint32_t width = texture.images[image].levels[stored].width;
    const std::uint32_t height = texture.images[image].levels[stored].height;
    if (isBlockFormat(texture.format) && !isBlockFormat(shape.format)) {
        *bytes = decodeBlocks(texture.format, *bytes, width, height);
    }
    if (held.onProcessor) *bytes = halve(*bytes, width, height, shape.format);
    return bytes;
}

BudgetPlan planBudget(std::span<const Texture* const> textures, bool blocksSampled, std::uint64_t budget,
                      const std::vector<bool>& copied)
{
    const auto isCopied = [&](std::size_t i) { return i < copied.size() && copied[i]; };
    BudgetPlan plan;
    for (std::size_t i = 0; i < textures.size(); ++i) {
        plan.shapes.push_back(textureShape(*textures[i], blocksSampled, false, isCopied(i)));
        plan.bytesBefore += plan.shapes.back().bytes;
    }
    plan.bytes = plan.bytesBefore;
    std::vector<std::size_t> largestFirst(textures.size());
    std::ranges::iota(largestFirst, std::size_t(0));
    std::ranges::stable_sort(largestFirst, std::ranges::greater{}, [&](std::size_t i) { return plan.shapes[i].bytes; });
    for (const std::size_t i : largestFirst) {
        if (plan.bytes <= budget) break;
        TextureShape half = textureShape(*textures[i], blocksSampled, true, isCopied(i));
        if (half.bytes >= plan.shapes[i].bytes) continue;
        plan.bytes -= plan.shapes[i].bytes - half.bytes;
        plan.shapes[i] = std::move(half);
    }
    return plan;
}

std::vector<std::uint8_t> decodeBlocks(TextureFormat format, std::span<const std::uint8_t> blocks, std::uint32_t width,
                                       std::uint32_t height)
{
    std::vector<std::uint8_t> out(std::size_t(width) * height * 4);
    const std::uint32_t across = (width + 3) / 4;
    const std::size_t blockBytes = textureLevelBytes(format, 4, 4);
    for (std::uint32_t by = 0; by < (height + 3) / 4; ++by) {
        for (std::uint32_t bx = 0; bx < across; ++bx) {
            const std::uint8_t* block = blocks.data() + (std::size_t(by) * across + bx) * blockBytes;
            const std::uint8_t* colour = format == TextureFormat::Bc1 ? block : block + 8;
            const auto palette = colourPalette(colour, format == TextureFormat::Bc1);
            std::array<std::uint8_t, 8> alphas{};
            if (format == TextureFormat::Bc3) {
                const unsigned a0 = block[0], a1 = block[1];
                alphas[0] = std::uint8_t(a0);
                alphas[1] = std::uint8_t(a1);
                for (unsigned i = 1; i < 7; ++i) {
                    if (a0 > a1) {
                        alphas[i + 1] = std::uint8_t(((7 - i) * a0 + i * a1 + 3) / 7);
                    } else if (i < 5) {
                        alphas[i + 1] = std::uint8_t(((5 - i) * a0 + i * a1 + 2) / 5);
                    }
                }
                if (a0 <= a1) {
                    alphas[6] = 0;
                    alphas[7] = 255;
                }
            }
            std::uint64_t alphaBits = 0;
            for (int i = 0; i < 6; ++i) alphaBits |= std::uint64_t(block[2 + i]) << (8 * i);
            for (unsigned py = 0; py < 4; ++py) {
                for (unsigned px = 0; px < 4; ++px) {
                    const std::uint32_t x = bx * 4 + px;
                    const std::uint32_t y = by * 4 + py;
                    if (x >= width || y >= height) continue;
                    const unsigned index = py * 4 + px;
                    const unsigned pick = (colour[4 + py] >> (2 * px)) & 3;
                    std::uint8_t* pixel = out.data() + (std::size_t(y) * width + x) * 4;
                    for (int c = 0; c < 4; ++c) pixel[c] = palette[pick][c];
                    if (format == TextureFormat::Bc2) {
                        const unsigned nibble = (block[index / 2] >> (4 * (index % 2))) & 15;
                        pixel[3] = std::uint8_t(nibble * 17);
                    } else if (format == TextureFormat::Bc3) {
                        pixel[3] = alphas[(alphaBits >> (3 * index)) & 7];
                    }
                }
            }
        }
    }
    return out;
}

} // namespace wallpaperx::we
