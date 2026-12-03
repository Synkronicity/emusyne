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
    // The alpha test, on colour 0's alpha before blending: the functions are Vulkan's order.
    const uint test = xenos_constants.alpha_test;
    if ((test & 8u) != 0u) {
        const float a = x_c0.a, ref = xenos_constants.alpha_ref;
        const uint f = test & 7u;
        const bool pass = f == 0u ? false : f == 1u ? a < ref : f == 2u ? a == ref : f == 3u ? a <= ref :
                          f == 4u ? a > ref : f == 5u ? a != ref : f == 6u ? a >= ref : true;
        if (!pass) discard;
    }
    o_color0 = x_c0;
}
