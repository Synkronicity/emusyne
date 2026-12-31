#include <memory>
#include <map>
#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "ppc.h"
#include "ppc_fpu.h"
#include "ppc_vmx.h"

// The instruction semantics and the opcode table that drives decode and disassembly.
//
// Fields are numbered as Book I numbers them, bit 0 the most significant. Where Book I leaves a
// result's bits undefined, the choice follows Xenia, so its tests agree: mulhw's upper word as its
// emitter sets it; divw's 0 on overflow or by zero as its tests expect (its emitter leaves that open).
namespace PPC {
namespace {

inline u32 rd(u32 op) { return (op >> 21) & 31; }
inline u32 ra(u32 op) { return (op >> 16) & 31; }
inline u32 rb(u32 op) { return (op >> 11) & 31; }
inline bool rc(u32 op) { return op & 1; }
inline bool oe(u32 op) { return (op >> 10) & 1; }
inline u64 simm(u32 op) { return static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xffff))); }
inline u64 uimm(u32 op) { return op & 0xffff; }
// DS-form displacement: the low two bits name the instruction.
inline u64 ds(u32 op) { return static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc))); }

inline u64 &gpr(core &c, u32 r) { return c.regs.gpr[r]; }
// (rA|0): register 0 reads as zero in an address.
inline u64 base(core &c, u32 r) { return r ? c.regs.gpr[r] : 0; }
// 32-bit mode drops an effective address's upper word for the access. An update form still writes
// the whole 64-bit address to rA (Book I 1.12.3: the upper word is "included whenever an effective
// address is placed into a GPR by Load with Update and Store with Update"); the kernel's
// interrupt entry relies on it, keeping the hypervisor's copy of r1 in r1's upper word across
// stwu r1,-1792(r1).
inline u64 ea_mode(const core &c, u64 ea) { return c.mode64() ? ea : (ea & 0xffffffffull); }

inline u64 sext32(u64 v) { return static_cast<u64>(static_cast<i64>(static_cast<i32>(v))); }
inline u64 zext32(u64 v) { return v & 0xffffffffull; }

// CR fields are four bits, field 0 the most significant.
void set_cr_field(core &c, u32 field, u32 value) {
    c.regs.crf[field] = static_cast<u8>(value & 0xf);
}
u32 so_bit(const core &c) { return (c.regs.xer & XER_SO) ? 1 : 0; }
u32 compare_signed(const core &c, i64 a, i64 b) { return (a < b ? 8 : a > b ? 4 : 2) | so_bit(c); }
u32 compare_unsigned(const core &c, u64 a, u64 b) { return (a < b ? 8 : a > b ? 4 : 2) | so_bit(c); }
// A record form (Rc=1) compares the result with zero in the current mode's width.
void record(core &c, u64 result) {
    const i64 v = c.mode64() ? static_cast<i64>(result) : static_cast<i64>(static_cast<i32>(result));
    set_cr_field(c, 0, compare_signed(c, v, 0));
}
void set_ca(core &c, bool ca) { c.regs.xer = ca ? (c.regs.xer | XER_CA) : (c.regs.xer & ~XER_CA); }
bool get_ca(const core &c) { return (c.regs.xer & XER_CA) != 0; }
void set_ov(core &c, bool ov) { c.regs.xer = ov ? (c.regs.xer | XER_OV | XER_SO) : (c.regs.xer & ~XER_OV); }

// a + b + carry_in, with the carry and signed overflow of the current mode's width.
struct sum_t { u64 value; bool carry, overflow; };
sum_t add3(const core &c, u64 a, u64 b, u64 carry_in) {
    const u64 r = a + b + carry_in;
    if (c.mode64()) {
        const unsigned __int128 wide = static_cast<unsigned __int128>(a) + b + carry_in;
        return {r, (wide >> 64) != 0, (((a ^ r) & (b ^ r)) >> 63) != 0};
    }
    const u64 low = zext32(a) + zext32(b) + carry_in;
    return {r, (low >> 32) != 0, ((((a ^ r) & (b ^ r)) >> 31) & 1) != 0};
}

// Bits mb..me set, bit 0 the most significant; a mask with mb > me wraps round.
u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb;
    const u64 to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}
u64 rotl64(u64 x, u32 n) { return std::rotl(x, static_cast<int>(n & 63)); }
// The 32-bit rotates rotate the low word doubled, so a wrapping mask sees the copy.
u64 rotl32(u64 x, u32 n) {
    const u64 low = zext32(x);
    return rotl64(low | (low << 32), n & 31);
}

// ---- Integer arithmetic ----

void op_addi(core &c, u32 op) { gpr(c, rd(op)) = base(c, ra(op)) + simm(op); }
void op_addis(core &c, u32 op) { gpr(c, rd(op)) = base(c, ra(op)) + (simm(op) << 16); }
void op_addic(core &c, u32 op) {
    const sum_t s = add3(c, gpr(c, ra(op)), simm(op), 0);
    gpr(c, rd(op)) = s.value;
    set_ca(c, s.carry);
}
void op_addic_rc(core &c, u32 op) {
    op_addic(c, op);
    record(c, gpr(c, rd(op)));
}
void op_subfic(core &c, u32 op) {
    const sum_t s = add3(c, ~gpr(c, ra(op)), simm(op), 1);
    gpr(c, rd(op)) = s.value;
    set_ca(c, s.carry);
}
void op_mulli(core &c, u32 op) {
    gpr(c, rd(op)) = static_cast<u64>(static_cast<i64>(gpr(c, ra(op))) * static_cast<i64>(simm(op)));
}

