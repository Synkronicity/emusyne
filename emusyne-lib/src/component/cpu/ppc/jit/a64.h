#pragma once
// A small AArch64 encoder for the PowerPC JIT: the instructions it emits, encoded from the Arm
// Architecture Reference Manual (A64 base instructions), into a growing word buffer. Registers are
// numbers 0-31; 31 is xzr/wzr where the instruction reads a zero register, sp where it reads the
// stack pointer (only the ADD/SUB immediate forms here).
#include <cstdint>
#include <vector>

#include "helpers/int.h"

namespace PPC::jit::a64 {

enum cond : u32 { EQ = 0, NE = 1, HS = 2, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7, HI = 8, LS = 9, GE = 10, LT = 11, GT = 12, LE = 13, AL = 14 };
inline cond invert(cond c) { return static_cast<cond>(c ^ 1); }
constexpr u32 ZR = 31;

// A bitmask immediate (the logical-immediate forms' N:immr:imms) for value in a register of
// `width` bits, or false where none encodes it (all zeros and all ones never do).
inline bool bitmask_immediate(u64 value, u32 width, u32 &n, u32 &immr, u32 &imms) {
    if (width == 32) value = (value & 0xffffffffull) | (value << 32);
    if (value == 0 || value == ~0ull) return false;
    // The smallest element size the value repeats at.
    u32 size = 64;
    while (size > 2) {
        const u32 half = size / 2;
        const u64 mask = (1ull << half) - 1;
        if ((value & mask) != ((value >> half) & mask)) break;
        size = half;
    }
    const u64 emask = size == 64 ? ~0ull : (1ull << size) - 1;
    const u64 elem = value & emask;
    // The element must be a rotated run of ones: find the rotation that makes it 0..01..1.
    u32 rotation = 0;
    u64 run = elem;
    for (; rotation < size; ++rotation) {
        // A run starting at bit 0: elem rotated right by `rotation` is (1 << ones) - 1.
        run = rotation ? ((elem >> rotation) | (elem << (size - rotation))) & emask : elem;
        if (run & 1 && ((run + 1) & run) == 0) break;
    }
    if (rotation == size) return false;
    u32 ones = 0;
    while (ones < size && ((run >> ones) & 1)) ++ones;
    if (ones == size) return false;
    // immr: the right rotation that maps the run back to the element; imms: the size code and ones.
    immr = (size - rotation) % size;
    const u32 size_code = size == 64 ? 0 : (~(size * 2 - 1) & 0x3f);
    imms = size_code | (ones - 1);
    n = size == 64 ? 1 : 0;
    return true;
}

struct buffer {
    std::vector<u32> w;
    u32 pos() const { return static_cast<u32>(w.size()); }
    void put(u32 v) { w.push_back(v); }
    // rd = the address `off` bytes from this instruction (within 1 MB).
    void adr(u32 rd, i32 off) { put(0x10000000u | (static_cast<u32>(off) & 3) << 29 | ((static_cast<u32>(off) >> 2) & 0x7ffff) << 5 | rd); }
    void patch(u32 at, u32 v) { w[at] = v; }

    // ---- Moves ----
    void movz(u32 rd, u32 imm16, u32 shift, bool x = true) { put((x ? 0xD2800000u : 0x52800000u) | (shift / 16) << 21 | (imm16 & 0xffff) << 5 | rd); }
    void movk(u32 rd, u32 imm16, u32 shift, bool x = true) { put((x ? 0xF2800000u : 0x72800000u) | (shift / 16) << 21 | (imm16 & 0xffff) << 5 | rd); }
    void movn(u32 rd, u32 imm16, u32 shift, bool x = true) { put((x ? 0x92800000u : 0x12800000u) | (shift / 16) << 21 | (imm16 & 0xffff) << 5 | rd); }
    void mov(u32 rd, u32 rm, bool x = true) { orr(rd, ZR, rm, x); }
    // Any 64-bit constant: MOVZ or MOVN and MOVKs, or a logical immediate.
    void mov_imm(u32 rd, u64 v) {
        u32 n, r, s;
        if (v != 0 && v != ~0ull && bitmask_immediate(v, 64, n, r, s)) {
            put(0xB2000000u | n << 22 | r << 16 | s << 10 | ZR << 5 | rd); // orr rd, xzr, #v
            return;
        }
        int zeros = 0, ones = 0;
        for (u32 i = 0; i < 4; ++i) {
            const u32 h = (v >> (16 * i)) & 0xffff;
            zeros += h == 0;
            ones += h == 0xffff;
        }
        if (ones > zeros) {
            bool first = true;
            for (u32 i = 0; i < 4; ++i) {
                const u32 h = (v >> (16 * i)) & 0xffff;
                if (first && (h != 0xffff || i == 3)) {
                    movn(rd, ~h & 0xffff, 16 * i);
                    first = false;
                } else if (!first && h != 0xffff) movk(rd, h, 16 * i);
            }
            if (first) movn(rd, 0, 0);
            return;
        }
        bool first = true;
        for (u32 i = 0; i < 4; ++i) {
            const u32 h = (v >> (16 * i)) & 0xffff;
            if (first && (h != 0 || i == 3)) {
                movz(rd, h, 16 * i);
                first = false;
            } else if (!first && h != 0) movk(rd, h, 16 * i);
        }
    }

