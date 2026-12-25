// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Of which layers the user is told what a scene asks for in vain (Unmet::said, we_unmet.h).

#include "scene.h"
#include "we_unmet.h"

#include <optional>
#include <vector>

namespace wallpaperx::we {

// A layer that asks for something in vain, which shows only where the layer does.
struct Asker {
    const SceneObject* object = nullptr;
    // Its effects that must be on for it to show, one of them at least; none: whichever are.
    std::vector<const EffectInstance*> effects;
};
// Those that ask for `entry`. Nothing: it is the scene's or a script's own, and shows whatever its layers do.
std::optional<std::vector<Asker>> askersOf(const Scene& scene, const Unmet& entry);
// What of a layer such a thing is about, where only its kind tells.
NotDrawn::About aboutOf(NotDrawnKind kind);

// Whether the layer's own angles turn it out of the scene's plane, or a setting or its animation may.
bool mayTilt(const SceneObject& object);

} // namespace wallpaperx::we
