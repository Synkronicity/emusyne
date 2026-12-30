// Xenos's shader interpreter: the draw's vertex or pixel shader run from its steps. xenos_interp.vert and .frag include it, each
// built once for each size of program (XI_REGS: the registers a program may use; XI_RARE: with what few programs do).
//
// A step is two uvec4 (xenos_shader_interp.cpp encode), a and b:
//  a.x  bits 0-2 the kind: 0 vertex fetch, 1 texture fetch, 2 ALU, 4 save_predicate, 5 loop_start, 6 loop_end;
//       3 predicated, 4 the p0 it wants, 5 never, 6 neutral, 7 repeat, 8 loop_break, 9-12 save, 13-17 the loop constant,
//       18-25 the guard + 1, 26 a do-while
//  a.y  bits 0-15 the saved predicates of the jumps around it, 16-31 the values they are wanted at
//  a.z, a.w, b  by kind. An ALU step's:
//  a.z  bits 0-4 the vector operation, 5-10 the scalar one (both by how often programs use them: VECTOR_ORDER, SCALAR_ORDER),
//       11-16, 17-22 their destinations, 23-26, 27-30 their masks, 31 an export
//  a.w  bits 0-3 an export's components of 1, 4-7 of 0 (an export goes to a register behind the program's own: 11-16); 8, 9 the results clamped; 10 the scalar's second operand read, 11 it is
//       the previous scalar; 12-13 the vector's sources; 14 it runs; 15 it sets p0; 16 a vector kill, 17 a scalar one; 18 the
//       scalar sets p0; 19-20 a0 from the vector's maxa, the scalar's maxas, maxasf; 21 no scalar; 22 a memory export (left out)
//  b.x, b.y, b.z  the vector's sources: temporary | index << 1 (9 bits, a pixel shader's constants from 256) | negate << 10 |
//       absolute << 11 | relative << 12 | relative to aL << 13 | swizzle << 14 (2 bits each) | 1 << 22 one component for all,
//       2 << 22 another order than x y z w
//  b.z  bit 31 also: a plain step, with no condition of its own, no relative constant, no kill, no p0 or a0 set
//  b.w  the scalar's operands, 16 bits each: temporary | index << 1 | negate << 10 | absolute << 11 | relative << 12 |
//       relative to aL << 13 | component << 14
//
// How it is written is for the GPUs' compilers, AMD's above all: every invocation of a subgroup runs the same step (a loop goes on
// while any of them runs it, the others writing nothing), so a step's words, and every choice made by them, are one value for
// all, in scalar registers. A value read from an array is not: hence no array here holds one, nor the program's registers, each
// a variable that a tree of branches picks (an indexed read took ten instructions a component). And the fewer registers a build
// has, the more subgroups run side by side.

const uint XI_LOOPS = 4u;

layout(std430, set = 2, binding = 0) readonly buffer xenos_steps_block { uvec4 w[]; } xenos_steps;

#ifndef XI_REGS
#define XI_REGS 64
#endif
#define XI_ON(x, bits) (((x) & (bits)) != 0u)

float xi_ps, xi_a0, xi_aL;
bool xi_p0;
uint xi_saved; // the saved predicates, a bit each
float xi_tex_lod;
#ifdef XI_RARE
vec4 xi_grad_h, xi_grad_v;
#endif

// The registers.
#if XI_REGS > 32
vec4 xi_r[XI_REGS];
#define XI_PICK(X, n) X(xi_r[(n) & uint(XI_REGS - 1)])
#else
#define XI_1(X, n, a, b) if (XI_ON(n, 1u)) { X(xi_r##b) } else { X(xi_r##a) }
#define XI_2(X, n, a, b, c, d) if (XI_ON(n, 2u)) { XI_1(X, n, c, d) } else { XI_1(X, n, a, b) }
#define XI_3(X, n, a, b, c, d, e, f, g, h) if (XI_ON(n, 4u)) { XI_2(X, n, e, f, g, h) } else { XI_2(X, n, a, b, c, d) }
#if XI_REGS == 10
#define XI_EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9)
#define XI_PICK(X, n) if (XI_ON(n, 8u)) { XI_1(X, n, 8, 9) } else { XI_3(X, n, 0, 1, 2, 3, 4, 5, 6, 7) }
#elif XI_REGS == 32
#define XI_EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) \
    X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
