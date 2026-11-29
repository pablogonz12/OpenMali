#version 450
#extension GL_EXT_geometry_shader : require
layout(location = 0) out vec4 color;
void main() { color = vec4(float(gl_Layer)); }
