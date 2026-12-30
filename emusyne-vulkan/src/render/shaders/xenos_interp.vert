#version 450
#extension GL_KHR_shader_subgroup_vote : require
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

#include "xenos_vertex_fetch.glsl"

#include "xenos_interp.glsl"

// inputs.z from bit 8 on, 6 bits each: the program's r0 (its exports come first, the position in register 0, the interpolators from
// register 1 on), how many interpolators it has registers for, and export 63's register (0: it writes none).
#define XI_FIRST ((xenos_draw.inputs.z >> 8) & 63u)
#define XI_INTERPOLATORS ((xenos_draw.inputs.z >> 14) & 63u)
#define XI_SIZE ((xenos_draw.inputs.z >> 20) & 63u)
#if XI_REGS > 32
#define XI_AT(n) xi_r[n]
#else
#define XI_AT(n) xi_r##n
#endif
// X(output, register) for each interpolator this build has a register for.
#if XI_REGS == 10
#define XI_EACH_INTERPOLATOR(X) X(0, 1) X(1, 2) X(2, 3) X(3, 4) X(4, 5) X(5, 6) X(6, 7) X(7, 8) X(8, 9)
#else
#define XI_EACH_INTERPOLATOR(X) X(0, 1) X(1, 2) X(2, 3) X(3, 4) X(4, 5) X(5, 6) X(6, 7) X(7, 8) X(8, 9) X(9, 10) X(10, 11) X(11, 12) X(12, 13) \
    X(13, 14) X(14, 15) X(15, 16)
#endif

// One vertex's exports: the vertex shader starts with the vertex's index in r0.x; the position at (0, 0, 0, 1).
void xenos_exports(const float vertex_index) {
    xi_start();
    XI_AT(0) = vec4(0.0, 0.0, 0.0, 1.0);
    xi_set(XI_FIRST, vec4(vertex_index, 0.0, 0.0, 0.0));
    xi_run(xenos_draw.program.x, xenos_draw.program.y, false);
}

#define XENOS_OWN_MAIN 1
#include "xenos_vertex_main.glsl"

void main() {
    // control.w: the first index (VGT_INDX_OFFSET).
    const uint base = xenos_draw.control.w;
    vec4 position, size = vec4(0.0);
#ifdef XENOS_RECTANGLES
    // A rectangle list, drawn as two triangles per rectangle. Xenia's rule: the fourth corner mirrors the vertex opposite the
    // longest edge across it. The strip starts at that vertex: a b c, and d = -a + b + c; its triangles a b c, c b d.
    // The program runs in one place, so a compiler takes it as code once: for the three positions, then for what this corner is of
    // them, in that order (the first of a sum as it is, not added to 0).
    const uint r = uint(gl_VertexIndex) / 6u, k = uint(gl_VertexIndex) % 6u;
    const uint corner = k == 5u ? 3u : k == 3u ? 2u : k == 4u ? 1u : k;
    vec2 at0 = vec2(0.0), at1 = vec2(0.0), at2 = vec2(0.0);
    uint start = 0u;
    vec4 sum[16];
    for (int n = 0; n < 16; ++n) sum[n] = vec4(0.0);
    position = vec4(0.0);
    for (uint turn = 0u; turn < 6u; ++turn) {
        if (turn == 3u) {
            const float e12 = dot(at2 - at1, at2 - at1), e20 = dot(at0 - at2, at0 - at2), e01 = dot(at1 - at0, at1 - at0);
            start = (e12 > e20 && e12 > e01) ? 0u : (e20 > e01) ? 1u : 2u;
        }
        // Which of the rectangle's vertices: in order; then a, b, c.
        const uint which = turn < 3u ? turn : (start + turn - 3u) % 3u;
        xenos_exports(float(base + 3u * r + which));
        if (turn < 3u) {
            const vec2 at = xenos_window(XI_AT(0)).xy;
            if (turn == 0u) at0 = at;
            else if (turn == 1u) at1 = at;
            else at2 = at;
        } else {
            const bool alone = corner == turn - 3u, first = corner == 3u && turn == 3u, further = corner == 3u && turn != 3u;
            const vec4 q = XI_AT(0);
            position = alone ? q : first ? -q : further ? position + q : position;
#define XI_SUM(n, m) if (uint(n) < XI_INTERPOLATORS) sum[n] = alone ? XI_AT(m) : first ? -XI_AT(m) : further ? sum[n] + XI_AT(m) : sum[n];
            XI_EACH_INTERPOLATOR(XI_SUM)
            if (XI_SIZE != 0u && (alone || first)) size = xi_register(XI_SIZE);
        }
    }
    for (int n = 0; n < 16; ++n) o_interpolators[n] = sum[n];
#else
    xenos_exports(float(base + uint(gl_VertexIndex)));
    position = XI_AT(0);
    if (XI_SIZE != 0u) size = xi_register(XI_SIZE);
    // (Each chosen as it is written: zeros put there first would take 64 registers while the program's are still in use.)
#define XI_PASS(n, m) o_interpolators[n] = uint(n) < XI_INTERPOLATORS ? XI_AT(m) : vec4(0.0);
    XI_EACH_INTERPOLATOR(XI_PASS)
#if XI_REGS == 10
    for (int n = 9; n < 16; ++n) o_interpolators[n] = vec4(0.0);
#endif
#endif
    const vec4 p = xenos_window(position);
    const vec2 ndc = p.xy / xenos_draw.target.xy * 2.0 - 1.0;
    gl_Position = vec4(ndc * p.w, p.z * p.w, p.w);
    // Export 63's point size where written (else 1), and its kill: a killed vertex's position NaN,
    // which drops each primitive using it (the host's; the chip kills them: Xenia's notes).
    gl_PointSize = size.x > 0.0 ? clamp(size.x, 1.0, 256.0) : 1.0;
    if (size.z != 0.0) gl_Position = vec4(uintBitsToFloat(0x7fc00000u));
}
