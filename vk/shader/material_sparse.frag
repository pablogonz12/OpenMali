#version 450
// SPDX-License-Identifier: MIT
layout(location=0) out vec4 out_color;
layout(set=1, binding=9, std140) uniform U {
    vec4 pad[4];
    vec4 colour;
    vec4 tail;
} u[3];
layout(set=1, binding=12, std140) uniform V {
    vec4 pad[4];
    vec4 colour;
    vec4 tail;
} v;
void main() {
    out_color = gl_FragCoord.x < 128.0 ? u[2].colour : v.colour;
}
