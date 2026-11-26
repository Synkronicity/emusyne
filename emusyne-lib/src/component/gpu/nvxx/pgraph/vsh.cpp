#include "vsh.h"
#include <algorithm>
#include <cmath>

namespace NVxx::VSH {
namespace {
using vec = std::array<f32, 4>;
// The Kelvin's multiplier: 0.0 times anything, infinities and NaNs included, is +0.0;
// NV_vertex_program 2.14.1.11: programs select by multiplying by 1.0 or 0.0, and a skinning
// program's unweighted bone may hold garbage. The NV2A does not let multiplication of finite
// numbers produce infinity, and normalizes infinities to the largest representable magnitude.
f32 fix_inf_mult(f32 a, f32 b) {
    if (a == 0.0f || b == 0.0f) return 0.0f;
    const f32 product = a * b;
    if (!std::isinf(product) || std::isinf(a) || std::isinf(b)) return product;
    u32 bits;
    std::memcpy(&bits, &product, 4);
    bits = (bits & 0xFF000000u) + 0x7FFFFF;
    f32 r;
    std::memcpy(&r, &bits, 4);
    return r;
}

f32 fix_inf(f32 in) {
    if (!std::isinf(in)) return in;
    u32 bits;
    std::memcpy(&bits, &in, 4);
    bits = (bits & 0xFF000000u) + 0x7FFFFF;
    f32 r;
    std::memcpy(&r, &bits, 4);
    return r;
}

vec swizzle(const vec &source, u32 selectors) { return {source[(selectors >> 6) & 3], source[(selectors >> 4) & 3], source[(selectors >> 2) & 3], source[selectors & 3]}; }
f32 dot3(const vec &a, const vec &b) { return fix_inf_mult(a[0], b[0]) + fix_inf_mult(a[1], b[1]) + fix_inf_mult(a[2], b[2]); }
f32 dot4(const vec &a, const vec &b) { return fix_inf_mult(a[0], b[0]) + fix_inf_mult(a[1], b[1]) + fix_inf_mult(a[2], b[2]) + fix_inf_mult(a[3], b[3]); }
}

u32 core::run(const program_words &program, u32 start) {
    for (u32 at = start * 4; at + 3 < program.size();) {
        const u32 d1 = program[at + 1], d2 = program[at + 2], d3 = program[at + 3];
        const u32 ilu = (d1 >> 25) & 7, mac = (d1 >> 21) & 0xf, creg = (d1 >> 13) & 0xff, vreg = (d1 >> 9) & 0xf;
        const u32 a_neg = (d1 >> 8) & 1, a_swz = d1 & 0xff;
        const u32 a_r = (d2 >> 28) & 0xf, a_mux = (d2 >> 26) & 3;
        const u32 b_neg = (d2 >> 25) & 1, b_swz = (d2 >> 17) & 0xff, b_r = (d2 >> 13) & 0xf, b_mux = (d2 >> 11) & 3;
        const u32 c_neg = (d2 >> 10) & 1, c_swz = (d2 >> 2) & 0xff, c_r = ((d2 & 3) << 2) | ((d3 >> 30) & 3), c_mux = (d3 >> 28) & 3;
        const u32 out_mac = (d3 >> 24) & 0xf, out_r = (d3 >> 20) & 0xf, out_ilu = (d3 >> 16) & 0xf, out_o = (d3 >> 12) & 0xf;
        const u32 out_orb = (d3 >> 11) & 1, out_addr = (d3 >> 3) & 0xff, out_mux = (d3 >> 2) & 1, a0x = (d3 >> 1) & 1, final = d3 & 1;
        last_instruction = at;
        if (mac == 0 && ilu == 0) {
            if (final) break;
            at += 4;
            continue;
        }
        const i32 a0i = static_cast<i32>(a0[0]);
        const auto fetch = [&](u32 mux, u32 reg, u32 swz_bits, u32 neg) -> vec {
            vec s{};
            switch (mux) {
                case 1: s = (reg & 0xf) == 12 ? o[0] : r[reg & 0xf]; break; // TEMPORARY (12==o0)
                case 2: s = v[vreg & 0xf]; break; // INPUT
                case 3: s = c[std::min<u32>(static_cast<u32>(a0x ? static_cast<i32>(creg) + a0i : creg), 191)]; break; // CONTEXT
                default: break; // NONE
            }
            s = swizzle(s, swz_bits);
            if (neg) for (auto &x : s) x = -x;
            return s;
        };
        vec mac_result{}, ilu_result{};
        if (mac != 0) {
            const vec a = fetch(a_mux, a_r, a_swz, a_neg);
            const vec b = fetch(b_mux, b_r, b_swz, b_neg);
            const vec cc = fetch(c_mux, c_r, c_swz, c_neg);
            switch (mac) {
                case 1: mac_result = a; break; // MOV
                case 2: for (u32 i = 0; i < 4; ++i) mac_result[i] = fix_inf_mult(a[i], b[i]); break; // MUL
                case 3: for (u32 i = 0; i < 4; ++i) mac_result[i] = a[i] + cc[i]; break; // ADD
                case 4: for (u32 i = 0; i < 4; ++i) mac_result[i] = fix_inf_mult(a[i], b[i]) + cc[i]; break; // MAD
                case 5: { const f32 d = fix_inf(dot3(a, b)); mac_result = {d, d, d, d}; } break; // DP3
                case 6: { const f32 d = fix_inf(dot3(a, b) + b[3]); mac_result = {d, d, d, d}; } break; // DPH
                case 7: { const f32 d = fix_inf(dot4(a, b)); mac_result = {d, d, d, d}; } break; // DP4
                case 8: mac_result = {1.0f, a[1] == 0.0f || b[1] == 0.0f ? 0.0f : a[1] * b[1], a[2], b[3]}; break; // DST
                case 9: for (u32 i = 0; i < 4; ++i) mac_result[i] = std::min(a[i], b[i]); break;
                case 10: for (u32 i = 0; i < 4; ++i) mac_result[i] = std::max(a[i], b[i]); break;
                case 11: for (u32 i = 0; i < 4; ++i) mac_result[i] = a[i] < b[i] ? 1.0f : 0.0f; break;
                case 12: for (u32 i = 0; i < 4; ++i) mac_result[i] = a[i] >= b[i] ? 1.0f : 0.0f; break;
                case 13: { const f32 v = std::floor(a[0]); a0[0] = v; mac_result = {v, v, v, v}; } break; // ARL: the floor
                default: break;
            }
        }
        if (ilu != 0) {
            const vec cc = fetch(c_mux, c_r, c_swz, c_neg);
            switch (ilu) {
                case 1: ilu_result = cc; break; // MOV
                case 2: { // RCP
                    const f32 in = cc[0];
                    f32 r;
                    if (in == 1.0f) r = 1.0f;
                    else if (in == 0.0f) r = std::signbit(in) ? -INFINITY : INFINITY;
                    else r = 1.0f / in;
                    ilu_result = {r, r, r, r};
                } break;
                case 3: { // RCC
                    f32 in = cc[0], r;
                    if (in == 1.0f) r = 1.0f;
                    else {
                        r = 1.0f / in;
                        if (r > 0.0f) {
                            if (r < 5.42101e-20f) r = 5.42101e-20f;
                            else if (r > 1.884467e19f) r = 1.884467e19f;
                        } else {
                            if (r < -1.884467e19f) r = -1.884467e19f;
                            else if (r > -5.42101e-20f) r = -5.42101e-20f;
                        }
                    }
                    ilu_result = {r, r, r, r};
                } break;
                case 4: { // RSQ
                    const f32 in = std::fabs(cc[0]);
                    f32 r;
                    if (in == 1.0f) r = 1.0f;
                    else if (in == 0.0f) r = INFINITY;
                    else r = 1.0f / std::sqrt(in);
                    ilu_result = {r, r, r, r};
                } break;
                case 5: { // EXP
                    const f32 t = std::floor(cc[0]);
                    ilu_result = {std::exp2(t), cc[0] - t, std::exp2(cc[0]), 1.0f};
                } break;
                case 6: { // LOG
                    const f32 t = std::fabs(cc[0]);
                    if (t == 0.0f) ilu_result = {-INFINITY, 1.0f, -INFINITY, 1.0f};
                    else if (std::isinf(t)) ilu_result = {INFINITY, 1.0f, INFINITY, 1.0f};
                    else {
                        u32 ti;
                        std::memcpy(&ti, &t, 4);
                        const u32 mant = (ti & 0x7fffffu) | 0x3f800000u;
                        f32 m;
                        std::memcpy(&m, &mant, 4);
                        ilu_result = {static_cast<f32>(static_cast<i32>((ti >> 23) & 0xff) - 127), m, std::log2(t), 1.0f};
                    }
                } break;
                case 7: { // LIT
                    const f32 power_limit = 127.9961f;
                    ilu_result = {1.0f, 0.0f, 0.0f, 1.0f};
                    const f32 power = cc[3] < -power_limit ? -power_limit : (cc[3] > power_limit ? power_limit : cc[3]);
                    if (cc[0] > 0.0f) {
                        ilu_result[1] = cc[0];
                        if (cc[1] > 0.0f) ilu_result[2] = std::pow(cc[1], power);
                    }
                } break;
                default: break;
            }
        }
        const vec &result = out_mux ? ilu_result : mac_result;
        // NV2A write masks name components in reverse bit order
        // (W=1, Z=2, Y=4, X=8), so mask bit (3-c) selects component c.
        const auto writes = [&](u32 mask, u32 k) { return mask & (1u << (3 - k)); };
        if (out_orb == 1) {
            for (u32 k = 0; k < 4; ++k) if (writes(out_o, k)) o[out_addr & 0xf][k] = result[k];
        } else if (out_addr < c.size()) {
            for (u32 k = 0; k < 4; ++k) if (writes(out_o, k)) c[out_addr][k] = result[k];
        }
        if (mac != 0) for (u32 k = 0; k < 4; ++k) if (writes(out_mac, k)) r[out_r & 0xf][k] = mac_result[k];
        if (ilu != 0) for (u32 k = 0; k < 4; ++k) if (writes(out_ilu, k)) r[((mac != 0) ? 1 : out_r) & 0xf][k] = ilu_result[k];
        if (final) break;
        at += 4;
    }
    return last_instruction;
}
}