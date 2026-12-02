#include <bit>
#include <cfenv>
#include <cfloat>
#include <cmath>

#include "helpers/report_unmodelled.h"
#include "ppc_fpu.h"

// The floating-point processor (Book I chapter 4).
//
// The host's IEEE arithmetic computes every result, under its floating-point environment: the
// rounding mode set from FPSCR[RN] and the exception flags read back. Each operation runs twice,
// once rounded toward zero and once in FPSCR[RN]'s mode. The truncated result gives what the
// FPSCR needs and the host does not report:
//   FR, the fraction incremented in rounding: the rounded magnitude above the truncated one;
//   underflow's "tiny", detected before rounding (Book I 4.4.4): the truncated magnitude below
//   the format's smallest normal number. Underflow (UX) is tiny with loss of accuracy (inexact).
// A single-precision result is rounded once, correctly: the double result rounded toward zero,
// its last bit set where it was inexact (round to odd), then rounded to single in FPSCR[RN]'s
// mode; 53 bits are more than 24 + 2, which round to odd needs.
//
// Operands are classified here, not by the host: NaN operands propagate as Book I orders them
// (FRA, then FRB, then FRC, quieted; frsp clears the low 29 bits), invalid operations give the
// default QNaN 0x7FF8000000000000, and the host never sees a NaN.
//
// Where Book I leaves bits undefined, the choice is Xenia's (its emitters and tests): fctiw[z]'s
// upper word is the sign extension of its result, except a NaN's 0x80000000 has 0 above it;
// mffs's upper word is 0; fres and frsqrte return the exact reciprocal (square root), not the
// hardware's estimate. Not modelled, and stopping: an enabled overflow or underflow (their
// scaled results), the non-IEEE mode's flushes (reported, computed as IEEE), mtfsf's L and W.
#pragma STDC FENV_ACCESS ON

namespace PPC::fp {
namespace {

// FPSCR bits, as a 32-bit register (Book I Figure 27, bit 0 the most significant).
constexpr u32 FX = 1u << 31, FEX = 1u << 30, VX = 1u << 29, OX = 1u << 28, UX = 1u << 27, ZX = 1u << 26,
              XX = 1u << 25, VXSNAN = 1u << 24, VXISI = 1u << 23, VXIDI = 1u << 22, VXZDZ = 1u << 21,
              VXIMZ = 1u << 20, VXVC = 1u << 19, FR = 1u << 18, FI = 1u << 17, FPRF = 0x1fu << 12,
              FPCC = 0xfu << 12, VXSOFT = 1u << 10, VXSQRT = 1u << 9, VXCVI = 1u << 8, VE = 1u << 7,
              OE = 1u << 6, UE = 1u << 5, ZE = 1u << 4, XE = 1u << 3, NI = 1u << 2, RN = 3u;
constexpr u32 VX_ALL = VXSNAN | VXISI | VXIDI | VXZDZ | VXIMZ | VXVC | VXSOFT | VXSQRT | VXCVI;
// The exception bits: an instruction that sets one of them from 0 sets FX.
constexpr u32 EXCEPTION_BITS = OX | UX | ZX | XX | VX_ALL;

constexpr u64 SIGN = 1ull << 63, ABS = ~SIGN, EXP = 0x7ff0000000000000ull, QUIET = 1ull << 51;
constexpr u64 FRACTION = (1ull << 52) - 1;
constexpr u64 DEFAULT_NAN = 0x7ff8000000000000ull;
// SRR1 bit 43: a Program interrupt for a floating-point enabled exception (Book III 5.5.9).
constexpr u64 SRR1_FP_ENABLED = 1ull << 20;

inline u32 frt(u32 op) { return (op >> 21) & 31; }
inline u32 fra(u32 op) { return (op >> 16) & 31; }
inline u32 frb(u32 op) { return (op >> 11) & 31; }
inline u32 frc(u32 op) { return (op >> 6) & 31; }
inline bool rc(u32 op) { return op & 1; }
inline u64 simm(u32 op) { return static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xffff))); }

inline bool is_nan(u64 x) { return (x & ABS) > EXP; }
inline bool is_snan(u64 x) { return is_nan(x) && !(x & QUIET); }
inline bool is_inf(u64 x) { return (x & ABS) == EXP; }
inline bool is_zero(u64 x) { return !(x & ABS); }
inline bool negative(u64 x) { return (x & SIGN) != 0; }
inline double as_double(u64 x) { return std::bit_cast<double>(x); }
inline u64 bits(double d) { return std::bit_cast<u64>(d); }

