// Xenos's shader interpreter (the owner's idea, 2026-12-11: no draw left out while its own pipeline is
// built): the parsed program's steps (UCODE::step, encoded by xenos_shader_interp.cpp, XI_WORDS words
// each) run one after another from a storage buffer, each as the translator (xenos_shader_spirv.cpp)
// writes it, through the same operations (xenos_ops.glsl). Where the translator keeps a new value
// only where a step runs (its saved predicates, its predicate, its guard), the interpreter writes only
// where `runs_here`. The including skeleton (xenos_interp.vert, xenos_interp.frag) defines XI_OUTPUTS
// and runs xi_run over its stage's steps.
//
// A step's words:
//   0: kind (0 vertex fetch, 1 texture fetch, 2 ALU, 3 export end, 4 save predicate, 5 loop start,
//      6 loop end) | predicated << 3 | condition << 4 | never << 5 | neutral << 6 | repeat << 7 |
//      loop_break << 8 | save << 9 (4 bits) | loop << 13 (5 bits) | guard + 1 << 18 (8 bits: 0 none,
//      the guard's bit for xenos_guard plus one) | a loop's do-while << 26 (its id 32: no loop constant)
//   1: the saved predicates it asks for (16 bits) | the values it wants them at << 16
//   loop start: 2 its loop end's step, from the program's first
//   vertex fetch: 2 source register | component << 6 | destination << 8 | its selectors << 14 (3 bits
//      each) | flags << 26 (3 bits); 3 slot | format << 8; 4 offset; 5 stride
//   texture fetch: 2 source register | swizzle << 6 (2 bits each, x y z) | destination << 12 |
//      selectors << 18 | dimension << 30; 3 slot | denormalized << 5 | query << 6 (3 bits) |
//      explicit LOD << 9 | register LOD << 10 | register gradients << 11 | LOD bias << 12 (8 bits,
//      signed, 1/16ths); 4 offsets x, y, z (a signed byte each, half texels)
//   ALU: 2 vector op | scalar op << 5 | vector destination << 11 | scalar destination << 17 | the
//      vector's mask << 23 | the scalar's << 27 | exporting << 31 (the masks as the translator
//      takes them on an export: each less the other's); 3 the export's ones mask | zeros mask << 4 |
//      vector clamp << 8 | scalar clamp << 9 | the scalar's operands << 10 (2 bits) | the vector's
//      sources << 12 (2 bits) | the vector op runs << 14 | it sets p0 << 15 | it kills << 16 | the
//      scalar kills << 17 | it sets p0 << 18 | a0 << 19 (2 bits: 1 maxa, 2 maxas, 3 maxasf) | the
//      scalar retains the previous << 21 | a memory export (nothing written) << 22 | the export's
//      output << 23 (5 bits); 4-8 its sources (src1-src3, the scalar's a and b): temporary |
//      index << 1 (9 bits, a pixel shader's constants from 256) | negate << 10 | absolute << 11 |
//      relative << 12 | relative to aL << 13 | swizzle << 14 (2 bits each) | component << 22

const uint XI_WORDS = 12u;
const uint XI_LOOPS = 8u;

layout(std430, set = 2, binding = 0) readonly buffer xenos_steps_block { uint w[]; } xenos_steps;

vec4 xi_r[64];
float xi_ps, xi_p0, xi_a0, xi_aL;
vec4 xi_grad_h, xi_grad_v, xi_tex_lod;
float xi_saved[16];
vec4 xi_out[XI_OUTPUTS];

void xi_start() {
    for (uint i = 0u; i < 64u; ++i) xi_r[i] = vec4(0.0);
    for (uint i = 0u; i < 16u; ++i) xi_saved[i] = 0.0;
    for (uint i = 0u; i < uint(XI_OUTPUTS); ++i) xi_out[i] = vec4(0.0);
    xi_ps = 0.0;
    xi_p0 = 0.0;
    xi_a0 = 0.0;
    xi_aL = 0.0;
    xi_grad_h = vec4(0.0);
    xi_grad_v = vec4(0.0);
    xi_tex_lod = vec4(0.0);
}

uint xi_word(const uint step, const uint k) { return xenos_steps.w[step * XI_WORDS + k]; }

