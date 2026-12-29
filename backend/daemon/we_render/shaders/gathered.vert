// SPDX-License-Identifier: GPL-3.0-or-later
#version 460

// Over the whole of a layer's canvas, with where each of its points lies on what the layer is laid onto. The locations and
// the block are those SceneRenderer::Builder::gathered() gives, the bindings shader_layout.h's.
layout(location = 0) in vec3 position;
layout(location = 1) in vec2 place;
layout(set = 0, binding = 0, std140) uniform Block { mat4 layerOnto; vec4 look; float apart; };
layout(location = 0) out vec3 onto;

void main() {
    onto = (layerOnto * vec4(position, 1.0)).xyw;
    gl_Position = vec4(place * 2.0 - 1.0, 0.5, 1.0);
}
