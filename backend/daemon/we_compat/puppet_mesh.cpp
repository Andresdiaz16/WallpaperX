// SPDX-License-Identifier: GPL-3.0-or-later

#include "puppet_mesh.h"

#include "byte_cursor.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>

namespace wallpaperx::we {

namespace {

// One axis: where the mesh has each vertex, `x`, over where the picture has it, `u`, 0 to 1.
struct Axis {
    double n = 0, u = 0, x = 0, uu = 0, ux = 0, xx = 0;
    double least = 0, most = 0;
    void add(double atU, double atX)
    {
        least = n == 0 ? atX : std::min(least, atX);
        most = n == 0 ? atX : std::max(most, atX);
        ++n;
        u += atU;
        x += atX;
        uu += atU * atU;
        ux += atU * atX;
        xx += atX * atX;
    }
    double spread() const { return xx - x * x / n; }
    // What of the spread one stretch of the whole picture, the best there is, does not explain.
    double leftOver() const
    {
        const double across = uu - u * u / n;
        const double along = ux - u * x / n;
        return across > 0 ? spread() - along * along / across : spread();
    }
};

// Of a vertex: its bytes, its place being the first two numbers and the picture's the last two; 0 for a layout not known.
std::size_t strideOf(std::uint32_t format)
{
    switch (format) {
    case 0x00000009: return 20;
    case 0x0000000F: return 48;
    case 0x01800009: return 52;
    case 0x0180000F: return 80;
    case 0x0181000E: return 84;
    default: return 0;
    }
}

} // namespace

std::optional<Vec2> figureInPieces(std::string_view mdl)
{
    ByteCursor read(mdl);
    const auto magic = read.take(9);
    int version = 0;
    if (!magic || !magic->starts_with("MDLV") || std::from_chars(magic->data() + 4, magic->data() + 8, version).ec != std::errc()) return std::nullopt;
    std::optional<std::uint32_t> format = read.u32();
    if (!read.take(8)) return std::nullopt;
    const std::size_t name = mdl.find('\0', read.position());
    if (name == mdl.npos || !read.take(name + 1 - read.position()) || !read.take(version >= 17 ? 28 : 4)) return std::nullopt;
    if (version >= 16) format = read.u32();
    const std::optional<std::uint32_t> bytes = read.u32();
    const std::size_t stride = strideOf(format.value_or(0));
    const auto vertices = read.take(bytes.value_or(0));
    if (stride == 0 || !vertices || vertices->size() < stride) return std::nullopt;

    Axis across, down;
    for (std::size_t at = 0; at + stride <= vertices->size(); at += stride) {
        ByteCursor place(vertices->substr(at, 8));
        ByteCursor picture(vertices->substr(at + stride - 8, 8));
        const std::array<float, 4> numbers{*place.f32(), *place.f32(), *picture.f32(), *picture.f32()};
        if (!std::ranges::all_of(numbers, [](float number) { return std::isfinite(number); })) return std::nullopt;
        across.add(numbers[2], numbers[0]);
        down.add(numbers[3], numbers[1]);
    }
    // Of the user's puppets the one stretch explains all of a whole picture's, to a rounding, and leaves over 8 parts in 100 or
    // more of one taken apart.
    constexpr double kApart = 0.01;
    const double spread = across.spread() + down.spread();
    if (!(across.leftOver() + down.leftOver() > kApart * spread)) return std::nullopt;
    return Vec2{across.most - across.least, down.most - down.least};
}

} // namespace wallpaperx::we
