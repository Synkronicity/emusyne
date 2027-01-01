// Xenos shader operations, shared by the vertex and pixel skeletons (xenos.vert, xenos.frag). The
// translator (xenos_shader_spirv.cpp) calls them by name; their parameters are const so that
// glslang passes them by value, as the translator's calls do.

layout(std430, set = 0, binding = 1) readonly buffer xenos_constants_block {
    vec4 alu[512];         // the vertex shader's 0-255, the pixel shader's 256-511
    uint fetch[192];       // 0x4800-0x48BF: 32 texture slots of six dwords, 96 vertex slots of two
    uint vertex_base[96];  // each vertex slot's buffer: its first word in the vertex memory
    uint texture_binding[32]; // each texture slot's image among the draw's (Metal binds 16 a stage)
    uint alpha_test;          // bit 3 on, bits 0-2 the function (RB_COLORCONTROL's)
    float alpha_ref;          // RB_ALPHA_REF
    uint guards_met[2];       // the vertex shader's guards the boolean constants meet, the pixel shader's
    int window_offset[2];     // PA_SC_WINDOW_OFFSET where the draw's positions are moved by it, else 0
    uint primitive;           // 1 points, 2 lines, 0 the rest (the generated parameters' signs)
    float color_scale[4];     // each colour target's 2^(RB_COLORn_INFO's exponent bias): its output times it
    uint loops[32];           // the loop constants (0x4908-0x4927): count bits 0-7, aL's start 8-15, its step 16-23
    uint color_clamp;         // target i held as half floats, its colour as its own format holds it: bit i 2:10:10:10 unsigned normalised, 4 + i 7e3, 8 + i 16:16:16:16 fixed; 12 + i an 8:8:8:8 gamma target's (its colour gamma-encoded)
    uint guards_met_hi[2];    // each stage's guards 32-63 met (guards_met: 0-31)
    uvec4 fetch_fast[32];     // each texture slot's fetch worked out once a draw (xenos_fetch_result, xenos_lod)
    uvec4 open_layout[128];   // a vertex program's fetches where its module leaves them open, two each (UCODE::open_layout)
    uvec4 open_outs[8];       // ... and its interpolators' numbers, a byte a place (UCODE::open_layout::outs)
} xenos_constants;

// As many as the console has fetch constants, or as the device binds (xenos_renderer::with_textures writes its number here).
layout(constant_id = 0) const uint XENOS_TEXTURES = 32u;
layout(set = 1, binding = 0) uniform sampler2D xenos_textures[XENOS_TEXTURES];

vec4 xenos_constant(const uint index) { return xenos_constants.alu[index]; }
// A constant addressed by a0: its index (the pixel shader's from 256) plus a0, wrapped within the
// stage's 256 (inferred: what the chip does past them has no source).
vec4 xenos_constant_relative(const uint index, const float a0) {
    return xenos_constants.alu[(index & 256u) | (uint(int(index & 255u) + int(a0)) & 255u)];
}
// The address register a0 as maxa and maxas set it (rounded) and maxasf (floored), clamped to
// -256..255 (Xenia's ucode.h definitions).
float xenos_a0_round(const float a) { return clamp(floor(a + 0.5), -256.0, 255.0); }
float xenos_a0_floor(const float a) { return clamp(floor(a), -256.0, 255.0); }
// 1 where guard `bit % 32` of the shader's (bit / 32: 0 the vertex shader's, 1 the pixel shader's)
// is met at the draw, else 0.
// Guard n of a stage (0 vertex, 1 pixel) at bit 64 stage + n: its first 32 in guards_met, the next in
// guards_met_hi.
float xenos_guard(const uint bit) {
    const uint stage = bit >> 6u, n = bit & 63u;
    const uint word = mix(xenos_constants.guards_met_hi[stage], xenos_constants.guards_met[stage], n < 32u);
    return float((word >> (n & 31u)) & 1u);
}
// Loops (the translator makes each a structured loop, its counter i a float from 0): iteration i of
// loop constant `id` runs where i is below the constant's count and `live` (its guard) is not 0.
bool xenos_loop_runs(const uint id, const float i, const float live) {
    // id 32: a do-while (UCODE::DO_WHILE), up to 256 iterations, ended by its predicated break.
    return live != 0.0 && i < (id >= 32u ? 256.0 : float(xenos_constants.loops[id] & 255u));
}
// aL at iteration i: the constant's start, or `outer` (the enclosing loop's aL) where the loop
// repeats it, plus i times its step (signed).
float xenos_loop_address(const uint id, const float i, const float outer, const float repeat) {
    if (id >= 32u) return outer; // a do-while: the enclosing loop's aL
    const uint c = xenos_constants.loops[id];
    return (repeat != 0.0 ? outer : float((c >> 8) & 255u)) + i * float(int(c << 8) >> 24);
}
// The next iteration, or 256 (past any count) where the loop_end's predicated break holds: brk 1
// where p0 is 0, 2 where it is 1. Per pixel: the chip breaks only once all 64 of a vector's do.
float xenos_loop_next(const float i, const float p0, const uint brk) {
    return brk != 0u && p0 == float(brk - 1u) ? 256.0 : i + 1.0;
}
vec4 xenos_abs(const vec4 a) { return abs(a); }
vec4 xenos_saturate(const vec4 a) { return clamp(a, 0.0, 1.0); }

// Multiplication as Xenos does it (Direct3D 9's rule, which Xenia follows): zero times anything,
// infinity and NaN too, is zero.
vec4 xenos_mul_legacy(const vec4 a, const vec4 b) {
    return mix(a * b, vec4(0.0), bvec4(uvec4(equal(a, vec4(0.0))) | uvec4(equal(b, vec4(0.0)))));
}
float xenos_dot_legacy(const vec4 a, const vec4 b, const uint n) {
    const vec4 p = xenos_mul_legacy(a, b);
    const float two = p.x + p.y, three = two + p.z;
    return mix(mix(three + p.w, three, n == 3u), two, n == 2u);
}