// ---- Availability, summaries and the enabled-exception interrupt ----

// MSR[FP] clear: the Floating-Point Unavailable interrupt (0x800), the instruction not run.
bool available(core &c) {
    if (c.regs.msr & MSR_FP) return true;
    c.interrupt(VEC_FP_UNAVAILABLE, c.cia, 0);
    return false;
}

// VX is the OR of the invalid-operation bits, FEX of the exception bits each enable bit allows.
void summarise(u32 &f) {
    f &= ~(VX | FEX);
    if (f & VX_ALL) f |= VX;
    if (((f & VX) && (f & VE)) || ((f & OX) && (f & OE)) || ((f & UX) && (f & UE)) || ((f & ZX) && (f & ZE)) ||
        ((f & XX) && (f & XE)))
        f |= FEX;
}
// An instruction's exceptions, by the usual rule: FX set where one of them was 0.
void signal(u32 &f, u32 exc) {
    if (exc & ~f & EXCEPTION_BITS) f |= FX;
    f |= exc;
    summarise(f);
}
bool any_enabled(u32 f, u32 exc) {
    return ((exc & VX_ALL) && (f & VE)) || ((exc & OX) && (f & OE)) || ((exc & UX) && (f & UE)) ||
           ((exc & ZX) && (f & ZE)) || ((exc & XX) && (f & XE));
}

// The end of an instruction that may change the FPSCR: CR1 for a record form (FX, FEX, VX, OX),
// and the Program interrupt where it raised an enabled exception (or set FEX) with MSR[FE0,FE1]
// not 0. The imprecise modes are taken precisely, at the instruction (reported).
void finish(core &c, u32 op, u32 before, u32 exc) {
    const u32 f = c.regs.fpscr;
    if (rc(op)) c.regs.crf[1] = static_cast<u8>(f >> 28);
    const u64 fe = c.regs.msr & (MSR_FE0 | MSR_FE1);
    if (!fe || !(f & FEX) || ((before & FEX) && !any_enabled(f, exc))) return;
    if (fe != (MSR_FE0 | MSR_FE1))
        report_unmodelled("ppc FPU", "an imprecise floating-point exception mode (MSR[FE0,FE1]): the interrupt is taken precisely");
    c.interrupt(VEC_PROGRAM, c.cia, SRR1_FP_ENABLED);
}

// FPRF for a result (Book I Figure 28), its class judged in the result's own format.
u32 result_class(u64 x, bool single) {
    const bool neg = negative(x);
    if (is_nan(x)) return 0x11;
    if (is_inf(x)) return neg ? 0x09 : 0x05;
    if (is_zero(x)) return neg ? 0x12 : 0x02;
    const bool denormal = single ? std::fabs(as_double(x)) < FLT_MIN : (x & EXP) == 0;
    if (denormal) return neg ? 0x18 : 0x14;
    return neg ? 0x08 : 0x04;
}

// The common end of an arithmetic, rounding or conversion instruction. An enabled invalid
// operation or zero divide leaves the target and FPRF as they were, with FR and FI 0 (Book I
// 4.4.1.2, 4.4.2.2).
void commit(core &c, u32 op, u32 before, u32 exc, u64 result, bool single, bool fr, bool fi, bool set_class = true) {
    u32 &f = c.regs.fpscr;
    const bool suppress = ((exc & VX_ALL) && (f & VE)) || ((exc & ZX) && (f & ZE));
    signal(f, exc);
    if (suppress) {
        f &= ~(FR | FI);
    } else {
        c.regs.fpr[frt(op)] = result;
        f = (f & ~(FR | FI)) | (fr ? FR : 0) | (fi ? FI : 0);
        if (set_class) f = (f & ~FPRF) | (result_class(result, single) << 12);
    }
    finish(c, op, before, exc);
}

void non_ieee_check(u32 f) {
    if (f & NI) report_unmodelled("ppc FPU", "non-IEEE mode (FPSCR[NI]) set: computed as in IEEE mode");
}

// ---- The host's arithmetic ----

enum class kind : u8 { add, sub, mul, div, sqrt, madd, msub, res, rsqrte };

int host_mode(u32 f) {
    static constexpr int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    return modes[f & RN];
}

struct host_t {
    double v;
    int flags;
};

