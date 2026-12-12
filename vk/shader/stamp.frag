// SPDX-License-Identifier: MIT
#version 450
layout(location=0) in vec2 v_uv;
layout(location=0) out vec4 colour;
void main() { colour = vec4(v_uv, 1.0, 1.0); }
