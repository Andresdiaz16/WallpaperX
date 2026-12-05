// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// How every compiled Wallpaper Engine program takes its inputs, the same for all of them, so one
// descriptor set layout and one pipeline layout serve every material:
//
//   set 0, binding 0       uniform buffer: the program's parameters, std140, at the offsets its
//                          Program::parameters give; present in the layout even when the program
//                          has none (uniformBytes 0), so a draw binds a placeholder
//   set 0, binding 1 + N   combined image sampler for slot N (g_TextureN), N < kTextureSlots
//
// Every binding is visible to the vertex and the fragment stage: built-in shaders sample in the
// vertex stage too (morph targets). No push constants. Vertex inputs are at the locations
// Program::attributes gives; the fragment colour is written to location 0.

#include "scene.h"

#include <cstdint>

namespace wallpaperx::we::shader_layout {

inline constexpr std::uint32_t kSet = 0;
inline constexpr std::uint32_t kUniformBinding = 0;
inline constexpr std::uint32_t kTextureSlots = 16;
inline constexpr std::uint32_t kFirstTextureBinding = 1;
inline constexpr std::uint32_t kColorOutputLocation = 0;
// The uniform buffer range every Vulkan device must accept (maxUniformBufferRange's minimum).
inline constexpr std::uint32_t kMaxUniformBytes = 16384;
// Vertex inputs: the Vulkan minimum of maxVertexInputAttributes, so every device binds them.
inline constexpr std::uint32_t kMaxVertexInputLocations = 16;
// Locations between the stages: above the Vulkan minimum of 16 (64 output components), so the drawing
// must still compare a program's with the device's own maxVertexOutputComponents. Basis in PLAN.md.
inline constexpr std::uint32_t kMaxVaryingLocations = 32;

static_assert(kTextureSlots == kMaxPassTextures, "a material can name a texture for every slot a program has");

constexpr std::uint32_t textureBinding(std::uint32_t slot) { return kFirstTextureBinding + slot; }

} // namespace wallpaperx::we::shader_layout
