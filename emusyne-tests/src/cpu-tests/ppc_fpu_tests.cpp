// The PowerPC core's floating point (ppc_fpu.cpp): what Xenia's tests do not check, the FPSCR (FR,
// FI, FPRF, the exception bits and their summaries), the single-precision rounding of a fused
// multiply-add, NaN propagation, the conversions, the FPSCR instructions, the enabled-exception
// and FP-unavailable interrupts, and the load/store single conversions. Each case runs one
// instruction through the opcode table.
#include <array>
#include <bit>
#include <cfenv>
#include <cfloat>
#include <cstdio>

#include "component/cpu/ppc/ppc.h"

using namespace PPC;

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

// FPSCR bits (Book I Figure 27).
constexpr u32 FX = 1u << 31, FEX = 1u << 30, VX = 1u << 29, OX = 1u << 28, UX = 1u << 27, ZX = 1u << 26,
              XX = 1u << 25, VXSNAN = 1u << 24, VXISI = 1u << 23, VXIMZ = 1u << 20, VXVC = 1u << 19,
              FR = 1u << 18, FI = 1u << 17, VXSQRT = 1u << 9, VXCVI = 1u << 8, VE = 1u << 7, ZE = 1u << 4,
              XE = 1u << 3;
u32 fprf(const core &c) { return (c.regs.fpscr >> 12) & 0x1f; }

std::array<u8, 0x1000> memory{};
u64 mem_read(void *, u64 ea, u32 size) {
    u64 v = 0;
    for (u32 i = 0; i < size; ++i) v = (v << 8) | memory[(ea + i) & 0xfff];
    return v;
}
void mem_write(void *, u64 ea, u32 size, u64 value) {
    for (u32 i = 0; i < size; ++i) memory[(ea + i) & 0xfff] = static_cast<u8>(value >> (8 * (size - 1 - i)));
}
u32 mem_fetch(void *, u64 ea) { return static_cast<u32>(mem_read(nullptr, ea, 4)); }

void fresh(core &c) {
    c.reset();
    c.regs.msr = MSR_SF | MSR_FP;
    c.regs.fpscr = 0;
    c.mem = {nullptr, mem_read, mem_write, mem_fetch};
}

// Runs one instruction as the interpreter does: cia the instruction, pc past it.
void run(core &c, u32 op) {
    const op_entry *e = decode(op);
    if (!e) {
        check(false, "the instruction decodes");
        return;
    }
    c.cia = 0x1000;
    c.regs.pc = 0x1004;
    e->exec(c, op);
}

u64 d(double v) { return std::bit_cast<u64>(v); }

// Encodings: A-form (primary 59 single, 63 double) and X-form (63).
u32 a_form(u32 primary, u32 xo, u32 t, u32 a, u32 b, u32 cc, bool rc = false) {
    return (primary << 26) | (t << 21) | (a << 16) | (b << 11) | (cc << 6) | (xo << 1) | (rc ? 1 : 0);
}
u32 x63(u32 xo, u32 t, u32 a, u32 b, bool rc = false) { return (63u << 26) | (t << 21) | (a << 16) | (b << 11) | (xo << 1) | (rc ? 1 : 0); }
constexpr u32 FADD = 21, FSUB = 20, FMUL = 25, FDIV = 18, FMADD = 29, FNMADD = 31, FSEL = 23, FRES = 24, FRSQRTE = 26;

} // namespace