vec4 xenos_v_add(const vec4 a, const vec4 b, const vec4 c) { return a + b; }
vec4 xenos_v_mul(const vec4 a, const vec4 b, const vec4 c) { return xenos_mul_legacy(a, b); }
vec4 xenos_v_max(const vec4 a, const vec4 b, const vec4 c) { return mix(b, a, greaterThanEqual(a, b)); }
vec4 xenos_v_min(const vec4 a, const vec4 b, const vec4 c) { return mix(b, a, lessThan(a, b)); }
vec4 xenos_v_seq(const vec4 a, const vec4 b, const vec4 c) { return vec4(equal(a, b)); }
vec4 xenos_v_sgt(const vec4 a, const vec4 b, const vec4 c) { return vec4(greaterThan(a, b)); }
vec4 xenos_v_sge(const vec4 a, const vec4 b, const vec4 c) { return vec4(greaterThanEqual(a, b)); }
vec4 xenos_v_sne(const vec4 a, const vec4 b, const vec4 c) { return vec4(notEqual(a, b)); }
vec4 xenos_v_frc(const vec4 a, const vec4 b, const vec4 c) { return fract(a); }
vec4 xenos_v_trunc(const vec4 a, const vec4 b, const vec4 c) { return trunc(a); }
vec4 xenos_v_floor(const vec4 a, const vec4 b, const vec4 c) { return floor(a); }
vec4 xenos_v_mad(const vec4 a, const vec4 b, const vec4 c) { return xenos_mul_legacy(a, b) + c; }
vec4 xenos_v_cnd_eq(const vec4 a, const vec4 b, const vec4 c) { return mix(c, b, equal(a, vec4(0.0))); }
vec4 xenos_v_cnd_ge(const vec4 a, const vec4 b, const vec4 c) { return mix(c, b, greaterThanEqual(a, vec4(0.0))); }
vec4 xenos_v_cnd_gt(const vec4 a, const vec4 b, const vec4 c) { return mix(c, b, greaterThan(a, vec4(0.0))); }
vec4 xenos_v_dp4(const vec4 a, const vec4 b, const vec4 c) { return vec4(xenos_dot_legacy(a, b, 4u)); }
vec4 xenos_v_dp3(const vec4 a, const vec4 b, const vec4 c) { return vec4(xenos_dot_legacy(a, b, 3u)); }
vec4 xenos_v_dp2add(const vec4 a, const vec4 b, const vec4 c) { return vec4(xenos_dot_legacy(a, b, 2u) + c.x); }
vec4 xenos_v_max4(const vec4 a, const vec4 b, const vec4 c) { return vec4(max(max(a.x, a.y), max(a.z, a.w))); }
// dst: (1, a.y * b.y, a.z, b.w). maxa: the per-component maximum (it also sets a0, from a.w).
vec4 xenos_v_dst(const vec4 a, const vec4 b, const vec4 c) { return vec4(1.0, xenos_mul_legacy(a, b).y, a.z, b.w); }
vec4 xenos_v_maxa(const vec4 a, const vec4 b, const vec4 c) { return mix(b, a, greaterThanEqual(a, b)); }
// cube (written `cube r, v.zzxy, v.yxzz`): the direction (x, y, z) is a's .z, .w, .x; the result
// (T, S, 2 |major axis|, face 0-5: +x -x +y -y +z -z), by the face selection AMD's R600 ISA gives.
vec4 xenos_v_cube(const vec4 a, const vec4 b, const vec4 c) {
    const vec3 v = vec3(a.z, a.w, a.x), m = abs(v);
    const bvec3 below = lessThan(v, vec3(0.0));
    const vec4 z = vec4(-v.y, mix(v.x, -v.x, below.z), 2.0 * m.z, mix(4.0, 5.0, below.z)), y = vec4(mix(v.z, -v.z, below.y), v.x, 2.0 * m.y, mix(2.0, 3.0, below.y)),
               x = vec4(-v.y, mix(-v.z, v.z, below.x), 2.0 * m.x, mix(0.0, 1.0, below.x));
    return mix(mix(x, y, bvec4(m.y >= m.x)), z, bvec4(all(greaterThanEqual(m.zz, m.xy))));
}

// Scalar operations (Xenia's ucode.h gives each one's definition): `a`, `b` and the previous
// scalar result `ps`. A choice is a mix with a bool here and in the helpers around, not a `?:`, and `&&` and `||` are all() and
// any(): glslang makes branches of those, and a helper of one block is copied into a program where it is called
// (xenos_shader_generator::copies).
const float XENOS_FLT_MAX = 3.402823466e+38;
float xenos_mul_scalar(const float a, const float b) { return mix(a * b, 0.0, any(equal(vec2(a, b), vec2(0.0)))); }
float xenos_clamp_infinity(const float t, const float to) { return mix(t, mix(to, -to, t < 0.0), isinf(t)); }
bool xenos_finite(const float v) { return !any(bvec2(isinf(v), isnan(v))); }
float xenos_s_adds(const float a, const float b, const float ps) { return a + b; }
float xenos_s_adds_prev(const float a, const float b, const float ps) { return a + ps; }
float xenos_s_muls(const float a, const float b, const float ps) { return xenos_mul_scalar(a, b); }
float xenos_s_muls_prev(const float a, const float b, const float ps) { return xenos_mul_scalar(a, ps); }
float xenos_s_muls_prev2(const float a, const float b, const float ps) {
    return mix(-XENOS_FLT_MAX, xenos_mul_scalar(a, ps), all(bvec4(ps != -XENOS_FLT_MAX, xenos_finite(ps), xenos_finite(b), b > 0.0)));
}
float xenos_s_maxs(const float a, const float b, const float ps) { return a >= b ? a : b; }
float xenos_s_mins(const float a, const float b, const float ps) { return a < b ? a : b; }
float xenos_s_seqs(const float a, const float b, const float ps) { return a == 0.0 ? 1.0 : 0.0; }
float xenos_s_sgts(const float a, const float b, const float ps) { return a > 0.0 ? 1.0 : 0.0; }
float xenos_s_sges(const float a, const float b, const float ps) { return a >= 0.0 ? 1.0 : 0.0; }
float xenos_s_snes(const float a, const float b, const float ps) { return a != 0.0 ? 1.0 : 0.0; }
float xenos_s_frcs(const float a, const float b, const float ps) { return a - floor(a); }
float xenos_s_truncs(const float a, const float b, const float ps) { return trunc(a); }
float xenos_s_floors(const float a, const float b, const float ps) { return floor(a); }
float xenos_s_exp(const float a, const float b, const float ps) { return mix(exp2(a), 1.0, a == 0.0); }
float xenos_s_logc(const float a, const float b, const float ps) {
    const float t = mix(log2(a), 0.0, a == 1.0);
    return mix(t, -XENOS_FLT_MAX, all(bvec2(isinf(t), t < 0.0)));
}
float xenos_s_log(const float a, const float b, const float ps) { return mix(log2(a), 0.0, a == 1.0); }
float xenos_s_rcpc(const float a, const float b, const float ps) { return xenos_clamp_infinity(mix(1.0 / a, 1.0, a == 1.0), XENOS_FLT_MAX); }
float xenos_s_rcpf(const float a, const float b, const float ps) { return xenos_clamp_infinity(mix(1.0 / a, 1.0, a == 1.0), 0.0); }
float xenos_s_rcp(const float a, const float b, const float ps) { return mix(1.0 / a, 1.0, a == 1.0); }
float xenos_s_rsqc(const float a, const float b, const float ps) { return xenos_clamp_infinity(mix(inversesqrt(a), 1.0, a == 1.0), XENOS_FLT_MAX); }
float xenos_s_rsqf(const float a, const float b, const float ps) { return xenos_clamp_infinity(mix(inversesqrt(a), 1.0, a == 1.0), 0.0); }
float xenos_s_rsq(const float a, const float b, const float ps) { return mix(inversesqrt(a), 1.0, a == 1.0); }
float xenos_s_subs(const float a, const float b, const float ps) { return a - b; }
float xenos_s_maxas(const float a, const float b, const float ps) { return a >= b ? a : b; }
float xenos_s_maxasf(const float a, const float b, const float ps) { return a >= b ? a : b; }
float xenos_s_subs_prev(const float a, const float b, const float ps) { return a - ps; }
float xenos_s_sqrt(const float a, const float b, const float ps) { return sqrt(a); }
float xenos_s_mulsc(const float a, const float b, const float ps) { return xenos_mul_scalar(a, b); }
float xenos_s_addsc(const float a, const float b, const float ps) { return a + b; }
float xenos_s_subsc(const float a, const float b, const float ps) { return a - b; }
float xenos_s_sin(const float a, const float b, const float ps) { return sin(a); }
float xenos_s_cos(const float a, const float b, const float ps) { return cos(a); }
vec4 xenos_splat(const float v) { return vec4(v); }
float xenos_saturate_scalar(const float v) { return clamp(v, 0.0, 1.0); }