// An ALU source: a temporary or a float constant (relative to a0, or to aL), its absolute value,
// swizzle and negation in that order (the translator's source()).
vec4 xi_source(const uint e) {
    const uint index = (e >> 1) & 511u;
    vec4 v;
    if ((e & 1u) != 0u) v = xi_r[index & 63u];
    else if ((e & (1u << 12)) != 0u) v = xenos_constant_relative(index, (e & (1u << 13)) != 0u ? xi_aL : xi_a0);
    else v = xenos_constant(index);
    if ((e & (1u << 11)) != 0u) v = abs(v);
    const uint s = (e >> 14) & 255u;
    v = vec4(v[s & 3u], v[(s >> 2) & 3u], v[(s >> 4) & 3u], v[(s >> 6) & 3u]);
    if ((e & (1u << 10)) != 0u) v = -v;
    return v;
}
float xi_operand(const uint e) { return xi_source(e)[(e >> 22) & 3u]; }

vec4 xi_masked(const vec4 old, const vec4 v, const uint mask) {
    return mix(old, v, bvec4((mask & 1u) != 0u, (mask & 2u) != 0u, (mask & 4u) != 0u, (mask & 8u) != 0u));
}
// A fetch's destination selectors: 0-3 a fetched component, 4 zero, 5 one, 7 the register's own.
vec4 xi_fetched(const vec4 old, const vec4 v, const uint select) {
    vec4 r;
    for (uint i = 0u; i < 4u; ++i) {
        const uint s = (select >> (3u * i)) & 7u;
        r[i] = s < 4u ? v[s] : s == 4u ? 0.0 : s == 5u ? 1.0 : old[i];
    }
    return r;
}

vec4 xi_vector(const uint op, const vec4 a, const vec4 b, const vec4 c) {
    switch (op) {
        case 0u: return xenos_v_add(a, b, c);
        case 1u: return xenos_v_mul(a, b, c);
        case 2u: return xenos_v_max(a, b, c);
        case 3u: return xenos_v_min(a, b, c);
        case 4u: return xenos_v_seq(a, b, c);
        case 5u: return xenos_v_sgt(a, b, c);
        case 6u: return xenos_v_sge(a, b, c);
        case 7u: return xenos_v_sne(a, b, c);
        case 8u: return xenos_v_frc(a, b, c);
        case 9u: return xenos_v_trunc(a, b, c);
        case 10u: return xenos_v_floor(a, b, c);
        case 11u: return xenos_v_mad(a, b, c);
        case 12u: return xenos_v_cnd_eq(a, b, c);
        case 13u: return xenos_v_cnd_ge(a, b, c);
        case 14u: return xenos_v_cnd_gt(a, b, c);
        case 15u: return xenos_v_dp4(a, b, c);
        case 16u: return xenos_v_dp3(a, b, c);
        case 17u: return xenos_v_dp2add(a, b, c);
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
        case 29u: return xenos_v_maxa(a, b, c);
        default: return vec4(0.0);
    }
}
float xi_vector_predicate(const uint op, const vec4 a, const vec4 b) {
    switch (op) {
        case 20u: return xenos_vp_setp_eq_push(a, b);
        case 21u: return xenos_vp_setp_ne_push(a, b);
        case 22u: return xenos_vp_setp_gt_push(a, b);
        case 23u: return xenos_vp_setp_ge_push(a, b);
        default: return 0.0;
    }
}
float xi_scalar(const uint op, const float a, const float b, const float ps) {
    switch (op) {
        case 0u: return xenos_s_adds(a, b, ps);
        case 1u: return xenos_s_adds_prev(a, b, ps);
        case 2u: return xenos_s_muls(a, b, ps);
        case 3u: return xenos_s_muls_prev(a, b, ps);
        case 4u: return xenos_s_muls_prev2(a, b, ps);
        case 5u: return xenos_s_maxs(a, b, ps);
        case 6u: return xenos_s_mins(a, b, ps);
        case 7u: return xenos_s_seqs(a, b, ps);
        case 8u: return xenos_s_sgts(a, b, ps);
        case 9u: return xenos_s_sges(a, b, ps);
        case 10u: return xenos_s_snes(a, b, ps);
        case 11u: return xenos_s_frcs(a, b, ps);
        case 12u: return xenos_s_truncs(a, b, ps);
        case 13u: return xenos_s_floors(a, b, ps);
        case 14u: return xenos_s_exp(a, b, ps);
        case 15u: return xenos_s_logc(a, b, ps);
        case 16u: return xenos_s_log(a, b, ps);
        case 17u: return xenos_s_rcpc(a, b, ps);
        case 18u: return xenos_s_rcpf(a, b, ps);
        case 19u: return xenos_s_rcp(a, b, ps);
        case 20u: return xenos_s_rsqc(a, b, ps);
        case 21u: return xenos_s_rsqf(a, b, ps);
        case 22u: return xenos_s_rsq(a, b, ps);
        case 23u: return xenos_s_maxas(a, b, ps);
        case 24u: return xenos_s_maxasf(a, b, ps);
        case 25u: return xenos_s_subs(a, b, ps);
        case 26u: return xenos_s_subs_prev(a, b, ps);
        case 27u: return xenos_s_setp_eq(a, b, ps);
        case 28u: return xenos_s_setp_ne(a, b, ps);
        case 29u: return xenos_s_setp_gt(a, b, ps);
        case 30u: return xenos_s_setp_ge(a, b, ps);
        case 31u: return xenos_s_setp_inv(a, b, ps);
        case 32u: return xenos_s_setp_pop(a, b, ps);
        case 33u: return xenos_s_setp_clr(a, b, ps);
        case 34u: return xenos_s_setp_rstr(a, b, ps);
        case 35u: return xenos_s_kills_eq(a, b, ps);
        case 36u: return xenos_s_kills_gt(a, b, ps);
        case 37u: return xenos_s_kills_ge(a, b, ps);
        case 38u: return xenos_s_kills_ne(a, b, ps);
        case 39u: return xenos_s_kills_one(a, b, ps);
        case 40u: return xenos_s_sqrt(a, b, ps);
        case 42u: case 43u: return xenos_s_mulsc(a, b, ps);
        case 44u: case 45u: return xenos_s_addsc(a, b, ps);
        case 46u: case 47u: return xenos_s_subsc(a, b, ps);
        case 48u: return xenos_s_sin(a, b, ps);
        case 49u: return xenos_s_cos(a, b, ps);
        default: return 0.0;
    }
}
float xi_scalar_predicate(const uint op, const float a) {
    switch (op) {
        case 27u: return xenos_sp_setp_eq(a);
        case 28u: return xenos_sp_setp_ne(a);
        case 29u: return xenos_sp_setp_gt(a);
        case 30u: return xenos_sp_setp_ge(a);
        case 31u: return xenos_sp_setp_inv(a);
        case 32u: return xenos_sp_setp_pop(a);
        case 33u: return xenos_sp_setp_clr(a);
        case 34u: return xenos_sp_setp_rstr(a);
        default: return 0.0;
    }
}