int main() {
    core c{};

    // Inexact in round to nearest: 1 + 2^-60 is 1, FI and XX set, FR clear; FX by the usual rule.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0, true));
    check(c.regs.fpr[3] == d(1.0), "fadd: 1 + 2^-60 rounds to 1");
    check((c.regs.fpscr & (FX | XX | FI | FR)) == (FX | XX | FI), "fadd: FX, XX and FI set, FR clear");
    check(fprf(c) == 0x04, "fadd: FPRF a positive normal number");
    check(c.regs.crf[1] == 0x8, "fadd.: CR1 is FX FEX VX OX");

    // Toward +infinity: the fraction is incremented, FR set.
    fresh(c);
    c.regs.fpscr = 2;
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(1.0 + 0x1p-52), "fadd toward +infinity: the next double up");
    check((c.regs.fpscr & (FR | FI)) == (FR | FI), "fadd toward +infinity: FR and FI set");
    check(std::fegetround() == FE_TONEAREST, "the host's rounding mode is put back");

    // fmadds rounds once: (1 + 2^-12)^2 + 2^-60 is just above a single's halfway point, so it rounds
    // up; rounded to double first it would be the halfway point exactly and round to even, down.
    fresh(c);
    c.regs.fpr[1] = d(1.0 + 0x1p-12);
    c.regs.fpr[2] = d(0x1p-60);
    c.regs.fpr[3] = d(1.0 + 0x1p-12);
    run(c, a_form(59, FMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(1.0 + 0x1p-11 + 0x1p-23), "fmadds: rounded once, to single");
    check((c.regs.fpscr & (FR | FI | XX)) == (FR | FI | XX), "fmadds: FR, FI and XX set");

    // NaN operands: FRA's first, quieted; an SNaN anywhere sets VXSNAN.
    fresh(c);
    c.regs.fpr[1] = 0x7ff8000000000001ull;
    c.regs.fpr[2] = 0x7ff0000000000002ull;
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == 0x7ff8000000000001ull, "fadd: FRA's NaN propagates");
    check((c.regs.fpscr & (VXSNAN | VX | FX)) == (VXSNAN | VX | FX), "fadd: FRB's SNaN sets VXSNAN, VX and FX");
    check(fprf(c) == 0x11, "fadd: FPRF a quiet NaN");
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = 0xfff0000000000002ull;
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == 0xfff8000000000002ull, "fadd: an SNaN propagates quieted, its sign kept");

    // Invalid operations give the default QNaN; with VE set the target is left as it was.
    fresh(c);
    c.regs.fpr[1] = d(INFINITY);
    c.regs.fpr[2] = d(INFINITY);
    c.regs.fpr[3] = d(123.0);
    run(c, a_form(63, FSUB, 3, 1, 2, 0));
    check(c.regs.fpr[3] == 0x7ff8000000000000ull && (c.regs.fpscr & VXISI), "fsub inf - inf: the default QNaN, VXISI");
    fresh(c);
    c.regs.fpscr = VE;
    c.regs.fpr[1] = d(INFINITY);
    c.regs.fpr[2] = d(-INFINITY);
    c.regs.fpr[3] = d(123.0);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(123.0), "fadd inf + -inf with VE: the target unchanged");
    check((c.regs.fpscr & (VXISI | FEX)) == (VXISI | FEX) && fprf(c) == 0, "fadd with VE: FEX set, FPRF unchanged");

    // inf x 0 in a multiply-add is invalid whatever the addend; a NaN addend is still the result.
    fresh(c);
    c.regs.fpr[1] = d(INFINITY);
    c.regs.fpr[2] = 0x7ff8000000000005ull;
    c.regs.fpr[3] = d(0.0);
    run(c, a_form(63, FMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == 0x7ff8000000000005ull && (c.regs.fpscr & VXIMZ), "fmadd inf x 0 + QNaN: the QNaN, VXIMZ");

    // The negative forms negate a number, not a NaN.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(1.0);
    c.regs.fpr[3] = d(1.0);
    run(c, a_form(63, FNMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(-2.0), "fnmadd: -(1 x 1 + 1)");
    c.regs.fpr[1] = 0x7ff8000000000007ull;
    run(c, a_form(63, FNMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == 0x7ff8000000000007ull, "fnmadd: a NaN keeps its sign");

    // Zero divide: an infinity; with ZE set, the target unchanged.
    fresh(c);
    c.regs.fpr[1] = d(-1.0);
    c.regs.fpr[2] = d(0.0);
    run(c, a_form(63, FDIV, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(-INFINITY) && (c.regs.fpscr & ZX) && fprf(c) == 0x09, "fdiv -1/0: -infinity, ZX");
    check(!(c.regs.fpscr & (FI | FR | XX)), "fdiv -1/0: exact");
    fresh(c);
    c.regs.fpscr = ZE;
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0.0);
    c.regs.fpr[3] = d(5.0);
    run(c, a_form(63, FDIV, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(5.0) && (c.regs.fpscr & FEX), "fdiv 1/0 with ZE: the target unchanged, FEX");

    // Underflow: tininess before rounding. (1 - 2^-53) x 2^-1022 lies half a denormal step below
    // the smallest normal and rounds to it: tiny and inexact, so UX, though the result is normal.
    fresh(c);
    c.regs.fpr[1] = d(1.0 - 0x1p-53);
    c.regs.fpr[3] = d(DBL_MIN);
    run(c, a_form(63, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(DBL_MIN), "fmul: rounds up to the smallest normal");
    check((c.regs.fpscr & (UX | XX | FI | FR)) == (UX | XX | FI | FR), "fmul: tiny before rounding, so UX");
    check(fprf(c) == 0x04, "fmul: FPRF a normal number");
    fresh(c);
    c.regs.fpr[1] = d(0.5);
    c.regs.fpr[3] = d(DBL_MIN);
    run(c, a_form(63, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(DBL_MIN / 2) && !(c.regs.fpscr & UX) && fprf(c) == 0x14, "fmul: an exact denormal, no UX");

    // Single results: overflow to infinity, and a single denormal's class.
    fresh(c);
    c.regs.fpr[1] = d(0x1p100);
    c.regs.fpr[3] = d(0x1p100);
    run(c, a_form(59, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(INFINITY) && (c.regs.fpscr & (OX | XX)) == (OX | XX), "fmuls: overflows to infinity");
    fresh(c);
    c.regs.fpr[1] = d(0x1p-100);
    c.regs.fpr[3] = d(0x1p-30);
    run(c, a_form(59, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(0x1p-130) && fprf(c) == 0x14 && !(c.regs.fpscr & UX), "fmuls: a single denormal, exact");

    // Square root and reciprocals.
    fresh(c);
    c.regs.fpr[2] = d(-4.0);
    run(c, a_form(63, 22, 3, 0, 2, 0));
    check(c.regs.fpr[3] == 0x7ff8000000000000ull && (c.regs.fpscr & VXSQRT), "fsqrt -4: invalid");
    fresh(c);
    c.regs.fpr[2] = d(-0.0);
    run(c, a_form(63, 22, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(-0.0) && !(c.regs.fpscr & VX), "fsqrt -0: -0");
    fresh(c);
    c.regs.fpr[2] = d(0.0);
    run(c, a_form(59, FRES, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(INFINITY) && (c.regs.fpscr & ZX), "fres 0: +infinity, ZX");
    fresh(c);
    c.regs.fpr[2] = d(-0.0);
    run(c, a_form(63, FRSQRTE, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(-INFINITY) && (c.regs.fpscr & ZX), "frsqrte -0: -infinity, ZX");
    fresh(c);
    c.regs.fpr[2] = d(4.0);
    run(c, a_form(63, FRSQRTE, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(0.5), "frsqrte 4: 0.5");

    // fsel: -0 counts as >= 0; a NaN does not.
    fresh(c);
    c.regs.fpr[1] = d(-0.0);
    c.regs.fpr[2] = d(2.0);
    c.regs.fpr[3] = d(3.0);
    run(c, a_form(63, FSEL, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(3.0), "fsel -0: FRC");
    c.regs.fpr[1] = 0x7ff8000000000000ull;
    run(c, a_form(63, FSEL, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(2.0) && c.regs.fpscr == 0, "fsel NaN: FRB, no exception");

    // frsp: inexact rounding; an SNaN quieted with its low 29 bits cleared.
    fresh(c);
    c.regs.fpr[2] = d(1.0 + 0x1p-30);
    run(c, x63(12, 3, 0, 2));
    check(c.regs.fpr[3] == d(1.0) && (c.regs.fpscr & (XX | FI | FR)) == (XX | FI), "frsp: 1 + 2^-30 to 1, inexact");
    fresh(c);
    c.regs.fpr[2] = 0xfff00000ffffffffull;
    run(c, x63(12, 3, 0, 2));
    check(c.regs.fpr[3] == 0xfff80000e0000000ull && (c.regs.fpscr & VXSNAN), "frsp SNaN: quieted, low 29 bits cleared");

    // Converts to integer.
    fresh(c);
    c.regs.fpr[2] = d(-1.5);
    run(c, x63(15, 3, 0, 2));
    check(c.regs.fpr[3] == 0xffffffffffffffffull && (c.regs.fpscr & (XX | FI | FR)) == (XX | FI), "fctiwz -1.5: -1, inexact");
    fresh(c);
    c.regs.fpr[2] = d(2.5);
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 2 && (c.regs.fpscr & FI), "fctiw 2.5: 2 (to even)");
    fresh(c);
    c.regs.fpr[2] = d(3.5);
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 4 && (c.regs.fpscr & FR), "fctiw 3.5: 4, FR");
    fresh(c);
    c.regs.fpr[2] = d(3e9);
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 0x7fffffffull && (c.regs.fpscr & VXCVI) && !(c.regs.fpscr & XX), "fctiw 3e9: saturated, VXCVI");
    fresh(c);
    c.regs.fpr[2] = 0x7ff0000000000001ull;
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 0x80000000ull && (c.regs.fpscr & (VXCVI | VXSNAN)) == (VXCVI | VXSNAN), "fctiw SNaN: 0x80000000");
    fresh(c);
    c.regs.fpr[2] = d(-0x1p63);
    run(c, x63(815, 3, 0, 2));
    check(c.regs.fpr[3] == 0x8000000000000000ull && !(c.regs.fpscr & VXCVI), "fctidz -2^63: exact");
    fresh(c);
    c.regs.fpr[2] = (1ull << 53) + 1;
    run(c, x63(846, 3, 0, 2));
    check(c.regs.fpr[3] == d(0x1p53) && (c.regs.fpscr & (XX | FI | FR)) == (XX | FI), "fcfid 2^53+1: to even, down");
    fresh(c);
    c.regs.fpscr = 2;
    c.regs.fpr[2] = (1ull << 53) + 1;
    run(c, x63(846, 3, 0, 2));
    check(c.regs.fpr[3] == d(0x1p53 + 2) && (c.regs.fpscr & FR), "fcfid toward +infinity: up, FR");

    // Compares: CR field and FPCC; an unordered compare with a QNaN is invalid only for fcmpo.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(2.0);
    run(c, x63(0, 3 << 2, 1, 2));
    check(c.regs.crf[3] == 8 && fprf(c) == 8, "fcmpu 1, 2: less than");
    c.regs.fpr[2] = 0x7ff8000000000000ull;
    run(c, x63(0, 3 << 2, 1, 2));
    check(c.regs.crf[3] == 1 && !(c.regs.fpscr & VXVC), "fcmpu with a QNaN: unordered, no exception");
    run(c, x63(32, 3 << 2, 1, 2));
    check(c.regs.crf[3] == 1 && (c.regs.fpscr & VXVC), "fcmpo with a QNaN: VXVC");

    // The FPSCR's own instructions.
    fresh(c);
    c.regs.fpscr = FX | XX | FI | 0x4000;
    run(c, x63(583, 5, 0, 0));
    check(c.regs.fpr[5] == (FX | XX | FI | 0x4000), "mffs: the FPSCR, 0 above it");
    run(c, x63(64, 2 << 2, 1 << 2, 0)); // mcrfs cr2, field 1 (UX ZX XX VXSNAN)
    check(c.regs.crf[2] == 0x2 && !(c.regs.fpscr & XX) && (c.regs.fpscr & FX), "mcrfs: field 1 copied, XX cleared");
    run(c, x63(64, 2 << 2, 0, 0)); // mcrfs cr2, field 0 (FX FEX VX OX)
    check(c.regs.crf[2] == 0x8 && !(c.regs.fpscr & FX), "mcrfs: field 0 copied, FX cleared");
    fresh(c);
    c.regs.fpr[7] = 0x00000000ffffffffull;
    run(c, x63(711, 0, (0xff << 1), 7)); // mtfsf 0xFF, f7
    check(c.regs.fpscr == 0xffffffffu, "mtfsf all ones: FEX and VX by their rules (all set)");
    c.regs.fpr[7] = 0x0000000060000000ull; // FEX and VX given, nothing behind them
    run(c, x63(711, 0, (0xff << 1), 7));
    check(c.regs.fpscr == 0, "mtfsf: FEX and VX not taken from the source");
    run(c, x63(134, 7 << 2, 0, 2 << 1)); // mtfsfi 7, 2: RN toward +infinity
    check(c.regs.fpscr == 2u, "mtfsfi field 7");
    fresh(c);
    run(c, x63(38, 6, 0, 0)); // mtfsb1 6 (XX)
    check(c.regs.fpscr == (FX | XX), "mtfsb1 XX: FX by the usual rule");
    run(c, x63(70, 6, 0, 0)); // mtfsb0 6
    check(c.regs.fpscr == FX, "mtfsb0 XX");

    // An enabled exception with MSR[FE0,FE1] set: the result written (inexact), then the Program
    // interrupt at the instruction, SRR1 bit 43.
    fresh(c);
    c.regs.msr |= MSR_FE0 | MSR_FE1;
    c.regs.fpscr = XE;
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(1.0), "an enabled inexact: the result written");
    check(c.regs.srr0 == 0x1000 && (c.regs.srr1 & (1ull << 20)) && c.regs.pc == 0x700, "an enabled inexact: Program interrupt");
    // The same with FE0 and FE1 clear: no interrupt.
    fresh(c);
    c.regs.fpscr = XE;
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.pc == 0x1004 && (c.regs.fpscr & FEX), "ignore-exceptions mode: FEX, no interrupt");

    // MSR[FP] clear: the FP Unavailable interrupt, nothing run.
    fresh(c);
    c.regs.msr &= ~MSR_FP;
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(2.0);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.pc == 0x800 && c.regs.srr0 == 0x1000 && c.regs.fpr[3] == 0, "FP unavailable: vector 0x800");

    // Load and store single.
    fresh(c);
    mem_write(nullptr, 0x100, 4, 0x00000001);
    c.regs.gpr[4] = 0x100;
    run(c, (48u << 26) | (5 << 21) | (4 << 16)); // lfs f5,0(r4)
    check(c.regs.fpr[5] == d(0x1p-149), "lfs: a single denormal, exactly");
    mem_write(nullptr, 0x100, 4, 0x7f800001);
    run(c, (48u << 26) | (5 << 21) | (4 << 16));
    check(c.regs.fpr[5] == 0x7ff0000020000000ull, "lfs: an SNaN, not quieted");
    c.regs.fpr[6] = d(0x1.8p-149);
    run(c, (52u << 26) | (6 << 21) | (4 << 16)); // stfs f6,0(r4)
    check(mem_read(nullptr, 0x100, 4) == 0x00000001, "stfs: a single denormal, truncated");
    c.regs.fpr[6] = d(-1.5);
    run(c, (52u << 26) | (6 << 21) | (4 << 16));
    check(mem_read(nullptr, 0x100, 4) == 0xbfc00000, "stfs -1.5");
    c.regs.fpr[6] = 0x123456789abcdef0ull;
    run(c, (31u << 26) | (6 << 21) | (0 << 16) | (4 << 11) | (983 << 1)); // stfiwx f6,0,r4
    check(mem_read(nullptr, 0x100, 4) == 0x9abcdef0, "stfiwx: the low word");

    check(std::fegetround() == FE_TONEAREST, "the host's rounding mode is round to nearest at the end");
    if (failures) {
        std::printf("ppc-fpu-tests: %d failed\n", failures);
        return 1;
    }
    std::printf("ppc-fpu-tests: all passed\n");
    return 0;
}
