#version 450
layout(push_constant) uniform P { vec4 rect; vec4 color; } p;
layout(location=0) out vec4 col;
void main()
{
   vec2 v[3] = vec2[](vec2(0,0), vec2(2,0), vec2(0,2));
   vec2 q = p.rect.xy + v[gl_VertexIndex] * p.rect.zw;
   gl_Position = vec4(q * 2.0 - 1.0, 0, 1);
   col = p.color;
}
