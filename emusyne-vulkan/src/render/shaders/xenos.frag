#version 450
// Xenos's pixel shader skeleton: xenos_shader_spirv.cpp puts a translated program in place of
// xenos_generated()'s body, which reads the interpolators (xenos_interpolator) and writes the colour
// exports (x_c0-x_c3). Built twice: with XENOS_DEPTH, for the shaders that export their depth
// (x_depth.x, which starts as the rasterised depth), and without, so the rest keep early depth tests.

#include "xenos_ops.glsl"

layout(location = 0) in vec4 i_interpolators[16];
// The colour exports to render targets 0-3 (the render pass has an attachment for each the draw uses).
layout(location = 0) out vec4 o_color0;
layout(location = 1) out vec4 o_color1;
layout(location = 2) out vec4 o_color2;
layout(location = 3) out vec4 o_color3;

vec4 x_c0, x_c1, x_c2, x_c3;
#ifdef XENOS_DEPTH
vec4 x_depth;
#endif

vec4 xenos_interpolator(const uint i) { return i_interpolators[i]; }

// The generated parameters (SQ_PROGRAM_CNTL param_gen), by Xenia's notes: |xy| the pixel's position
// on screen (whole numbers; less the window offset where the positions were moved by it), x negative
// on a back face, y negative on a point; zw a point's coordinates (gl_PointCoord), else 0, z
// negative on a line. A zero's sign carries it (-0.0).
vec4 xenos_param_gen() {
    const vec2 p = floor(gl_FragCoord.xy) - vec2(xenos_constants.window_offset[0], xenos_constants.window_offset[1]);
    const uint prim = xenos_constants.primitive;
    const vec2 zw = prim == 1u ? gl_PointCoord : vec2(0.0);
    return vec4(gl_FrontFacing ? p.x : -p.x, prim == 1u ? -p.y : p.y, prim == 2u ? -zw.x : zw.x, zw.y);
}

void xenos_generated() {
    x_c0 = xenos_every_op(xenos_interpolator(0u)) + xenos_param_gen();
#ifdef XENOS_DEPTH
    x_depth = x_c0;
#endif
}

void main() {
    x_c0 = vec4(0.0); x_c1 = x_c0; x_c2 = x_c0; x_c3 = x_c0;
#ifdef XENOS_DEPTH
    x_depth = vec4(gl_FragCoord.z);
#endif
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
    // Each target's exponent bias scales what goes into it (after the alpha test, before blending).
    // A 2:10:10:10 target held as half floats takes its colour clamped to [0, 1], as its own format would.
    const uint clamped = xenos_constants.color_clamp;
    o_color0 = x_c0 * xenos_constants.color_scale[0];
    o_color1 = x_c1 * xenos_constants.color_scale[1];
    o_color2 = x_c2 * xenos_constants.color_scale[2];
    o_color3 = x_c3 * xenos_constants.color_scale[3];
    if ((clamped & 1u) != 0u) o_color0 = clamp(o_color0, 0.0, 1.0);
    if ((clamped & 2u) != 0u) o_color1 = clamp(o_color1, 0.0, 1.0);
    if ((clamped & 4u) != 0u) o_color2 = clamp(o_color2, 0.0, 1.0);
    if ((clamped & 8u) != 0u) o_color3 = clamp(o_color3, 0.0, 1.0);
#ifdef XENOS_DEPTH
    gl_FragDepth = clamp(x_depth.x, 0.0, 1.0);
#endif
}