// XO-form adds and subtracts: with OE they set OV/SO; with Rc, CR0.
void finish_xo(core &c, u32 op, const sum_t &s) {
    gpr(c, rd(op)) = s.value;
    if (oe(op)) set_ov(c, s.overflow);
    if (rc(op)) record(c, s.value);
}
void op_add(core &c, u32 op) { finish_xo(c, op, add3(c, gpr(c, ra(op)), gpr(c, rb(op)), 0)); }
void op_addc(core &c, u32 op) {
    const sum_t s = add3(c, gpr(c, ra(op)), gpr(c, rb(op)), 0);
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_adde(core &c, u32 op) {
    const sum_t s = add3(c, gpr(c, ra(op)), gpr(c, rb(op)), get_ca(c));
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_addze(core &c, u32 op) {
    const sum_t s = add3(c, gpr(c, ra(op)), 0, get_ca(c));
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_addme(core &c, u32 op) {
    const sum_t s = add3(c, gpr(c, ra(op)), ~0ull, get_ca(c));
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_subf(core &c, u32 op) { finish_xo(c, op, add3(c, ~gpr(c, ra(op)), gpr(c, rb(op)), 1)); }
void op_subfc(core &c, u32 op) {
    const sum_t s = add3(c, ~gpr(c, ra(op)), gpr(c, rb(op)), 1);
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_subfe(core &c, u32 op) {
    const sum_t s = add3(c, ~gpr(c, ra(op)), gpr(c, rb(op)), get_ca(c));
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_subfze(core &c, u32 op) {
    const sum_t s = add3(c, ~gpr(c, ra(op)), 0, get_ca(c));
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_subfme(core &c, u32 op) {
    const sum_t s = add3(c, ~gpr(c, ra(op)), ~0ull, get_ca(c));
    set_ca(c, s.carry);
    finish_xo(c, op, s);
}
void op_neg(core &c, u32 op) { finish_xo(c, op, add3(c, ~gpr(c, ra(op)), 0, 1)); }

void op_mullw(core &c, u32 op) {
    const i64 p = static_cast<i64>(static_cast<i32>(gpr(c, ra(op)))) * static_cast<i32>(gpr(c, rb(op)));
    gpr(c, rd(op)) = static_cast<u64>(p);
    if (oe(op)) set_ov(c, p != static_cast<i32>(p));
    if (rc(op)) record(c, static_cast<u64>(p));
}
void op_mulhw(core &c, u32 op) {
    const i64 p = static_cast<i64>(static_cast<i32>(gpr(c, ra(op)))) * static_cast<i32>(gpr(c, rb(op)));
    gpr(c, rd(op)) = sext32(static_cast<u64>(p) >> 32);
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_mulhwu(core &c, u32 op) {
    const u64 p = zext32(gpr(c, ra(op))) * zext32(gpr(c, rb(op)));
    gpr(c, rd(op)) = p >> 32;
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_mulld(core &c, u32 op) {
    const __int128 p = static_cast<__int128>(static_cast<i64>(gpr(c, ra(op)))) * static_cast<i64>(gpr(c, rb(op)));
    gpr(c, rd(op)) = static_cast<u64>(p);
    if (oe(op)) set_ov(c, p != static_cast<i64>(p));
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_mulhd(core &c, u32 op) {
    const __int128 p = static_cast<__int128>(static_cast<i64>(gpr(c, ra(op)))) * static_cast<i64>(gpr(c, rb(op)));
    gpr(c, rd(op)) = static_cast<u64>(p >> 64);
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_mulhdu(core &c, u32 op) {
    const unsigned __int128 p = static_cast<unsigned __int128>(gpr(c, ra(op))) * gpr(c, rb(op));
    gpr(c, rd(op)) = static_cast<u64>(p >> 64);
    if (rc(op)) record(c, gpr(c, rd(op)));
}
// A division Book I leaves undefined (by zero, or the most negative by -1) gives 0 and sets OV.
void op_divw(core &c, u32 op) {
    const i32 a = static_cast<i32>(gpr(c, ra(op))), b = static_cast<i32>(gpr(c, rb(op)));
    const bool bad = b == 0 || (a == INT32_MIN && b == -1);
    gpr(c, rd(op)) = bad ? 0 : zext32(static_cast<u32>(a / b));
    if (oe(op)) set_ov(c, bad);
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_divwu(core &c, u32 op) {
    const u32 a = static_cast<u32>(gpr(c, ra(op))), b = static_cast<u32>(gpr(c, rb(op)));
    gpr(c, rd(op)) = b ? a / b : 0;
    if (oe(op)) set_ov(c, b == 0);
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_divd(core &c, u32 op) {
    const i64 a = static_cast<i64>(gpr(c, ra(op))), b = static_cast<i64>(gpr(c, rb(op)));
    const bool bad = b == 0 || (a == INT64_MIN && b == -1);
    gpr(c, rd(op)) = bad ? 0 : static_cast<u64>(a / b);
    if (oe(op)) set_ov(c, bad);
    if (rc(op)) record(c, gpr(c, rd(op)));
}
void op_divdu(core &c, u32 op) {
    const u64 a = gpr(c, ra(op)), b = gpr(c, rb(op));
    gpr(c, rd(op)) = b ? a / b : 0;
    if (oe(op)) set_ov(c, b == 0);
    if (rc(op)) record(c, gpr(c, rd(op)));
}

// ---- Logical (results land in rA; the source register sits where rD does) ----

void op_andi_rc(core &c, u32 op) { gpr(c, ra(op)) = gpr(c, rd(op)) & uimm(op); record(c, gpr(c, ra(op))); }
void op_andis_rc(core &c, u32 op) { gpr(c, ra(op)) = gpr(c, rd(op)) & (uimm(op) << 16); record(c, gpr(c, ra(op))); }
void op_ori(core &c, u32 op) { gpr(c, ra(op)) = gpr(c, rd(op)) | uimm(op); }
void op_oris(core &c, u32 op) { gpr(c, ra(op)) = gpr(c, rd(op)) | (uimm(op) << 16); }
void op_xori(core &c, u32 op) { gpr(c, ra(op)) = gpr(c, rd(op)) ^ uimm(op); }
void op_xoris(core &c, u32 op) { gpr(c, ra(op)) = gpr(c, rd(op)) ^ (uimm(op) << 16); }

void logical_result(core &c, u32 op, u64 v) {
    gpr(c, ra(op)) = v;
    if (rc(op)) record(c, v);
}
void op_and(core &c, u32 op) { logical_result(c, op, gpr(c, rd(op)) & gpr(c, rb(op))); }
void op_andc(core &c, u32 op) { logical_result(c, op, gpr(c, rd(op)) & ~gpr(c, rb(op))); }
void op_or(core &c, u32 op) { logical_result(c, op, gpr(c, rd(op)) | gpr(c, rb(op))); }
void op_orc(core &c, u32 op) { logical_result(c, op, gpr(c, rd(op)) | ~gpr(c, rb(op))); }
void op_xor(core &c, u32 op) { logical_result(c, op, gpr(c, rd(op)) ^ gpr(c, rb(op))); }
void op_nand(core &c, u32 op) { logical_result(c, op, ~(gpr(c, rd(op)) & gpr(c, rb(op)))); }
void op_nor(core &c, u32 op) { logical_result(c, op, ~(gpr(c, rd(op)) | gpr(c, rb(op)))); }
void op_eqv(core &c, u32 op) { logical_result(c, op, ~(gpr(c, rd(op)) ^ gpr(c, rb(op)))); }
void op_extsb(core &c, u32 op) {
    logical_result(c, op, static_cast<u64>(static_cast<i64>(static_cast<i8>(gpr(c, rd(op))))));
}
void op_extsh(core &c, u32 op) {
    logical_result(c, op, static_cast<u64>(static_cast<i64>(static_cast<i16>(gpr(c, rd(op))))));
}
void op_extsw(core &c, u32 op) { logical_result(c, op, sext32(gpr(c, rd(op)))); }
void op_cntlzw(core &c, u32 op) {
    logical_result(c, op, static_cast<u64>(std::countl_zero(static_cast<u32>(gpr(c, rd(op))))));
}
void op_cntlzd(core &c, u32 op) { logical_result(c, op, static_cast<u64>(std::countl_zero(gpr(c, rd(op))))); }

// ---- Compare: L (bit 10) picks the doubleword compare ----

inline u32 crf_d(u32 op) { return (op >> 23) & 7; }
inline bool cmp_l(u32 op) { return (op >> 21) & 1; }
void op_cmpi(core &c, u32 op) {
    const u64 a = gpr(c, ra(op));
    const i64 x = cmp_l(op) ? static_cast<i64>(a) : static_cast<i64>(static_cast<i32>(a));
    set_cr_field(c, crf_d(op), compare_signed(c, x, static_cast<i64>(simm(op))));
}
void op_cmpli(core &c, u32 op) {
    const u64 a = gpr(c, ra(op));
    set_cr_field(c, crf_d(op), compare_unsigned(c, cmp_l(op) ? a : zext32(a), uimm(op)));
}
void op_cmp(core &c, u32 op) {
    const u64 a = gpr(c, ra(op)), b = gpr(c, rb(op));
    const i64 x = cmp_l(op) ? static_cast<i64>(a) : static_cast<i64>(static_cast<i32>(a));
    const i64 y = cmp_l(op) ? static_cast<i64>(b) : static_cast<i64>(static_cast<i32>(b));
    set_cr_field(c, crf_d(op), compare_signed(c, x, y));
}
void op_cmpl(core &c, u32 op) {
    const u64 a = gpr(c, ra(op)), b = gpr(c, rb(op));
    set_cr_field(c, crf_d(op), compare_unsigned(c, cmp_l(op) ? a : zext32(a), cmp_l(op) ? b : zext32(b)));
}

// ---- Rotate and shift ----

inline u32 sh32(u32 op) { return (op >> 11) & 31; }
inline u32 mb32(u32 op) { return (op >> 6) & 31; }
inline u32 me32(u32 op) { return (op >> 1) & 31; }
// MD/MDS forms split their 6-bit fields: sh's top bit at bit 30, mb/me's at bit 26.
inline u32 sh64(u32 op) { return ((op >> 11) & 31) | ((op & 2) << 4); }
inline u32 mb64(u32 op) { return ((op >> 6) & 31) | (op & 0x20); }

void op_rlwinm(core &c, u32 op) {
    logical_result(c, op, rotl32(gpr(c, rd(op)), sh32(op)) & mask64(mb32(op) + 32, me32(op) + 32));
}
void op_rlwnm(core &c, u32 op) {
    logical_result(c, op, rotl32(gpr(c, rd(op)), gpr(c, rb(op)) & 31) & mask64(mb32(op) + 32, me32(op) + 32));
}
void op_rlwimi(core &c, u32 op) {
    const u64 m = mask64(mb32(op) + 32, me32(op) + 32);
    logical_result(c, op, (rotl32(gpr(c, rd(op)), sh32(op)) & m) | (gpr(c, ra(op)) & ~m));
}
void op_rldicl(core &c, u32 op) { logical_result(c, op, rotl64(gpr(c, rd(op)), sh64(op)) & mask64(mb64(op), 63)); }
void op_rldicr(core &c, u32 op) { logical_result(c, op, rotl64(gpr(c, rd(op)), sh64(op)) & mask64(0, mb64(op))); }
void op_rldic(core &c, u32 op) {
    logical_result(c, op, rotl64(gpr(c, rd(op)), sh64(op)) & mask64(mb64(op), 63 - sh64(op)));
}
void op_rldimi(core &c, u32 op) {
    const u64 m = mask64(mb64(op), 63 - sh64(op));
    logical_result(c, op, (rotl64(gpr(c, rd(op)), sh64(op)) & m) | (gpr(c, ra(op)) & ~m));
}
void op_rldcl(core &c, u32 op) {
    logical_result(c, op, rotl64(gpr(c, rd(op)), gpr(c, rb(op)) & 63) & mask64(mb64(op), 63));
}
void op_rldcr(core &c, u32 op) {
    logical_result(c, op, rotl64(gpr(c, rd(op)), gpr(c, rb(op)) & 63) & mask64(0, mb64(op)));
}

void op_slw(core &c, u32 op) {
    const u32 n = gpr(c, rb(op)) & 63;
    logical_result(c, op, n > 31 ? 0 : zext32(static_cast<u32>(gpr(c, rd(op))) << n));
}
void op_srw(core &c, u32 op) {
    const u32 n = gpr(c, rb(op)) & 63;
    logical_result(c, op, n > 31 ? 0 : zext32(static_cast<u32>(gpr(c, rd(op))) >> n));
}
void op_sld(core &c, u32 op) {
    const u32 n = gpr(c, rb(op)) & 127;
    logical_result(c, op, n > 63 ? 0 : gpr(c, rd(op)) << n);
}
void op_srd(core &c, u32 op) {
    const u32 n = gpr(c, rb(op)) & 127;
    logical_result(c, op, n > 63 ? 0 : gpr(c, rd(op)) >> n);
}
// Algebraic shifts set CA when a negative value loses one bits.
void sraw_by(core &c, u32 op, u32 n) {
    const i32 s = static_cast<i32>(gpr(c, rd(op)));
    if (n > 31) {
        set_ca(c, s < 0);
        logical_result(c, op, s < 0 ? ~0ull : 0);
        return;
    }
    set_ca(c, s < 0 && n && (static_cast<u32>(s) & ((1u << n) - 1)));
    logical_result(c, op, sext32(static_cast<u32>(s >> n)));
}
void op_sraw(core &c, u32 op) { sraw_by(c, op, gpr(c, rb(op)) & 63); }
void op_srawi(core &c, u32 op) { sraw_by(c, op, sh32(op)); }
void srad_by(core &c, u32 op, u32 n) {
    const i64 s = static_cast<i64>(gpr(c, rd(op)));
    if (n > 63) {
        set_ca(c, s < 0);
        logical_result(c, op, s < 0 ? ~0ull : 0);
        return;
    }
    set_ca(c, s < 0 && n && (static_cast<u64>(s) & ((1ull << n) - 1)));
    logical_result(c, op, static_cast<u64>(s >> n));
}
void op_srad(core &c, u32 op) { srad_by(c, op, gpr(c, rb(op)) & 127); }
void op_sradi(core &c, u32 op) { srad_by(c, op, sh64(op)); }

// ---- Branch ----

inline u32 bo(u32 op) { return (op >> 21) & 31; }
inline u32 bi(u32 op) { return (op >> 16) & 31; }
inline bool lk(u32 op) { return op & 1; }
inline bool aa(u32 op) { return op & 2; }
bool cr_bit(const core &c, u32 bit) { return (c.regs.crf[bit >> 2] >> (3 - (bit & 3))) & 1; }

// BO: 0x10 ignores the condition, 0x08 is the value it wants; 0x04 leaves CTR alone, 0x02 branches
// when the decremented CTR is zero.
bool branch_taken(core &c, u32 op, bool use_ctr) {
    const u32 b = bo(op);
    bool ctr_ok = true;
    if (use_ctr && !(b & 4)) {
        --c.regs.ctr;
        const u64 ctr = c.mode64() ? c.regs.ctr : zext32(c.regs.ctr);
        ctr_ok = (ctr != 0) != ((b & 2) != 0);
    }
    const bool cond_ok = (b & 0x10) || cr_bit(c, bi(op)) == ((b & 8) != 0);
    return ctr_ok && cond_ok;
}
void op_b(core &c, u32 op) {
    const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
    if (lk(op)) c.regs.lr = c.next_address(c.cia + 4);
    c.regs.pc = c.next_address(aa(op) ? li : c.cia + li);
}
void op_bc(core &c, u32 op) {
    const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
    const bool taken = branch_taken(c, op, true);
    if (lk(op)) c.regs.lr = c.next_address(c.cia + 4);
    if (taken) c.regs.pc = c.next_address(aa(op) ? bd : c.cia + bd);
}
void op_bclr(core &c, u32 op) {
    const u64 target = c.regs.lr & ~3ull;
    const bool taken = branch_taken(c, op, true);
    if (lk(op)) c.regs.lr = c.next_address(c.cia + 4);
    if (taken) c.regs.pc = c.next_address(target);
}
void op_bcctr(core &c, u32 op) {
    const bool taken = branch_taken(c, op, false);
    if (lk(op)) c.regs.lr = c.next_address(c.cia + 4);
    if (taken) c.regs.pc = c.next_address(c.regs.ctr & ~3ull);
}

// ---- Condition register ----

void set_cr_bit(core &c, u32 bit, bool v) {
    const u8 m = static_cast<u8>(1u << (3 - (bit & 3)));
    u8 &f = c.regs.crf[bit >> 2];
    f = v ? static_cast<u8>(f | m) : static_cast<u8>(f & ~m);
}
inline bool cba(const core &c, u32 op) { return cr_bit(c, ra(op)); }
inline bool cbb(const core &c, u32 op) { return cr_bit(c, rb(op)); }
void op_crand(core &c, u32 op) { set_cr_bit(c, rd(op), cba(c, op) && cbb(c, op)); }
void op_crandc(core &c, u32 op) { set_cr_bit(c, rd(op), cba(c, op) && !cbb(c, op)); }
void op_cror(core &c, u32 op) { set_cr_bit(c, rd(op), cba(c, op) || cbb(c, op)); }
void op_crorc(core &c, u32 op) { set_cr_bit(c, rd(op), cba(c, op) || !cbb(c, op)); }
void op_crxor(core &c, u32 op) { set_cr_bit(c, rd(op), cba(c, op) != cbb(c, op)); }
void op_crnand(core &c, u32 op) { set_cr_bit(c, rd(op), !(cba(c, op) && cbb(c, op))); }
void op_crnor(core &c, u32 op) { set_cr_bit(c, rd(op), !(cba(c, op) || cbb(c, op))); }
void op_creqv(core &c, u32 op) { set_cr_bit(c, rd(op), cba(c, op) == cbb(c, op)); }
void op_mcrf(core &c, u32 op) {
    const u32 from = (op >> 18) & 7;
    set_cr_field(c, crf_d(op), c.regs.crf[from]);
}
// mfocrf (bit 11 set) leaves the other fields undefined: they read as mfcr's.
void op_mfcr(core &c, u32 op) { gpr(c, rd(op)) = c.regs.cr_value(); }
void op_mtcrf(core &c, u32 op) {
    const u32 fxm = (op >> 12) & 0xff;
    u32 mask = 0;
    for (u32 f = 0; f < 8; ++f)
        if (fxm & (0x80u >> f)) mask |= 0xf0000000u >> (f * 4);
    c.regs.set_cr_value((c.regs.cr_value() & ~mask) | (static_cast<u32>(gpr(c, rd(op))) & mask));
}

// ---- Load and store ----

u64 load(core &c, u64 ea, u32 size, bool sign) {
    const u64 v = c.read(ea_mode(c, ea), size);
    if (!sign) return v;
    switch (size) {
        case 1: return static_cast<u64>(static_cast<i64>(static_cast<i8>(v)));
        case 2: return static_cast<u64>(static_cast<i64>(static_cast<i16>(v)));
        case 4: return sext32(v);
        default: return v;
    }
}
void store(core &c, u64 ea, u32 size, u64 v) { c.write(ea_mode(c, ea), size, v); }

#define PPC_LOADS(name, size, sign) \
    void op_##name(core &c, u32 op) { gpr(c, rd(op)) = load(c, base(c, ra(op)) + simm(op), size, sign); } \
    void op_##name##u(core &c, u32 op) { \
        const u64 ea = gpr(c, ra(op)) + simm(op); \
        gpr(c, rd(op)) = load(c, ea, size, sign); \
        gpr(c, ra(op)) = ea; \
    } \
    void op_##name##x(core &c, u32 op) { gpr(c, rd(op)) = load(c, base(c, ra(op)) + gpr(c, rb(op)), size, sign); } \
    void op_##name##ux(core &c, u32 op) { \
        const u64 ea = gpr(c, ra(op)) + gpr(c, rb(op)); \
        gpr(c, rd(op)) = load(c, ea, size, sign); \
        gpr(c, ra(op)) = ea; \
    }
PPC_LOADS(lbz, 1, false)
PPC_LOADS(lhz, 2, false)
PPC_LOADS(lha, 2, true)
PPC_LOADS(lwz, 4, false)
#undef PPC_LOADS

#define PPC_STORES(name, size) \
    void op_##name(core &c, u32 op) { store(c, base(c, ra(op)) + simm(op), size, gpr(c, rd(op))); } \
    void op_##name##u(core &c, u32 op) { \
        const u64 ea = gpr(c, ra(op)) + simm(op); \
        store(c, ea, size, gpr(c, rd(op))); \
        gpr(c, ra(op)) = ea; \
    } \
    void op_##name##x(core &c, u32 op) { store(c, base(c, ra(op)) + gpr(c, rb(op)), size, gpr(c, rd(op))); } \
    void op_##name##ux(core &c, u32 op) { \
        const u64 ea = gpr(c, ra(op)) + gpr(c, rb(op)); \
        store(c, ea, size, gpr(c, rd(op))); \
        gpr(c, ra(op)) = ea; \
    }
PPC_STORES(stb, 1)
PPC_STORES(sth, 2)
PPC_STORES(stw, 4)
#undef PPC_STORES

// Doubleword and word-algebraic loads: DS-form displacements and X-form indexes.
void op_ld(core &c, u32 op) { gpr(c, rd(op)) = load(c, base(c, ra(op)) + ds(op), 8, false); }
void op_ldu(core &c, u32 op) {
    const u64 ea = gpr(c, ra(op)) + ds(op);
    gpr(c, rd(op)) = load(c, ea, 8, false);
    gpr(c, ra(op)) = ea;
}
void op_lwa(core &c, u32 op) { gpr(c, rd(op)) = load(c, base(c, ra(op)) + ds(op), 4, true); }
void op_ldx(core &c, u32 op) { gpr(c, rd(op)) = load(c, base(c, ra(op)) + gpr(c, rb(op)), 8, false); }
void op_ldux(core &c, u32 op) {
    const u64 ea = gpr(c, ra(op)) + gpr(c, rb(op));
    gpr(c, rd(op)) = load(c, ea, 8, false);
    gpr(c, ra(op)) = ea;
}
void op_lwax(core &c, u32 op) { gpr(c, rd(op)) = load(c, base(c, ra(op)) + gpr(c, rb(op)), 4, true); }
void op_lwaux(core &c, u32 op) {
    const u64 ea = gpr(c, ra(op)) + gpr(c, rb(op));
    gpr(c, rd(op)) = load(c, ea, 4, true);
    gpr(c, ra(op)) = ea;
}
void op_std(core &c, u32 op) { store(c, base(c, ra(op)) + ds(op), 8, gpr(c, rd(op))); }
void op_stdu(core &c, u32 op) {
    const u64 ea = gpr(c, ra(op)) + ds(op);
    store(c, ea, 8, gpr(c, rd(op)));
    gpr(c, ra(op)) = ea;
}
void op_stdx(core &c, u32 op) { store(c, base(c, ra(op)) + gpr(c, rb(op)), 8, gpr(c, rd(op))); }
void op_stdux(core &c, u32 op) {
    const u64 ea = gpr(c, ra(op)) + gpr(c, rb(op));
    store(c, ea, 8, gpr(c, rd(op)));
    gpr(c, ra(op)) = ea;
}

void op_lmw(core &c, u32 op) {
    u64 ea = base(c, ra(op)) + simm(op);
    for (u32 r = rd(op); r < 32; ++r, ea += 4) gpr(c, r) = load(c, ea, 4, false);
}
void op_stmw(core &c, u32 op) {
    u64 ea = base(c, ra(op)) + simm(op);
    for (u32 r = rd(op); r < 32; ++r, ea += 4) store(c, ea, 4, gpr(c, r));
}

// Byte-reversed: the value as a little-endian number.
void op_lhbrx(core &c, u32 op) {
    gpr(c, rd(op)) = std::byteswap(static_cast<u16>(load(c, base(c, ra(op)) + gpr(c, rb(op)), 2, false)));
}
void op_lwbrx(core &c, u32 op) {
    gpr(c, rd(op)) = std::byteswap(static_cast<u32>(load(c, base(c, ra(op)) + gpr(c, rb(op)), 4, false)));
}
void op_ldbrx(core &c, u32 op) {
    gpr(c, rd(op)) = std::byteswap(load(c, base(c, ra(op)) + gpr(c, rb(op)), 8, false));
}
void op_sthbrx(core &c, u32 op) {
    store(c, base(c, ra(op)) + gpr(c, rb(op)), 2, std::byteswap(static_cast<u16>(gpr(c, rd(op)))));
}
void op_stwbrx(core &c, u32 op) {
    store(c, base(c, ra(op)) + gpr(c, rb(op)), 4, std::byteswap(static_cast<u32>(gpr(c, rd(op)))));
}
void op_stdbrx(core &c, u32 op) { store(c, base(c, ra(op)) + gpr(c, rb(op)), 8, std::byteswap(gpr(c, rd(op)))); }

// Reservations, between threads that take turns: a store-conditional succeeds where its own thread
// holds a reservation on that address and the word still holds what the load-and-reserve read. A
// store by another thread between them would have cleared the reservation on the hardware (Book II
// 1.7.3); comparing the value catches every store that changed it, at a JIT's cost (one load and a
// compare: Xenia does the same), where watching every store would not. A store that wrote the same
// value back (ABA) is missed: the store-conditional succeeds as if it had not happened.
namespace {
// XBOX360_RESERVE_CHECK: each doubleword's successful store-conditionals, by a hash of its address.
constexpr u32 RESERVE_GENS = 1u << 20;
std::atomic<u32> *reserve_gens() {
    static std::atomic<u32> *const gens = new std::atomic<u32>[RESERVE_GENS]{};
    return gens;
}
std::atomic<u32> &reserve_gen_of(u64 ea) { return reserve_gens()[((ea >> 3) ^ (ea >> 23)) & (RESERVE_GENS - 1)]; }
std::atomic<u64> reserve_abas{};
} // namespace

void reserve_load(core &c, u32 op, u32 size) {
    const u64 ea = ea_mode(c, base(c, ra(op)) + gpr(c, rb(op)));
    // (The count before the value: a store-conditional between them is seen.)
    if (reserve_check()) c.regs.reserve_gen = reserve_gen_of(ea).load(std::memory_order_acquire);
    const u64 v = c.read(ea, size);
    gpr(c, rd(op)) = v;
    c.regs.reserve_ea = ea;
    c.regs.reserve_value = v;
    c.regs.reserved = true;
    if (strong_order()) std::atomic_thread_fence(std::memory_order_seq_cst);
}
void store_conditional(core &c, u32 op, u32 size) {
    const u64 ea = ea_mode(c, base(c, ra(op)) + gpr(c, rb(op)));
    bool ok = false;
    if (c.regs.reserved && c.regs.reserve_ea == ea) {
        const u64 value = size == 4 ? gpr(c, rd(op)) & 0xffffffffu : gpr(c, rd(op));
        const int check = reserve_check();
        // XBOX360_RESERVE_CHECK=2: another thread's store-conditional to it since the load fails it.
        const bool lost = check == 2 && reserve_gen_of(ea).load(std::memory_order_acquire) != c.regs.reserve_gen;
        if (!lost && (!c.mem.store_conditional || !c.mem.store_conditional(c.mem.ctx, c, ea, size, c.regs.reserve_value, value, ok))) {
            ok = c.read(ea, size) == c.regs.reserve_value;
            if (ok) c.write(ea, size, gpr(c, rd(op)));
        }
        if (check && ok && reserve_gen_of(ea).fetch_add(1, std::memory_order_acq_rel) != c.regs.reserve_gen) {
            const u64 n = reserve_abas.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 40 || n % 1000 == 0)
                std::fprintf(stderr, "[ppc] reservation ABA %llu: stwcx. at %08llx to %08llx succeeded by its value after another "
                                     "thread's store-conditional there\n",
                             static_cast<unsigned long long>(n), static_cast<unsigned long long>(c.regs.pc),
                             static_cast<unsigned long long>(ea));
        }
    }
    c.regs.reserved = false;
    set_cr_field(c, 0, (ok ? 2 : 0) | so_bit(c));
    if (ok && store_wake_mask && store_wake_mask->load(std::memory_order_relaxed)) store_wake(store_wake_ctx, ea);
}
void op_lwarx(core &c, u32 op) { reserve_load(c, op, 4); }
void op_ldarx(core &c, u32 op) { reserve_load(c, op, 8); }
void op_stwcx(core &c, u32 op) { store_conditional(c, op, 4); }
void op_stdcx(core &c, u32 op) { store_conditional(c, op, 8); }

// ---- Cache control: no caches are modelled, except that dcbz writes its zeros ----

// An instruction whose effect (on caches or the TLB) is not modelled: reported once by mnemonic.
void op_unmodelled_nop(core &, u32 op) {
    report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", decode(op)->name);
}
// No instruction cache is modelled; the machine hears of the block so a cached interpreter drops
// what it built from it.
void op_icbi(core &c, u32 op) {
    report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", decode(op)->name);
    last_icbi_pc = c.cia, last_icbi_lr = c.regs.lr;
    if (c.mem.code_invalidated) c.mem.code_invalidated(c.mem.ctx, ea_mode(c, base(c, ra(op)) + gpr(c, rb(op))));
}
// Bit 10 (the RT field's low bit) set is dcbz128.
void op_dcbz(core &c, u32 op) {
    const u64 size = (op & (1u << 21)) ? 128 : 32;
    const u64 ea = ea_mode(c, base(c, ra(op)) + gpr(c, rb(op))) & ~(size - 1);
    for (u64 i = 0; i < size; i += 8) c.write(ea + i, 8, 0);
}

// ---- System ----

// One hardware thread and no caches: every access is already complete and in order.
// sync, eieio and tlbsync: a host fence, for the machine's threads on host threads of their own.
void op_sync(core &, u32) { std::atomic_thread_fence(std::memory_order_seq_cst); }
void op_isync(core &c, u32) {
    if (strong_order()) std::atomic_thread_fence(std::memory_order_seq_cst);
    c.context_synchronize();
}
inline u32 spr_field(u32 op) { return ((op >> 16) & 31) | (((op >> 11) & 31) << 5); }
void op_mfspr(core &c, u32 op) {
    u64 v = 0;
    if (c.read_spr(spr_field(op), v)) gpr(c, rd(op)) = v;
}
void op_mtspr(core &c, u32 op) { c.write_spr(spr_field(op), gpr(c, rd(op))); }
void op_mftb(core &c, u32 op) {
    const u32 tbr = spr_field(op);
    if (tbr == 268) gpr(c, rd(op)) = c.read_tb();
    else if (tbr == 269) gpr(c, rd(op)) = c.read_tb() >> 32;
    else c.stop("mftb of time base register %u at %016llx", tbr, static_cast<unsigned long long>(c.cia));
}
void op_mfmsr(core &c, u32 op) { gpr(c, rd(op)) = c.regs.msr; }
// mtmsrd with L=1 moves only EE and RI. Without it the whole register is written; the hardware's
// rules about HV and ME are not modelled.
void op_mtmsrd(core &c, u32 op) {
    const u64 v = gpr(c, rd(op));
    if ((op >> 16) & 1) c.regs.msr = (c.regs.msr & ~(MSR_EE | MSR_RI)) | (v & (MSR_EE | MSR_RI));
    else c.regs.msr = v;
    c.msr_written();
}
void op_mtmsr(core &c, u32 op) {
    c.regs.msr = (c.regs.msr & 0xffffffff00000000ull) | zext32(gpr(c, rd(op)));
    c.msr_written();
}
// hv_trace: a return from hypervisor state to another (a hypervisor call's, or an interrupt's).
static void trace_hv_return(core &c, u64 srr0, u64 srr1, const char *how) {
    if (c.hv_trace && (c.regs.msr & MSR_HV) && !(srr1 & MSR_HV))
        std::fprintf(stderr, "[hv] t%u %s r3 %016llx to %016llx\n", c.regs.pir, how, static_cast<unsigned long long>(c.regs.gpr[3]),
                     static_cast<unsigned long long>(srr0));
}
void op_rfid(core &c, u32) {
    trace_hv_return(c, c.regs.srr0, c.regs.srr1, "rfid");
    c.context_synchronize();
    c.regs.msr = c.regs.srr1;
    c.msr_written();
    c.regs.pc = c.next_address(c.regs.srr0 & ~3ull);
}
void op_hrfid(core &c, u32) {
    trace_hv_return(c, c.regs.hsrr0, c.regs.hsrr1, "hrfid");
    c.context_synchronize();
    c.regs.msr = c.regs.hsrr1;
    c.msr_written();
    c.regs.pc = c.next_address(c.regs.hsrr0 & ~3ull);
}
// sc: the System Call interrupt (Book III 5.5.13): SRR0 the next instruction, vector 0xC00; MSR[HV]
// set when LEV is 1 or LPES1 is 0 (Figure 35, "s"). On the Xbox 360 this is how the kernel calls
// the hypervisor.
void op_sc(core &c, u32 op) {
    const u32 lev = (op >> 5) & 0x7f;
    if (lev > 1) {
        c.stop("sc with LEV %u at %016llx: only 0 and 1 are defined", lev, static_cast<unsigned long long>(c.cia));
        return;
    }
    if (c.hv_trace)
        std::fprintf(stderr, "[hv] t%u sc%u r0 %llx r3 %016llx r4 %016llx r5 %016llx at %016llx\n", c.regs.pir, lev,
                     static_cast<unsigned long long>(c.regs.gpr[0]), static_cast<unsigned long long>(c.regs.gpr[3]),
                     static_cast<unsigned long long>(c.regs.gpr[4]), static_cast<unsigned long long>(c.regs.gpr[5]),
                     static_cast<unsigned long long>(c.cia));
    if (tlb_census_on.load(std::memory_order_relaxed)) c.census_sc();
    c.interrupt(0xc00, c.regs.pc, 0);
    if (lev == 1) c.regs.msr = (c.regs.msr | MSR_HV) & ~MSR_LE;
}

// hostcall N (HOST_CALL): the machine's own call, placed in guest code by the machine. The cached
// tiers run it from the block (run_host_call); here where they leave it to the interpreter.
void op_hostcall(core &c, u32 op) {
    c.abandonable = false; // its work is the host's: not run twice
    u64 cycles = 0;
    if (c.mem.host_call && c.mem.host_call(c.mem.ctx, c, op & 0x03ffffffu, cycles)) c.charge += cycles;
    else c.stop("unknown instruction %08x at %016llx (a host call the machine has none for)", op, static_cast<unsigned long long>(c.cia));
}

// ---- Storage management ----

// tlbie and tlbiel: L (bit 10) says RB names a large page.
void op_tlbiel(core &c, u32 op) { c.tlb_invalidate(gpr(c, rb(op)), (op >> 21) & 1, true); }
void op_tlbie(core &c, u32 op) { c.tlb_invalidate(gpr(c, rb(op)), (op >> 21) & 1, false); }

constexpr u64 SLB_V = 1ull << 27; // ESID word bit 36
void drop_segment(core &c, const regs_t::slb_entry &e) {
    if (e.esid & SLB_V) c.mapping_changed({mapping_change::segment, 0, e.esid >> 28, 0});
}

// slbmte: rB carries the ESID, V and the entry's index (its low 12 bits); rS the VSID and flags.
void op_slbmte(core &c, u32 op) {
    const u64 esid = gpr(c, rb(op));
    drop_segment(c, c.regs.slb[esid & 63]);
    c.regs.slb[esid & 63] = {esid & ~0xfffull, gpr(c, rd(op))};
}
void op_slbmfee(core &c, u32 op) { gpr(c, rd(op)) = c.regs.slb[gpr(c, rb(op)) & 63].esid; }
void op_slbmfev(core &c, u32 op) { gpr(c, rd(op)) = c.regs.slb[gpr(c, rb(op)) & 63].vsid; }
// slbia leaves entry 0 (Book III); slbie drops the entry whose ESID matches rB's.
void op_slbia(core &c, u32) {
    for (u32 i = 1; i < 64; ++i) c.regs.slb[i] = {};
    c.mapping_changed({mapping_change::all_segments});
}
void op_slbie(core &c, u32 op) {
    const u64 esid = gpr(c, rb(op)) >> 28;
    for (auto &e : c.regs.slb)
        if ((e.esid >> 28) == esid) {
            drop_segment(c, e);
            e = {};
        }
}

// TO: 0x10 less (signed), 0x08 greater, 0x04 equal, 0x02 less (unsigned), 0x01 greater (unsigned).
bool trap_condition(u32 to, i64 a, i64 b) {
    const u64 ua = static_cast<u64>(a), ub = static_cast<u64>(b);
    return ((to & 0x10) && a < b) || ((to & 0x08) && a > b) || ((to & 0x04) && a == b) ||
           ((to & 0x02) && ua < ub) || ((to & 0x01) && ua > ub);
}
void trap(core &c, u32 op, i64 a, i64 b) {
    if (trap_condition(rd(op), a, b))
        c.interrupt(0x700, c.cia, 0x20000); // a Program interrupt, SRR1 bit 46: a trap (Book III 5.5.10)
}
void op_tw(core &c, u32 op) {
    trap(c, op, static_cast<i32>(gpr(c, ra(op))), static_cast<i32>(gpr(c, rb(op))));
}
void op_twi(core &c, u32 op) { trap(c, op, static_cast<i32>(gpr(c, ra(op))), static_cast<i64>(simm(op))); }
void op_td(core &c, u32 op) {
    trap(c, op, static_cast<i64>(gpr(c, ra(op))), static_cast<i64>(gpr(c, rb(op))));
}
void op_tdi(core &c, u32 op) { trap(c, op, static_cast<i64>(gpr(c, ra(op))), static_cast<i64>(simm(op))); }

// ---- The table ----

constexpr u32 P(u32 primary) { return primary << 26; }
// Masks: the primary opcode alone; X/XL-form (10-bit extended opcode, Rc ignored); XO-form
// (9-bit, OE and Rc ignored); DS-form (2-bit); MD-form (3-bit); MDS-form (4-bit); XS-form (9-bit).
constexpr u32 M_PRIMARY = 0xfc000000u;
constexpr u32 M_X = 0xfc0007feu;
constexpr u32 M_X_RC = 0xfc0007ffu;
constexpr u32 M_XO = 0xfc0003feu;
constexpr u32 M_DS = 0xfc000003u;
constexpr u32 M_MD = 0xfc00001cu;
constexpr u32 M_MDS = 0xfc00001eu;
constexpr u32 M_XS = 0xfc0007fcu;
constexpr u32 M_A = 0xfc00003eu;
constexpr u32 X(u32 primary, u32 xo) { return P(primary) | (xo << 1); }

constexpr op_entry table[] = {
    // Integer arithmetic.
    {M_PRIMARY, P(14), "addi", form::d_arith, op_addi, op_id::addi},
    {M_PRIMARY, P(15), "addis", form::d_arith, op_addis, op_id::addis},
    {M_PRIMARY, P(12), "addic", form::d_arith, op_addic, op_id::addic},
    {M_PRIMARY, P(13), "addic.", form::d_arith, op_addic_rc, op_id::addic_rc},
    {M_PRIMARY, P(8), "subfic", form::d_arith, op_subfic, op_id::subfic},
    {M_PRIMARY, P(7), "mulli", form::d_arith, op_mulli, op_id::mulli},
    {M_XO, X(31, 266), "add", form::xo_arith, op_add, op_id::add},
    {M_XO, X(31, 10), "addc", form::xo_arith, op_addc, op_id::addc},
    {M_XO, X(31, 138), "adde", form::xo_arith, op_adde, op_id::adde},
    {M_XO, X(31, 202), "addze", form::xo_arith1, op_addze, op_id::addze},
    {M_XO, X(31, 234), "addme", form::xo_arith1, op_addme, op_id::addme},
    {M_XO, X(31, 40), "subf", form::xo_arith, op_subf, op_id::subf},
    {M_XO, X(31, 8), "subfc", form::xo_arith, op_subfc, op_id::subfc},
    {M_XO, X(31, 136), "subfe", form::xo_arith, op_subfe, op_id::subfe},
    {M_XO, X(31, 200), "subfze", form::xo_arith1, op_subfze, op_id::subfze},
    {M_XO, X(31, 232), "subfme", form::xo_arith1, op_subfme, op_id::subfme},
    {M_XO, X(31, 104), "neg", form::xo_arith1, op_neg, op_id::neg},
    {M_XO, X(31, 235), "mullw", form::xo_arith, op_mullw, op_id::mullw},
    {M_XO, X(31, 75), "mulhw", form::xo_arith, op_mulhw, op_id::mulhw},
    {M_XO, X(31, 11), "mulhwu", form::xo_arith, op_mulhwu, op_id::mulhwu},
    {M_XO, X(31, 233), "mulld", form::xo_arith, op_mulld, op_id::mulld},
    {M_XO, X(31, 73), "mulhd", form::xo_arith, op_mulhd, op_id::mulhd},
    {M_XO, X(31, 9), "mulhdu", form::xo_arith, op_mulhdu, op_id::mulhdu},
    {M_XO, X(31, 491), "divw", form::xo_arith, op_divw, op_id::divw},
    {M_XO, X(31, 459), "divwu", form::xo_arith, op_divwu, op_id::divwu},
    {M_XO, X(31, 489), "divd", form::xo_arith, op_divd, op_id::divd},
    {M_XO, X(31, 457), "divdu", form::xo_arith, op_divdu, op_id::divdu},
    // Logical.
    {M_PRIMARY, P(28), "andi.", form::d_logical, op_andi_rc, op_id::andi_rc},
    {M_PRIMARY, P(29), "andis.", form::d_logical, op_andis_rc, op_id::andis_rc},
    {M_PRIMARY, P(24), "ori", form::d_logical, op_ori, op_id::ori},
    {M_PRIMARY, P(25), "oris", form::d_logical, op_oris, op_id::oris},
    {M_PRIMARY, P(26), "xori", form::d_logical, op_xori, op_id::xori},
    {M_PRIMARY, P(27), "xoris", form::d_logical, op_xoris, op_id::xoris},
    {M_X, X(31, 28), "and", form::x_logical, op_and, op_id::and_},
    {M_X, X(31, 60), "andc", form::x_logical, op_andc, op_id::andc},
    {M_X, X(31, 444), "or", form::x_logical, op_or, op_id::or_},
    {M_X, X(31, 412), "orc", form::x_logical, op_orc, op_id::orc},
    {M_X, X(31, 316), "xor", form::x_logical, op_xor, op_id::xor_},
    {M_X, X(31, 476), "nand", form::x_logical, op_nand, op_id::nand},
    {M_X, X(31, 124), "nor", form::x_logical, op_nor, op_id::nor},
    {M_X, X(31, 284), "eqv", form::x_logical, op_eqv, op_id::eqv},
    {M_X, X(31, 954), "extsb", form::x_logical1, op_extsb, op_id::extsb},
    {M_X, X(31, 922), "extsh", form::x_logical1, op_extsh, op_id::extsh},
    {M_X, X(31, 986), "extsw", form::x_logical1, op_extsw, op_id::extsw},
    {M_X, X(31, 26), "cntlzw", form::x_logical1, op_cntlzw, op_id::cntlzw},
    {M_X, X(31, 58), "cntlzd", form::x_logical1, op_cntlzd, op_id::cntlzd},
    // Compare.
    {M_PRIMARY, P(11), "cmpi", form::d_cmp, op_cmpi, op_id::cmpi},
    {M_PRIMARY, P(10), "cmpli", form::d_cmp, op_cmpli, op_id::cmpli},
    {M_X, X(31, 0), "cmp", form::x_cmp, op_cmp, op_id::cmp},
    {M_X, X(31, 32), "cmpl", form::x_cmp, op_cmpl, op_id::cmpl},
    // Rotate and shift.
    {M_PRIMARY, P(21), "rlwinm", form::rlw_imm, op_rlwinm, op_id::rlwinm},
    {M_PRIMARY, P(23), "rlwnm", form::rlw_reg, op_rlwnm, op_id::rlwnm},
    {M_PRIMARY, P(20), "rlwimi", form::rlw_imm, op_rlwimi, op_id::rlwimi},
    {M_MD, P(30) | (0u << 2), "rldicl", form::rld_mb, op_rldicl, op_id::rldicl},
    {M_MD, P(30) | (1u << 2), "rldicr", form::rld_me, op_rldicr, op_id::rldicr},
    {M_MD, P(30) | (2u << 2), "rldic", form::rld_mb, op_rldic, op_id::rldic},
    {M_MD, P(30) | (3u << 2), "rldimi", form::rld_mb, op_rldimi, op_id::rldimi},
    {M_MDS, P(30) | (8u << 1), "rldcl", form::rld_reg_mb, op_rldcl, op_id::rldcl},
    {M_MDS, P(30) | (9u << 1), "rldcr", form::rld_reg_me, op_rldcr, op_id::rldcr},
    {M_X, X(31, 24), "slw", form::x_logical, op_slw, op_id::slw},
    {M_X, X(31, 536), "srw", form::x_logical, op_srw, op_id::srw},
    {M_X, X(31, 27), "sld", form::x_logical, op_sld, op_id::sld},
    {M_X, X(31, 539), "srd", form::x_logical, op_srd, op_id::srd},
    {M_X, X(31, 792), "sraw", form::x_logical, op_sraw, op_id::sraw},
    {M_X, X(31, 824), "srawi", form::x_shift_imm, op_srawi, op_id::srawi},
    {M_X, X(31, 794), "srad", form::x_logical, op_srad, op_id::srad},
    {M_XS, P(31) | (413u << 2), "sradi", form::x_shift_imm, op_sradi, op_id::sradi},
    // Branch.
    {M_PRIMARY, P(18), "b", form::branch, op_b, op_id::b},
    {M_PRIMARY, P(16), "bc", form::branch_cond, op_bc, op_id::bc},
    {M_X, X(19, 16), "bclr", form::branch_reg, op_bclr, op_id::bclr},
    {M_X, X(19, 528), "bcctr", form::branch_reg, op_bcctr, op_id::bcctr},
    // Condition register.
    {M_X, X(19, 257), "crand", form::cr_logical, op_crand, op_id::crand},
    {M_X, X(19, 129), "crandc", form::cr_logical, op_crandc, op_id::crandc},
    {M_X, X(19, 449), "cror", form::cr_logical, op_cror, op_id::cror},
    {M_X, X(19, 417), "crorc", form::cr_logical, op_crorc, op_id::crorc},
    {M_X, X(19, 193), "crxor", form::cr_logical, op_crxor, op_id::crxor},
    {M_X, X(19, 225), "crnand", form::cr_logical, op_crnand, op_id::crnand},
    {M_X, X(19, 33), "crnor", form::cr_logical, op_crnor, op_id::crnor},
    {M_X, X(19, 289), "creqv", form::cr_logical, op_creqv, op_id::creqv},
    {M_X, X(19, 0), "mcrf", form::cr_field, op_mcrf, op_id::mcrf},
    {M_X, X(31, 19), "mfcr", form::mfcr, op_mfcr, op_id::mfcr},
    {M_X, X(31, 144), "mtcrf", form::mtcrf, op_mtcrf, op_id::mtcrf},
    // Load and store.
    {M_PRIMARY, P(34), "lbz", form::d_load, op_lbz, op_id::lbz},
    {M_PRIMARY, P(35), "lbzu", form::d_load, op_lbzu, op_id::lbzu},
    {M_X, X(31, 87), "lbzx", form::x_load, op_lbzx, op_id::lbzx},
    {M_X, X(31, 119), "lbzux", form::x_load, op_lbzux, op_id::lbzux},
    {M_PRIMARY, P(40), "lhz", form::d_load, op_lhz, op_id::lhz},
    {M_PRIMARY, P(41), "lhzu", form::d_load, op_lhzu, op_id::lhzu},
    {M_X, X(31, 279), "lhzx", form::x_load, op_lhzx, op_id::lhzx},
    {M_X, X(31, 311), "lhzux", form::x_load, op_lhzux, op_id::lhzux},
    {M_PRIMARY, P(42), "lha", form::d_load, op_lha, op_id::lha},
    {M_PRIMARY, P(43), "lhau", form::d_load, op_lhau, op_id::lhau},
    {M_X, X(31, 343), "lhax", form::x_load, op_lhax, op_id::lhax},
    {M_X, X(31, 375), "lhaux", form::x_load, op_lhaux, op_id::lhaux},
    {M_PRIMARY, P(32), "lwz", form::d_load, op_lwz, op_id::lwz},
    {M_PRIMARY, P(33), "lwzu", form::d_load, op_lwzu, op_id::lwzu},
    {M_X, X(31, 23), "lwzx", form::x_load, op_lwzx, op_id::lwzx},
    {M_X, X(31, 55), "lwzux", form::x_load, op_lwzux, op_id::lwzux},
    {M_DS, P(58) | 2, "lwa", form::ds_load, op_lwa, op_id::lwa},
    {M_X, X(31, 341), "lwax", form::x_load, op_lwax, op_id::lwax},
    {M_X, X(31, 373), "lwaux", form::x_load, op_lwaux, op_id::lwaux},
    {M_DS, P(58) | 0, "ld", form::ds_load, op_ld, op_id::ld},
    {M_DS, P(58) | 1, "ldu", form::ds_load, op_ldu, op_id::ldu},
    {M_X, X(31, 21), "ldx", form::x_load, op_ldx, op_id::ldx},
    {M_X, X(31, 53), "ldux", form::x_load, op_ldux, op_id::ldux},
    {M_PRIMARY, P(38), "stb", form::d_store, op_stb, op_id::stb},
    {M_PRIMARY, P(39), "stbu", form::d_store, op_stbu, op_id::stbu},
    {M_X, X(31, 215), "stbx", form::x_store, op_stbx, op_id::stbx},
    {M_X, X(31, 247), "stbux", form::x_store, op_stbux, op_id::stbux},
    {M_PRIMARY, P(44), "sth", form::d_store, op_sth, op_id::sth},
    {M_PRIMARY, P(45), "sthu", form::d_store, op_sthu, op_id::sthu},
    {M_X, X(31, 407), "sthx", form::x_store, op_sthx, op_id::sthx},
    {M_X, X(31, 439), "sthux", form::x_store, op_sthux, op_id::sthux},
    {M_PRIMARY, P(36), "stw", form::d_store, op_stw, op_id::stw},
    {M_PRIMARY, P(37), "stwu", form::d_store, op_stwu, op_id::stwu},
    {M_X, X(31, 151), "stwx", form::x_store, op_stwx, op_id::stwx},
    {M_X, X(31, 183), "stwux", form::x_store, op_stwux, op_id::stwux},
    {M_DS, P(62) | 0, "std", form::ds_store, op_std, op_id::std},
    {M_DS, P(62) | 1, "stdu", form::ds_store, op_stdu, op_id::stdu},
    {M_X, X(31, 149), "stdx", form::x_store, op_stdx, op_id::stdx},
    {M_X, X(31, 181), "stdux", form::x_store, op_stdux, op_id::stdux},
    {M_PRIMARY, P(46), "lmw", form::multiple_load, op_lmw, op_id::lmw},
    {M_PRIMARY, P(47), "stmw", form::multiple_store, op_stmw, op_id::stmw},
    {M_X, X(31, 790), "lhbrx", form::x_load, op_lhbrx, op_id::lhbrx},
    {M_X, X(31, 534), "lwbrx", form::x_load, op_lwbrx, op_id::lwbrx},
    {M_X, X(31, 532), "ldbrx", form::x_load, op_ldbrx, op_id::ldbrx},
    {M_X, X(31, 918), "sthbrx", form::x_store, op_sthbrx, op_id::sthbrx},
    {M_X, X(31, 662), "stwbrx", form::x_store, op_stwbrx, op_id::stwbrx},
    {M_X, X(31, 660), "stdbrx", form::x_store, op_stdbrx, op_id::stdbrx},
    {M_X, X(31, 20), "lwarx", form::x_load, op_lwarx, op_id::lwarx},
    {M_X, X(31, 84), "ldarx", form::x_load, op_ldarx, op_id::ldarx},
    {M_X_RC, X(31, 150) | 1, "stwcx.", form::x_store, op_stwcx, op_id::stwcx_rc},
    {M_X_RC, X(31, 214) | 1, "stdcx.", form::x_store, op_stdcx, op_id::stdcx_rc},
    // Floating point (ppc_fpu.cpp). A-form opcodes match their primary and 5-bit extended
    // opcode; every X-form opcode of primary 63 has its low five bits below 18, so none collide.
    {M_PRIMARY, P(48), "lfs", form::fp_load, fp::op_lfs, op_id::lfs},
    {M_PRIMARY, P(49), "lfsu", form::fp_load, fp::op_lfsu, op_id::lfsu},
    {M_PRIMARY, P(50), "lfd", form::fp_load, fp::op_lfd, op_id::lfd},
    {M_PRIMARY, P(51), "lfdu", form::fp_load, fp::op_lfdu, op_id::lfdu},
    {M_PRIMARY, P(52), "stfs", form::fp_store, fp::op_stfs, op_id::stfs},
    {M_PRIMARY, P(53), "stfsu", form::fp_store, fp::op_stfsu, op_id::stfsu},
    {M_PRIMARY, P(54), "stfd", form::fp_store, fp::op_stfd, op_id::stfd},
    {M_PRIMARY, P(55), "stfdu", form::fp_store, fp::op_stfdu, op_id::stfdu},
    {M_X, X(31, 535), "lfsx", form::fp_load_x, fp::op_lfsx, op_id::lfsx},
    {M_X, X(31, 567), "lfsux", form::fp_load_x, fp::op_lfsux, op_id::lfsux},
    {M_X, X(31, 599), "lfdx", form::fp_load_x, fp::op_lfdx, op_id::lfdx},
    {M_X, X(31, 631), "lfdux", form::fp_load_x, fp::op_lfdux, op_id::lfdux},
    {M_X, X(31, 663), "stfsx", form::fp_store_x, fp::op_stfsx, op_id::stfsx},
    {M_X, X(31, 695), "stfsux", form::fp_store_x, fp::op_stfsux, op_id::stfsux},
    {M_X, X(31, 727), "stfdx", form::fp_store_x, fp::op_stfdx, op_id::stfdx},
    {M_X, X(31, 759), "stfdux", form::fp_store_x, fp::op_stfdux, op_id::stfdux},
    {M_X, X(31, 983), "stfiwx", form::fp_store_x, fp::op_stfiwx, op_id::stfiwx},
    {M_A, X(63, 18), "fdiv", form::fp_arith, fp::op_fdiv, op_id::fdiv},
    {M_A, X(59, 18), "fdivs", form::fp_arith, fp::op_fdivs, op_id::fdivs},
    {M_A, X(63, 20), "fsub", form::fp_arith, fp::op_fsub, op_id::fsub},
    {M_A, X(59, 20), "fsubs", form::fp_arith, fp::op_fsubs, op_id::fsubs},
    {M_A, X(63, 21), "fadd", form::fp_arith, fp::op_fadd, op_id::fadd},
    {M_A, X(59, 21), "fadds", form::fp_arith, fp::op_fadds, op_id::fadds},
    {M_A, X(63, 22), "fsqrt", form::fp_unary, fp::op_fsqrt, op_id::fsqrt},
    {M_A, X(59, 22), "fsqrts", form::fp_unary, fp::op_fsqrts, op_id::fsqrts},
    {M_A, X(63, 23), "fsel", form::fp_madd, fp::op_fsel, op_id::fsel},
    {M_A, X(59, 24), "fres", form::fp_unary, fp::op_fres, op_id::fres},
    {M_A, X(63, 25), "fmul", form::fp_mul, fp::op_fmul, op_id::fmul},
    {M_A, X(59, 25), "fmuls", form::fp_mul, fp::op_fmuls, op_id::fmuls},
    {M_A, X(63, 26), "frsqrte", form::fp_unary, fp::op_frsqrte, op_id::frsqrte},
    {M_A, X(63, 28), "fmsub", form::fp_madd, fp::op_fmsub, op_id::fmsub},
    {M_A, X(59, 28), "fmsubs", form::fp_madd, fp::op_fmsubs, op_id::fmsubs},
    {M_A, X(63, 29), "fmadd", form::fp_madd, fp::op_fmadd, op_id::fmadd},
    {M_A, X(59, 29), "fmadds", form::fp_madd, fp::op_fmadds, op_id::fmadds},
    {M_A, X(63, 30), "fnmsub", form::fp_madd, fp::op_fnmsub, op_id::fnmsub},
    {M_A, X(59, 30), "fnmsubs", form::fp_madd, fp::op_fnmsubs, op_id::fnmsubs},
    {M_A, X(63, 31), "fnmadd", form::fp_madd, fp::op_fnmadd, op_id::fnmadd},
    {M_A, X(59, 31), "fnmadds", form::fp_madd, fp::op_fnmadds, op_id::fnmadds},
    {M_X, X(63, 0), "fcmpu", form::fp_cmp, fp::op_fcmpu, op_id::fcmpu},
    {M_X, X(63, 12), "frsp", form::fp_unary, fp::op_frsp, op_id::frsp},
    {M_X, X(63, 14), "fctiw", form::fp_unary, fp::op_fctiw, op_id::fctiw},
    {M_X, X(63, 15), "fctiwz", form::fp_unary, fp::op_fctiwz, op_id::fctiwz},
    {M_X, X(63, 32), "fcmpo", form::fp_cmp, fp::op_fcmpo, op_id::fcmpo},
    {M_X, X(63, 38), "mtfsb1", form::fp_mtfsb, fp::op_mtfsb1, op_id::mtfsb1},
    {M_X, X(63, 40), "fneg", form::fp_unary, fp::op_fneg, op_id::fneg},
    {M_X, X(63, 64), "mcrfs", form::cr_field, fp::op_mcrfs, op_id::mcrfs},
    {M_X, X(63, 70), "mtfsb0", form::fp_mtfsb, fp::op_mtfsb0, op_id::mtfsb0},
    {M_X, X(63, 72), "fmr", form::fp_unary, fp::op_fmr, op_id::fmr},
    {M_X, X(63, 134), "mtfsfi", form::fp_mtfsfi, fp::op_mtfsfi, op_id::mtfsfi},
    {M_X, X(63, 136), "fnabs", form::fp_unary, fp::op_fnabs, op_id::fnabs},
    {M_X, X(63, 264), "fabs", form::fp_unary, fp::op_fabs, op_id::fabs},
    {M_X, X(63, 583), "mffs", form::fp_mffs, fp::op_mffs, op_id::mffs},
    {M_X, X(63, 711), "mtfsf", form::fp_mtfsf, fp::op_mtfsf, op_id::mtfsf},
    {M_X, X(63, 814), "fctid", form::fp_unary, fp::op_fctid, op_id::fctid},
    {M_X, X(63, 815), "fctidz", form::fp_unary, fp::op_fctidz, op_id::fctidz},
    {M_X, X(63, 846), "fcfid", form::fp_unary, fp::op_fcfid, op_id::fcfid},
    // Cache control.
    {M_X, X(31, 86), "dcbf", form::x_cache, op_unmodelled_nop, op_id::dcbf},
    {M_X, X(31, 54), "dcbst", form::x_cache, op_unmodelled_nop, op_id::dcbst},
    {M_X, X(31, 278), "dcbt", form::x_cache, op_unmodelled_nop, op_id::dcbt},
    {M_X, X(31, 246), "dcbtst", form::x_cache, op_unmodelled_nop, op_id::dcbtst},
    {M_X, X(31, 470), "dcbi", form::x_cache, op_unmodelled_nop, op_id::dcbi},
    {M_X, X(31, 982), "icbi", form::x_cache, op_icbi, op_id::icbi},
    {M_X, X(31, 1014), "dcbz", form::x_cache, op_dcbz, op_id::dcbz},
    // Storage management.
    {M_X, X(31, 274), "tlbiel", form::tlb_inval, op_tlbiel, op_id::tlbiel},
    {M_X, X(31, 306), "tlbie", form::tlb_inval, op_tlbie, op_id::tlbie},
    {M_X, X(31, 566), "tlbsync", form::none, op_sync, op_id::tlbsync},
    {M_X, X(31, 402), "slbmte", form::slb_write, op_slbmte, op_id::slbmte},
    {M_X, X(31, 915), "slbmfee", form::slb_read, op_slbmfee, op_id::slbmfee},
    {M_X, X(31, 851), "slbmfev", form::slb_read, op_slbmfev, op_id::slbmfev},
    {M_X, X(31, 498), "slbia", form::none, op_slbia, op_id::slbia},
    {M_X, X(31, 434), "slbie", form::slb_inval, op_slbie, op_id::slbie},
    // System.
    {M_X, X(31, 598), "sync", form::none, op_sync, op_id::sync},
    {M_X, X(31, 854), "eieio", form::none, op_sync, op_id::eieio},
    {M_X, X(19, 150), "isync", form::none, op_isync, op_id::isync},
    {M_X, X(31, 339), "mfspr", form::spr_read, op_mfspr, op_id::mfspr},
    {M_X, X(31, 467), "mtspr", form::spr_write, op_mtspr, op_id::mtspr},
    {M_X, X(31, 371), "mftb", form::spr_read, op_mftb, op_id::mftb},
    {M_X, X(31, 83), "mfmsr", form::msr_read, op_mfmsr, op_id::mfmsr},
    {M_X, X(31, 178), "mtmsrd", form::msr_write, op_mtmsrd, op_id::mtmsrd},
    {M_X, X(31, 146), "mtmsr", form::msr_write, op_mtmsr, op_id::mtmsr},
    {M_X, X(19, 18), "rfid", form::none, op_rfid, op_id::rfid},
    {M_X, X(19, 274), "hrfid", form::none, op_hrfid, op_id::hrfid},
    {0xfc000002u, P(17) | 2, "sc", form::none, op_sc, op_id::sc},
    {M_X, X(31, 4), "tw", form::trap_reg, op_tw, op_id::tw},
    {M_PRIMARY, P(3), "twi", form::trap_imm, op_twi, op_id::twi},
    {M_X, X(31, 68), "td", form::trap_reg, op_td, op_id::td},
    {M_PRIMARY, P(2), "tdi", form::trap_imm, op_tdi, op_id::tdi},
    {M_PRIMARY, HOST_CALL, "hostcall", form::host_call, op_hostcall, op_id::hostcall},
};

// Decode looks up the primary opcode, then, where its entries need it, the low eleven bits (the extended opcode and Rc): a
// list of the entries that can match, checked against their full masks. Small, since every block built and every trace compiled
// goes through it for each instruction: 64 lists, a table of 4 KB for each primary opcode with extended ones, and the lists'
// masks beside each other.
struct lookup_t {
    struct can {
        u32 mask, match;
        const op_entry *entry; // (null: the list's end)
    };
    static constexpr u16 SPLIT = 0xffff;
    std::array<u16, 64> whole{}, split{}; // by primary opcode: its list, or SPLIT and which table
    std::vector<std::array<u16, 2048>> tables;
    std::vector<can> lists;
    lookup_t() {
        auto cells = std::make_unique<std::array<std::array<std::vector<const op_entry *>, 2048>, 64>>();
        for (const op_entry &e : table) add(*cells, e);
        // The vector unit's table (ppc_vmx.cpp), after this one: its own order decides within it.
        for (size_t i = 0; i < vmx::table_size; ++i) add(*cells, vmx::table[i]);
        std::map<std::vector<const op_entry *>, u16> made;
        const auto list = [&](const std::vector<const op_entry *> &v) {
            const auto [it, fresh] = made.try_emplace(v, static_cast<u16>(lists.size()));
            if (fresh) {
                for (const op_entry *e : v) lists.push_back({e->mask, e->match, e});
                lists.push_back({0, 0, nullptr});
            }
            return it->second;
        };
        for (u32 p = 0; p < 64; ++p) {
            const auto &of = (*cells)[p];
            if (std::all_of(of.begin(), of.end(), [&](const auto &v) { return v == of[0]; })) {
                whole[p] = list(of[0]);
                continue;
            }
            whole[p] = SPLIT, split[p] = static_cast<u16>(tables.size());
            auto &t = tables.emplace_back();
            for (u32 low = 0; low < 2048; ++low) t[low] = list(of[low]);
        }
    }
    [[nodiscard]] const op_entry *find(u32 op) const {
        u16 at = whole[op >> 26];
        if (at == SPLIT) at = tables[split[op >> 26]][op & 0x7ff];
        for (const can *c = &lists[at];; ++c)
            if ((op & c->mask) == c->match) return c->entry; // (the end's masks match anything)
    }
    static void add(std::array<std::array<std::vector<const op_entry *>, 2048>, 64> &cells, const op_entry &e) {
        // Its id names it (ppc_op_ids.h is generated from these tables: run tools/ppc_op_ids.py
        // after changing one).
        const auto at = static_cast<size_t>(e.id);
        if (at == 0 || at >= static_cast<size_t>(op_id::count) || std::strcmp(op_id_names[at], e.name) != 0) {
            std::fprintf(stderr, "[ppc] decoder entry %s has id %zu (%s): run tools/ppc_op_ids.py\n", e.name, at,
                         at < static_cast<size_t>(op_id::count) ? op_id_names[at] : "?");
            std::abort();
        }
        const u32 primary = e.match >> 26;
        for (u32 low = 0; low < 2048; ++low) {
            const u32 probe = (primary << 26) | low;
            if (((probe ^ e.match) & e.mask & 0x7ffu) == 0) cells[primary][low].push_back(&e);
        }
    }
};
const lookup_t &lookup() {
    static const lookup_t built;
    return built;
}

} // namespace

bool run_host_call(core &c, u32 op, u64 cia, u64 &cycles) {
    c.cia = cia;
    c.regs.pc = c.next_address(cia + 4);
    cycles = 0;
    if (c.mem.host_call && c.mem.host_call(c.mem.ctx, c, op & 0x03ffffffu, cycles)) return true;
    c.regs.pc = cia;
    return false;
}

bool strong_order() {
    static const bool on = test_env("XBOX360_STRONG_ORDER") && test_env("XBOX360_STRONG_ORDER")[0] == '1';
    return on;
}

int reserve_check() {
    static const int mode = [] {
        const char *v = test_env("XBOX360_RESERVE_CHECK");
        return v && *v >= '1' && *v <= '2' ? *v - '0' : 0;
    }();
    return mode;
}

const op_entry *decode(u32 op) {
    return lookup().find(op);
}

} // namespace PPC