    // ---- Arithmetic and logic, register forms (shift: 0 LSL, 1 LSR, 2 ASR, 3 ROR) ----
    void op_reg(u32 base, u32 rd, u32 rn, u32 rm, u32 shift, u32 amount) { put(base | shift << 22 | rm << 16 | (amount & 63) << 10 | rn << 5 | rd); }
    void add(u32 rd, u32 rn, u32 rm, bool x = true, u32 lsl = 0) { op_reg(x ? 0x8B000000u : 0x0B000000u, rd, rn, rm, 0, lsl); }
    // add xd, xn, wm, uxtw #shift (0-4): xn plus rm's low word zero-extended and shifted (the
    // dispatch's slot from the aperture and the pc's low word, in one).
    void add_uxtw(u32 rd, u32 rn, u32 rm, u32 shift = 0) { put(0x8B204000u | rm << 16 | (shift & 7) << 10 | rn << 5 | rd); }
    void sub(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xCB000000u : 0x4B000000u, rd, rn, rm, 0, 0); }
    void adds(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xAB000000u : 0x2B000000u, rd, rn, rm, 0, 0); }
    void subs(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xEB000000u : 0x6B000000u, rd, rn, rm, 0, 0); }
    void cmp(u32 rn, u32 rm, bool x = true) { subs(ZR, rn, rm, x); }
    void neg(u32 rd, u32 rm, bool x = true) { sub(rd, ZR, rm, x); }
    void and_(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0x8A000000u : 0x0A000000u, rd, rn, rm, 0, 0); }
    void orr(u32 rd, u32 rn, u32 rm, bool x = true, u32 shift = 0, u32 amount = 0) { op_reg(x ? 0xAA000000u : 0x2A000000u, rd, rn, rm, shift, amount); }
    void eor(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xCA000000u : 0x4A000000u, rd, rn, rm, 0, 0); }
    void bic(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0x8A200000u : 0x0A200000u, rd, rn, rm, 0, 0); }
    void orn(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xAA200000u : 0x2A200000u, rd, rn, rm, 0, 0); }
    void eon(u32 rd, u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xCA200000u : 0x4A200000u, rd, rn, rm, 0, 0); }
    void mvn(u32 rd, u32 rm, bool x = true) { orn(rd, ZR, rm, x); }
    void tst(u32 rn, u32 rm, bool x = true) { op_reg(x ? 0xEA000000u : 0x6A000000u, ZR, rn, rm, 0, 0); }

    // ---- Immediate forms ----
    void add_imm(u32 rd, u32 rn, u32 imm12, bool x = true, bool shift12 = false) { put((x ? 0x91000000u : 0x11000000u) | (shift12 ? 1u << 22 : 0) | (imm12 & 0xfff) << 10 | rn << 5 | rd); }
    void sub_imm(u32 rd, u32 rn, u32 imm12, bool x = true, bool shift12 = false) { put((x ? 0xD1000000u : 0x51000000u) | (shift12 ? 1u << 22 : 0) | (imm12 & 0xfff) << 10 | rn << 5 | rd); }
    void subs_imm(u32 rd, u32 rn, u32 imm12, bool x = true) { put((x ? 0xF1000000u : 0x71000000u) | (imm12 & 0xfff) << 10 | rn << 5 | rd); }
    void adds_imm(u32 rd, u32 rn, u32 imm12, bool x = true) { put((x ? 0xB1000000u : 0x31000000u) | (imm12 & 0xfff) << 10 | rn << 5 | rd); }
    void cmp_imm(u32 rn, u32 imm12, bool x = true) { subs_imm(ZR, rn, imm12, x); }
    void cmn_imm(u32 rn, u32 imm12, bool x = true) { adds_imm(ZR, rn, imm12, x); }
    // Logical immediate; false where the value has no encoding (the caller materialises it).
    bool logic_imm(u32 base64, u32 base32, u32 rd, u32 rn, u64 v, bool x) {
        u32 n, r, s;
        if (!bitmask_immediate(v, x ? 64 : 32, n, r, s)) return false;
        put((x ? base64 : base32) | n << 22 | r << 16 | s << 10 | rn << 5 | rd);
        return true;
    }
    bool and_imm(u32 rd, u32 rn, u64 v, bool x = true) { return logic_imm(0x92000000u, 0x12000000u, rd, rn, v, x); }
    bool orr_imm(u32 rd, u32 rn, u64 v, bool x = true) { return logic_imm(0xB2000000u, 0x32000000u, rd, rn, v, x); }
    bool eor_imm(u32 rd, u32 rn, u64 v, bool x = true) { return logic_imm(0xD2000000u, 0x52000000u, rd, rn, v, x); }
    bool tst_imm(u32 rn, u64 v, bool x = true) { return logic_imm(0xF2000000u, 0x72000000u, ZR, rn, v, x); }

    // ---- Shifts, bitfields, bit counts, byte reversal ----
    void lslv(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9AC02000u : 0x1AC02000u) | rm << 16 | rn << 5 | rd); }
    void lsrv(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9AC02400u : 0x1AC02400u) | rm << 16 | rn << 5 | rd); }
    void asrv(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9AC02800u : 0x1AC02800u) | rm << 16 | rn << 5 | rd); }
    void rorv(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9AC02C00u : 0x1AC02C00u) | rm << 16 | rn << 5 | rd); }
    void ubfm(u32 rd, u32 rn, u32 immr, u32 imms, bool x = true) { put((x ? 0xD3400000u : 0x53000000u) | immr << 16 | imms << 10 | rn << 5 | rd); }
    void sbfm(u32 rd, u32 rn, u32 immr, u32 imms, bool x = true) { put((x ? 0x93400000u : 0x13000000u) | immr << 16 | imms << 10 | rn << 5 | rd); }
    void lsl_imm(u32 rd, u32 rn, u32 s, bool x = true) { const u32 b = x ? 64 : 32; ubfm(rd, rn, (b - s) % b, b - 1 - s, x); }
    void lsr_imm(u32 rd, u32 rn, u32 s, bool x = true) { ubfm(rd, rn, s, x ? 63 : 31, x); }
    void asr_imm(u32 rd, u32 rn, u32 s, bool x = true) { sbfm(rd, rn, s, x ? 63 : 31, x); }
    void sxtb(u32 rd, u32 rn) { sbfm(rd, rn, 0, 7); }
    void sxth(u32 rd, u32 rn) { sbfm(rd, rn, 0, 15); }
    void sxtw(u32 rd, u32 rn) { sbfm(rd, rn, 0, 31); }
    // Zero-extend the low word (a 32-bit move clears the upper half).
    void uxtw(u32 rd, u32 rn) { mov(rd, rn, false); }
    void extr(u32 rd, u32 rn, u32 rm, u32 lsb, bool x = true) { put((x ? 0x93C00000u : 0x13800000u) | rm << 16 | lsb << 10 | rn << 5 | rd); }
    void ror_imm(u32 rd, u32 rn, u32 s, bool x = true) { extr(rd, rn, rn, s, x); }
    // Insert the low `width` bits of rn at bit `lsb` of rd.
    void bfi(u32 rd, u32 rn, u32 lsb, u32 width, bool x = true) { const u32 b = x ? 64 : 32; put((x ? 0xB3400000u : 0x33000000u) | ((b - lsb) % b) << 16 | (width - 1) << 10 | rn << 5 | rd); }
    void clz(u32 rd, u32 rn, bool x = true) { put((x ? 0xDAC01000u : 0x5AC01000u) | rn << 5 | rd); }
    // Load-acquire and store-release (another core's stores seen in order, ours seen by it so).
    void ldar(u32 rt, u32 rn, bool x = true) { put((x ? 0xC8DFFC00u : 0x88DFFC00u) | rn << 5 | rt); }
    void stlr(u32 rt, u32 rn, bool x = true) { put((x ? 0xC89FFC00u : 0x889FFC00u) | rn << 5 | rt); }
    // [xn] += ws, one atomic word (LSE), nothing returned.
    void stadd_w(u32 rs, u32 rn) { put(0xB8200000u | rs << 16 | rn << 5 | 31u); }
    // [xn] &= ~ws, one atomic word (LSE, release), nothing returned.
    void stclrl_w(u32 rs, u32 rn) { put(0xB8601000u | rs << 16 | rn << 5 | 31u); }
    void rev64(u32 rd, u32 rn) { put(0xDAC00C00u | rn << 5 | rd); }
    void rev32(u32 rd, u32 rn) { put(0x5AC00800u | rn << 5 | rd); }
    void rev16(u32 rd, u32 rn) { put(0x5AC00400u | rn << 5 | rd); }

    // Add with carry (C in, and out for the S forms).
    void adc(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9A000000u : 0x1A000000u) | rm << 16 | rn << 5 | rd); }
    void adcs(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0xBA000000u : 0x3A000000u) | rm << 16 | rn << 5 | rd); }
    void dmb_ish() { put(0xD5033BBFu); }
    void sdiv(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9AC00C00u : 0x1AC00C00u) | rm << 16 | rn << 5 | rd); }
    void udiv(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9AC00800u : 0x1AC00800u) | rm << 16 | rn << 5 | rd); }
    // ccmn rn, #imm5, #nzcv, cond: the flags of rn + imm where cond holds, else nzcv.
    void ccmn_imm(u32 rn, u32 imm5, u32 nzcv, cond c, bool x = true) { put((x ? 0xBA400800u : 0x3A400800u) | (imm5 & 31) << 16 | c << 12 | rn << 5 | (nzcv & 15)); }
    void umull(u32 rd, u32 rn, u32 rm) { put(0x9BA00000u | rm << 16 | ZR << 10 | rn << 5 | rd); }

    // ---- Multiplies ----
    void mul(u32 rd, u32 rn, u32 rm, bool x = true) { put((x ? 0x9B000000u : 0x1B000000u) | rm << 16 | ZR << 10 | rn << 5 | rd); }
    void smull(u32 rd, u32 rn, u32 rm) { put(0x9B200000u | rm << 16 | ZR << 10 | rn << 5 | rd); }
    void umulh(u32 rd, u32 rn, u32 rm) { put(0x9BC07C00u | rm << 16 | rn << 5 | rd); }
    void smulh(u32 rd, u32 rn, u32 rm) { put(0x9B407C00u | rm << 16 | rn << 5 | rd); }

    // ---- Conditional selects ----
    void csinc(u32 rd, u32 rn, u32 rm, cond c, bool x = true) { put((x ? 0x9A800400u : 0x1A800400u) | rm << 16 | c << 12 | rn << 5 | rd); }
    void csel(u32 rd, u32 rn, u32 rm, cond c, bool x = true) { put((x ? 0x9A800000u : 0x1A800000u) | rm << 16 | c << 12 | rn << 5 | rd); }
    void cset(u32 rd, cond c, bool x = false) { csinc(rd, ZR, ZR, invert(c), x); }

    // ---- Loads and stores: unsigned scaled offsets (size 1, 2, 4, 8 bytes) ----
    static u32 size_bits(u32 size) { return size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3; }
    static bool fits(u32 size, i64 off) { return off >= 0 && off % size == 0 && off / size < 4096; }
    void ldr_off(u32 rt, u32 rn, u32 off, u32 size) { put(0x39400000u | size_bits(size) << 30 | (off / size) << 10 | rn << 5 | rt); }
    void str_off(u32 rt, u32 rn, u32 off, u32 size) { put(0x39000000u | size_bits(size) << 30 | (off / size) << 10 | rn << 5 | rt); }
    // Register offset, unscaled: [rn, xm].
    void ldr_reg(u32 rt, u32 rn, u32 rm, u32 size) { put(0x38606800u | size_bits(size) << 30 | rm << 16 | rn << 5 | rt); }
    void str_reg(u32 rt, u32 rn, u32 rm, u32 size) { put(0x38206800u | size_bits(size) << 30 | rm << 16 | rn << 5 | rt); }
    // ldp x, x with a signed offset (a multiple of 8, -512..504).
    void stp(u32 rt, u32 rt2, u32 rn, i32 off) { put(0xA9000000u | ((static_cast<u32>(off / 8)) & 0x7f) << 15 | rt2 << 10 | rn << 5 | rt); }
    void ldp(u32 rt, u32 rt2, u32 rn, i32 off) { put(0xA9400000u | ((static_cast<u32>(off / 8)) & 0x7f) << 15 | rt2 << 10 | rn << 5 | rt); }

    // ---- Floating point, double precision (d registers 0-31) ----
    void ldr_d(u32 dt, u32 rn, u32 off) { put(0xFD400000u | (off / 8) << 10 | rn << 5 | dt); }
    void str_d(u32 dt, u32 rn, u32 off) { put(0xFD000000u | (off / 8) << 10 | rn << 5 | dt); }
    void fmov_d_x(u32 dd, u32 xn) { put(0x9E670000u | xn << 5 | dd); }
    void fmov_x_d(u32 xd, u32 dn) { put(0x9E660000u | dn << 5 | xd); }
    void fmov_s_w(u32 sd, u32 wn) { put(0x1E270000u | wn << 5 | sd); }
    void fmov_w_s(u32 wd, u32 sn) { put(0x1E260000u | sn << 5 | wd); }
    // A three-register vector op of the 128-bit form, its element size (0 b, 1 h, 2 s, 3 d) in
    // bits 22-23: enc one of the V3 constants below.
    void v3(u32 enc, u32 size, u32 vd, u32 vn, u32 vm) { put(enc | size << 22 | vm << 16 | vn << 5 | vd); }
    static constexpr u32 V_ADD = 0x4E208400u, V_SUB = 0x6E208400u, V_UQADD = 0x6E200C00u, V_SQADD = 0x4E200C00u,
                         V_UQSUB = 0x6E202C00u, V_SQSUB = 0x4E202C00u, V_UMAX = 0x6E206400u, V_SMAX = 0x4E206400u,
                         V_UMIN = 0x6E206C00u, V_SMIN = 0x4E206C00u, V_URHADD = 0x6E201400u, V_SRHADD = 0x4E201400u,
                         V_CMEQ = 0x6E208C00u, V_CMHI = 0x6E203400u, V_CMGT = 0x4E203400u,
                         V_USHL = 0x6E204400u, V_ZIP1 = 0x4E003800u, V_ZIP2 = 0x4E007800u;
    // The smallest byte of a 16-byte vector into the low byte of vd (the rest zero).
    void uminv_16b(u32 vd, u32 vn) { put(0x6E31A800u | vn << 5 | vd); }
    void umaxv_16b(u32 vd, u32 vn) { put(0x6E30A800u | vn << 5 | vd); }
    void fmov_d_one(u32 dd) { put(0x1E601000u | 0x70u << 13 | dd); } // fmov dd, #1.0
    void fadd(u32 dd, u32 dn, u32 dm) { put(0x1E602800u | dm << 16 | dn << 5 | dd); }
    void fsub(u32 dd, u32 dn, u32 dm) { put(0x1E603800u | dm << 16 | dn << 5 | dd); }
    void fmul(u32 dd, u32 dn, u32 dm) { put(0x1E600800u | dm << 16 | dn << 5 | dd); }
    void fdiv(u32 dd, u32 dn, u32 dm) { put(0x1E601800u | dm << 16 | dn << 5 | dd); }
    void fsqrt(u32 dd, u32 dn) { put(0x1E61C000u | dn << 5 | dd); }
    void fneg(u32 dd, u32 dn) { put(0x1E614000u | dn << 5 | dd); }
    void fabs(u32 dd, u32 dn) { put(0x1E60C000u | dn << 5 | dd); }
    // dd = da + dn * dm; dd = -da + dn * dm.
    void fmadd(u32 dd, u32 dn, u32 dm, u32 da) { put(0x1F400000u | dm << 16 | da << 10 | dn << 5 | dd); }
    void fnmsub(u32 dd, u32 dn, u32 dm, u32 da) { put(0x1F608000u | dm << 16 | da << 10 | dn << 5 | dd); }
    // Double to single and back (in the current rounding mode).
    void fcvt_s_d(u32 sd, u32 dn) { put(0x1E624000u | dn << 5 | sd); }
    void fcvt_d_s(u32 dd, u32 sn) { put(0x1E22C000u | sn << 5 | dd); }
    void fcmp(u32 dn, u32 dm) { put(0x1E602000u | dm << 16 | dn << 5); }
    void fcmp_zero(u32 dn) { put(0x1E602008u | dn << 5); }
    void fcsel(u32 dd, u32 dn, u32 dm, cond c) { put(0x1E600C00u | dm << 16 | c << 12 | dn << 5 | dd); }
    void scvtf_d_x(u32 dd, u32 xn) { put(0x9E620000u | xn << 5 | dd); }
    // To integer: toward zero, or to nearest (ties to even); w or x.
    void fcvtzs(u32 rd, u32 dn, bool x) { put((x ? 0x9E780000u : 0x1E780000u) | dn << 5 | rd); }
    // Round to integral in the FPCR's mode (double).
    void frinti_d(u32 dd, u32 dn) { put(0x1E67C000u | dn << 5 | dd); }
    void fcvtns(u32 rd, u32 dn, bool x) { put((x ? 0x9E600000u : 0x1E600000u) | dn << 5 | rd); }

    // ---- NEON, the 128-bit q registers ----
    void ldr_q(u32 qt, u32 rn, u32 off) { put(0x3DC00000u | (off / 16) << 10 | rn << 5 | qt); }
    void str_q(u32 qt, u32 rn, u32 off) { put(0x3D800000u | (off / 16) << 10 | rn << 5 | qt); }
    void ldr_q_reg(u32 qt, u32 rn, u32 rm) { put(0x3CE06800u | rm << 16 | rn << 5 | qt); }
    void str_q_reg(u32 qt, u32 rn, u32 rm) { put(0x3CA06800u | rm << 16 | rn << 5 | qt); }
    void rev32_16b(u32 vd, u32 vn) { put(0x6E200800u | vn << 5 | vd); }
    void and_16b(u32 vd, u32 vn, u32 vm) { put(0x4E201C00u | vm << 16 | vn << 5 | vd); }
    void bic_16b(u32 vd, u32 vn, u32 vm) { put(0x4E601C00u | vm << 16 | vn << 5 | vd); }
    void orr_16b(u32 vd, u32 vn, u32 vm) { put(0x4EA01C00u | vm << 16 | vn << 5 | vd); }
    void eor_16b(u32 vd, u32 vn, u32 vm) { put(0x6E201C00u | vm << 16 | vn << 5 | vd); }
    void not_16b(u32 vd, u32 vn) { put(0x6E205800u | vn << 5 | vd); }
    void add_16b(u32 vd, u32 vn, u32 vm) { put(0x4E208400u | vm << 16 | vn << 5 | vd); }
    // dup vd.4s, vn.s[index]; dup vd.4s, wn; dup vd.16b, wn.
    void dup_4s_lane(u32 vd, u32 vn, u32 index) { put(0x4E000400u | (((index & 3) << 3) | 4) << 16 | vn << 5 | vd); }
    void dup_4s_w(u32 vd, u32 wn) { put(0x4E040C00u | wn << 5 | vd); }
    void dup_16b_w(u32 vd, u32 wn) { put(0x4E010C00u | wn << 5 | vd); }
    void dup_8h_w(u32 vd, u32 wn) { put(0x4E020C00u | wn << 5 | vd); }
    void dup_8h_lane(u32 vd, u32 vn, u32 index) { put(0x4E000400u | (((index & 7) << 2) | 2) << 16 | vn << 5 | vd); }
    void dup_16b_lane(u32 vd, u32 vn, u32 index) { put(0x4E000400u | (((index & 15) << 1) | 1) << 16 | vn << 5 | vd); }
    // Halfwords swapped within each word.
    void rev32_8h(u32 vd, u32 vn) { put(0x6E600800u | vn << 5 | vd); }
    // Widen with sign: the low (or, 2, high) half's elements to twice their size.
    void sxtl_4s(u32 vd, u32 vn) { put(0x0F10A400u | vn << 5 | vd); }
    void uxtl_4s(u32 vd, u32 vn) { put(0x2F10A400u | vn << 5 | vd); }
    // UQXTN/UQXTN2: unsigned saturating narrows (words to halfwords, halfwords to bytes).
    void uqxtn_4h(u32 vd, u32 vn) { put(0x2E614800u | vn << 5 | vd); }
    void uqxtn2_8h(u32 vd, u32 vn) { put(0x6E614800u | vn << 5 | vd); }
    void uqxtn_8b(u32 vd, u32 vn) { put(0x2E214800u | vn << 5 | vd); }
    void uqxtn2_16b(u32 vd, u32 vn) { put(0x6E214800u | vn << 5 | vd); }
    void sxtl2_4s(u32 vd, u32 vn) { put(0x4F10A400u | vn << 5 | vd); }
    void sxtl_8h(u32 vd, u32 vn) { put(0x0F08A400u | vn << 5 | vd); }
    void sxtl2_8h(u32 vd, u32 vn) { put(0x4F08A400u | vn << 5 | vd); }
    // Narrow (the low half of each element) into the low half of vd (xtn) or its high half (xtn2).
    void xtn_4h(u32 vd, u32 vn) { put(0x0E612800u | vn << 5 | vd); }
    void xtn2_8h(u32 vd, u32 vn) { put(0x4E612800u | vn << 5 | vd); }
    void xtn_8b(u32 vd, u32 vn) { put(0x0E212800u | vn << 5 | vd); }
    // Saturating narrows (signed halfwords to unsigned bytes), the zero-extending widens, and the
    // byte and halfword compares, shifts and negations the VMX element ops need.
    void sqxtun_8b(u32 vd, u32 vn) { put(0x2E212800u | vn << 5 | vd); }
    void sqxtun2_16b(u32 vd, u32 vn) { put(0x6E212800u | vn << 5 | vd); }
    void uxtl_8h(u32 vd, u32 vn) { put(0x2F08A400u | vn << 5 | vd); }
    void uxtl2_8h(u32 vd, u32 vn) { put(0x6F08A400u | vn << 5 | vd); }
    void cmeq_8h(u32 vd, u32 vn, u32 vm) { put(0x6E608C00u | vm << 16 | vn << 5 | vd); }
    void ushl_16b(u32 vd, u32 vn, u32 vm) { put(0x6E204400u | vm << 16 | vn << 5 | vd); }
    void ushl_8h(u32 vd, u32 vn, u32 vm) { put(0x6E604400u | vm << 16 | vn << 5 | vd); }
    void sshl_16b(u32 vd, u32 vn, u32 vm) { put(0x4E204400u | vm << 16 | vn << 5 | vd); }
    void sshl_8h(u32 vd, u32 vn, u32 vm) { put(0x4E604400u | vm << 16 | vn << 5 | vd); }
    void neg_16b(u32 vd, u32 vn) { put(0x6E20B800u | vn << 5 | vd); }
    void neg_8h(u32 vd, u32 vn) { put(0x6E60B800u | vn << 5 | vd); }
    void xtn2_16b(u32 vd, u32 vn) { put(0x4E212800u | vn << 5 | vd); }
    // ext vd.16b, vn.16b, vm.16b, #bytes: (vm:vn) shifted right by `bytes`.
    void ext_16b(u32 vd, u32 vn, u32 vm, u32 bytes) { put(0x6E000000u | vm << 16 | (bytes & 15) << 11 | vn << 5 | vd); }
    // Single-precision lanes.
    void fadd_4s(u32 vd, u32 vn, u32 vm) { put(0x4E20D400u | vm << 16 | vn << 5 | vd); }
    void fdiv_4s(u32 vd, u32 vn, u32 vm) { put(0x6E20FC00u | vm << 16 | vn << 5 | vd); }
    void fcmeq_4s(u32 vd, u32 vn, u32 vm) { put(0x4E20E400u | vm << 16 | vn << 5 | vd); }
    void fcmge_4s(u32 vd, u32 vn, u32 vm) { put(0x6E20E400u | vm << 16 | vn << 5 | vd); }
    void fcmgt_4s(u32 vd, u32 vn, u32 vm) { put(0x6EA0E400u | vm << 16 | vn << 5 | vd); }
    void facgt_4s(u32 vd, u32 vn, u32 vm) { put(0x6EA0EC00u | vm << 16 | vn << 5 | vd); } // |vn| > |vm|
    void fsqrt_4s(u32 vd, u32 vn) { put(0x6EA1F800u | vn << 5 | vd); }
    // Floats to integer (or fixed-point, fbits 1-32) words toward zero, saturating, NaN to 0.
    void fcvtz_4s(u32 vd, u32 vn, bool sign, u32 fbits) {
        if (!fbits) put((sign ? 0x4EA1B800u : 0x6EA1B800u) | vn << 5 | vd);
        else put((sign ? 0x4F00FC00u : 0x6F00FC00u) | (64 - fbits) << 16 | vn << 5 | vd);
    }
    // Integer (or fixed-point, fbits 1-32) words to floats, signed or unsigned.
    void cvtf_4s(u32 vd, u32 vn, bool sign, u32 fbits) {
        if (!fbits) put((sign ? 0x4E21D800u : 0x6E21D800u) | vn << 5 | vd);
        else put((sign ? 0x4F00E400u : 0x6F00E400u) | (64 - fbits) << 16 | vn << 5 | vd);
    }
    // Every lane 1.0f.
    void fmov_4s_one(u32 vd) { put(0x4F03F600u | vd); }
    void fsub_4s(u32 vd, u32 vn, u32 vm) { put(0x4EA0D400u | vm << 16 | vn << 5 | vd); }
    void fmul_4s(u32 vd, u32 vn, u32 vm) { put(0x6E20DC00u | vm << 16 | vn << 5 | vd); }
    void faddp_4s(u32 vd, u32 vn, u32 vm) { put(0x6E20D400u | vm << 16 | vn << 5 | vd); }
    void fneg_4s(u32 vd, u32 vn) { put(0x6EA0F800u | vn << 5 | vd); }
    void cmeq0_4s(u32 vd, u32 vn) { put(0x4EA09800u | vn << 5 | vd); }
    // bsl vd.16b: vd = (vd & vn) | (~vd & vm).
    void bsl_16b(u32 vd, u32 vn, u32 vm) { put(0x6E601C00u | vm << 16 | vn << 5 | vd); }
    // Word lanes (.4s).
    void add_4s(u32 vd, u32 vn, u32 vm) { put(0x4EA08400u | vm << 16 | vn << 5 | vd); }
    void sub_4s(u32 vd, u32 vn, u32 vm) { put(0x6EA08400u | vm << 16 | vn << 5 | vd); }
    // vd += vn * vm, fused (one rounding).
    void fmla_4s(u32 vd, u32 vn, u32 vm) { put(0x4E20CC00u | vm << 16 | vn << 5 | vd); }
    void fcvtzs_4s(u32 vd, u32 vn) { put(0x4EA1B800u | vn << 5 | vd); }
    void scvtf_4s(u32 vd, u32 vn) { put(0x4E21D800u | vn << 5 | vd); }
    void umax_4s(u32 vd, u32 vn, u32 vm) { put(0x6EA06400u | vm << 16 | vn << 5 | vd); }
    void umin_4s(u32 vd, u32 vn, u32 vm) { put(0x6EA06C00u | vm << 16 | vn << 5 | vd); }
    void smax_4s(u32 vd, u32 vn, u32 vm) { put(0x4EA06400u | vm << 16 | vn << 5 | vd); }
    void smin_4s(u32 vd, u32 vn, u32 vm) { put(0x4EA06C00u | vm << 16 | vn << 5 | vd); }
    // Shifts by each lane's low byte, signed: left where positive, right where negative.
    void ushl_4s(u32 vd, u32 vn, u32 vm) { put(0x6EA04400u | vm << 16 | vn << 5 | vd); }
    void sshl_4s(u32 vd, u32 vn, u32 vm) { put(0x4EA04400u | vm << 16 | vn << 5 | vd); }
    void neg_4s(u32 vd, u32 vn) { put(0x6EA0B800u | vn << 5 | vd); }
    void zip1_4s(u32 vd, u32 vn, u32 vm) { put(0x4E803800u | vm << 16 | vn << 5 | vd); }
    void zip2_4s(u32 vd, u32 vn, u32 vm) { put(0x4E807800u | vm << 16 | vn << 5 | vd); }
    // tbl vd.16b, {vn.16b, vn+1.16b}, vm.16b: an index of 32 or more gives 0.
    void tbl2_16b(u32 vd, u32 vn, u32 vm) { put(0x4E002000u | vm << 16 | vn << 5 | vd); }
    // umov wd, vn.s[3].
    void umov_s3(u32 wd, u32 vn) { put(0x0E1C3C00u | vn << 5 | wd); }
    // ldr wt, [xn, xm, lsl #2].
    void ldr_w_scaled(u32 rt, u32 rn, u32 rm) { put(0xB8607800u | rm << 16 | rn << 5 | rt); }
    // tbl vd.16b, {vn.16b}, vm.16b: an index of 16 or more gives 0.
    void tbl_16b(u32 vd, u32 vn, u32 vm) { put(0x4E000000u | vm << 16 | vn << 5 | vd); }
    // casal: compare [xn] with ws (which gets the old value); where equal, store wt (or x).
    void casal(u32 rs, u32 rt, u32 rn, bool x) { put((x ? 0xC8E0FC00u : 0x88E0FC00u) | rs << 16 | rn << 5 | rt); }
    // ins vd.s[3], wn.
    void ins_4s(u32 vd, u32 to, u32 vn, u32 from) { put(0x6E000400u | ((to & 3) << 3 | 4) << 16 | (from & 3) << 13 | vn << 5 | vd); } // vd.s[to] = vn.s[from]
    void ins_s3(u32 vd, u32 wn) { put(0x4E1C1C00u | wn << 5 | vd); }
    // ins vd.d[1], xn.
    void ins_d1(u32 vd, u32 xn) { put(0x4E181C00u | xn << 5 | vd); }
    // ins vd.s[di], vn.s[si].
    void ins_s_lane(u32 vd, u32 di, u32 vn, u32 si) { put(0x6E000400u | ((di & 3) << 3 | 4) << 16 | (si & 3) << 13 | vn << 5 | vd); }
    // Word lanes shifted by an immediate: left (0-31), right logical or arithmetic (1-32).
    void shl_4s(u32 vd, u32 vn, u32 sh) { put(0x4F005400u | (32 + sh) << 16 | vn << 5 | vd); }
    void ushr_4s(u32 vd, u32 vn, u32 sh) { put(0x6F000400u | (64 - sh) << 16 | vn << 5 | vd); }
    void sshr_4s(u32 vd, u32 vn, u32 sh) { put(0x4F000400u | (64 - sh) << 16 | vn << 5 | vd); }
    // movi vd.4s, #imm8, lsl #shift (0, 8, 16, 24).
    void movi_4s(u32 vd, u32 imm8, u32 shift) {
        put(0x4F000400u | (imm8 >> 5 & 7) << 16 | (shift / 8 * 2) << 12 | (imm8 & 31) << 5 | vd);
    }
    void movi_16b(u32 vd, u32 imm8) { put(0x4F00E400u | (imm8 >> 5 & 7) << 16 | (imm8 & 31) << 5 | vd); }
    // ldr qt, from a constant after the code (literals()).
    struct literal { u32 at; u64 lo, hi; };
    std::vector<literal> literal_q;
    void ldr_q_literal(u32 qt, u64 lo, u64 hi) { literal_q.push_back({pos(), lo, hi}), put(0x9C000000u | qt); }
    void literals() {
        std::vector<std::pair<std::pair<u64, u64>, u32>> placed;
        for (const literal &l : literal_q) {
            u32 at = ~0u;
            for (const auto &[value, where] : placed)
                if (value == std::pair{l.lo, l.hi}) at = where;
            if (at == ~0u) {
                at = pos();
                placed.push_back({{l.lo, l.hi}, at});
                for (u64 v : {l.lo, l.hi}) put(static_cast<u32>(v)), put(static_cast<u32>(v >> 32));
            }
            patch(l.at, w[l.at] | ((at - l.at) & 0x7ffff) << 5);
        }
        literal_q.clear();
    }
    // fmov vd.4s, #imm8 (the FP immediate's encoding: 0x70 1.0, 0x08 3.0).
    void fmov_4s_imm(u32 vd, u32 imm8) { put(0x4F00F400u | (imm8 >> 5 & 7) << 16 | (imm8 & 31) << 5 | vd); }
    // Widen without sign: the high half's halfwords to words.
    void uxtl2_4s(u32 vd, u32 vn) { put(0x6F10A400u | vn << 5 | vd); }
    // Bytes swapped within each halfword.
    void rev16_16b(u32 vd, u32 vn) { put(0x4E201800u | vn << 5 | vd); }
    // Singles to halves (the FPCR's rounding), into the low half.
    void fcvtn_4h(u32 vd, u32 vn) { put(0x0E216800u | vn << 5 | vd); }
    // Round to integral: to nearest (ties even), toward -inf, +inf, zero.
    void frintn_4s(u32 vd, u32 vn) { put(0x4E218800u | vn << 5 | vd); }
    void frintm_4s(u32 vd, u32 vn) { put(0x4E219800u | vn << 5 | vd); }
    void frintp_4s(u32 vd, u32 vn) { put(0x4EA18800u | vn << 5 | vd); }
    void frintz_4s(u32 vd, u32 vn) { put(0x4EA19800u | vn << 5 | vd); }
    // mrs xt, fpcr; msr fpcr, xt.
    void mrs_fpcr(u32 xt) { put(0xD53B4400u | xt); }
    void msr_nzcv(u32 xt) { put(0xD51B4200u | xt); }
    void mrs_nzcv(u32 xt) { put(0xD53B4200u | xt); }
    void msr_fpcr(u32 xt) { put(0xD51B4400u | xt); }
    // umov xd, vn.d[1].
    void umov_d1(u32 xd, u32 vn) { put(0x4E183C00u | vn << 5 | xd); }
    // Narrow words to halfwords with signed saturation, into the low half (or, 2, the high half).
    void sqxtn_4h(u32 vd, u32 vn) { put(0x0E614800u | vn << 5 | vd); }
    void sqxtn2_8h(u32 vd, u32 vn) { put(0x4E614800u | vn << 5 | vd); }
    // Single-precision max and min (a NaN operand gives a NaN).
    void fmax_4s(u32 vd, u32 vn, u32 vm) { put(0x4E20F400u | vm << 16 | vn << 5 | vd); }
    void fmin_4s(u32 vd, u32 vn, u32 vm) { put(0x4EA0F400u | vm << 16 | vn << 5 | vd); }

    // ---- Branches; offsets in instructions, patched when the target is known ----
    u32 b(i32 off = 0) { put(0x14000000u | (static_cast<u32>(off) & 0x3ffffff)); return pos() - 1; }
    u32 b_cond(cond c, i32 off = 0) { put(0x54000000u | (static_cast<u32>(off) & 0x7ffff) << 5 | c); return pos() - 1; }
    u32 cbz(u32 rt, i32 off = 0, bool x = false) { put((x ? 0xB4000000u : 0x34000000u) | (static_cast<u32>(off) & 0x7ffff) << 5 | rt); return pos() - 1; }
    u32 cbnz(u32 rt, i32 off = 0, bool x = false) { put((x ? 0xB5000000u : 0x35000000u) | (static_cast<u32>(off) & 0x7ffff) << 5 | rt); return pos() - 1; }
    // Test bit `bit` of rt and branch where it is zero (tbz) or set (tbnz): +-32 KB.
    u32 tbz(u32 rt, u32 bit, i32 off = 0) { put(0x36000000u | (bit >> 5) << 31 | (bit & 31) << 19 | (static_cast<u32>(off) & 0x3fff) << 5 | rt); return pos() - 1; }
    u32 tbnz(u32 rt, u32 bit, i32 off = 0) { put(0x37000000u | (bit >> 5) << 31 | (bit & 31) << 19 | (static_cast<u32>(off) & 0x3fff) << 5 | rt); return pos() - 1; }
    // Point the branch at `at` to `target` (both instruction indices).
    void bind(u32 at, u32 target) {
        const i32 off = static_cast<i32>(target) - static_cast<i32>(at);
        u32 v = w[at];
        if ((v & 0xFC000000u) == 0x14000000u) v = (v & 0xFC000000u) | (static_cast<u32>(off) & 0x3ffffff);
        else if ((v & 0x7E000000u) == 0x36000000u) {
            if (off < -(1 << 13) || off >= (1 << 13)) __builtin_trap(); // past tbz's reach
            v = (v & 0xFFF8001Fu) | (static_cast<u32>(off) & 0x3fff) << 5;
        } else v = (v & 0xFF00001Fu) | (static_cast<u32>(off) & 0x7ffff) << 5;
        w[at] = v;
    }
    void br(u32 rn) { put(0xD61F0000u | rn << 5); }
    void blr(u32 rn) { put(0xD63F0000u | rn << 5); }
    void ret() { put(0xD65F03C0u); }
};

} // namespace PPC::jit::a64