// The rule above changes a product only where one factor is zero and the other infinite or NaN. So a pixel shader's
// translation, which knows of most values that they are finite (xenos_shader_spirv.cpp's bounds), makes a factor zero only
// where it may not be (`where`: 1 a component to look at) and its other factor is, then multiplies as the host does: these.
// The rule on every product was a fifth of the GPU's time in Rise of the Tomb Raider.
vec4 xenos_zero_by(const vec4 v, const vec4 other, const vec4 where) {
    return mix(v, vec4(0.0), bvec4(uvec4(equal(other, vec4(0.0))) & uvec4(notEqual(where, vec4(0.0)))));
}
float xenos_zero_by_scalar(const float v, const float other) { return other == 0.0 ? 0.0 : v; }
vec4 xenos_p_mul(const vec4 a, const vec4 b, const vec4 c) { return a * b; }
vec4 xenos_p_mad(const vec4 a, const vec4 b, const vec4 c) { return a * b + c; }
vec4 xenos_p_dp4(const vec4 a, const vec4 b, const vec4 c) { return vec4(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w); }
vec4 xenos_p_dp3(const vec4 a, const vec4 b, const vec4 c) { return vec4(a.x * b.x + a.y * b.y + a.z * b.z); }
vec4 xenos_p_dp2add(const vec4 a, const vec4 b, const vec4 c) { return vec4(a.x * b.x + a.y * b.y + c.x); }
float xenos_p_muls(const float a, const float b) { return a * b; }
// A value kept within a size: an infinity made that instead.
vec4 xenos_within(const vec4 v, const float most) { return clamp(v, -most, most); }
float xenos_within_scalar(const float v, const float most) { return clamp(v, -most, most); }

float xenos_every_scalar(const float v) {
    return xenos_s_adds(v, v, v) + xenos_s_adds_prev(v, v, v) + xenos_s_muls(v, v, v) + xenos_s_muls_prev(v, v, v) +
           xenos_s_muls_prev2(v, v, v) + xenos_s_maxs(v, v, v) + xenos_s_mins(v, v, v) + xenos_s_seqs(v, v, v) +
           xenos_s_sgts(v, v, v) + xenos_s_sges(v, v, v) + xenos_s_snes(v, v, v) + xenos_s_frcs(v, v, v) +
           xenos_s_truncs(v, v, v) + xenos_s_floors(v, v, v) + xenos_s_exp(v, v, v) + xenos_s_logc(v, v, v) +
           xenos_s_log(v, v, v) + xenos_s_rcpc(v, v, v) + xenos_s_rcpf(v, v, v) + xenos_s_rcp(v, v, v) +
           xenos_s_rsqc(v, v, v) + xenos_s_rsqf(v, v, v) + xenos_s_rsq(v, v, v) + xenos_s_subs(v, v, v) +
           xenos_s_subs_prev(v, v, v) + xenos_s_sqrt(v, v, v) + xenos_s_mulsc(v, v, v) + xenos_s_addsc(v, v, v) +
           xenos_s_subsc(v, v, v) + xenos_s_sin(v, v, v) + xenos_s_cos(v, v, v) + xenos_saturate_scalar(v) +
           xenos_s_maxas(v, v, v) + xenos_s_maxasf(v, v, v) + xenos_a0_round(v) + xenos_a0_floor(v) + xenos_zero_by_scalar(v, v) + xenos_p_muls(v, v) + xenos_within_scalar(v, v);
}

