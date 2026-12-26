// SPDX-License-Identifier: GPL-3.0-or-later
#version 460

// Leaves only the pixels in which the two pictures differ, for an occlusion query to count. The bindings are
// shader_layout.h's of texture slots 0 and 1.
layout(set = 0, binding = 1) uniform sampler2D one;
layout(set = 0, binding = 2) uniform sampler2D other;

void main() {
    const ivec2 at = ivec2(gl_FragCoord.xy);
    if (texelFetch(one, at, 0) == texelFetch(other, at, 0)) discard;
}
