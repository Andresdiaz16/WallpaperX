// SPDX-License-Identifier: GPL-3.0-or-later
#version 460

// One triangle over all of the viewport.
void main() {
    gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
