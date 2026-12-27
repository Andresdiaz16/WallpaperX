// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// How a scene's sound layers stand (we_render/scene_sounds.h), kept for another build of the scene to go on from.

#include "scene_values.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <variant>
#include <vector>

namespace wallpaperx::we {

struct SoundSilent {};
// That file, whose beginning was, or would have been, at `began`, in the scene's time; many times its length ago for one that loops.
struct SoundPlaying {
    std::size_t file = 0;
    double began = 0;
};
struct SoundWaiting {
    double until = 0;
};
// So far into a file, or with so long still to wait.
struct SoundPaused {
    std::optional<std::size_t> file;
    double held = 0;
};
using SoundState = std::variant<SoundSilent, SoundPlaying, SoundWaiting, SoundPaused>;
// It plays, or will by itself.
inline bool goesOn(const SoundState& state) { return std::holds_alternative<SoundPlaying>(state) || std::holds_alternative<SoundWaiting>(state); }

// One layer, with what its scripts said of it, and whether it is one file again and again.
struct SoundKept {
    SoundState state;
    SoundRun::Phase phase = SoundRun::Phase::Plays;
    bool loops = false;
};
// By layer.
using SoundsKept = std::vector<SoundKept>;
inline bool goesOn(const SoundsKept& kept)
{
    return std::ranges::any_of(kept, [](const SoundKept& layer) { return goesOn(layer.state); });
}

} // namespace wallpaperx::we
