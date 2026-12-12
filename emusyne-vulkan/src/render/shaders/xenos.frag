#version 450
// Xenos's pixel shader skeleton: xenos_shader_spirv.cpp puts a translated program in place of
// xenos_generated()'s body, which reads the interpolators (xenos_interpolator) and writes the colour
// exports (x_c0-x_c3). Built twice: with XENOS_DEPTH, for the shaders that export their depth
// (x_depth.x, which starts as the rasterised depth), and without, so the rest keep early depth tests.

#include "xenos_ops.glsl"

#include "xenos_pixel_head.glsl"

void xenos_generated() {
    x_c0 = xenos_every_op(xenos_interpolator(0u)) + xenos_param_gen();
#ifdef XENOS_DEPTH
    x_depth = x_c0;
#endif
}

#include "xenos_pixel_main.glsl"