// One operation in a rounding mode, with the exception flags it raised. The host's mode is put
// back to round to nearest after.
[[gnu::noinline]] host_t evaluate(kind k, double a, double b, double c, int mode) {
    std::fesetround(mode);
    std::feclearexcept(FE_ALL_EXCEPT);
    double v = 0;
    switch (k) {
        case kind::add: v = a + b; break;
        case kind::sub: v = a - b; break;
        case kind::mul: v = a * c; break;
        case kind::div: v = a / b; break;
        case kind::sqrt: v = std::sqrt(b); break;
        case kind::madd: v = std::fma(a, c, b); break;
        case kind::msub: v = std::fma(a, c, -b); break;
        case kind::res: v = 1.0 / b; break;
        case kind::rsqrte: v = 1.0 / std::sqrt(b); break;
    }
    const int flags = std::fetestexcept(FE_ALL_EXCEPT);
    std::fesetround(FE_TONEAREST);
    return {v, flags};
}
// A double rounded to single in a mode, widened back.
[[gnu::noinline]] host_t narrow(double d, int mode) {
    std::fesetround(mode);
    std::feclearexcept(FE_ALL_EXCEPT);
    const float s = static_cast<float>(d);
    const int flags = std::fetestexcept(FE_ALL_EXCEPT);
    std::fesetround(FE_TONEAREST);
    return {static_cast<double>(s), flags};
}
// A double rounded to an integral value in a mode.
[[gnu::noinline]] double integral(double d, int mode) {
    std::fesetround(mode);
    const double r = std::nearbyint(d);
    std::fesetround(FE_TONEAREST);
    return r;
}
// A 64-bit integer converted to double in a mode.
[[gnu::noinline]] host_t from_integer(i64 v, int mode) {
    std::fesetround(mode);
    std::feclearexcept(FE_ALL_EXCEPT);
    const double d = static_cast<double>(v);
    const int flags = std::fetestexcept(FE_ALL_EXCEPT);
    std::fesetround(FE_TONEAREST);
    return {d, flags};
}

struct rounded {
    u64 bits;
    bool inexact, overflow, tiny, fr;
};

// An operation on numbers and infinities (no NaN, no invalid operation), rounded to the target
// precision in FPSCR[RN]'s mode.
rounded round_op(kind k, double a, double b, double c, u32 f, bool single) {
    const host_t z = evaluate(k, a, b, c, FE_TOWARDZERO);
    const bool z_inexact = (z.flags & FE_INEXACT) != 0;
    const bool nonzero = z.v != 0.0 || z_inexact;
    rounded r{};
    if (!single) {
        const host_t n = evaluate(k, a, b, c, host_mode(f));
        r.bits = bits(n.v);
        r.inexact = (n.flags & FE_INEXACT) != 0;
        r.overflow = (n.flags & FE_OVERFLOW) != 0;
        r.fr = r.inexact && (r.bits & ABS) != (bits(z.v) & ABS);
        r.tiny = nonzero && std::fabs(z.v) < DBL_MIN;
        return r;
    }
    u64 odd = bits(z.v);
    if (z_inexact && !is_inf(odd)) odd |= 1;
    const host_t n = narrow(as_double(odd), host_mode(f));
    const host_t t = narrow(z.v, FE_TOWARDZERO);
    r.bits = bits(n.v);
    r.inexact = (n.flags & FE_INEXACT) != 0;
    r.overflow = (n.flags & FE_OVERFLOW) != 0;
    r.fr = r.inexact && (r.bits & ABS) != (bits(t.v) & ABS);
    r.tiny = nonzero && std::fabs(z.v) < FLT_MIN;
    return r;
}

// Overflow and underflow with their exceptions enabled deliver a scaled result, which is not
// modelled: the machine stops.
bool scaled_result(core &c, const rounded &r, u32 f) {
    if (r.overflow && (f & OE)) {
        c.stop("floating-point overflow with its exception enabled (FPSCR[OE]): the scaled result is not modelled");
        return true;
    }
    if (r.tiny && (f & UE)) {
        c.stop("floating-point underflow with its exception enabled (FPSCR[UE]): the scaled result is not modelled");
        return true;
    }
    return false;
}

// ---- Arithmetic ----

