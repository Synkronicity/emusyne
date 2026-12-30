#version 450
#extension GL_KHR_shader_subgroup_vote : require
bool xi_dead = false; // killed: discarded at the end, the steps alike for all till then
#define XENOS_KILL(k, gate) if ((k) && (gate) != 0.0) xi_dead = true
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

#include "xenos_interp.glsl"

// The registers: first the exports, colour i in register i, an exported depth in register 4, where the end finds them with nothing to
// pick; then the program's own from inputs.w on: 1 where it writes colour 0 alone, else 4, or 5 with a depth. Register n of this build:
#if XI_REGS > 32
#define XI_AT(n) xi_r[n]
#else
#define XI_AT(n) xi_r##n
#endif
#define XI_INPUT(n, m) if (uint(n) < xenos_draw.inputs.x) XI_AT(m) = i_interpolators[n];

void xenos_generated() {
    const uint first = xenos_draw.inputs.w;
    xi_start();
    // The interpolators the draw passes in the program's first registers, the generated parameters in theirs.
    if (first == 1u) {
        XI_INPUT(0, 1) XI_INPUT(1, 2) XI_INPUT(2, 3) XI_INPUT(3, 4) XI_INPUT(4, 5) XI_INPUT(5, 6) XI_INPUT(6, 7) XI_INPUT(7, 8) XI_INPUT(8, 9)
#if XI_REGS > 10
        XI_INPUT(9, 10) XI_INPUT(10, 11) XI_INPUT(11, 12) XI_INPUT(12, 13) XI_INPUT(13, 14) XI_INPUT(14, 15) XI_INPUT(15, 16)
#endif
    } else if (first == 4u) {
        XI_INPUT(0, 4) XI_INPUT(1, 5) XI_INPUT(2, 6) XI_INPUT(3, 7) XI_INPUT(4, 8) XI_INPUT(5, 9)
#if XI_REGS > 10
        XI_INPUT(6, 10) XI_INPUT(7, 11) XI_INPUT(8, 12) XI_INPUT(9, 13) XI_INPUT(10, 14) XI_INPUT(11, 15) XI_INPUT(12, 16) XI_INPUT(13, 17)
        XI_INPUT(14, 18) XI_INPUT(15, 19)
#endif
    } else {
        XI_INPUT(0, 5) XI_INPUT(1, 6) XI_INPUT(2, 7) XI_INPUT(3, 8) XI_INPUT(4, 9)
#if XI_REGS > 10
        XI_INPUT(5, 10) XI_INPUT(6, 11) XI_INPUT(7, 12) XI_INPUT(8, 13) XI_INPUT(9, 14) XI_INPUT(10, 15) XI_INPUT(11, 16) XI_INPUT(12, 17)
        XI_INPUT(13, 18) XI_INPUT(14, 19)
#endif
#if XI_REGS > 20
        XI_INPUT(15, 20)
#endif
#ifdef XENOS_DEPTH
        XI_AT(4) = x_depth;
#endif
    }
    if (xenos_draw.inputs.y < 64u) xi_set(first + xenos_draw.inputs.y, xenos_param_gen());
    xi_run(xenos_draw.program.z, xenos_draw.program.w, (xenos_draw.inputs.z & 1u) != 0u);
    if (xi_dead) discard;
    x_c0 = XI_AT(0);
    x_c1 = first > 1u ? XI_AT(1) : vec4(0.0);
    x_c2 = first > 1u ? XI_AT(2) : vec4(0.0);
    x_c3 = first > 1u ? XI_AT(3) : vec4(0.0);
#ifdef XENOS_DEPTH
    x_depth = first == 5u ? XI_AT(4) : x_depth;
#endif
}

#include "xenos_pixel_main.glsl"
