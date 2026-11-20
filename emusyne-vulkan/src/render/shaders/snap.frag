#version 450
#extension GL_GOOGLE_include_directive : require
#include "dc_shading.glsl"
layout(location = 0) out vec4 o_color;

void main() {
    vec4 c = dc_shade();
    if (u.atest != 0 && c.a < u.aref) discard;
    o_color = c;
    gl_FragDepth = dc_depth(v_uvw.z);
}
