// The PowerPC core's floating point (ppc_fpu.cpp), at the accuracy a JIT gets in one or two host
// instructions: results in FPSCR[RN]'s rounding mode, FPSCR[NI]'s flush to zero, the conversions'
// saturation, compares and FPCC, the FPSCR instructions, FP Unavailable and the load/store single
// conversions; and that the status bits, which are not computed, are left alone. Each case runs
// one instruction through the opcode table.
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

constexpr u32 FX = 1u << 31, FEX = 1u << 30, VX = 1u << 29, XX = 1u << 25, NI = 1u << 2;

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

u32 a_form(u32 primary, u32 xo, u32 t, u32 a, u32 b, u32 cc, bool rc = false) {
    return (primary << 26) | (t << 21) | (a << 16) | (b << 11) | (cc << 6) | (xo << 1) | (rc ? 1 : 0);
}
u32 x63(u32 xo, u32 t, u32 a, u32 b, bool rc = false) { return (63u << 26) | (t << 21) | (a << 16) | (b << 11) | (xo << 1) | (rc ? 1 : 0); }
constexpr u32 FADD = 21, FSUB = 20, FMUL = 25, FDIV = 18, FMADD = 29, FNMADD = 31, FSEL = 23, FRES = 24, FRSQRTE = 26;

} // namespace

