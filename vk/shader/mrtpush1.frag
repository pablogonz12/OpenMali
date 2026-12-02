#version 450
/* SPDX-License-Identifier: MIT */
/* MRT FAU regression: every colour is read from the API push block. */
layout(push_constant) uniform P { vec4 colour[4]; } pc;
layout(location=0) out vec4 o0;
void main()
{
   o0 = pc.colour[0];
}