// The predicate p0 (0 or 1) and the operations that set it (Xenia's ucode.h definitions): each one's
// result, and p0 after it.
vec4 xenos_v_setp_eq_push(const vec4 a, const vec4 b, const vec4 c) { return vec4(mix(a.x + 1.0, 0.0, all(bvec2(a.x == 0.0, b.x == 0.0)))); }
vec4 xenos_v_setp_ne_push(const vec4 a, const vec4 b, const vec4 c) { return vec4(mix(a.x + 1.0, 0.0, all(bvec2(a.x == 0.0, b.x != 0.0)))); }
vec4 xenos_v_setp_gt_push(const vec4 a, const vec4 b, const vec4 c) { return vec4(mix(a.x + 1.0, 0.0, all(bvec2(a.x == 0.0, b.x > 0.0)))); }
vec4 xenos_v_setp_ge_push(const vec4 a, const vec4 b, const vec4 c) { return vec4(mix(a.x + 1.0, 0.0, all(bvec2(a.x == 0.0, b.x >= 0.0)))); }
float xenos_vp_setp_eq_push(const vec4 a, const vec4 b) { return mix(0.0, 1.0, all(bvec2(a.w == 0.0, b.w == 0.0))); }
float xenos_vp_setp_ne_push(const vec4 a, const vec4 b) { return mix(0.0, 1.0, all(bvec2(a.w == 0.0, b.w != 0.0))); }
float xenos_vp_setp_gt_push(const vec4 a, const vec4 b) { return mix(0.0, 1.0, all(bvec2(a.w == 0.0, b.w > 0.0))); }
float xenos_vp_setp_ge_push(const vec4 a, const vec4 b) { return mix(0.0, 1.0, all(bvec2(a.w == 0.0, b.w >= 0.0))); }
float xenos_s_setp_eq(const float a, const float b, const float ps) { return a == 0.0 ? 0.0 : 1.0; }
float xenos_s_setp_ne(const float a, const float b, const float ps) { return a != 0.0 ? 0.0 : 1.0; }
float xenos_s_setp_gt(const float a, const float b, const float ps) { return a > 0.0 ? 0.0 : 1.0; }
float xenos_s_setp_ge(const float a, const float b, const float ps) { return a >= 0.0 ? 0.0 : 1.0; }
float xenos_s_setp_inv(const float a, const float b, const float ps) { return mix(mix(a, 1.0, a == 0.0), 0.0, a == 1.0); }
float xenos_s_setp_pop(const float a, const float b, const float ps) { return mix(a - 1.0, 0.0, a - 1.0 <= 0.0); }
float xenos_s_setp_clr(const float a, const float b, const float ps) { return XENOS_FLT_MAX; }
float xenos_s_setp_rstr(const float a, const float b, const float ps) { return a == 0.0 ? 0.0 : a; }
float xenos_sp_setp_eq(const float a) { return a == 0.0 ? 1.0 : 0.0; }
float xenos_sp_setp_ne(const float a) { return a != 0.0 ? 1.0 : 0.0; }
float xenos_sp_setp_gt(const float a) { return a > 0.0 ? 1.0 : 0.0; }
float xenos_sp_setp_ge(const float a) { return a >= 0.0 ? 1.0 : 0.0; }
float xenos_sp_setp_inv(const float a) { return a == 1.0 ? 1.0 : 0.0; }
float xenos_sp_setp_pop(const float a) { return a - 1.0 <= 0.0 ? 1.0 : 0.0; }
float xenos_sp_setp_clr(const float a) { return 0.0; }
float xenos_sp_setp_rstr(const float a) { return a == 0.0 ? 1.0 : 0.0; }
// The pixel kills (vector 24-27 against b, scalar 35-39 against 0 or 1): 1 where they compare true,
// else 0; the pixel discarded there where the gate (the vector's c.x, the scalar's b: 1 where the
// instruction runs) is set. Not in vertex shaders (the parser refuses them there).
#ifdef XENOS_KILL
#elif defined(XENOS_VERTEX)
#define XENOS_KILL(k, gate)
#else
#define XENOS_KILL(k, gate) if ((k) && (gate) != 0.0) discard
#endif
vec4 xenos_v_kill_eq(const vec4 a, const vec4 b, const vec4 c) { const bool k = any(equal(a, b)); XENOS_KILL(k, c.x); return vec4(k ? 1.0 : 0.0); }
vec4 xenos_v_kill_gt(const vec4 a, const vec4 b, const vec4 c) { const bool k = any(greaterThan(a, b)); XENOS_KILL(k, c.x); return vec4(k ? 1.0 : 0.0); }
vec4 xenos_v_kill_ge(const vec4 a, const vec4 b, const vec4 c) { const bool k = any(greaterThanEqual(a, b)); XENOS_KILL(k, c.x); return vec4(k ? 1.0 : 0.0); }
vec4 xenos_v_kill_ne(const vec4 a, const vec4 b, const vec4 c) { const bool k = any(notEqual(a, b)); XENOS_KILL(k, c.x); return vec4(k ? 1.0 : 0.0); }
float xenos_s_kills_eq(const float a, const float b, const float ps) { const bool k = a == 0.0; XENOS_KILL(k, b); return k ? 1.0 : 0.0; }
float xenos_s_kills_gt(const float a, const float b, const float ps) { const bool k = a > 0.0; XENOS_KILL(k, b); return k ? 1.0 : 0.0; }
float xenos_s_kills_ge(const float a, const float b, const float ps) { const bool k = a >= 0.0; XENOS_KILL(k, b); return k ? 1.0 : 0.0; }
float xenos_s_kills_ne(const float a, const float b, const float ps) { const bool k = a != 0.0; XENOS_KILL(k, b); return k ? 1.0 : 0.0; }
float xenos_s_kills_one(const float a, const float b, const float ps) { const bool k = a == 1.0; XENOS_KILL(k, b); return k ? 1.0 : 0.0; }
// A predicated instruction's result: the new value where p0 is its condition, else the old.
vec4 xenos_pick(const vec4 n, const vec4 o, const float p, const float want) { return p == want ? n : o; }
float xenos_pick_scalar(const float n, const float o, const float p, const float want) { return p == want ? n : o; }

float xenos_every_predicate(const vec4 v) {
    return xenos_v_setp_eq_push(v, v, v).x + xenos_v_setp_ne_push(v, v, v).x + xenos_v_setp_gt_push(v, v, v).x +
           xenos_v_setp_ge_push(v, v, v).x + xenos_vp_setp_eq_push(v, v) + xenos_vp_setp_ne_push(v, v) +
           xenos_vp_setp_gt_push(v, v) + xenos_vp_setp_ge_push(v, v) + xenos_s_setp_eq(v.x, v.x, v.x) +
           xenos_s_setp_ne(v.x, v.x, v.x) + xenos_s_setp_gt(v.x, v.x, v.x) + xenos_s_setp_ge(v.x, v.x, v.x) +
           xenos_s_setp_inv(v.x, v.x, v.x) + xenos_s_setp_pop(v.x, v.x, v.x) + xenos_s_setp_clr(v.x, v.x, v.x) +
           xenos_s_setp_rstr(v.x, v.x, v.x) + xenos_sp_setp_eq(v.x) + xenos_sp_setp_ne(v.x) + xenos_sp_setp_gt(v.x) +
           xenos_sp_setp_ge(v.x) + xenos_sp_setp_inv(v.x) + xenos_sp_setp_pop(v.x) + xenos_sp_setp_clr(v.x) +
           xenos_sp_setp_rstr(v.x) + xenos_pick(v, v, v.x, v.y).x + xenos_pick_scalar(v.x, v.y, v.z, v.w);
}

// The fetch constant's component signs (dword 0, bits 2-9: X, Y, Z, W, two bits each) and number
// format (dword 3, bit 0: integer), on what the image holds (8 bits a component, read as unsigned):
// 0 unsigned; 1 signed (the stored byte as two's complement, over 127 and clamped at -1 unless
// integer); 2 unsigned biased (2 v - 1); 3 gamma (xenos_gamma_to_linear). Integer:
// the stored byte itself, not over 255. After filtering, so texels either side of 0x80 filter as
// unsigned: a texture all of whose components are signed never comes here, its image of a signed
// format (xenos_texture.h's texture_signed_bytes). Then the exponent adjust (dword 3 bits 13-18, signed): times 2^n.
// The renderer decodes 16:16, 16:16:16:16 and 2:10:10:10 (and as 16:16:16:16) to floats with
// their signs and exponent adjust already; float formats (16-bit float and _EXPAND, 32-bit float,
// 24:8 depth) carry their own sign and value, so the signs mean nothing there.
// Xenos's gamma (a component's sign 3) to linear: a piecewise-linear curve over the 8-bit code g,
// each segment twice the slope of the one before (Xenia's notes give the curve): g / 1024 below 64,
// (g - 32) / 512 to 95, (g - 64) / 256 to 191, (g - 128) / 128 from 192. Near linear in the darks,
// where 2.2 (taken here before, to 2026-12-09) made them up to four times darker. Applied after
// filtering (the hardware converts each texel before): exact within a segment.
vec4 xenos_gamma_to_linear(const vec4 t) {
    const vec4 g = clamp(t, 0.0, 1.0) * 255.0; // (each segment steeper than the one before: the curve is the most of the four lines)
    return max(max(g / 1024.0, (g - 32.0) / 512.0), max((g - 64.0) / 256.0, (g - 128.0) / 128.0));
}