int main() {
    core c{};

    // Round to nearest; the status bits are not computed: an inexact add leaves the FPSCR as it was.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0, true));
    check(c.regs.fpr[3] == d(1.0), "fadd: 1 + 2^-60 rounds to 1");
    check(c.regs.fpscr == 0 && c.regs.crf[1] == 0, "fadd.: no status computed; CR1 the FPSCR's (0)");

    // The other rounding modes.
    fresh(c);
    c.regs.fpscr = 2; // toward +infinity
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(1.0 + 0x1p-52), "fadd toward +infinity: the next double up");
    check(std::fegetround() == FE_TONEAREST, "the host's rounding mode is put back");
    c.regs.fpscr = 3; // toward -infinity
    c.regs.fpr[2] = d(-0x1p-60);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(1.0 - 0x1p-53), "fadd toward -infinity: the next double down");
    c.regs.fpscr = 1; // toward zero
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(3.0);
    run(c, a_form(59, FDIV, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(static_cast<double>(0x1.555554p-2f)), "fdivs toward zero: 1/3 truncated to single");

    // Single results are the double result rounded to single.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(3.0);
    run(c, a_form(59, FDIV, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(static_cast<double>(1.0f / 3.0f)), "fdivs: 1/3 in single");
    fresh(c);
    c.regs.fpr[1] = d(5.0);
    c.regs.fpr[2] = d(15.0);
    c.regs.fpr[3] = d(5.0);
    run(c, a_form(59, FMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(40.0), "fmadds: 5 x 5 + 15");

    // The negative multiply-adds negate a number, not a NaN.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(1.0);
    c.regs.fpr[3] = d(1.0);
    run(c, a_form(63, FNMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(-2.0), "fnmadd: -(1 x 1 + 1)");
    c.regs.fpr[1] = 0x7ff8000000000007ull;
    run(c, a_form(63, FNMADD, 4, 1, 2, 3));
    check(c.regs.fpr[4] == 0x7ff8000000000007ull, "fnmadd: a NaN keeps its sign");

    // Special values: as IEEE gives them.
    fresh(c);
    c.regs.fpr[1] = d(-1.0);
    c.regs.fpr[2] = d(0.0);
    run(c, a_form(63, FDIV, 3, 1, 2, 0));
    check(c.regs.fpr[3] == d(-INFINITY), "fdiv -1/0: -infinity");
    fresh(c);
    c.regs.fpr[1] = d(INFINITY);
    c.regs.fpr[2] = d(INFINITY);
    run(c, a_form(63, FSUB, 3, 1, 2, 0));
    check((c.regs.fpr[3] & 0x7fffffffffffffffull) > 0x7ff0000000000000ull, "fsub inf - inf: a NaN");
    fresh(c);
    c.regs.fpr[2] = d(-0.0);
    run(c, a_form(63, 22, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(-0.0), "fsqrt -0: -0");
    fresh(c);
    c.regs.fpr[2] = d(4.0);
    run(c, a_form(63, FRSQRTE, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(0.5), "frsqrte 4: 0.5");
    c.regs.fpr[2] = d(4.0);
    run(c, a_form(59, FRES, 3, 0, 2, 0));
    check(c.regs.fpr[3] == d(0.25), "fres 4: 0.25");
    fresh(c);
    c.regs.fpr[1] = d(0x1p100);
    c.regs.fpr[3] = d(0x1p100);
    run(c, a_form(59, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(INFINITY), "fmuls: overflows to infinity");

    // FPSCR[NI]: denormal results flush to zero (in the result's precision); without it they stay.
    fresh(c);
    c.regs.fpr[1] = d(0.5);
    c.regs.fpr[3] = d(DBL_MIN);
    run(c, a_form(63, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(DBL_MIN / 2), "fmul: a denormal result");
    c.regs.fpscr = NI;
    c.regs.fpr[1] = d(-0.5);
    run(c, a_form(63, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(-0.0), "fmul with NI: flushed to -0");
    c.regs.fpr[1] = d(0x1p-100);
    c.regs.fpr[3] = d(0x1p-30);
    run(c, a_form(59, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(0.0), "fmuls with NI: a single denormal flushed");
    c.regs.fpscr = 0;
    run(c, a_form(59, FMUL, 4, 1, 0, 3));
    check(c.regs.fpr[4] == d(0x1p-130), "fmuls: a single denormal");

    // fsel: -0 counts as >= 0; a NaN does not.
    fresh(c);
    c.regs.fpr[1] = d(-0.0);
    c.regs.fpr[2] = d(2.0);
    c.regs.fpr[3] = d(3.0);
    run(c, a_form(63, FSEL, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(3.0), "fsel -0: FRC");
    c.regs.fpr[1] = 0x7ff8000000000000ull;
    run(c, a_form(63, FSEL, 4, 1, 2, 3));
    check(c.regs.fpr[4] == d(2.0), "fsel NaN: FRB");

    // frsp.
    fresh(c);
    c.regs.fpr[2] = d(1.0 + 0x1p-30);
    run(c, x63(12, 3, 0, 2));
    check(c.regs.fpr[3] == d(1.0), "frsp: 1 + 2^-30 to 1");

    // Converts to integer: rounding, saturation, NaN.
    fresh(c);
    c.regs.fpr[2] = d(-1.5);
    run(c, x63(15, 3, 0, 2));
    check(c.regs.fpr[3] == 0xffffffffffffffffull, "fctiwz -1.5: -1, sign-extended");
    c.regs.fpr[2] = d(2.5);
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 2, "fctiw 2.5: 2 (to even)");
    c.regs.fpscr = 2;
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 3, "fctiw 2.5 toward +infinity: 3");
    c.regs.fpscr = 0;
    c.regs.fpr[2] = d(3e9);
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 0x7fffffffull, "fctiw 3e9: saturated");
    c.regs.fpr[2] = d(-INFINITY);
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 0xffffffff80000000ull, "fctiw -infinity: saturated");
    c.regs.fpr[2] = 0x7ff0000000000001ull;
    run(c, x63(14, 3, 0, 2));
    check(c.regs.fpr[3] == 0x80000000ull, "fctiw NaN: 0x80000000");
    c.regs.fpr[2] = d(1e19);
    run(c, x63(815, 3, 0, 2));
    check(c.regs.fpr[3] == 0x7fffffffffffffffull, "fctidz 1e19: saturated");
    c.regs.fpr[2] = (1ull << 53) + 1;
    run(c, x63(846, 3, 0, 2));
    check(c.regs.fpr[3] == d(0x1p53), "fcfid 2^53+1: to even");
    c.regs.fpscr = 2;
    run(c, x63(846, 3, 0, 2));
    check(c.regs.fpr[3] == d(0x1p53 + 2), "fcfid toward +infinity: up");

    // Compares: the CR field and FPCC, nothing else.
    fresh(c);
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(2.0);
    run(c, x63(0, 3 << 2, 1, 2));
    check(c.regs.crf[3] == 8 && c.regs.fpscr == 0x8000, "fcmpu 1, 2: less than");
    c.regs.fpr[2] = 0x7ff8000000000000ull;
    run(c, x63(32, 3 << 2, 1, 2));
    check(c.regs.crf[3] == 1 && c.regs.fpscr == 0x1000, "fcmpo with a NaN: unordered");

    // The FPSCR's own instructions.
    fresh(c);
    c.regs.fpscr = FX | XX | 0x4000;
    run(c, x63(583, 5, 0, 0));
    check(c.regs.fpr[5] == (FX | XX | 0x4000), "mffs: the FPSCR, 0 above it");
    run(c, x63(64, 2 << 2, 1 << 2, 0)); // mcrfs cr2, field 1 (UX ZX XX VXSNAN)
    check(c.regs.crf[2] == 0x2 && !(c.regs.fpscr & XX) && (c.regs.fpscr & FX), "mcrfs: field 1 copied, XX cleared");
    run(c, x63(64, 2 << 2, 0, 0));
    check(c.regs.crf[2] == 0x8 && !(c.regs.fpscr & FX), "mcrfs: field 0 copied, FX cleared");
    fresh(c);
    c.regs.fpr[7] = 0x0000000060000000ull; // FEX and VX given, nothing behind them
    run(c, x63(711, 0, (0xff << 1), 7));
    check(c.regs.fpscr == 0, "mtfsf: FEX and VX not taken from the source");
    c.regs.fpr[7] = 0x0000000001000000ull; // VXSNAN
    run(c, x63(711, 0, (0xff << 1), 7));
    check(c.regs.fpscr == (0x01000000u | VX), "mtfsf: VX the summary of what was written");
    run(c, x63(134, 7 << 2, 0, 2 << 1)); // mtfsfi 7, 2
    check((c.regs.fpscr & 0xf) == 2, "mtfsfi field 7");
    fresh(c);
    run(c, x63(38, 6, 0, 0)); // mtfsb1 6 (XX)
    check(c.regs.fpscr == (FX | XX), "mtfsb1 XX: FX set with it");
    run(c, x63(70, 6, 0, 0));
    check(c.regs.fpscr == FX, "mtfsb0 XX");
    run(c, x63(70, 1, 0, 0));
    check(c.regs.fpscr == FX && !(c.regs.fpscr & FEX), "mtfsb0 FEX: not explicitly");

    // MSR[FP] clear: the FP Unavailable interrupt, nothing run.
    fresh(c);
    c.regs.msr &= ~MSR_FP;
    c.regs.fpr[1] = d(1.0);
    c.regs.fpr[2] = d(2.0);
    run(c, a_form(63, FADD, 3, 1, 2, 0));
    check(c.regs.pc == 0x800 && c.regs.srr0 == 0x1000 && c.regs.fpr[3] == 0, "FP unavailable: vector 0x800");

    // Load and store single, and stfiwx.
    fresh(c);
    mem_write(nullptr, 0x100, 4, 0x00000001);
    c.regs.gpr[4] = 0x100;
    run(c, (48u << 26) | (5 << 21) | (4 << 16)); // lfs f5,0(r4)
    check(c.regs.fpr[5] == d(0x1p-149), "lfs: a single denormal");
    mem_write(nullptr, 0x100, 4, 0xbfc00000);
    run(c, (49u << 26) | (5 << 21) | (4 << 16) | 4); // lfsu f5,4(r4)
    check(c.regs.gpr[4] == 0x104, "lfsu: rA updated");
    c.regs.gpr[4] = 0x100;
    run(c, (48u << 26) | (5 << 21) | (4 << 16));
    check(c.regs.fpr[5] == d(-1.5), "lfs -1.5");
    c.regs.fpr[6] = d(0.75);
    run(c, (52u << 26) | (6 << 21) | (4 << 16)); // stfs f6,0(r4)
    check(mem_read(nullptr, 0x100, 4) == 0x3f400000, "stfs 0.75");
    c.regs.fpr[6] = d(2.5);
    run(c, (54u << 26) | (6 << 21) | (4 << 16)); // stfd f6,0(r4)
    check(mem_read(nullptr, 0x100, 8) == d(2.5), "stfd 2.5");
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