#define XI_PICK(X, n) if (XI_ON(n, 16u)) { if (XI_ON(n, 8u)) { XI_3(X, n, 24, 25, 26, 27, 28, 29, 30, 31) } else { XI_3(X, n, 16, 17, 18, 19, 20, 21, 22, 23) } } \
    else if (XI_ON(n, 8u)) { XI_3(X, n, 8, 9, 10, 11, 12, 13, 14, 15) } else { XI_3(X, n, 0, 1, 2, 3, 4, 5, 6, 7) }
#else
#define XI_EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19)
#define XI_PICK(X, n) if (XI_ON(n, 16u)) { XI_2(X, n, 16, 17, 18, 19) } else if (XI_ON(n, 8u)) { XI_3(X, n, 8, 9, 10, 11, 12, 13, 14, 15) } \
    else { XI_3(X, n, 0, 1, 2, 3, 4, 5, 6, 7) }
#endif
#define XI_VARIABLE(n) vec4 xi_r##n;
XI_EACH(XI_VARIABLE)
#endif

void xi_start() {
#if XI_REGS > 32
    // (At once: a loop over them Apple's compiler got wrong in the pixel stage, and programs that count on zeros read what was there.)
#define XI_ZEROS_8 vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0)
    xi_r = vec4[XI_REGS](XI_ZEROS_8, XI_ZEROS_8, XI_ZEROS_8, XI_ZEROS_8, XI_ZEROS_8, XI_ZEROS_8, XI_ZEROS_8, XI_ZEROS_8);
#else
#define XI_ZERO(n) xi_r##n = vec4(0.0);
    XI_EACH(XI_ZERO)
#endif
    xi_ps = 0.0;
    xi_p0 = false;
    xi_a0 = 0.0;
    xi_aL = 0.0;
    xi_saved = 0u;
    xi_tex_lod = 0.0;
#ifdef XI_RARE
    xi_grad_h = vec4(0.0);
    xi_grad_v = vec4(0.0);
#endif
}

vec4 xi_register(const uint n) {
    vec4 v;
#define XI_GET(r) v = r;
    XI_PICK(XI_GET, n)
    return v;
}
void xi_set(const uint n, const vec4 v) {
#define XI_SET(r) r = v;
    XI_PICK(XI_SET, n)
}
vec4 xi_masked(const vec4 old, const vec4 v, const uint mask) {
    return vec4(XI_ON(mask, 1u) ? v.x : old.x, XI_ON(mask, 2u) ? v.y : old.y, XI_ON(mask, 4u) ? v.z : old.z, XI_ON(mask, 8u) ? v.w : old.w);
}
// A result's components in `mask` into register n; `some`: only where `runs`.
void xi_write(const uint n, const vec4 v, const uint mask, const bool some, const bool runs) {
#define XI_PUT(r) r = xi_masked(r, v, mask);
#define XI_PUT_SOME(r) r = mix(r, xi_masked(r, v, mask), bvec4(runs));
    if (some) { XI_PICK(XI_PUT_SOME, n) } else { XI_PICK(XI_PUT, n) }
}

// The component by bits 0-1.
float xi_component(const vec4 v, const uint c) { return XI_ON(c, 2u) ? (XI_ON(c, 1u) ? v.w : v.z) : (XI_ON(c, 1u) ? v.y : v.x); }