// What the chip returns in a format's missing components (Xenia's host swizzles for its formats):
// a one-component format's X in all four (RRRR: 8, 16, 32-bit, the depth formats, DXT3A, DXT5A), a
// two-component format's X Y Y Y (RGGG: 8:8, 16:16, 32:32, DXN, CTX1), the three-component packed
// formats' X Y Z Z (RGBB: 5:6:5, 6:5:5, 10:11:11, 11:11:10, 32:32:32 float). The host's images hold
// 0 and 1 there: a greyscale texture read red (Halo 3's bark and ground).
//
// Those channels and the constant's swizzle are the image view's (xenos_renderer_vk.cpp ordered_view), so what comes here is in
// the order the fetch gives. What is left to do is the slot's code (fetch_code): bits 0-7 each component's sign, two bits each,
// already in that order; bit 8 the integer format; bits 9-12 the components the swizzle makes 0 or 1, left as they are. Straight
// vector code, every case worked out and the component's kept: with the formats compared and the components branched on
// here, inlined at each fetch, a vertex shader of Rise of the Tomb Raider's with 21 texture fetches was 7,754 blocks
// and AMD's compiler took 45 s over it.
vec4 xenos_texel_signs(const uint code, const vec4 t, const float scale) {
    const bool integer = (code & 256u) != 0u;
    const uvec4 sign = (uvec4(code) >> uvec4(0u, 2u, 4u, 6u)) & 3u;
    const vec4 b = floor(t * 255.0 + 0.5);
    const vec4 s = mix(b, b - 256.0, greaterThanEqual(b, vec4(128.0)));
    vec4 r = mix(t, b, bvec4(integer));
    r = mix(r, mix(max(s / 127.0, vec4(-1.0)), s, bvec4(integer)), equal(sign, uvec4(1u)));
    r = mix(r, t * 2.0 - 1.0, equal(sign, uvec4(2u)));
    r = mix(r, xenos_gamma_to_linear(t), equal(sign, uvec4(3u)));
    return mix(r * scale, t, notEqual((uvec4(code) >> uvec4(9u, 10u, 11u, 12u)) & 1u, uvec4(0u)));
}

// The conversions of nearly every slot, taken from the draw: a component as it is, 2 v - 1, or gamma. Each is the most of a few
// lines. A general variant's (`known` 0x2000): by eighteen games' lists of pipelines a signed or an integer slot is some ten programs'
// of a game at most, and a draw with one has a general variant of its own (recipe's SLOTS_ANY). With every case at each fetch the
// general variants of 41 of Rise of the Tomb Raider's programs took AMD's Windows driver 7.3 s to compile, with these 5.4.
vec4 xenos_result_common(const uint slot, const vec4 t) {
    const uvec4 f = xenos_constants.fetch_fast[slot];
    const bvec4 gamma = notEqual(uvec4(f.w) & uvec4(1u, 4u, 16u, 64u), uvec4(0u)), other = notEqual(uvec4(f.w) & uvec4(2u, 8u, 32u, 128u), uvec4(0u));
    const vec4 line = t * mix(mix(vec4(1.0), vec4(2.0), other), vec4(0.2490234375), gamma) + mix(mix(vec4(0.0), vec4(-1.0), other), vec4(0.0), gamma);
    // (xenos_gamma_to_linear's other three)
    const vec4 curve = max(max(t * 0.498046875 - 0.0625, t * 0.99609375 - 0.25), t * 1.9921875 - 1.0);
    return mix(line, max(line, curve), gamma) * uintBitsToFloat(f.y);
}

// A texture fetch's result from what was sampled: the constant's component signs and exponent adjust. The renderer works each
// slot out once a draw (fetch_fast; xenos_renderer_vk.cpp fetch_fast_of): y the scale, w its code, 0 where the scale is all.
// `known`: the code as the shader was made for (bit 15 set; recipe::fetches), a constant the translator gives, so that only
// the conversion the slot needs is compiled; 0 where it was not (the interpreter's, a vertex shader's): taken from the draw.
// (Far Cry 3's lighting shader, ~126 fetches a pixel, spent more than half its time on the cases it did not need; one of
// Rise of the Tomb Raider's, some 60 instructions, was 2,500 on AMD's Vega.)
vec4 xenos_fetch_result(const uint slot, const vec4 sampled, const uint known) {
    if (known == 0x2000u) return xenos_result_common(slot, sampled);
    const uvec4 f = xenos_constants.fetch_fast[slot];
    const uint code = known != 0u ? known & 0x1fffu : f.w;
    const float scale = uintBitsToFloat(f.y);
    if (code == 0u) return sampled * scale;
    return xenos_texel_signs(code, sampled, scale);
}

// A sample at the fetch's level of detail (Xenia's notes): the fetch constant's bias (dword 4 bits
// 12-21, signed, 1/32nds: fetch_fast's z), the fetch's own (lod.x), and set_tex_lod's register LOD where the fetch asks
// (lod.z; reg.x); explicit where the fetch does not use the computed LOD (lod.y, and always in a vertex
// shader), else a bias on the computed one. The constant's mip range (dword 4 bits 2-9) is the sampler's.
//
// XENOS_NUDGED (the pixel skeletons NVIDIA's and Intel's GPUs get; the vertex shaders' and the memory exports' on every GPU): a
// point-sampled texture's coordinates a hair further on, fetch_fast's x (xenos_renderer_vk.cpp fetch_nudge); the others' skeletons
// are the same to the word without it.
#ifdef XENOS_NUDGED
#define XENOS_MOVED(slot, uv) ((uv) + uintBitsToFloat(xenos_constants.fetch_fast[slot].x))
#else
#define XENOS_MOVED(slot, uv) uv
#endif
float xenos_lod(const uint slot, const vec4 lod, const vec4 reg) {
    return uintBitsToFloat(xenos_constants.fetch_fast[slot].z) + lod.x + (lod.z != 0.0 ? reg.x : 0.0);
}
vec4 xenos_sample(const uint b, const uint slot, const vec2 uv, const vec4 lod, const vec4 reg) {
    const float l = xenos_lod(slot, lod, reg);
#ifdef XENOS_VERTEX
    return textureLod(xenos_textures[b], XENOS_MOVED(slot, uv), l);
#else
    return lod.y != 0.0 ? textureLod(xenos_textures[b], XENOS_MOVED(slot, uv), l) : texture(xenos_textures[b], XENOS_MOVED(slot, uv), l);
#endif
}

// A 2D texture fetch: the constant's swizzle (dword 3, bits 1-12) applied to what the image holds.
// `offset`: the fetch's, in texels, added to the texel address before sampling (3D: z in slices).
vec4 xenos_texture_2d(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset, const vec4 lod, const vec4 reg, const uint known) {
    const vec2 size = vec2(textureSize(xenos_textures[xenos_constants.texture_binding[slot]], 0));
    vec2 uv = coord.xy;
    if (denormalized != 0u) uv /= size;
    if (offset.x != 0.0 || offset.y != 0.0) uv += offset.xy / size; // (constants: the size is asked for only where it is used)
    return xenos_fetch_result(slot, xenos_sample(xenos_constants.texture_binding[slot], slot, uv, lod, reg), known);
}

