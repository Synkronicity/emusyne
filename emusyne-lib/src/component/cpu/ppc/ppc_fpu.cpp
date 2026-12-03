#include <bit>
#include <cfenv>
#include <cfloat>
#include <cmath>

#include "helpers/report_unmodelled.h"
#include "ppc_fpu.h"

// The floating-point processor (Book I chapter 4), at the accuracy a JIT gets from one or two host
// instructions per guest instruction. The Xbox 360 has three 3.2 GHz cores' FPUs to keep up with,
// and Xenia runs titles at this accuracy (2026-12-02: its UpdateFPSCR writes no status at all;
// its single-precision results are rounded twice; its estimates and NaNs are the host's). The
// exact version, with every FPSCR status bit, single rounding through round to odd and Book I's
// NaN rules, is in the history (commit "PPC: the floating-point unit").
//
// - Results are the host's IEEE double arithmetic in FPSCR[RN]'s rounding mode. A single-precision
//   result is the double result rounded to single: rounded twice, so it can differ in its last
//   bit where the double result falls on a single's halfway point.
// - NaNs are the host's: which operand's NaN propagates, and the default NaN.
// - The FPSCR's controls are modes: RN rounds, NI flushes denormal results to zero (as Xenia's
//   flush-to-zero; inputs are not flushed). Its status bits (FX to FI, FPRF) are not computed:
//   they hold what software writes, except FPCC, which the compares set. So no exception is
//   ever raised: a write that enables one is reported.
// - Load and store single convert as the host does (an SNaN comes out quieted).
// - fctiw[z] and fctid[z] saturate as Book I says; fres and frsqrte are the host's reciprocal and
//   reciprocal square root, not the hardware's estimates.
// - Where Book I leaves bits undefined, the choice is Xenia's: fctiw's upper word is the sign
//   extension of its result, except a NaN's 0x80000000 has 0 above it; mffs's upper word is 0.
//
// A rounding mode other than nearest is set on the host around each operation here; a JIT sets
// it once, when the FPSCR changes.
#pragma STDC FENV_ACCESS ON

namespace PPC::fp {
namespace {

// FPSCR bits, as a 32-bit register (Book I Figure 27, bit 0 the most significant).
constexpr u32 FX = 1u << 31, FEX = 1u << 30, VX = 1u << 29, OX = 1u << 28, UX = 1u << 27, ZX = 1u << 26,
              XX = 1u << 25, FPCC = 0xfu << 12, VE = 1u << 7, OE = 1u << 6, UE = 1u << 5, ZE = 1u << 4, XE = 1u << 3,
              NI = 1u << 2, RN = 3u;
constexpr u32 VX_ALL = 0x01f80700u;               // VXSNAN, VXISI, VXIDI, VXZDZ, VXIMZ, VXVC, VXSOFT, VXSQRT, VXCVI
constexpr u32 EXCEPTION_BITS = OX | UX | ZX | XX | VX_ALL;
constexpr u32 ENABLES = VE | OE | UE | ZE | XE;

constexpr u64 SIGN = 1ull << 63, ABS = ~SIGN, EXP = 0x7ff0000000000000ull;

inline u32 frt(u32 op) { return (op >> 21) & 31; }
inline u32 fra(u32 op) { return (op >> 16) & 31; }
inline u32 frb(u32 op) { return (op >> 11) & 31; }
inline u32 frc(u32 op) { return (op >> 6) & 31; }
inline bool rc(u32 op) { return op & 1; }
inline u64 simm(u32 op) { return static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xffff))); }

inline bool is_nan(u64 x) { return (x & ABS) > EXP; }
inline bool is_zero(u64 x) { return !(x & ABS); }
inline bool negative(u64 x) { return (x & SIGN) != 0; }
inline double as_double(u64 x) { return std::bit_cast<double>(x); }
inline u64 bits(double d) { return std::bit_cast<u64>(d); }

// MSR[FP] clear: the Floating-Point Unavailable interrupt (0x800), the instruction not run.
bool available(core &c) {
    if (c.regs.msr & MSR_FP) return true;
    c.interrupt(VEC_FP_UNAVAILABLE, c.cia, 0);
    return false;
}

// CR1 for a record form: FX, FEX, VX, OX as the FPSCR holds them.
void record(core &c, u32 op) {
    if (rc(op)) c.regs.crf[1] = static_cast<u8>(c.regs.fpscr >> 28);
}

// op() in FPSCR[RN]'s rounding mode; round to nearest, the host's own, costs nothing.
template <class F> double in_mode(u32 f, F op) {
    if (!(f & RN)) return op();
    static constexpr int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    std::fesetround(modes[f & RN]);
    const double r = op();
    std::fesetround(FE_TONEAREST);
    return r;
}

