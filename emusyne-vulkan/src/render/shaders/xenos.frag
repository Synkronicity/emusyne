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

// A colour as its target's format holds it (color_clamp's bits for the target, shifted to bit 0:
// bit 0 unsigned normalised, bit 4 7e3, bit 8 16:16:16:16 fixed): clamped, a NaN as 0 (the
// hardware's conversions; tested by its bits, which a fast-math compiler cannot fold away).
// Xenos's gamma from linear, as an 8:8:8:8 gamma target stores red, green and blue: the inverse of
// xenos_gamma_to_linear's piecewise-linear curve (each segment's code = linear * its slope + its start).
float xenos_linear_to_gamma(const float l) {
    const float x = clamp(l, 0.0, 1.0);
    const float g = x < 0.0625 ? x * 1024.0 : x < 0.125 ? x * 512.0 + 32.0 : x < 0.5 ? x * 256.0 + 64.0 : x * 128.0 + 128.0;
    return min(g, 255.0) / 255.0;
}

vec4 xenos_held(const vec4 v, const uint bits) {
    if ((bits & 0x1000u) != 0u)
        return vec4(xenos_linear_to_gamma(v.r), xenos_linear_to_gamma(v.g), xenos_linear_to_gamma(v.b), clamp(v.a, 0.0, 1.0));
    if ((bits & 0x111u) == 0u) return v;
    const vec2 range = (bits & 1u) != 0u ? vec2(0.0, 1.0) : (bits & 0x10u) != 0u ? vec2(0.0, 31.875) : vec2(-32.0, 32.0);
    const bvec4 nan = greaterThan(floatBitsToUint(v) & 0x7fffffffu, uvec4(0x7f800000u));
    return mix(clamp(v, range.x, range.y), vec4(0.0), nan);
}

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
    // A target held as half floats whose own format holds less takes its colour as that format
    // would: 2:10:10:10 unsigned normalised [0, 1], 7e3 [0, 31.875], 16:16:16:16 fixed [-32, 32].
    const uint clamped = xenos_constants.color_clamp;
    o_color0 = xenos_held(x_c0 * xenos_constants.color_scale[0], clamped);
    o_color1 = xenos_held(x_c1 * xenos_constants.color_scale[1], clamped >> 1);
    o_color2 = xenos_held(x_c2 * xenos_constants.color_scale[2], clamped >> 2);
    o_color3 = xenos_held(x_c3 * xenos_constants.color_scale[3], clamped >> 3);
#ifdef XENOS_DEPTH
    gl_FragDepth = clamp(x_depth.x, 0.0, 1.0);
#endif
}
