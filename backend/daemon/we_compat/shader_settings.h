// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "scene.h"
#include "shader_program.h"

#include <functional>
#include <string>
#include <string_view>

namespace wallpaperx::we {

// Into EffectPassValues::unset, and shares, of each effect of `scene`: every setting its shaders take as numbers and the scene leaves
// out, at the value it has without: the material's, else the shader's own default. A script may read and set them all,
// and knows only what it is told. An effect whose files do not read is left as it is. `input` gives a shader's files by its
// name, null where they do not read.
void writeOutSettings(Scene& scene, const std::function<const ProgramInput*(const std::string&)>& input);

// What of the layer's own the drawing gives in the uniform, over which a setting counts as a share: without one it is drawn
// as with 1, and any other as with 0.
enum class LayersOwn { None, Color4, Color, Alpha, Brightness };
inline LayersOwn layersOwn(std::string_view uniform)
{
    if (uniform == "g_Color4") return LayersOwn::Color4;
    if (uniform == "g_Color") return LayersOwn::Color;
    if (uniform == "g_UserAlpha" || uniform == "g_Alpha") return LayersOwn::Alpha;
    if (uniform == "g_Brightness") return LayersOwn::Brightness;
    return LayersOwn::None;
}

} // namespace wallpaperx::we