// FPSCR[NI]: a denormal result becomes a zero of its sign (judged in the result's precision).
u64 flush(u64 x, bool single, u32 f) {
    if (!(f & NI) || is_zero(x) || is_nan(x)) return x;
    const bool denormal = single ? std::fabs(as_double(x)) < FLT_MIN : (x & EXP) == 0;
    return denormal ? x & SIGN : x;
}

double to_single(double v) { return static_cast<double>(static_cast<float>(v)); }

// The FPSCR's own instructions: FEX and VX are summaries, never written directly; an enabled
// exception is not modelled, so a write that enables one says so.
void summarise(u32 &f) {
    f &= ~(VX | FEX);
    if (f & VX_ALL) f |= VX;
    if (((f & VX) && (f & VE)) || ((f & OX) && (f & OE)) || ((f & UX) && (f & UE)) || ((f & ZX) && (f & ZE)) ||
        ((f & XX) && (f & XE)))
        f |= FEX;
    if (f & ENABLES)
        report_unmodelled("ppc FPU", "an FPSCR exception enable set: floating-point exceptions are not detected, none is raised", f & ENABLES);
}

enum class kind : u8 { add, sub, mul, div, sqrt, madd, msub, res, rsqrte };

double evaluate(kind k, double a, double b, double c) {
    switch (k) {
        case kind::add: return a + b;
        case kind::sub: return a - b;
        case kind::mul: return a * c;
        case kind::div: return a / b;
        case kind::sqrt: return std::sqrt(b);
        case kind::madd: return std::fma(a, c, b);
        case kind::msub: return std::fma(a, c, -b);
        case kind::res: return 1.0 / b;
        case kind::rsqrte: return 1.0 / std::sqrt(b);
    }
    return 0;
}

void arith(core &c, u32 op, kind k, bool single, bool negate) {
    if (!available(c)) return;
    const u32 f = c.regs.fpscr;
    const double a = as_double(c.regs.fpr[fra(op)]), b = as_double(c.regs.fpr[frb(op)]),
                 cc = as_double(c.regs.fpr[frc(op)]);
    u64 r = bits(in_mode(f, [&] {
        const double v = evaluate(k, a, b, cc);
        return single ? to_single(v) : v;
    }));
    // The negative multiply-adds negate the rounded result; a NaN keeps its sign (Book I fnmadd).
    if (negate && !is_nan(r)) r ^= SIGN;
    c.regs.fpr[frt(op)] = flush(r, single, f);
    record(c, op);
}

u64 ea_mode(const core &c, u64 ea) { return c.mode64() ? ea : (ea & 0xffffffffull); }
u64 d_ea(const core &c, u32 op) { return (fra(op) ? c.regs.gpr[fra(op)] : 0) + simm(op); }
u64 x_ea(const core &c, u32 op) { return (fra(op) ? c.regs.gpr[fra(op)] : 0) + c.regs.gpr[frb(op)]; }

void load_single(core &c, u32 op, u64 ea) {
    const float s = std::bit_cast<float>(static_cast<u32>(c.read(ea_mode(c, ea), 4)));
    c.regs.fpr[frt(op)] = bits(static_cast<double>(s));
}
void load_double(core &c, u32 op, u64 ea) { c.regs.fpr[frt(op)] = c.read(ea_mode(c, ea), 8); }
void store_single(core &c, u32 op, u64 ea) {
    const double d = as_double(c.regs.fpr[frt(op)]);
    const float s = static_cast<float>(in_mode(c.regs.fpscr, [&] { return to_single(d); }));
    c.write(ea_mode(c, ea), 4, std::bit_cast<u32>(s));
}
void store_double(core &c, u32 op, u64 ea) { c.write(ea_mode(c, ea), 8, c.regs.fpr[frt(op)]); }

void to_integer(core &c, u32 op, bool word, bool toward_zero) {
    if (!available(c)) return;
    const u64 B = c.regs.fpr[frb(op)];
    u64 result;
    if (is_nan(B)) {
        result = word ? 0x80000000ull : SIGN;
    } else {
        const double b = as_double(B);
        const double v = in_mode(toward_zero ? 1u : c.regs.fpscr, [&] { return std::nearbyint(b); });
        if (word ? v > 2147483647.0 : v >= 9223372036854775808.0)
            result = word ? 0x7fffffffull : ~SIGN;
        else if (word ? v < -2147483648.0 : v < -9223372036854775808.0)
            result = word ? 0xffffffff80000000ull : SIGN;
        else
            result = word ? static_cast<u64>(static_cast<i64>(static_cast<i32>(v))) : static_cast<u64>(static_cast<i64>(v));
    }
    c.regs.fpr[frt(op)] = result;
    record(c, op);
}

} // namespace

