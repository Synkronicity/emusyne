#version 450
// Xenos's pixel shader skeleton: xenos_shader_spirv.cpp puts a translated program in place of
// xenos_generated()'s body, which reads the interpolators (xenos_interpolator) and writes the colour
// exports (x_c0-x_c3). Built twice: with XENOS_DEPTH, for the shaders that export their depth
// (x_depth.x, which starts as the rasterised depth), and without, so the rest keep early depth tests.

// The draw's vertex memory: a pixel shader's vertex fetches read buffers from it by an index they
// compute (Rise of the Tomb Raider's), as a vertex shader's do.
layout(std430, set = 0, binding = 0) readonly buffer xenos_vertex_block { uint words[]; } xenos_vertex_memory;

#include "xenos_ops.glsl"

#include "xenos_pixel_head.glsl"

#include "xenos_vertex_fetch.glsl"

void xenos_generated() {
    x_c0 = xenos_every_op(xenos_interpolator(0u)) + xenos_param_gen() + xenos_vertex_fetch(0.0, 0u, 0u, 0u, 0u, 0u);
    xenos_inputs_kept();
#ifdef XENOS_DEPTH
    x_depth = x_c0;
#endif
}

#include "xenos_pixel_main.glsl"
