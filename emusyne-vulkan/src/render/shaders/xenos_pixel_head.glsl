// The pixel skeletons' shared declarations and helpers (xenos.frag, the translated programs';
// xenos_interp.frag, the interpreter's): the interpolators, the colour outputs, the exports, the
// generated parameters. After xenos_ops.glsl.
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
#ifdef XENOS_ROUNDED
// A depth in [0, 1] as EDRAM's 24 bits hold it (and xenos_edram_copy.frag gives those back): the 20e4 float (20 bits of
// mantissa; below 2^-14 steps of 2^-34), or 24-bit unsigned normalised. To nearest, ties to even.
float xenos_rounded(const float z, const bool float_depth) {
    if (!float_depth) return float(uint(roundEven(z * 16777215.0))) / 16777215.0;
    const uint bits = floatBitsToUint(z);
    if (bits < 0x38800000u) return roundEven(z * 17179869184.0) / 17179869184.0;
    return uintBitsToFloat((bits + 3u + ((bits >> 3) & 1u)) & ~7u);
}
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