// An ALU source: a temporary or a float constant (relative to a0, or to aL), its swizzle, absolute value and negation.
vec4 xi_source(const uint e) {
    vec4 v;
    if (XI_ON(e, 1u)) {
        const uint n = e >> 1;
        XI_PICK(XI_GET, n)
        if (XI_ON(e, 3u << 22)) {
            if (XI_ON(e, 1u << 22)) v = vec4(xi_component(v, e >> 14));
            else v = vec4(xi_component(v, e >> 14), xi_component(v, e >> 16), xi_component(v, e >> 18), xi_component(v, e >> 20));
        }
    } else {
        const uint index = (e >> 1) & 511u;
        if (XI_ON(e, 0x1000u)) {
            const vec4 k = xenos_constant_relative(index, XI_ON(e, 0x2000u) ? xi_aL : xi_a0);
            v = vec4(xi_component(k, e >> 14), xi_component(k, e >> 16), xi_component(k, e >> 18), xi_component(k, e >> 20));
        } else
            v = vec4(xenos_constants.alu[index][(e >> 14) & 3u], xenos_constants.alu[index][(e >> 16) & 3u], xenos_constants.alu[index][(e >> 18) & 3u],
                     xenos_constants.alu[index][(e >> 20) & 3u]);
    }
    if (XI_ON(e, 0xc00u)) v = uintBitsToFloat((floatBitsToUint(v) & (XI_ON(e, 0x800u) ? 0x7fffffffu : 0xffffffffu)) ^ ((e & 0x400u) << 21));
    return v;
}
float xi_operand(const uint e) {
    float v;
    if (XI_ON(e, 1u)) v = xi_component(xi_register(e >> 1), e >> 14);
    else {
        const uint index = (e >> 1) & 511u;
        if (XI_ON(e, 0x1000u)) v = xi_component(xenos_constant_relative(index, XI_ON(e, 0x2000u) ? xi_aL : xi_a0), e >> 14);
        else v = xenos_constants.alu[index][(e >> 14) & 3u];
    }
    if (XI_ON(e, 0xc00u)) v = uintBitsToFloat((floatBitsToUint(v) & (XI_ON(e, 0x800u) ? 0x7fffffffu : 0xffffffffu)) ^ ((e & 0x400u) << 21));
    return v;
}

// A fetch's result by its destination selectors: 0-3 a fetched component, 4 zero, 5 one, 7 the register's own.
void xi_fetched(const uint n, const vec4 v, const uint select, const bool some, const bool runs) {
    vec4 t = v;
    uint mask = 15u;
    if (select != 0x688u) { // (x y z w: as it is)
        const uint s0 = select & 7u, s1 = (select >> 3) & 7u, s2 = (select >> 6) & 7u, s3 = (select >> 9) & 7u;
        t = vec4(s0 < 4u ? xi_component(v, s0) : float(s0 == 5u), s1 < 4u ? xi_component(v, s1) : float(s1 == 5u),
                 s2 < 4u ? xi_component(v, s2) : float(s2 == 5u), s3 < 4u ? xi_component(v, s3) : float(s3 == 5u));
        mask = (s0 < 6u ? 1u : 0u) | (s1 < 6u ? 2u : 0u) | (s2 < 6u ? 4u : 0u) | (s3 < 6u ? 8u : 0u);
    }
    xi_write(n, t, mask, some, runs);
}

