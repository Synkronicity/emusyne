#version 450
// Xenos's pixel shader interpreter (xenos_interp.glsl): the draw's pixel shader run from its steps in
// the steps buffer (push constants program.z, program.w), for a draw whose own pipeline is still being
// built. Otherwise as xenos.frag, whose declarations and main it shares; built three times the same way
// (XENOS_DEPTH: with the depth export; XENOS_ROUNDED with it: its depth, its own or the rasterised one, as EDRAM holds it).

// The draw's vertex memory, as xenos.frag's: a pixel shader's vertex fetches read it.
layout(std430, set = 0, binding = 0) readonly buffer xenos_vertex_block { uint words[]; } xenos_vertex_memory;

#include "xenos_ops.glsl"

layout(push_constant) uniform xenos_draw_block {
    vec4 target;   // xenos_interp.vert's
    vec4 scale;
    vec4 offset;
    uvec4 control;
    uvec4 program; // the vertex shader's first step and count; the pixel shader's
    uvec4 inputs;  // the interpolators the pixel shader starts with; param_gen's register (64: none); kills discard
} xenos_draw;

#include "xenos_pixel_head.glsl"

#include "xenos_vertex_fetch.glsl"

// The exports: 0-3 the colours, 4 the depth (61).
#define XI_OUTPUTS 5
#include "xenos_interp.glsl"

void xenos_generated() {
    xi_start();
    // The interpolators the draw passes in its first registers, the generated parameters in theirs.
    for (uint i = 0u; i < 16u; ++i)
        if (i < xenos_draw.inputs.x) xi_r[i] = i_interpolators[i];
    if (xenos_draw.inputs.y < 64u) xi_r[xenos_draw.inputs.y] = xenos_param_gen();
#ifdef XENOS_DEPTH
    xi_out[4] = x_depth;
#endif
    xi_run(xenos_draw.program.z, xenos_draw.program.w, xenos_draw.inputs.z != 0u);
    x_c0 = xi_out[0];
    x_c1 = xi_out[1];
    x_c2 = xi_out[2];
    x_c3 = xi_out[3];
#ifdef XENOS_DEPTH
    x_depth = xi_out[4];
#endif
}

#include "xenos_pixel_main.glsl"