void arith(core &c, u32 op, kind k, bool single, bool negate) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    non_ieee_check(f);
    const u64 A = c.regs.fpr[fra(op)], B = c.regs.fpr[frb(op)], C = c.regs.fpr[frc(op)];
    const bool use_a = k != kind::sqrt && k != kind::res && k != kind::rsqrte;
    const bool use_b = k != kind::mul;
    const bool use_c = k == kind::mul || k == kind::madd || k == kind::msub;
    const bool multiplies = use_c;
    u32 exc = 0;
    if ((use_a && is_snan(A)) || (use_b && is_snan(B)) || (use_c && is_snan(C))) exc |= VXSNAN;
    // A multiply-add's rules apply to its multiply first: infinity times zero is invalid whatever
    // the addend.
    if (multiplies && !is_nan(A) && !is_nan(C) && ((is_inf(A) && is_zero(C)) || (is_zero(A) && is_inf(C)))) exc |= VXIMZ;
    u64 result = 0;
    rounded r{};
    const u64 *nan = use_a && is_nan(A) ? &A : use_b && is_nan(B) ? &B : use_c && is_nan(C) ? &C : nullptr;
    if (nan) {
        result = *nan | QUIET;
    } else {
        switch (k) {
            case kind::add:
                if (is_inf(A) && is_inf(B) && negative(A) != negative(B)) exc |= VXISI;
                break;
            case kind::sub:
                if (is_inf(A) && is_inf(B) && negative(A) == negative(B)) exc |= VXISI;
                break;
            case kind::div:
                if (is_inf(A) && is_inf(B)) exc |= VXIDI;
                else if (is_zero(A) && is_zero(B)) exc |= VXZDZ;
                else if (is_zero(B) && !is_inf(A)) exc |= ZX;
                break;
            case kind::sqrt:
                if (negative(B) && !is_zero(B)) exc |= VXSQRT;
                break;
            case kind::res:
                if (is_zero(B)) exc |= ZX;
                break;
            case kind::rsqrte:
                if (negative(B) && !is_zero(B)) exc |= VXSQRT;
                else if (is_zero(B)) exc |= ZX;
                break;
            case kind::madd:
            case kind::msub:
                if (!(exc & VXIMZ) && (is_inf(A) || is_inf(C)) && is_inf(B)) {
                    const bool product_negative = negative(A) != negative(C);
                    const bool addend_negative = (k == kind::msub) != negative(B);
                    if (product_negative != addend_negative) exc |= VXISI;
                }
                break;
            default: break;
        }
        if (exc & VX_ALL) {
            result = DEFAULT_NAN;
        } else {
            if (k == kind::res || k == kind::rsqrte)
                report_unmodelled("ppc FPU", "fres/frsqrte: the exact reciprocal, not the hardware's estimate");
            r = round_op(k, as_double(A), as_double(B), as_double(C), f, single);
            if (scaled_result(c, r, f)) return;
            result = r.bits;
            if (negate) result ^= SIGN;
            if (r.overflow) exc |= OX;
            if (r.tiny && r.inexact) exc |= UX;
            if (r.inexact) exc |= XX;
        }
    }
    commit(c, op, before, exc, result, single, r.fr, r.inexact);
}

// ---- Load and store conversions (Book I 4.6.2, 4.6.3) ----

// Load Single: the single value in double format, exactly; a NaN keeps its bits (not quieted).
u64 single_to_double(u32 s) {
    const u64 sign = static_cast<u64>(s >> 31) << 63;
    const u32 e = (s >> 23) & 0xff, frac = s & 0x7fffff;
    if (e == 0xff) return sign | EXP | (static_cast<u64>(frac) << 29);
    if (e) return sign | (static_cast<u64>(e + 896) << 52) | (static_cast<u64>(frac) << 29);
    if (!frac) return sign;
    const int m = 31 - std::countl_zero(frac); // the leading bit; the value is frac x 2^-149
    return sign | (static_cast<u64>(m - 149 + 1023) << 52) | ((static_cast<u64>(frac) << (52 - m)) & FRACTION);
}

// Store Single: no rounding. A value in single's normal range (or zero, an infinity, a NaN)
// keeps its sign, the exponent's top bit and low seven bits and the fraction's top 23; one
// between 2^-149 and 2^-126 is denormalized by truncation. Smaller is undefined: its sign alone.
u32 double_to_single(u64 d) {
    const u32 e = static_cast<u32>(d >> 52) & 0x7ff;
    if (e > 896 || !(d & ABS))
        return static_cast<u32>((d >> 32) & 0xc0000000u) | static_cast<u32>((d >> 29) & 0x3fffffffu);
    const u32 sign = static_cast<u32>(d >> 63) << 31;
    if (e >= 874) {
        const u64 significand = (1ull << 52) | (d & FRACTION);
        const u32 shift = 29 + (-126 - (static_cast<i32>(e) - 1023));
        return sign | (static_cast<u32>(significand >> shift) & 0x7fffff);
    }
    report_unmodelled("ppc FPU", "a store single of a value below single's denormals (undefined): its sign alone");
    return sign;
}