// The operations few programs use (after VECTOR_ORDER's and SCALAR_ORDER's first eleven and twelve).
vec4 xi_vector_seldom(const uint op, const vec4 a, const vec4 b, const vec4 c) {
    switch (op) {
        case 11u: return xenos_v_cnd_ge(a, b, c);
        case 12u: return xenos_v_cnd_gt(a, b, c);
        case 13u: return xenos_v_seq(a, b, c);
        case 14u: return xenos_v_sne(a, b, c);
        case 15u: return xenos_v_frc(a, b, c);
        case 16u: return xenos_v_trunc(a, b, c);
        case 17u: return xenos_v_floor(a, b, c);
        case 18u: return xenos_v_cube(a, b, c);
        case 19u: return xenos_v_max4(a, b, c);
        case 20u: return xenos_v_setp_eq_push(a, b, c);
        case 21u: return xenos_v_setp_ne_push(a, b, c);
        case 22u: return xenos_v_setp_gt_push(a, b, c);
        case 23u: return xenos_v_setp_ge_push(a, b, c);
        case 24u: return xenos_v_kill_eq(a, b, c);
        case 25u: return xenos_v_kill_gt(a, b, c);
        case 26u: return xenos_v_kill_ge(a, b, c);
        case 27u: return xenos_v_kill_ne(a, b, c);
        case 28u: return xenos_v_dst(a, b, c);
        default: return vec4(0.0);
    }
}
float xi_vector_predicate(const uint op, const vec4 a, const vec4 b) {
    switch (op) {
        case 20u: return xenos_vp_setp_eq_push(a, b);
        case 21u: return xenos_vp_setp_ne_push(a, b);
        case 22u: return xenos_vp_setp_gt_push(a, b);
        default: return xenos_vp_setp_ge_push(a, b);
    }
}
float xi_scalar_seldom(const uint op, const float a, const float b, const float ps) {
    switch (op) {
        case 12u: return xenos_s_muls_prev2(a, b, ps);
        case 13u: return xenos_s_seqs(a, b, ps);
        case 14u: return xenos_s_snes(a, b, ps);
        case 15u: return xenos_s_frcs(a, b, ps);
        case 16u: return xenos_s_truncs(a, b, ps);
        case 17u: return xenos_s_floors(a, b, ps);
        case 18u: return xenos_s_logc(a, b, ps);
        case 19u: return xenos_s_rcpc(a, b, ps);
        case 20u: return xenos_s_rcpf(a, b, ps);
        case 21u: return xenos_s_rsqc(a, b, ps);
        case 22u: return xenos_s_rsqf(a, b, ps);
        case 23u: return xenos_s_sin(a, b, ps);
        case 24u: return xenos_s_cos(a, b, ps);
        case 25u: return xenos_s_setp_eq(a, b, ps);
        case 26u: return xenos_s_setp_ne(a, b, ps);
        case 27u: return xenos_s_setp_gt(a, b, ps);
        case 28u: return xenos_s_setp_ge(a, b, ps);
        case 29u: return xenos_s_setp_inv(a, b, ps);
        case 30u: return xenos_s_setp_pop(a, b, ps);
        case 31u: return xenos_s_setp_clr(a, b, ps);
        case 32u: return xenos_s_setp_rstr(a, b, ps);
        case 33u: return xenos_s_kills_eq(a, b, ps);
        case 34u: return xenos_s_kills_gt(a, b, ps);
        case 35u: return xenos_s_kills_ge(a, b, ps);
        case 36u: return xenos_s_kills_ne(a, b, ps);
        case 37u: return xenos_s_kills_one(a, b, ps);
        default: return 0.0;
    }
}
float xi_scalar_predicate(const uint op, const float a) {
    switch (op) {
        case 25u: return xenos_sp_setp_eq(a);
        case 26u: return xenos_sp_setp_ne(a);
        case 27u: return xenos_sp_setp_gt(a);
        case 28u: return xenos_sp_setp_ge(a);
        case 29u: return xenos_sp_setp_inv(a);
        case 30u: return xenos_sp_setp_pop(a);
        case 31u: return xenos_sp_setp_clr(a);
        default: return xenos_sp_setp_rstr(a);
    }
}

