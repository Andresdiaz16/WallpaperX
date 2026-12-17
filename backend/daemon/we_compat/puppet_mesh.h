// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Of a puppet's mesh (.mdl, docs/phase4/spec_models.md) only what tells whether the layer's plain picture, which is drawn in
// its place, already is the figure.

#include "daemon/we_compat/scene.h"

#include <cstddef>
#include <optional>
#include <string_view>

namespace wallpaperx::we {

inline constexpr std::size_t kMaxPuppetBytes = 16u << 20;

// The width and height of the figure the mesh makes, in the layer's units, where its picture holds the figure's parts in other
// places than the mesh does. Nothing where the two agree, and for a file this does not read.
std::optional<Vec2> figureInPieces(std::string_view mdl);

} // namespace wallpaperx::we