// ---- Loads and stores ----

void op_lfs(core &c, u32 op) {
    if (available(c)) load_single(c, op, d_ea(c, op));
}
void op_lfsu(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + simm(op);
    load_single(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_lfsx(core &c, u32 op) {
    if (available(c)) load_single(c, op, x_ea(c, op));
}
void op_lfsux(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + c.regs.gpr[frb(op)];
    load_single(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_lfd(core &c, u32 op) {
    if (available(c)) load_double(c, op, d_ea(c, op));
}
void op_lfdu(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + simm(op);
    load_double(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_lfdx(core &c, u32 op) {
    if (available(c)) load_double(c, op, x_ea(c, op));
}
void op_lfdux(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + c.regs.gpr[frb(op)];
    load_double(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_stfs(core &c, u32 op) {
    if (available(c)) store_single(c, op, d_ea(c, op));
}
void op_stfsu(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + simm(op);
    store_single(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_stfsx(core &c, u32 op) {
    if (available(c)) store_single(c, op, x_ea(c, op));
}
void op_stfsux(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + c.regs.gpr[frb(op)];
    store_single(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_stfd(core &c, u32 op) {
    if (available(c)) store_double(c, op, d_ea(c, op));
}
void op_stfdu(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + simm(op);
    store_double(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
void op_stfdx(core &c, u32 op) {
    if (available(c)) store_double(c, op, x_ea(c, op));
}
void op_stfdux(core &c, u32 op) {
    if (!available(c)) return;
    const u64 ea = c.regs.gpr[fra(op)] + c.regs.gpr[frb(op)];
    store_double(c, op, ea);
    c.regs.gpr[fra(op)] = ea;
}
// The low word of FRS, as it is.
void op_stfiwx(core &c, u32 op) {
    if (available(c)) c.write(ea_mode(c, x_ea(c, op)), 4, c.regs.fpr[frt(op)] & 0xffffffffull);
}

// ---- Moves: the sign bit alone ----

namespace {
void move(core &c, u32 op, u64 value) {
    c.regs.fpr[frt(op)] = value;
    record(c, op);
}
} // namespace
void op_fmr(core &c, u32 op) {
    if (available(c)) move(c, op, c.regs.fpr[frb(op)]);
}
void op_fneg(core &c, u32 op) {
    if (available(c)) move(c, op, c.regs.fpr[frb(op)] ^ SIGN);
}
void op_fabs(core &c, u32 op) {
    if (available(c)) move(c, op, c.regs.fpr[frb(op)] & ABS);
}
void op_fnabs(core &c, u32 op) {
    if (available(c)) move(c, op, c.regs.fpr[frb(op)] | SIGN);
}
// FRA >= 0 (a NaN is not; -0 is): FRC, else FRB.
void op_fsel(core &c, u32 op) {
    if (!available(c)) return;
    const u64 A = c.regs.fpr[fra(op)];
    move(c, op, !is_nan(A) && (is_zero(A) || !negative(A)) ? c.regs.fpr[frc(op)] : c.regs.fpr[frb(op)]);
}

// ---- Arithmetic ----

void op_fadd(core &c, u32 op) { arith(c, op, kind::add, false, false); }
void op_fadds(core &c, u32 op) { arith(c, op, kind::add, true, false); }
void op_fsub(core &c, u32 op) { arith(c, op, kind::sub, false, false); }
void op_fsubs(core &c, u32 op) { arith(c, op, kind::sub, true, false); }
void op_fmul(core &c, u32 op) { arith(c, op, kind::mul, false, false); }
void op_fmuls(core &c, u32 op) { arith(c, op, kind::mul, true, false); }
void op_fdiv(core &c, u32 op) { arith(c, op, kind::div, false, false); }
void op_fdivs(core &c, u32 op) { arith(c, op, kind::div, true, false); }
void op_fsqrt(core &c, u32 op) { arith(c, op, kind::sqrt, false, false); }
void op_fsqrts(core &c, u32 op) { arith(c, op, kind::sqrt, true, false); }
void op_fres(core &c, u32 op) { arith(c, op, kind::res, true, false); }
void op_frsqrte(core &c, u32 op) { arith(c, op, kind::rsqrte, false, false); }
void op_fmadd(core &c, u32 op) { arith(c, op, kind::madd, false, false); }
void op_fmadds(core &c, u32 op) { arith(c, op, kind::madd, true, false); }
void op_fmsub(core &c, u32 op) { arith(c, op, kind::msub, false, false); }
void op_fmsubs(core &c, u32 op) { arith(c, op, kind::msub, true, false); }
void op_fnmadd(core &c, u32 op) { arith(c, op, kind::madd, false, true); }
void op_fnmadds(core &c, u32 op) { arith(c, op, kind::madd, true, true); }
void op_fnmsub(core &c, u32 op) { arith(c, op, kind::msub, false, true); }
void op_fnmsubs(core &c, u32 op) { arith(c, op, kind::msub, true, true); }

// ---- Rounding and conversion ----

void op_frsp(core &c, u32 op) {
    if (!available(c)) return;
    const u32 f = c.regs.fpscr;
    const double b = as_double(c.regs.fpr[frb(op)]);
    c.regs.fpr[frt(op)] = flush(bits(in_mode(f, [&] { return to_single(b); })), true, f);
    record(c, op);
}
void op_fctiw(core &c, u32 op) { to_integer(c, op, true, false); }
void op_fctiwz(core &c, u32 op) { to_integer(c, op, true, true); }
void op_fctid(core &c, u32 op) { to_integer(c, op, false, false); }
void op_fctidz(core &c, u32 op) { to_integer(c, op, false, true); }
void op_fcfid(core &c, u32 op) {
    if (!available(c)) return;
    const i64 v = static_cast<i64>(c.regs.fpr[frb(op)]);
    c.regs.fpr[frt(op)] = bits(in_mode(c.regs.fpscr, [&] { return static_cast<double>(v); }));
    record(c, op);
}

// ---- Compares: CR field BF and FPCC ----

namespace {
void compare(core &c, u32 op) {
    if (!available(c)) return;
    const u64 A = c.regs.fpr[fra(op)], B = c.regs.fpr[frb(op)];
    u32 cc = 1;
    if (!is_nan(A) && !is_nan(B)) {
        const double a = as_double(A), b = as_double(B);
        cc = a < b ? 8 : a > b ? 4 : 2;
    }
    c.regs.crf[(op >> 23) & 7] = static_cast<u8>(cc);
    c.regs.fpscr = (c.regs.fpscr & ~FPCC) | (cc << 12);
}
} // namespace
void op_fcmpu(core &c, u32 op) { compare(c, op); }
void op_fcmpo(core &c, u32 op) { compare(c, op); }

// ---- The FPSCR ----

void op_mffs(core &c, u32 op) {
    if (!available(c)) return;
    c.regs.fpr[frt(op)] = c.regs.fpscr;
    record(c, op);
}
// FPSCR field BFA to CR field BF; the exception bits copied (and FX) are cleared.
void op_mcrfs(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 shift = 4 * (7 - ((op >> 18) & 7));
    c.regs.crf[(op >> 23) & 7] = static_cast<u8>((f >> shift) & 0xf);
    f &= ~((0xfu << shift) & (EXCEPTION_BITS | FX));
    summarise(f);
}
void op_mtfsfi(core &c, u32 op) {
    if (!available(c)) return;
    if ((op >> 16) & 1) {
        c.stop("mtfsfi with W=1 (a later architecture's second FPSCR word): not modelled");
        return;
    }
    u32 &f = c.regs.fpscr;
    const u32 shift = 4 * (7 - ((op >> 23) & 7));
    f = (f & ~(0xfu << shift)) | (((op >> 12) & 0xf) << shift);
    summarise(f);
    record(c, op);
}
void op_mtfsf(core &c, u32 op) {
    if (!available(c)) return;
    if (((op >> 25) & 1) || ((op >> 16) & 1)) {
        c.stop("mtfsf with L or W set (a later architecture's forms): not modelled");
        return;
    }
    u32 &f = c.regs.fpscr;
    const u32 flm = (op >> 17) & 0xff;
    u32 mask = 0;
    for (u32 i = 0; i < 8; ++i)
        if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
    f = (f & ~mask) | (static_cast<u32>(c.regs.fpr[frb(op)]) & mask);
    summarise(f);
    record(c, op);
}
// FEX and VX (bits 1, 2) cannot be set or cleared directly; setting an exception bit sets FX.
void op_mtfsb0(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 bit = 1u << (31 - ((op >> 21) & 31));
    if (!(bit & (FEX | VX))) f &= ~bit;
    summarise(f);
    record(c, op);
}
void op_mtfsb1(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 bit = 1u << (31 - ((op >> 21) & 31));
    if (!(bit & (FEX | VX))) {
        if ((bit & EXCEPTION_BITS) && !(f & bit)) f |= FX;
        f |= bit;
    }
    summarise(f);
    record(c, op);
}

} // namespace PPC::fp
