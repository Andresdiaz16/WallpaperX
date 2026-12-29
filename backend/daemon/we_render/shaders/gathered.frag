// SPDX-License-Identifier: GPL-3.0-or-later
#version 460

// The picture of a layer that passes on what is behind it, given the layer's colour and opacity. Where `apart` is not 0,
// layers were drawn on it over the picture behind them, each with its own blending, and `drawn` is what came of it, its
// alpha how far they cover it. They are then told from it first: the colour and alpha that, laid over `behind`, give
// `drawn`. Where they brighten or darken more than their alpha tells, as one added to the picture does, the alpha is the
// least that can.
layout(set = 0, binding = 0, std140) uniform Block { mat4 layerOnto; vec4 look; float apart; };
layout(set = 0, binding = 1) uniform sampler2D drawn;
layout(set = 0, binding = 2) uniform sampler2D behind;
layout(location = 0) in vec3 onto;
layout(location = 0) out vec4 color;

// One step of an 8-bit channel is rounding, not a change.
const float kRounding = 1.5 / 255.0;
// From this alpha on rounding shifts the colour told by a tenth at most. Below it as much of the change is left out as keeps to that.
const float kTelling = 16.0 / 255.0;

vec4 toldApart(vec4 now) {
    const vec3 before = texture(behind, onto.xy / onto.z * 0.5 + 0.5).rgb;
    const vec3 change = now.rgb - before;
    const vec3 room = mix(before, 1.0 - before, greaterThan(change, vec3(0.0)));
    const vec3 least = mix(vec3(0.0), abs(change) / max(room, vec3(kRounding)), greaterThan(abs(change), vec3(kRounding)));
    const float alpha = clamp(max(now.a, max(least.r, max(least.g, least.b))), 0.0, 1.0);
    // Clear, it keeps the colour behind, so that what an effect mixes across the edge has no rim.
    if (alpha == 0.0) return vec4(before, 0.0);
    const vec3 sure = sign(change) * max(abs(change) - kRounding * max(1.0 - alpha / kTelling, 0.0), vec3(0.0));
    return vec4(clamp(before + sure / alpha, 0.0, 1.0), alpha);
}

void main() {
    const vec4 now = texelFetch(drawn, ivec2(gl_FragCoord.xy), 0);
    color = (apart != 0.0 ? toldApart(now) : now) * look;
}