u64 ea_mode(const core &c, u64 ea) { return c.mode64() ? ea : (ea & 0xffffffffull); }
u64 d_ea(const core &c, u32 op) { return (fra(op) ? c.regs.gpr[fra(op)] : 0) + simm(op); }
u64 x_ea(const core &c, u32 op) { return (fra(op) ? c.regs.gpr[fra(op)] : 0) + c.regs.gpr[frb(op)]; }

void load_single(core &c, u32 op, u64 ea) {
    c.regs.fpr[frt(op)] = single_to_double(static_cast<u32>(c.read(ea_mode(c, ea), 4)));
}
void load_double(core &c, u32 op, u64 ea) { c.regs.fpr[frt(op)] = c.read(ea_mode(c, ea), 8); }
void store_single(core &c, u32 op, u64 ea) { c.write(ea_mode(c, ea), 4, double_to_single(c.regs.fpr[frt(op)])); }
void store_double(core &c, u32 op, u64 ea) { c.write(ea_mode(c, ea), 8, c.regs.fpr[frt(op)]); }

// ---- Conversions ----

void to_integer(core &c, u32 op, bool word, bool toward_zero) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const u64 B = c.regs.fpr[frb(op)];
    u32 exc = 0;
    u64 result = 0;
    bool fr = false, fi = false;
    if (is_nan(B)) {
        exc |= VXCVI | (is_snan(B) ? VXSNAN : 0);
        result = word ? 0x80000000ull : SIGN;
    } else {
        const double b = as_double(B);
        const double v = integral(b, toward_zero ? FE_TOWARDZERO : host_mode(f));
        if (word ? v > 2147483647.0 : v >= 9223372036854775808.0) {
            exc |= VXCVI;
            result = word ? 0x7fffffffull : ~SIGN;
        } else if (word ? v < -2147483648.0 : v < -9223372036854775808.0) {
            exc |= VXCVI;
            result = word ? 0xffffffff80000000ull : SIGN;
        } else {
            result = word ? static_cast<u64>(static_cast<i64>(static_cast<i32>(v))) : static_cast<u64>(static_cast<i64>(v));
            if (v != b) {
                exc |= XX;
                fi = true;
                fr = std::fabs(v) > std::fabs(b);
            }
        }
    }
    // FPRF is undefined after a convert to integer (Book I 4.6.7): left as it was.
    commit(c, op, before, exc, result, false, fr, fi, false);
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

// ---- Moves: the sign bit alone, the FPSCR untouched ----

