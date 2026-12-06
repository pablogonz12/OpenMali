// SPDX-License-Identifier: MIT
#version 450
layout(set=0,binding=0,std140) uniform U { uvec4 v; } u;
layout(location=0) out uvec4 color;
void main() { color = u.v; }