// The steps first .. first + count - 1; `kills`: the pixel kills discard (the translator's `kills`).
void xi_run(const uint first, const uint count, const bool kills) {
    uint loop_id[XI_LOOPS], loop_body[XI_LOOPS];
    float loop_counter[XI_LOOPS], loop_outer[XI_LOOPS], loop_live[XI_LOOPS], loop_repeat[XI_LOOPS];
    uint depth = 0u;
    for (uint pc = 0u; pc < count;) {
        const uint s = first + pc;
        const uint w0 = xi_word(s, 0u), w1 = xi_word(s, 1u);
        const uint kind = w0 & 7u;
        // Whether the step runs here: the jumps on p0 over it not taken (its saved predicates at the
        // values it wants), its predicate's condition, its guard.
        const uint saved = w1 & 0xffffu;
        bool saved_ok = true;
        for (uint k = 0u; k < 16u && saved != 0u; ++k)
            if (((saved >> k) & 1u) != 0u && xi_saved[k] != float((w1 >> (16u + k)) & 1u)) saved_ok = false;
        const uint guard = (w0 >> 18) & 255u;
        const bool guard_ok = guard == 0u || xenos_guard(guard - 1u) != 0.0;
        const bool predicate_ok = (w0 & 8u) == 0u || xi_p0 == float((w0 >> 4) & 1u);
        const bool runs_here = saved_ok && predicate_ok && guard_ok;
        if (kind == 4u) {
            // save_predicate: p0 where the jumps around it run, else its range's neutral value.
            const float neutral = float((w0 >> 6) & 1u);
            xi_saved[(w0 >> 9) & 15u] = (w0 & 32u) != 0u ? neutral : saved != 0u ? (saved_ok ? xi_p0 : neutral) : xi_p0;
        } else if (kind == 5u) {
            // loop_start: its iterations run where the jumps around it and its guard allow; aL from
            // the constant's start, or the enclosing loop's with repeat.
            const uint id = (w0 >> 26 & 1u) != 0u ? 32u : (w0 >> 13) & 31u;
            const float live = saved_ok && guard_ok ? 1.0 : 0.0, repeat = float((w0 >> 7) & 1u), outer = xi_aL;
            if (depth < XI_LOOPS && xenos_loop_runs(id, 0.0, live)) {
                xi_aL = xenos_loop_address(id, 0.0, outer, repeat);
                loop_id[depth] = id;
                loop_body[depth] = pc + 1u;
                loop_counter[depth] = 0.0;
                loop_outer[depth] = outer;
                loop_live[depth] = live;
                loop_repeat[depth] = repeat;
                ++depth;
            } else {
                pc = xi_word(s, 2u) + 1u;
                continue;
            }
        } else if (kind == 6u) {
            // loop_end: the next iteration, or past the count where its predicated break holds.
            if (depth == 0u) {
                ++pc;
                continue;
            }
            const uint top = depth - 1u;
            const uint brk = ((w0 >> 8) & 1u) != 0u ? (((w0 >> 4) & 1u) != 0u ? 2u : 1u) : 0u;
            const float next = xenos_loop_next(loop_counter[top], xi_p0, brk);
            loop_counter[top] = next;
            if (xenos_loop_runs(loop_id[top], next, loop_live[top])) {
                xi_aL = xenos_loop_address(loop_id[top], next, loop_outer[top], loop_repeat[top]);
                pc = loop_body[top];
                continue;
            }
            xi_aL = loop_outer[top];
            depth = top;
        } else if (kind == 0u) {
            const uint w2 = xi_word(s, 2u), w3 = xi_word(s, 3u);
            const float index = xi_r[w2 & 63u][(w2 >> 6) & 3u];
            const vec4 v = xenos_vertex_fetch(index, w3 & 127u, xi_word(s, 4u), xi_word(s, 5u), (w3 >> 8) & 63u, (w2 >> 26) & 7u);
            const uint dst = (w2 >> 8) & 63u;
            if (runs_here) xi_r[dst] = xi_fetched(xi_r[dst], v, (w2 >> 14) & 0xfffu);
        } else if (kind == 1u) {
            const uint w2 = xi_word(s, 2u), w3 = xi_word(s, 3u), w4 = xi_word(s, 4u);
            const vec4 src = xi_r[w2 & 63u];
            const uint sx = (w2 >> 6) & 3u, sy = (w2 >> 8) & 3u, sz = (w2 >> 10) & 3u;
            const uint dimension = w2 >> 30, query = (w3 >> 6) & 7u;
            const vec4 swizzled = vec4(src[sx], src[sy], src[sz], src[sz]);
            if (query == 4u || query == 5u) {
                // setGradientH, setGradientV: the source kept for later fetches.
                if (runs_here) {
                    if (query == 4u) xi_grad_h = swizzled;
                    else xi_grad_v = swizzled;
                }
            } else if (query == 6u) {
                // setTexLOD: the source's x kept for later fetches with the register LOD.
                if (runs_here) xi_tex_lod = vec4(src[sx]);
            } else {
                // A 1D fetch: (x, 0.5), the middle of the 2D texture's one row.
                const vec4 coord = dimension == 0u && query == 0u ? vec4(src[sx], 0.5, 0.0, 0.0) : swizzled;
                const vec4 offset = vec4(float(int(w4 << 24) >> 24) * 0.5, float(int(w4 << 16) >> 24) * 0.5,
                                         float(int(w4 << 8) >> 24) * 0.5, 0.0);
                const uint slot = w3 & 31u, denormalized = (w3 >> 5) & 1u;
                vec4 v;
                if ((w3 & (1u << 11)) != 0u) {
                    v = dimension == 3u   ? xenos_texture_cube_grad(slot, coord, denormalized, offset, xi_grad_h, xi_grad_v, 0u)
                        : dimension == 2u ? xenos_texture_3d_grad(slot, coord, denormalized, offset, xi_grad_h, xi_grad_v, 0u)
                                          : xenos_texture_2d_grad(slot, coord, denormalized, offset, xi_grad_h, xi_grad_v, 0u);
                } else if (query == 1u) {
                    v = xenos_texture_lod(slot, coord, denormalized, offset);
                } else if (query == 2u) {
                    v = xenos_texture_weights(slot, coord, denormalized, offset);
                } else if (query == 3u) {
                    v = xenos_gradients(slot, coord, denormalized, offset);
                } else {
                    const vec4 lod = vec4(float(int(w3 << 12) >> 24) / 16.0, float((w3 >> 9) & 1u), float((w3 >> 10) & 1u), 0.0);
                    v = dimension == 3u   ? xenos_texture_cube(slot, coord, denormalized, offset, lod, xi_tex_lod, 0u)
                        : dimension == 2u ? xenos_texture_3d(slot, coord, denormalized, offset, lod, xi_tex_lod, 0u)
                                          : xenos_texture_2d(slot, coord, denormalized, offset, lod, xi_tex_lod, 0u);
                }
                const uint dst = (w2 >> 12) & 63u;
                if (runs_here) xi_r[dst] = xi_fetched(xi_r[dst], v, (w2 >> 18) & 0xfffu);
            }
        } else if (kind == 2u) {
            const uint w2 = xi_word(s, 2u), w3 = xi_word(s, 3u);
            const uint vector_op = w2 & 31u, scalar_op = (w2 >> 5) & 63u;
            const uint vector_mask = (w2 >> 23) & 15u, scalar_mask = (w2 >> 27) & 15u;
            const uint one_mask = w3 & 15u, zero_mask = (w3 >> 4) & 15u;
            const uint a0_kind = (w3 >> 19) & 3u;
            // A kill's gate: 1 where the instruction runs (and kills discard here), else 0.
            const vec4 gate = vec4(kills && runs_here ? 1.0 : 0.0);
            // Every source read before either result is written.
            vec4 v = vec4(0.0);
            float a0_next = xi_a0;
            bool a0_set = false;
            if ((w3 & (1u << 14)) != 0u) {
                const uint n = (w3 >> 12) & 3u;
                const vec4 s1 = n >= 1u ? xi_source(xi_word(s, 4u)) : vec4(0.0);
                const vec4 s2 = n >= 2u ? xi_source(xi_word(s, 5u)) : vec4(0.0);
                const vec4 s3 = (w3 & (1u << 16)) != 0u ? gate : n >= 3u ? xi_source(xi_word(s, 6u)) : vec4(0.0);
                v = xi_vector(vector_op, s1, s2, s3);
                if ((w3 & (1u << 8)) != 0u) v = clamp(v, 0.0, 1.0);
                if ((w3 & (1u << 15)) != 0u && runs_here) xi_p0 = xi_vector_predicate(vector_op, s1, s2);
                if (a0_kind == 1u) {
                    a0_next = xenos_a0_round(s1.w);
                    a0_set = true;
                }
            }
            float scalar = xi_ps;
            if ((w3 & (1u << 21)) == 0u) {
                const uint operands = (w3 >> 10) & 3u;
                const float a = operands >= 1u ? xi_operand(xi_word(s, 7u)) : 0.0;
                const float b = (w3 & (1u << 17)) != 0u ? gate.x : operands >= 2u ? xi_operand(xi_word(s, 8u)) : 0.0;
                scalar = xi_scalar(scalar_op, a, b, xi_ps);
                if (runs_here) xi_ps = scalar;
                if ((w3 & (1u << 18)) != 0u && runs_here) xi_p0 = xi_scalar_predicate(scalar_op, a);
                if (a0_kind >= 2u) {
                    a0_next = a0_kind == 2u ? xenos_a0_round(a) : xenos_a0_floor(a);
                    a0_set = true;
                }
            }
            if (a0_set && runs_here) xi_a0 = a0_next;
            const vec4 sv = vec4((w3 & (1u << 9)) != 0u ? clamp(scalar, 0.0, 1.0) : scalar);
            if ((w2 >> 31) != 0u) {
                if ((w3 & (1u << 22)) == 0u) {
                    const uint o = (w3 >> 23) & 31u;
                    if (o < uint(XI_OUTPUTS)) {
                        vec4 e = xi_out[o];
                        if (vector_mask != 0u) e = xi_masked(e, v, vector_mask);
                        if (scalar_mask != 0u) e = xi_masked(e, sv, scalar_mask);
                        if (one_mask != 0u) e = xi_masked(e, vec4(1.0), one_mask);
                        if (zero_mask != 0u) e = xi_masked(e, vec4(0.0), zero_mask);
                        if (runs_here) xi_out[o] = e;
                    }
                }
            } else if (runs_here) {
                const uint vd = (w2 >> 11) & 63u, sd = (w2 >> 17) & 63u;
                if (vector_mask != 0u) xi_r[vd] = xi_masked(xi_r[vd], v, vector_mask);
                if (scalar_mask != 0u) xi_r[sd] = xi_masked(xi_r[sd], sv, scalar_mask);
            }
        }
        ++pc;
    }
}