#ifdef XENOS_PIECES
// xenos_texture_2d's operations in its order, one piece for each part of a fetch's form (xenos_shader_spirv.cpp names the form).
// AMD's Windows compiler folds the whole helper down to these at every fetch and takes its time over it: one of Far Cry 3's
// lighting shaders has 65 fetches, 17,700 of its 30,800 instructions once inlined.
// Texel coordinates (a denormalised fetch's) to the image's.
vec2 xenos_coord_texels(const uint slot, const vec2 uv) {
    return uv / vec2(textureSize(xenos_textures[xenos_constants.texture_binding[slot]], 0));
}
// The fetch's offset, in texels.
vec2 xenos_coord_offset(const uint slot, const vec2 uv, const vec4 offset) {
    return uv + offset.xy / vec2(textureSize(xenos_textures[xenos_constants.texture_binding[slot]], 0));
}
// The sample (xenos_sample's): at the computed level of detail, biased; _level: at an explicit one; `own`: the fetch's own
// bias; _reg: with set_tex_lod's register LOD.
vec4 xenos_sample_2d(const uint slot, const vec2 uv, const float own) {
    const float l = uintBitsToFloat(xenos_constants.fetch_fast[slot].z) + own;
#ifdef XENOS_VERTEX
    return textureLod(xenos_textures[xenos_constants.texture_binding[slot]], XENOS_MOVED(slot, uv), l);
#else
    return texture(xenos_textures[xenos_constants.texture_binding[slot]], XENOS_MOVED(slot, uv), l);
#endif
}
vec4 xenos_sample_2d_level(const uint slot, const vec2 uv, const float own) {
    const float l = uintBitsToFloat(xenos_constants.fetch_fast[slot].z) + own;
    return textureLod(xenos_textures[xenos_constants.texture_binding[slot]], XENOS_MOVED(slot, uv), l);
}
vec4 xenos_sample_2d_reg(const uint slot, const vec2 uv, const float own, const vec4 reg) {
    const float l = uintBitsToFloat(xenos_constants.fetch_fast[slot].z) + own + reg.x;
#ifdef XENOS_VERTEX
    return textureLod(xenos_textures[xenos_constants.texture_binding[slot]], XENOS_MOVED(slot, uv), l);
#else
    return texture(xenos_textures[xenos_constants.texture_binding[slot]], XENOS_MOVED(slot, uv), l);
#endif
}
vec4 xenos_sample_2d_level_reg(const uint slot, const vec2 uv, const float own, const vec4 reg) {
    const float l = uintBitsToFloat(xenos_constants.fetch_fast[slot].z) + own + reg.x;
    return textureLod(xenos_textures[xenos_constants.texture_binding[slot]], XENOS_MOVED(slot, uv), l);
}
// The result (xenos_fetch_result's) of a slot with no conversion but its scale (code 0), and of one whose x y z are gamma
// (code 0x3f).
vec4 xenos_result_plain(const uint slot, const vec4 sampled) {
    const uvec4 f = xenos_constants.fetch_fast[slot];
    return sampled * uintBitsToFloat(f.y);
}
vec4 xenos_result_gamma(const uint slot, const vec4 sampled) {
    const uvec4 f = xenos_constants.fetch_fast[slot];
    return mix(sampled, xenos_gamma_to_linear(sampled), bvec4(true, true, true, false)) * uintBitsToFloat(f.y);
}
#endif

// A 2D fetch with the gradients setGradientH (along x) and setGradientV (along y) set, in the
// coordinates' units (texels where denormalised).
vec4 xenos_texture_2d_grad(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset, const vec4 gh, const vec4 gv, const uint known) {
    const uint b = xenos_constants.texture_binding[slot];
    const vec2 size = vec2(textureSize(xenos_textures[b], 0));
    vec2 uv = coord.xy, dx = gh.xy, dy = gv.xy;
    if (denormalized != 0u) {
        uv /= size;
        dx /= size;
        dy /= size;
    }
    if (offset.x != 0.0 || offset.y != 0.0) uv += offset.xy / size;
    return xenos_fetch_result(slot, textureGrad(xenos_textures[b], XENOS_MOVED(slot, uv), dx, dy), known);
}

// getCompTexLOD (fetch opcode 17): the LOD the texture unit computes at the coordinates, in x
// (Xenia's notes: for the quad, from implicit gradients, likely unclamped): the host's, unclamped.
// Pixel shaders only (the parse refuses a vertex shader's); 0 in the vertex skeleton.
vec4 xenos_texture_lod(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset) {
#ifdef XENOS_VERTEX
    return vec4(0.0);
#else
    const uint b = xenos_constants.texture_binding[slot];
    vec2 uv = coord.xy;
    if (denormalized != 0u) uv /= vec2(textureSize(xenos_textures[b], 0));
    return vec4(textureQueryLod(xenos_textures[b], uv).y, 0.0, 0.0, 0.0);
#endif
}

// getGradients (fetch opcode 18): the source's derivatives across the screen (Xenia's notes: XZ its x
// and y along x, YW along y), the host's own; no texture read. Pixel shaders only (0 in the vertex
// skeleton).
vec4 xenos_gradients(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset) {
#ifdef XENOS_VERTEX
    return vec4(0.0);
#else
    const vec2 dx = dFdx(coord.xy), dy = dFdy(coord.xy);
    return vec4(dx.x, dy.x, dx.y, dy.y);
#endif
}

// Whether v is not 0 in any pixel of its block of two by two (then not 0, in all four of them): a part of a program that takes textures
// at a level worked out from the pixels beside is run by a whole block or not at all. (A vertex shader's: its own alone.)
float xenos_quad_any(const float v) {
#ifdef XENOS_VERTEX
    return v;
#else
    const float row = v + abs(dFdxFine(v));
    return row + abs(dFdyFine(row));
#endif
}

// getWeights (fetch opcode 19): a bilinear fetch's lerp factors at the coordinates (Xenia's notes:
// x horizontal, y vertical, z depth, w between levels), the offsets applied: each axis's fraction
// past the texel centre before it, at the base level; z and w 0.
vec4 xenos_texture_weights(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset) {
    const uint b = xenos_constants.texture_binding[slot];
    const vec2 size = vec2(textureSize(xenos_textures[b], 0));
#ifdef XENOS_NUDGED
    // (Moved as the slot's samples are: just before a texel's centre the factor is near 1, the samples it blends a texel on, and
    // one moved without the other would be a texel apart.)
    const vec2 t = (denormalized != 0u ? coord.xy : coord.xy * size) + offset.xy + uintBitsToFloat(xenos_constants.fetch_fast[slot].x) * size;
#else
    const vec2 t = (denormalized != 0u ? coord.xy : coord.xy * size) + offset.xy;
#endif
    return vec4(fract(t - 0.5), 0.0, 0.0);
}