namespace {
void move(core &c, u32 op, u64 value) {
    c.regs.fpr[frt(op)] = value;
    if (rc(op)) c.regs.crf[1] = static_cast<u8>(c.regs.fpscr >> 28);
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
// FRA >= 0 (a NaN is not; -0 is): FRC, else FRB. No exception.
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
// The negative forms negate the rounded result; a NaN keeps its sign (Book I fnmadd).
void op_fnmadd(core &c, u32 op) { arith(c, op, kind::madd, false, true); }
void op_fnmadds(core &c, u32 op) { arith(c, op, kind::madd, true, true); }
void op_fnmsub(core &c, u32 op) { arith(c, op, kind::msub, false, true); }
void op_fnmsubs(core &c, u32 op) { arith(c, op, kind::msub, true, true); }

// ---- Rounding and conversion ----

void op_frsp(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    non_ieee_check(f);
    const u64 B = c.regs.fpr[frb(op)];
    u32 exc = 0;
    if (is_nan(B)) {
        if (is_snan(B)) exc |= VXSNAN;
        commit(c, op, before, exc, (B | QUIET) & ~0x1fffffffull, true, false, false);
        return;
    }
    const host_t n = narrow(as_double(B), host_mode(f));
    const host_t t = narrow(as_double(B), FE_TOWARDZERO);
    rounded r{bits(n.v), (n.flags & FE_INEXACT) != 0, (n.flags & FE_OVERFLOW) != 0,
              !is_zero(B) && std::fabs(as_double(B)) < FLT_MIN, false};
    r.fr = r.inexact && (r.bits & ABS) != (bits(t.v) & ABS);
    if (scaled_result(c, r, f)) return;
    if (r.overflow) exc |= OX;
    if (r.tiny && r.inexact) exc |= UX;
    if (r.inexact) exc |= XX;
    commit(c, op, before, exc, r.bits, true, r.fr, r.inexact);
}
void op_fctiw(core &c, u32 op) { to_integer(c, op, true, false); }
void op_fctiwz(core &c, u32 op) { to_integer(c, op, true, true); }
void op_fctid(core &c, u32 op) { to_integer(c, op, false, false); }
void op_fctidz(core &c, u32 op) { to_integer(c, op, false, true); }
void op_fcfid(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const i64 v = static_cast<i64>(c.regs.fpr[frb(op)]);
    const host_t n = from_integer(v, host_mode(f));
    const host_t t = from_integer(v, FE_TOWARDZERO);
    const bool inexact = (n.flags & FE_INEXACT) != 0;
    const bool fr = inexact && (bits(n.v) & ABS) != (bits(t.v) & ABS);
    commit(c, op, before, inexact ? XX : 0, bits(n.v), false, fr, inexact);
}

// ---- Compares: CR field BF and FPCC; FR, FI and C as they were ----

namespace {
void compare(core &c, u32 op, bool ordered) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const u64 A = c.regs.fpr[fra(op)], B = c.regs.fpr[frb(op)];
    u32 exc = 0, cc;
    if (is_nan(A) || is_nan(B)) {
        cc = 1;
        if (is_snan(A) || is_snan(B)) {
            exc |= VXSNAN;
            if (ordered && !(f & VE)) exc |= VXVC;
        } else if (ordered) {
            exc |= VXVC;
        }
    } else {
        const double a = as_double(A), b = as_double(B);
        cc = a < b ? 8 : a > b ? 4 : 2;
    }
    c.regs.crf[(op >> 23) & 7] = static_cast<u8>(cc);
    signal(f, exc);
    f = (f & ~FPCC) | (cc << 12);
    finish(c, op & ~1u, before, exc);
}
} // namespace
void op_fcmpu(core &c, u32 op) { compare(c, op, false); }
void op_fcmpo(core &c, u32 op) { compare(c, op, true); }

// ---- The FPSCR ----

void op_mffs(core &c, u32 op) {
    if (!available(c)) return;
    c.regs.fpr[frt(op)] = c.regs.fpscr;
    finish(c, op, c.regs.fpscr, 0);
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
// FX is written as given (field 0), not by the usual rule; FEX and VX by their rules alone.
void op_mtfsfi(core &c, u32 op) {
    if (!available(c)) return;
    if ((op >> 16) & 1) {
        c.stop("mtfsfi with W=1 (a later architecture's second FPSCR word): not modelled");
        return;
    }
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const u32 shift = 4 * (7 - ((op >> 23) & 7));
    f = (f & ~(0xfu << shift)) | (((op >> 12) & 0xf) << shift);
    summarise(f);
    finish(c, op, before, f & ~before & EXCEPTION_BITS);
}
void op_mtfsf(core &c, u32 op) {
    if (!available(c)) return;
    if (((op >> 25) & 1) || ((op >> 16) & 1)) {
        c.stop("mtfsf with L or W set (a later architecture's forms): not modelled");
        return;
    }
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const u32 flm = (op >> 17) & 0xff;
    u32 mask = 0;
    for (u32 i = 0; i < 8; ++i)
        if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
    f = (f & ~mask) | (static_cast<u32>(c.regs.fpr[frb(op)]) & mask);
    summarise(f);
    finish(c, op, before, f & ~before & EXCEPTION_BITS);
}
// FEX and VX (bits 1, 2) cannot be set or cleared explicitly.
void op_mtfsb0(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const u32 bit = 1u << (31 - ((op >> 21) & 31));
    if (!(bit & (FEX | VX))) f &= ~bit;
    summarise(f);
    finish(c, op, before, 0);
}
void op_mtfsb1(core &c, u32 op) {
    if (!available(c)) return;
    u32 &f = c.regs.fpscr;
    const u32 before = f;
    const u32 bit = 1u << (31 - ((op >> 21) & 31));
    u32 exc = 0;
    if (bit & EXCEPTION_BITS) {
        exc = bit;
        signal(f, bit);
    } else if (!(bit & (FEX | VX))) {
        f |= bit;
        summarise(f);
    }
    finish(c, op, before, exc);
}

} // namespace PPC::fp
