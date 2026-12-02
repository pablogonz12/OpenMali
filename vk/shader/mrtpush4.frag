#version 450
/* SPDX-License-Identifier: MIT */
/* MRT FAU regression: every colour is read from the API push block. */
layout(push_constant) uniform P { vec4 colour[4]; } pc;
layout(location=0) out vec4 o0;
layout(location=1) out vec4 o1;
layout(location=2) out vec4 o2;
layout(location=3) out vec4 o3;
void main()
{
   o0 = pc.colour[0];
   o1 = pc.colour[1];
   o2 = pc.colour[2];
   o3 = pc.colour[3];
}