// The steps first .. first + count - 1; `kills`: the pixel kills discard (the translator's `kills`).
void xi_run(const uint first, const uint count, const bool kills) {
    // Each open loop: its loop constant, the step after its start, its turn, aL round it. Alike for all; `on`: a bit a loop, whether
    // this invocation runs it still.
    uvec4 loop0 = uvec4(0u), loop1 = uvec4(0u), loop2 = uvec4(0u), loop3 = uvec4(0u);
    uint depth = 0u, on = 0u;
    uint pc = 0u;
    while (pc < count) {
        const uvec4 a = xenos_steps.w[(first + pc) * 2u], b = xenos_steps.w[(first + pc) * 2u + 1u];
        const uint w2 = a.z, w3 = a.w;
        uint kind = a.x & 7u;
        ++pc;
        // Whether the step runs here: the jumps on p0 over it not taken (its saved predicates at the values it wants), its
        // predicate's condition, its guard, and the loops round it still going. `some`: not everywhere, perhaps.
        bool some = false, runs = true, looped = true, saved_ok = true, guard_ok = true;
        if (!(XI_ON(b.z, 0x80000000u) && depth == 0u)) {
            const uint saved = a.y & 0xffffu, guard = (a.x >> 18) & 255u;
            if (guard != 0u) guard_ok = xenos_guard(guard - 1u) != 0.0;
            some = depth != 0u || saved != 0u || XI_ON(a.x, 8u);
            if (some) {
                looped = on == (1u << depth) - 1u;
                saved_ok = ((xi_saved ^ (a.y >> 16)) & saved) == 0u;
                runs = looped && saved_ok && (!XI_ON(a.x, 8u) || xi_p0 == XI_ON(a.x, 16u));
            }
            if (kind < 3u && (!guard_ok || (some && !subgroupAny(runs)))) kind = 7u; // (no `continue`: AMD's compiler held every register twice)
        }
        if (kind == 2u) {
            // Every source is read before either result is written; the scalar's part first, the vector's needing the more registers.
            float scalar = 0.0, a0_next = xi_a0;
            bool p0_next = xi_p0;
            const bool has_scalar = !XI_ON(w3, 1u << 21);
            if (has_scalar) {
                const uint op = (w2 >> 5) & 63u;
                const float sa = xi_operand(b.w);
                float sb = 0.0;
                if (XI_ON(w3, 3u << 10)) { if (XI_ON(w3, 1u << 11)) sb = xi_ps; else sb = xi_operand(b.w >> 16); }
                if (op < 4u) {
                    if (op < 2u) { if (op == 0u) scalar = xenos_s_maxs(sa, sb, 0.0); else scalar = xenos_mul_scalar(sa, sb); }
                    else if (op == 2u) scalar = sa + sb; else scalar = sa - sb;
                } else if (op < 7u) {
                    if (op == 4u) scalar = xenos_s_rsq(sa, sb, 0.0); else if (op == 5u) scalar = sqrt(sa); else scalar = xenos_s_rcp(sa, sb, 0.0);
                } else if (op < 12u) {
                    if (op < 9u) { if (op == 7u) scalar = xenos_s_exp(sa, sb, 0.0); else scalar = xenos_s_sges(sa, sb, 0.0); }
                    else if (op == 9u) scalar = xenos_s_sgts(sa, sb, 0.0);
                    else if (op == 10u) scalar = xenos_s_log(sa, sb, 0.0);
                    else scalar = xenos_s_mins(sa, sb, 0.0);
                } else {
                    scalar = xi_scalar_seldom(op, sa, XI_ON(w3, 1u << 17) ? (kills && runs ? 1.0 : 0.0) : sb, xi_ps);
                    if (XI_ON(w3, 1u << 18) && runs) p0_next = xi_scalar_predicate(op, sa) != 0.0;
                }
                if (XI_ON(w3, 2u << 19)) { if (XI_ON(w3, 1u << 19)) a0_next = xenos_a0_floor(sa); else a0_next = xenos_a0_round(sa); }
            }
            vec4 v = vec4(0.0);
            if (XI_ON(w3, 1u << 14)) {
                const uint op = w2 & 31u;
                const vec4 s1 = xi_source(b.x);
                vec4 s2 = vec4(0.0);
                if (XI_ON(w3, 2u << 12)) s2 = xi_source(b.y);
                if (op < 4u) {
                    if (op < 2u) {
                        v = xenos_mul_legacy(s1, s2);
                        if (op == 1u) v += xi_source(b.z);
                    } else if (op == 2u) v = s1 + s2; else v = xenos_v_max(s1, s2, s2);
                } else if (op < 7u) {
                    const vec3 p = xenos_mul_legacy(s1, s2).xyz;
                    float d = p.x + p.y;
                    if (op == 6u) d += xi_source(b.z).x;
                    else {
                        d += p.z;
                        if (op == 5u) d += xenos_mul_scalar(s1.w, s2.w);
                    }
                    v = vec4(d);
                } else if (op < 11u) {
                    if (op < 9u) { if (op == 7u) v = xenos_v_sge(s1, s2, s2); else v = xenos_v_sgt(s1, s2, s2); }
                    else if (op == 9u) v = xenos_v_min(s1, s2, s2); else v = xenos_v_cnd_eq(s1, s2, xi_source(b.z));
                } else {
                    vec4 s3 = vec4(0.0);
                    if (XI_ON(w3, 1u << 16)) s3 = vec4(kills && runs ? 1.0 : 0.0);
                    else if ((w3 & (3u << 12)) == (3u << 12)) s3 = xi_source(b.z);
                    v = xi_vector_seldom(op, s1, s2, s3);
                    // (the scalar's p0 over the vector's, where both set it)
                    if (XI_ON(w3, 1u << 15) && !XI_ON(w3, 1u << 18) && runs) p0_next = xi_vector_predicate(op, s1, s2) != 0.0;
                }
                if (XI_ON(w3, 1u << 8)) v = clamp(v, 0.0, 1.0);
                if ((w3 & (3u << 19)) == (1u << 19)) a0_next = xenos_a0_round(s1.w);
            }
            if (has_scalar) {
                if (some) xi_ps = runs ? scalar : xi_ps; else xi_ps = scalar;
            } else scalar = xi_ps;
            if (XI_ON(w3, 1u << 9)) scalar = clamp(scalar, 0.0, 1.0);
            if (XI_ON(w3, (3u << 19) | (1u << 15) | (1u << 18))) {
                xi_p0 = p0_next;
                xi_a0 = runs ? a0_next : xi_a0;
            }
            const uint vector_mask = (w2 >> 23) & 15u, scalar_mask = (w2 >> 27) & 15u;
            if (XI_ON(w2, 0x80000000u)) {
                // An export: both results to one register, with its ones and zeros.
                if (!XI_ON(w3, 1u << 22)) {
                    if (XI_ON(w3, 0xffu)) {
                        v = xi_masked(xi_masked(xi_masked(v, vec4(scalar), scalar_mask), vec4(1.0), w3 & 15u), vec4(0.0), (w3 >> 4) & 15u);
                        xi_write(w2 >> 11, v, vector_mask | scalar_mask | (w3 & 15u) | ((w3 >> 4) & 15u), some, runs);
                    } else xi_write(w2 >> 11, xi_masked(v, vec4(scalar), scalar_mask), vector_mask | scalar_mask, some, runs);
                }
            } else {
                if (vector_mask != 0u) xi_write(w2 >> 11, v, vector_mask, some, runs);
                if (scalar_mask != 0u) xi_write(w2 >> 17, vec4(scalar), scalar_mask, some, runs);
            }
        } else if (kind == 1u) {
            const uint dimension = w2 >> 30, query = (w3 >> 6) & 7u;
            const vec4 r = xi_register(w2);
            const float x = xi_component(r, w2 >> 6);
            const vec4 swizzled = vec4(x, xi_component(r, w2 >> 8), vec2(xi_component(r, w2 >> 10)));
            if (query >= 4u) {
                // setGradientH, setGradientV: the source kept for later fetches; setTexLOD: its x, for those with the register LOD.
                if (runs) {
#ifdef XI_RARE
                    if (query == 4u) xi_grad_h = swizzled;
                    else if (query == 5u) xi_grad_v = swizzled;
                    else
#endif
                        xi_tex_lod = x;
                }
            } else {
                // A 1D fetch: (x, 0.5), the middle of the 2D texture's one row.
                const vec4 coord = dimension == 0u && query == 0u ? vec4(x, 0.5, 0.0, 0.0) : swizzled;
                vec4 offset = vec4(0.0);
                if (b.x != 0u) offset = vec4(float(int(b.x << 24) >> 24) * 0.5, float(int(b.x << 16) >> 24) * 0.5, float(int(b.x << 8) >> 24) * 0.5, 0.0);
                const uint slot = w3 & 31u, denormalized = (w3 >> 5) & 1u;
                const vec4 lod = vec4(float(int(w3 << 12) >> 24) / 16.0, float((w3 >> 9) & 1u), float((w3 >> 10) & 1u), 0.0);
                vec4 v;
                if (query == 2u) v = xenos_texture_weights(slot, coord, denormalized, offset);
#ifdef XI_RARE
                else if (XI_ON(w3, 1u << 11)) {
                    if (dimension == 3u) v = xenos_texture_cube_grad(slot, coord, denormalized, offset, xi_grad_h, xi_grad_v, 0u);
                    else if (dimension == 2u) v = xenos_texture_3d_grad(slot, coord, denormalized, offset, xi_grad_h, xi_grad_v, 0u);
                    else v = xenos_texture_2d_grad(slot, coord, denormalized, offset, xi_grad_h, xi_grad_v, 0u);
                } else if (query == 1u) v = xenos_texture_lod(slot, coord, denormalized, offset);
                else if (query == 3u) v = xenos_gradients(slot, coord, denormalized, offset);
                else if (dimension == 3u) v = xenos_texture_cube(slot, coord, denormalized, offset, lod, vec4(xi_tex_lod), 0u);
                else if (dimension == 2u) v = xenos_texture_3d(slot, coord, denormalized, offset, lod, vec4(xi_tex_lod), 0u);
#endif
                else v = xenos_texture_2d(slot, coord, denormalized, offset, lod, vec4(xi_tex_lod), 0u);
                xi_fetched(w2 >> 12, v, (w2 >> 18) & 0xfffu, some, runs);
            }
#if defined XI_RARE || defined XENOS_VERTEX
        } else if (kind == 0u) {
            const float index = xi_component(xi_register(w2), w2 >> 6);
            const vec4 v = xenos_vertex_fetch(index, w3 & 127u, b.x, b.y, (w3 >> 8) & 63u, (w2 >> 26) & 7u);
            xi_fetched(w2 >> 8, v, (w2 >> 14) & 0xfffu, some, runs);
#endif
        } else if (kind == 4u) {
            // save_predicate: p0 where the jumps around it run, else its range's neutral value.
            const bool neutral = XI_ON(a.x, 64u), p = XI_ON(a.x, 32u) ? neutral : saved_ok ? xi_p0 : neutral;
            const uint bit = 1u << ((a.x >> 9) & 15u);
            if (looped) xi_saved = p ? xi_saved | bit : xi_saved & ~bit;
        } else if (kind == 5u) {
            // loop_start: its iterations run where the jumps around it and its guard allow; aL from the constant's start, or the
            // enclosing loop's with repeat.
            const uint id = XI_ON(a.x, 1u << 26) ? 32u : (a.x >> 13) & 31u;
            const bool live = looped && saved_ok && guard_ok;
            if (depth < XI_LOOPS && xenos_loop_runs(id, 0.0, 1.0) && subgroupAny(live)) {
                const uvec4 l = uvec4(id | (a.x & 128u), pc, 0u, floatBitsToUint(xi_aL));
                if (depth == 0u) loop0 = l;
                else if (depth == 1u) loop1 = l;
                else if (depth == 2u) loop2 = l;
                else loop3 = l;
                xi_aL = xenos_loop_address(id, 0.0, xi_aL, float((a.x >> 7) & 1u));
                on = live ? on | (1u << depth) : on & ~(1u << depth);
                ++depth;
            } else pc = w2 + 1u;
        } else if (kind == 6u && depth != 0u) {
            // loop_end: the next iteration, or past the count, or where its predicated break holds for all still in it.
            const uint top = depth - 1u, bit = 1u << top;
            const uvec4 l = top == 0u ? loop0 : top == 1u ? loop1 : top == 2u ? loop2 : loop3;
            const uint id = l.x & 63u, next = l.z + 1u;
            if (XI_ON(a.x, 1u << 8) && looped && xi_p0 == XI_ON(a.x, 16u)) on &= ~bit;
            const float outer = uintBitsToFloat(l.w);
            if (xenos_loop_runs(id, float(next), 1.0) && subgroupAny((on & bit) != 0u)) {
                if (top == 0u) loop0.z = next;
                else if (top == 1u) loop1.z = next;
                else if (top == 2u) loop2.z = next;
                else loop3.z = next;
                xi_aL = xenos_loop_address(id, float(next), outer, float((l.x >> 7) & 1u));
                pc = l.y;
            } else {
                xi_aL = outer;
                depth = top;
                on &= ~bit;
            }
        }
    }
}