// A cube map's fetch: the coordinates are (s, t, face), s and t in [1, 2] (the shader's scale and
// bias of the cube operation's results: s - 1 is the face's u). The renderer stacks the six faces
// in one image, face n in its rows n h to (n + 1) h - 1; v is kept within the face's own rows'
// centres, so filtering takes nothing from the next face (seams are not filtered across faces).
// Its levels stacked the same way (the renderer's), so a sample's level comes from the face's own
// coordinates: in a pixel shader their gradients (v's a sixth, the image six faces tall), where the
// quad stays on one face; where it crosses to another along one axis, the other axis's gradient
// stands for both (along both, none: the top level). The stacked image's own gradient jumps a face
// there, and with it the level, which drew the seams of the coarsest. v is kept half a texel of the
// coarser level sampled from the face's edges, so a level does not blend in the next face's rows.
vec4 xenos_texture_cube(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset, const vec4 lod, const vec4 reg, const uint known) {
    const uint b = xenos_constants.texture_binding[slot];
    const vec2 size = vec2(textureSize(xenos_textures[b], 0));
    const float rows = size.y / 6.0, top = float(textureQueryLevels(xenos_textures[b]) - 1);
    const float face = clamp(floor(coord.z + 0.5), 0.0, 5.0);
    const float l = xenos_lod(slot, lod, reg);
#ifdef XENOS_VERTEX
    const float level = clamp(l, 0.0, top);
#else
    vec2 dx = vec2(dFdx(coord.x), dFdx(coord.y) / 6.0), dy = vec2(dFdy(coord.x), dFdy(coord.y) / 6.0);
    const bool across_x = dFdx(face) != 0.0, across_y = dFdy(face) != 0.0;
    const vec2 own_x = dx;
    if (across_x) dx = across_y ? vec2(0.0) : dy;
    if (across_y) dy = across_x ? vec2(0.0) : own_x;
    const float level = clamp(lod.y != 0.0 ? l : l + log2(max(max(length(dx * size), length(dy * size)), 1e-8)), 0.0, top);
#endif
    const float margin = min(0.5 * exp2(ceil(level)) / rows, 0.5);
    // The fetch's offset, in texels, moves the coordinates on the face and not off it (the chip adds it to the texel's
    // address before sampling, the face already chosen; that it stays on the face inferred): Red Dead Redemption's opening
    // reads a cube's neighbouring texels so.
    const vec2 st = vec2(clamp(coord.x - 1.0 + offset.x / size.x, 0.0, 1.0), clamp(coord.y - 1.0 + offset.y / rows, margin, 1.0 - margin));
    const vec2 uv = vec2(st.x, (face + st.y) / 6.0);
#ifdef XENOS_VERTEX
    const vec4 sampled = textureLod(xenos_textures[b], uv, l);
#else
    const vec4 sampled = lod.y != 0.0 ? textureLod(xenos_textures[b], uv, l) : textureGrad(xenos_textures[b], uv, dx * exp2(l), dy * exp2(l));
#endif
    return xenos_fetch_result(slot, sampled, known);
}

// A coordinate mirrored about the extent's ends (clamp modes 1, 3 and 5, the last two as the sampler's: mirrored on and on).
float xenos_mirrored(const float x) { return 1.0 - abs(fract(x * 0.5) * 2.0 - 1.0); }

// A 3D or stacked texture's fetch: the renderer stacks its slices as the cube's faces (slice n in
// rows n h to (n + 1) h - 1; the depth from the constant's dword 2, bits 22-31, or a stacked
// texture's (dword 1 bit 10) bits 26-31); filtered across slices by blending the two nearest
// where the volume filters (dword 4 bits 0-1, the minifying one) are linear, else the nearest.
// The image being one of slices, the sampler's clamp modes hold across it alone: down a slice (dword 0 bits 13-15) and
// across them (bits 16-18; a stacked texture's layers clamp) they are worked out here. Repeated, the last slice blends into
// the first, and a slice's last row into its first; else v is kept within the slice's own rows. (Far Cry 3's ambient light is
// three volumes that repeat, moved along with the player: clamped, the light of a whole view was one row's once the player
// had climbed past a multiple of 2 m.)
vec4 xenos_texture_3d(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset, const vec4 lod, const vec4 reg, const uint known) {
    const uint b = xenos_constants.texture_binding[slot];
    const uint d0 = xenos_constants.fetch[6u * slot], d2 = xenos_constants.fetch[6u * slot + 2u];
    const bool stacked = ((xenos_constants.fetch[6u * slot + 1u] >> 10) & 1u) != 0u && ((xenos_constants.fetch[6u * slot + 5u] >> 9) & 3u) == 1u;
    const float depth = float(stacked ? ((d2 >> 26) & 0x3fu) + 1u : ((d2 >> 22) & 0x3ffu) + 1u);
    const bool between = ((xenos_constants.fetch[6u * slot + 4u] >> 1) & 1u) != 0u;
    const uint down = (d0 >> 13) & 7u, across = stacked ? 2u : (d0 >> 16) & 7u;
    const vec2 size = vec2(textureSize(xenos_textures[b], 0));
    const float rows = size.y / depth;
    vec3 c = coord.xyz;
    if (denormalized != 0u) c /= vec3(size.x, rows, depth);
    c += offset.xyz / vec3(size.x, rows, depth);
    float w = ((across & 1u) != 0u && across != 7u ? xenos_mirrored(c.z) : c.z) * depth - 0.5;
    if (across != 0u) w = clamp(w, 0.0, depth - 1.0);
    const float first = between ? floor(w) : floor(w + 0.5), blend = between ? w - first : 0.0;
    const float s0 = across == 0u ? mod(first, depth) : first;
    const float s1 = across == 0u ? mod(first + 1.0, depth) : min(first + 1.0, depth - 1.0);
    // A stacked texture's levels are stacked the same way: v half a texel of the coarser level
    // sampled from its slice's edges (the level the image's own gradients give; within a slice
    // they are the slice's).
    float level = 0.0;
    const bool levels = textureQueryLevels(xenos_textures[b]) > 1;
    if (levels) {
#ifdef XENOS_VERTEX
        level = xenos_lod(slot, lod, reg);
#else
        level = lod.y != 0.0 ? xenos_lod(slot, lod, reg) : textureQueryLod(xenos_textures[b], vec2(c.x, (s0 + c.y) / depth)).y + xenos_lod(slot, lod, reg);
#endif
        level = clamp(level, 0.0, float(textureQueryLevels(xenos_textures[b]) - 1));
    }
    const float margin = min(0.5 * exp2(ceil(level)) / rows, 0.5);
    const float y = down == 0u ? fract(c.y) : (down & 1u) != 0u && down != 7u ? xenos_mirrored(c.y) : c.y;
    const float v = clamp(y, margin, 1.0 - margin);
    const vec2 uv0 = vec2(c.x, (s0 + v) / depth), uv1 = vec2(c.x, (s1 + v) / depth);
    vec4 sampled;
#ifndef XENOS_VERTEX
    if (levels && down == 0u && lod.y == 0.0) {
        // Its levels by the gradients from before the repeat: they jump where it starts again.
        const float l = exp2(xenos_lod(slot, lod, reg));
        const vec2 dx = vec2(dFdx(c.x), dFdx(c.y) / depth) * l, dy = vec2(dFdy(c.x), dFdy(c.y) / depth) * l;
        sampled = mix(textureGrad(xenos_textures[b], uv0, dx, dy), textureGrad(xenos_textures[b], uv1, dx, dy), blend);
    } else
#endif
        sampled = mix(xenos_sample(b, slot, uv0, lod, reg), xenos_sample(b, slot, uv1, lod, reg), blend);
    // Within half a texel of a repeated slice's end, filtered: the row at its other end, half of it at the end itself.
    const float over = down == 0u && ((xenos_constants.fetch[6u * slot + 3u] >> 19) & 0xfu) != 0u ? 0.5 - 0.5 * min(y, 1.0 - y) / margin : 0.0;
    if (over > 0.0) {
        const float o = y < 0.5 ? 1.0 - margin : margin;
        sampled = mix(sampled, mix(textureLod(xenos_textures[b], vec2(c.x, (s0 + o) / depth), level),
                                   textureLod(xenos_textures[b], vec2(c.x, (s1 + o) / depth), level), blend), over);
    }
    return xenos_fetch_result(slot, sampled, known);
}

