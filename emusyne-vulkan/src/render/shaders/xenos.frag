#version 450
// Xenos's pixel shader skeleton: xenos_shader_spirv.cpp puts a translated program in place of
// xenos_generated()'s body, which reads the interpolators (xenos_interpolator) and writes the colour
// exports (x_c0-x_c3).

#include "xenos_ops.glsl"

layout(location = 0) in vec4 i_interpolators[16];
layout(location = 0) out vec4 o_color0;

vec4 x_c0, x_c1, x_c2, x_c3;

vec4 xenos_interpolator(const uint i) { return i_interpolators[i]; }

void xenos_generated() {
    x_c0 = xenos_every_op(xenos_interpolator(0u));
}

void main() {
    x_c0 = vec4(0.0); x_c1 = x_c0; x_c2 = x_c0; x_c3 = x_c0;
    xenos_generated();
    o_color0 = x_c0;
}
