// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The shader of a text with an outline, a blur or a shadow, or on a canvas with its box, written as an item's are, so that it blends as they do: the
// install's common_blending.h has the blend modes. TextPainter is the same on the processor, but for the box.

namespace wallpaperx::we {

// No file can have it.
inline constexpr const char* kStyledTextShader = "wallpaperx:styled-text";

inline constexpr const char* kStyledTextVertex = R"(
uniform mat4 g_ModelViewProjectionMatrix;

attribute vec3 a_Position;
attribute vec2 a_TexCoord;

varying vec2 v_TexCoord;
#if BLENDMODE
varying vec3 v_Onto;
#endif

void main() {
    v_TexCoord = a_TexCoord;
    gl_Position = mul(vec4(a_Position, 1.0), g_ModelViewProjectionMatrix);
#if BLENDMODE
    v_Onto = gl_Position.xyw;
#endif
}
)";

// g_Texture0 holds how much of a pixel the letters cover, and how many of its pixels that lies inside their edge. In those
// pixels: g_TextLook the outline, what the edges of letters and shadow soften to each side, and how much room the picture has
// around the letters, 0 where it holds no distances: clear pixels nearer to the words than to the box are kClearNearWords then. g_TextPlace: the picture on
// what is drawn, a scale and then an offset. g_TextShadowPlace: how far off the shadow lies, and the picture's size. The box, seen only on a layer's own canvas, is laid under the words here: laid
// there first, words that are partly clear would take its colour for more than it shows. ONCANVAS: drawn on that canvas.
inline constexpr const char* kStyledTextFragment = R"(
#if BLENDMODE
#include "common_blending.h"
#endif

uniform sampler2D g_Texture0;
uniform vec4 g_Color4;
uniform vec4 g_TextOutlineColor;
uniform vec4 g_TextShadowColor;
uniform vec4 g_TextLook;
uniform vec4 g_TextPlace;
uniform vec4 g_TextShadowPlace;
uniform vec4 g_TextBoxPlace;
uniform vec4 g_TextBoxColor;

varying vec2 v_TexCoord;
#if BLENDMODE
uniform sampler2D g_Texture4; // {"hidden":true,"default":"_rt_FullFrameBuffer"}
varying vec3 v_Onto;
#endif

float covered(float inside, float soft) {
    if (soft <= 0.5) return saturate(inside + 0.5);
    float t = saturate((inside / soft + 1.0) * 0.5);
    return t * t * (3.0 - 2.0 * t);
}

#if ONCANVAS
// As much of a soft edge as covers a thirtieth or more.
#define SEEN 0.8

// How far inside the letters' edge `at` is, of which the picture says `inside`: past its sides what it says there, and the way to it.
float told(vec2 at, float inside) {
    return inside - length(max(abs(at - vec2(0.5, 0.5)) - vec2(0.5, 0.5), vec2(0.0, 0.0)) * g_TextShadowPlace.zw);
}
#endif

void main() {
    vec2 at = v_TexCoord * g_TextPlace.xy + g_TextPlace.zw;
    vec2 words = texSample2D(g_Texture0, at).rg;
    float fill = words.r;
    bool beside = words.r * 255.0 > 0.5;
    if (g_TextLook.w == 0.0 && words.r * 255.0 < 1.5) fill = 0.0;
    if (g_TextLook.y > 0.0) fill = covered(words.g, g_TextLook.y);
    float whole = fill;
    if (g_TextLook.x > 0.0) whole = max(fill, covered(words.g + g_TextLook.x, g_TextLook.y));
    float letters = whole * g_Color4.a;
    float shadow = 0.0;
    float under = 0.0;
    float beneath = 0.0;
    if (g_TextShadowColor.a > 0.0) {
        beneath = texSample2D(g_Texture0, at - g_TextShadowPlace.xy).g;
        under = covered(beneath + g_TextLook.x, g_TextLook.z);
        shadow = saturate(under * g_TextShadowColor.a) * g_Color4.a * (1.0 - letters);
    }
    float alpha = letters + shadow;
    float share = 1.0;
    if (alpha > 0.0) share = letters / alpha;
#if ONCANVAS
    // Where nothing is, the colour of what is nearest: what an effect mixes across an edge then has no rim.
    bool onBox = g_TextBoxColor.a > 0.0 && at.x >= g_TextBoxPlace.x && at.y >= g_TextBoxPlace.y && at.x < g_TextBoxPlace.z && at.y < g_TextBoxPlace.w;
    float clear = 0.0;
    if (alpha == 0.0) clear = 1.0;
    float edge = told(at, words.g) + g_TextLook.x + g_TextLook.y * SEEN;
    if (g_TextShadowColor.a > 0.0 && !onBox) {
        // What is too thin to be seen is mixed as much as the rest, so it counts as nothing.
        clear = 1.0 - saturate(max(whole, under * min(g_TextShadowColor.a, 1.0)) * 32.0);
        float shadowEdge = told(at - g_TextShadowPlace.xy, beneath) + g_TextLook.x + g_TextLook.z * SEEN;
        // Over four pixels: few effects mix so finely that a sharp seam between the two would not show.
        share = mix(share, saturate((edge - shadowEdge) * 0.25 + 0.5), clear);
        edge = max(edge, shadowEdge);
    }
#endif
    vec3 color = mix(g_TextShadowColor.rgb, mix(g_TextOutlineColor.rgb, g_Color4.rgb, fill), share);
#if ONCANVAS
    if (onBox) {
        float both = alpha + g_TextBoxColor.a * (1.0 - alpha);
        color = mix(g_TextBoxColor.rgb, color, alpha / both);
        alpha = both;
    } else if (g_TextBoxColor.a > 0.0) {
        // Around the box, its own, but for what lies nearer to the words.
        vec2 off = max(max(g_TextBoxPlace.xy - at, at - g_TextBoxPlace.zw), vec2(0.0, 0.0)) * g_TextShadowPlace.zw;
        if (g_TextLook.w > 0.0) beside = edge > -length(off);
        if (!beside) color = mix(color, g_TextBoxColor.rgb, clear);
    }
#endif
#if BLENDMODE
    vec4 behind = texSample2D(g_Texture4, v_Onto.xy / v_Onto.z * vec2(0.5, 0.5) + vec2(0.5, 0.5));
    gl_FragColor = vec4(ApplyBlending(BLENDMODE, behind.rgb, color, alpha), behind.a);
#else
    gl_FragColor = vec4(color, alpha);
#endif
}
)";

} // namespace wallpaperx::we
