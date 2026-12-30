#version 450
// Xenos's vertex shader interpreter (xenos_interp.glsl): the draw's vertex shader run from its steps
// in the steps buffer (push constants program.x, program.y), for a draw whose own pipeline is still
// being built. Otherwise as xenos.vert, whose end it shares (xenos_vertex_main.glsl).
#define XENOS_VERTEX 1
#define XENOS_NUDGED 1 // (point-sampled reads moved a hair on, on every GPU: xenos_renderer_vk.cpp fetch_nudge)

layout(std430, set = 0, binding = 0) readonly buffer xenos_vertex_block { uint words[]; } xenos_vertex_memory;

#include "xenos_ops.glsl"

layout(push_constant) uniform xenos_draw_block {
    vec4 target;   // as xenos.vert's
    vec4 scale;
    vec4 offset;
    uvec4 control;
    uvec4 program; // the vertex shader's first step and count; the pixel shader's
    uvec4 inputs;  // the interpolators the pixel shader starts with; param_gen's register (64: none); kills discard
} xenos_draw;

layout(location = 0) out vec4 o_interpolators[16];

vec4 x_pos, x_i0, x_i1, x_i2, x_i3, x_i4, x_i5, x_i6, x_i7, x_i8, x_i9, x_i10, x_i11, x_i12, x_i13, x_i14, x_i15;
vec4 x_psize;

#include "xenos_vertex_fetch.glsl"

// The exports: 0 the position (62), 1-16 the interpolators (0-15), 17 export 63.
#define XI_OUTPUTS 18
#include "xenos_interp.glsl"

void xenos_generated(const float vertex_index) {
    xi_start();
    // The vertex shader starts with the vertex's index in r0.x; the position at (0, 0, 0, 1).
    xi_r[0] = vec4(vertex_index, 0.0, 0.0, 0.0);
    xi_out[0] = vec4(0.0, 0.0, 0.0, 1.0);
    xi_run(xenos_draw.program.x, xenos_draw.program.y, false);
    x_pos = xi_out[0];
    x_i0 = xi_out[1]; x_i1 = xi_out[2]; x_i2 = xi_out[3]; x_i3 = xi_out[4]; x_i4 = xi_out[5]; x_i5 = xi_out[6];
    x_i6 = xi_out[7]; x_i7 = xi_out[8]; x_i8 = xi_out[9]; x_i9 = xi_out[10]; x_i10 = xi_out[11]; x_i11 = xi_out[12];
    x_i12 = xi_out[13]; x_i13 = xi_out[14]; x_i14 = xi_out[15]; x_i15 = xi_out[16];
    x_psize = xi_out[17];
}

#include "xenos_vertex_main.glsl"
