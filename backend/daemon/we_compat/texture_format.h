// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <utility>

namespace wallpaperx::we {

// The layout of a decoded level's bytes. Embedded PNG and JPEG pictures decode to Rgba8; the block
// formats stay compressed, since the GPU samples them as they are.
enum class TextureFormat {
    Rgba8, // R, G, B, A
    Rg8,
    R8,
    Bc1, // 8 bytes per 4x4 block
    Bc2, // 16 bytes per 4x4 block, explicit 4-bit alpha
    Bc3, // 16 bytes per 4x4 block, interpolated alpha
};

// The number a .tex file gives the format (spec_tex.md), which shaders also compare against.
// `format` must be an enumerator.
constexpr std::uint32_t textureFormatNumber(TextureFormat format)
{
    switch (format) {
    case TextureFormat::Rgba8: return 0;
    case TextureFormat::Bc3: return 4;
    case TextureFormat::Bc2: return 6;
    case TextureFormat::Bc1: return 7;
    case TextureFormat::Rg8: return 8;
    case TextureFormat::R8: return 9;
    }
    std::unreachable();
}

} // namespace wallpaperx::we
