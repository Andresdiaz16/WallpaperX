// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The values a scene's fields take in a still frame: nothing moves, no script runs, and every
// setting stands at the value project.json gives it.

#include "scene.h"
#include "we_project.h"

#include <span>

namespace wallpaperx::we {

// Outermost first: a binding to a setting the item has, whose value suits the field, gives that value;
// one to a setting it lacks, or whose value does not suit the field, passes to the field written
// inside it. A keyframe animation, bound or not, gives its first keyframes (added to the written value
// when relative), component by component, the written value standing for a component without a
// channel. Otherwise the written value. A colour setting gives three numbers, a slider one and a
// checkbox 1 or 0, a combo or text the numbers its text holds (we_numbers.h); one number fills every
// component of a vector field and of a constant written with several.
double stillValue(const Field<double>& field, std::span<const Setting> settings);
bool stillValue(const Field<bool>& field, std::span<const Setting> settings);
Vec2 stillValue(const Field<Vec2>& field, std::span<const Setting> settings);
Vec3 stillValue(const Field<Vec3>& field, std::span<const Setting> settings);
Constant stillValue(const Field<Constant>& field, std::span<const Setting> settings);

} // namespace wallpaperx::we
