#version 450
// SPDX-License-Identifier: MIT
layout(location=0) out vec4 out_color;
layout(set=1, binding=9, std140) uniform U {
    vec4 pad[4];
    vec4 colour;
    vec4 tail;
} u[4];
void main() { out_color = u[3].colour; }