// A 3D or cube fetch with the gradients setGradientH and setGradientV set (Just Cause's 3D): the level from them, over
// the texture's own extent (a 3D texture's slices, a cube's face), sampled at it as an explicit level. As the 2D
// gradient fetch, no bias (the constant's taken back out of the explicit level's).
float xenos_grad_level(const vec3 extent, const uint denormalized, const vec4 gh, const vec4 gv, const uint n) {
    vec3 dx = gh.xyz, dy = gv.xyz;
    if (denormalized == 0u) {
        dx *= extent;
        dy *= extent;
    }
    if (n == 2u) {
        dx.z = 0.0;
        dy.z = 0.0;
    }
    return log2(max(max(length(dx), length(dy)), 1e-8));
}
vec4 xenos_texture_3d_grad(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset, const vec4 gh, const vec4 gv, const uint known) {
    const uint b = xenos_constants.texture_binding[slot];
    const uint d2 = xenos_constants.fetch[6u * slot + 2u];
    const bool stacked = ((xenos_constants.fetch[6u * slot + 1u] >> 10) & 1u) != 0u && ((xenos_constants.fetch[6u * slot + 5u] >> 9) & 3u) == 1u;
    const float depth = float(stacked ? ((d2 >> 26) & 0x3fu) + 1u : ((d2 >> 22) & 0x3ffu) + 1u);
    const vec2 size = vec2(textureSize(xenos_textures[b], 0));
    const float l = xenos_grad_level(vec3(size.x, size.y / depth, depth), denormalized, gh, gv, 3u);
    const float bias = float(int(xenos_constants.fetch[6u * slot + 4u] << 10) >> 22) / 32.0;
    return xenos_texture_3d(slot, coord, denormalized, offset, vec4(l - bias, 1.0, 0.0, 0.0), vec4(0.0), known);
}
vec4 xenos_texture_cube_grad(const uint slot, const vec4 coord, const uint denormalized, const vec4 offset, const vec4 gh, const vec4 gv, const uint known) {
    const uint b = xenos_constants.texture_binding[slot];
    const vec2 size = vec2(textureSize(xenos_textures[b], 0));
    const float l = xenos_grad_level(vec3(size.x, size.y / 6.0, 1.0), denormalized, gh, gv, 2u);
    const float bias = float(int(xenos_constants.fetch[6u * slot + 4u] << 10) >> 22) / 32.0;
    return xenos_texture_cube(slot, coord, denormalized, offset, vec4(l - bias, 1.0, 0.0, 0.0), vec4(0.0), known);
}

// Calls every operation, so that glslang keeps them for the translator.
vec4 xenos_every_op(const vec4 v) {
    return xenos_constant(0u) + xenos_constant_relative(0u, v.x) + xenos_v_dst(v, v, v) + xenos_v_maxa(v, v, v) +
           xenos_loop_address(0u, v.x, v.y, v.z) + xenos_loop_next(v.x, v.y, 1u) + (xenos_loop_runs(0u, v.x, v.y) ? 1.0 : 0.0) +
           xenos_guard(0u) + xenos_abs(v) + xenos_saturate(v) + xenos_v_add(v, v, v) + xenos_v_mul(v, v, v) +
           xenos_within(v, v.x) + xenos_zero_by(v, v, v) + xenos_p_mul(v, v, v) + xenos_p_mad(v, v, v) + xenos_p_dp4(v, v, v) + xenos_p_dp3(v, v, v) + xenos_p_dp2add(v, v, v) +
           xenos_v_max(v, v, v) + xenos_v_min(v, v, v) + xenos_v_seq(v, v, v) + xenos_v_sgt(v, v, v) + xenos_v_sge(v, v, v) +
           xenos_v_sne(v, v, v) + xenos_v_frc(v, v, v) + xenos_v_trunc(v, v, v) + xenos_v_floor(v, v, v) +
           xenos_v_mad(v, v, v) + xenos_v_cnd_eq(v, v, v) + xenos_v_cnd_ge(v, v, v) + xenos_v_cnd_gt(v, v, v) +
           xenos_v_dp4(v, v, v) + xenos_v_dp3(v, v, v) + xenos_v_dp2add(v, v, v) + xenos_v_max4(v, v, v) + xenos_v_cube(v, v, v) +
           xenos_texture_2d(0u, v, 0u, v, v, v, 0u) + xenos_texture_cube(0u, v, 0u, v, v, v, 0u) + xenos_texture_3d(0u, v, 0u, v, v, v, 0u) +
           xenos_texture_lod(0u, v, 0u, v) + xenos_texture_weights(0u, v, 0u, v) + xenos_gradients(0u, v, 0u, v) + xenos_texture_2d_grad(0u, v, 0u, v, v, v, 0u) + xenos_texture_3d_grad(0u, v, 0u, v, v, v, 0u) + xenos_texture_cube_grad(0u, v, 0u, v, v, v, 0u) + xenos_splat(xenos_every_scalar(v.x) + xenos_every_predicate(v) + xenos_quad_any(v.x)) +
#ifdef XENOS_PIECES
           xenos_result_common(0u, v) + xenos_result_plain(0u, xenos_sample_2d(0u, xenos_coord_texels(0u, v.xy), 0.0)) + xenos_result_gamma(0u, xenos_sample_2d_level(0u, xenos_coord_offset(0u, v.xy, v), 0.0)) +
           xenos_sample_2d_reg(0u, v.xy, 0.0, v) + xenos_sample_2d_level_reg(0u, v.xy, 0.0, v) +
#endif
           xenos_v_kill_eq(v, v, vec4(0.0)) + xenos_v_kill_gt(v, v, vec4(0.0)) + xenos_v_kill_ge(v, v, vec4(0.0)) +
           xenos_v_kill_ne(v, v, vec4(0.0)) +
           xenos_splat(xenos_s_kills_eq(v.x, 0.0, v.x) + xenos_s_kills_gt(v.x, 0.0, v.x) + xenos_s_kills_ge(v.x, 0.0, v.x) +
                       xenos_s_kills_ne(v.x, 0.0, v.x) + xenos_s_kills_one(v.x, 0.0, v.x));
}
