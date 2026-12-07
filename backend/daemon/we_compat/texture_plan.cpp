// SPDX-License-Identifier: GPL-2.0-or-later

#include "texture_plan.h"

#include <algorithm>
#include <array>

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

TextureShape textureShape(const Texture& texture, bool blocksSampled, std::uint32_t halvings)
{
    TextureShape shape;
    shape.halvings = halvings;
    bool processorHalved = false;
    for (const TextureImage& image : texture.images) {
        TextureShape::Image held;
        const auto stored = std::uint32_t(image.levels.size());
        held.firstLevel = std::min(halvings, stored - 1);
        held.extraHalvings = halvings - held.firstLevel;
        processorHalved = processorHalved || held.extraHalvings > 0;
        if (held.extraHalvings == 0) {
            for (std::uint32_t i = held.firstLevel; i < stored; ++i) {
                held.levels.push_back({image.levels[i].width, image.levels[i].height});
            }
        } else {
            const TextureLevel& last = image.levels.back();
            const std::uint32_t shift = std::min(held.extraHalvings, 31u);
            held.levels.push_back({std::max(last.width >> shift, 1u), std::max(last.height >> shift, 1u)});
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

std::expected<std::vector<std::uint8_t>, std::string> heldLevel(const TextureFile& file, const TextureShape& shape,
                                                                std::size_t image, std::size_t level)
{
    const Texture& texture = file.texture();
    const TextureShape::Image& held = shape.images.at(image);
    const std::size_t stored = held.extraHalvings == 0 ? held.firstLevel + level : texture.images[image].levels.size() - 1;
    auto bytes = file.decode(image, stored);
    if (!bytes) return bytes;
    std::uint32_t width = texture.images[image].levels[stored].width;
    std::uint32_t height = texture.images[image].levels[stored].height;
    if (isBlockFormat(texture.format) && !isBlockFormat(shape.format)) {
        *bytes = decodeBlocks(texture.format, *bytes, width, height);
    }
    for (std::uint32_t i = 0; i < held.extraHalvings && (width > 1 || height > 1); ++i) {
        *bytes = halve(*bytes, width, height, shape.format);
        width = std::max(width / 2, 1u);
        height = std::max(height / 2, 1u);
    }
    return bytes;
}

BudgetPlan planBudget(std::span<const Texture* const> textures, bool blocksSampled, std::uint64_t budget)
{
    BudgetPlan plan;
    for (const Texture* texture : textures) {
        plan.shapes.push_back(textureShape(*texture, blocksSampled, 0));
        plan.bytesBefore += plan.shapes.back().bytes;
    }
    plan.bytes = plan.bytesBefore;
    // A shape whose next halving would not shrink it is left alone from then on.
    std::vector<bool> stuck(textures.size(), false);
    while (plan.bytes > budget) {
        std::size_t largest = textures.size();
        for (std::size_t i = 0; i < textures.size(); ++i) {
            if (!stuck[i] && (largest == textures.size() || plan.shapes[i].bytes > plan.shapes[largest].bytes)) largest = i;
        }
        if (largest == textures.size()) break;
        // A block texture halved past its stored levels is decoded to four bytes a pixel, which only a
        // second halving makes smaller than its blocks were.
        TextureShape next;
        for (std::uint32_t more = 1; more <= 3; ++more) {
            next = textureShape(*textures[largest], blocksSampled, plan.shapes[largest].halvings + more);
            if (next.bytes < plan.shapes[largest].bytes) break;
        }
        if (next.bytes >= plan.shapes[largest].bytes) {
            stuck[largest] = true;
            continue;
        }
        plan.bytes -= plan.shapes[largest].bytes - next.bytes;
        plan.shapes[largest] = std::move(next);
    }
    plan.fits = plan.bytes <= budget;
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
