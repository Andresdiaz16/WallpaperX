// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "daemon/we_compat/scene.h"
#include "tests/we_item_fixture.h"

#include <cstddef>
#include <format>
#include <string>
#include <utility>

namespace wallpaperx::testing {

// The glow's built-in materials with stand-in shaders written here: the first pass keeps what is over
// the threshold, times the strength; the blurs copy; the last adds the result to the frame.
inline we_item::Files glowAssets()
{
    constexpr const char* clipVertex = R"(
attribute vec3 a_Position;
attribute vec2 a_TexCoord;
varying vec2 v_TexCoord;
void main() {
    gl_Position = vec4(a_Position, 1.0);
    v_TexCoord = a_TexCoord;
}
)";
    constexpr const char* bright = R"(
uniform sampler2D g_Texture0;
uniform float g_BloomStrength; // {"material":"bloomstrength","default":1}
uniform float g_BloomThreshold; // {"material":"bloomthreshold","default":0.5}
varying vec2 v_TexCoord;
void main() {
    vec3 c = texSample2D(g_Texture0, v_TexCoord).rgb;
    gl_FragColor = vec4(max(c - vec3(g_BloomThreshold, g_BloomThreshold, g_BloomThreshold), vec3(0.0, 0.0, 0.0)) * g_BloomStrength, 1.0);
}
)";
    constexpr const char* add = R"(
uniform sampler2D g_Texture0;
uniform sampler2D g_Texture1;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = vec4(texSample2D(g_Texture0, v_TexCoord).rgb + texSample2D(g_Texture1, v_TexCoord).rgb, 1.0);
}
)";
    constexpr const char* copy = R"(
uniform sampler2D g_Texture0;
varying vec2 v_TexCoord;
void main() {
    gl_FragColor = texSample2D(g_Texture0, v_TexCoord);
}
)";
    we_item::Files files = {{"shaders/glowbright.vert", clipVertex}, {"shaders/glowbright.frag", bright},
                   {"shaders/glowcopy.vert", clipVertex},   {"shaders/glowcopy.frag", copy},
                   {"shaders/glowadd.vert", clipVertex},    {"shaders/glowadd.frag", add}};
    const std::pair<const char*, const char*> passes[] = {{"glowbright", R"("_rt_FullFrameBuffer")"},
                                                          {"glowcopy", R"("_rt_4FrameBuffer")"},
                                                          {"glowcopy", R"("_rt_8FrameBuffer")"},
                                                          {"glowadd", R"("_rt_FullFrameBuffer", "_rt_Bloom")"}};
    for (std::size_t i = 0; i < we::kGlowMaterials.size(); ++i) {
        files.emplace_back(std::string(we::kGlowMaterials[i]),
                           std::format(R"({{"passes": [{{"shader": "{}", "textures": [{}]}}]}})", passes[i].first, passes[i].second));
    }
    return files;
}

}  // namespace wallpaperx::testing
