// The x87 unit on its own, in its extended-precision (SoftFloat) modes. No guest code runs, so it
// is an ordinary process on every host.
#include <cstdio>

#include "component/cpu/x86/x87.h"

namespace {

int checks = 0, failures = 0;

floatx80 x80(u16 high, u64 low) {
    floatx80 v;
    v.high = high;
    v.low = low;
    return v;
}

const floatx80 one = x80(0x3FFF, 0x8000000000000000ULL);
const floatx80 two = x80(0x4000, 0x8000000000000000ULL);
const floatx80 minus_one = x80(0xBFFF, 0x8000000000000000ULL);
const floatx80 zero = x80(0x0000, 0);
const floatx80 plus_inf = x80(0x7FFF, 0x8000000000000000ULL);
const floatx80 minus_inf = x80(0xFFFF, 0x8000000000000000ULL);
const floatx80 indefinite = x80(0xFFFF, 0xC000000000000000ULL);
// SoftFloat's 68k default NaN has this pattern, and so do these two operand NaNs once quieted.
const floatx80 all_ones_qnan = x80(0xFFFF, 0xFFFFFFFFFFFFFFFFULL);
const floatx80 snan_to_all_ones = x80(0xFFFF, 0xBFFFFFFFFFFFFFFFULL);
// Pairs for the two-NaN rule. Each larger significand sits on the negative NaN, so a sign- or
// order-based choice picks the wrong one.
const floatx80 qnan_small = x80(0x7FFF, 0xC000000000000001ULL);
const floatx80 qnan_large = x80(0xFFFF, 0xD000000000000000ULL);
const floatx80 snan_small = x80(0x7FFF, 0x8000000000000001ULL);
const floatx80 snan_large = x80(0xFFFF, 0xA000000000000000ULL);
const floatx80 snan_large_quiet = x80(0xFFFF, 0xE000000000000000ULL);
const floatx80 qnan_tie_plus = x80(0x7FFF, 0xC123000000000000ULL);
const floatx80 qnan_tie_minus = x80(0xFFFF, 0xC123000000000000ULL);

void expect(const char *what, u8 mode, const X87::core &f, floatx80 got, floatx80 want, bool want_ie) {
    ++checks;
    const bool ie = (f.sw & X87::SW_IE) != 0;
    if (got.high == want.high && got.low == want.low && ie == want_ie) return;
    ++failures;
    std::printf("FAIL %s mode=%u: got %04x:%016llx IE=%d, want %04x:%016llx IE=%d\n", what, mode,
                got.high, static_cast<unsigned long long>(got.low), ie, want.high,
                static_cast<unsigned long long>(want.low), want_ie);
}

void test_arith(X87::core &f, u8 mode, const char *what, u32 op, floatx80 a, floatx80 b,
                floatx80 want, bool want_ie) {
    f.sw = 0;
    const floatx80 r = f.arith(op, X87::core::xv(a), X87::core::xv(b)).x;
    expect(what, mode, f, r, want, want_ie);
}

// Masked invalid operations deliver the indefinite; a NaN operand keeps its payload even when
// that payload is all ones, the pattern SoftFloat uses for its own default NaN.
void test_nan_results(u8 mode) {
    X87::core f;
    f.set_mode(mode);
    f.init(); // all exceptions masked, extended precision, round to nearest

    test_arith(f, mode, "FADD 1+1", X87::OP_add, one, one, two, false);

    test_arith(f, mode, "FADD all-ones QNaN+1", X87::OP_add, all_ones_qnan, one, all_ones_qnan, false);
    test_arith(f, mode, "FADD 1+all-ones QNaN", X87::OP_add, one, all_ones_qnan, all_ones_qnan, false);
    test_arith(f, mode, "FADD SNaN+1", X87::OP_add, snan_to_all_ones, one, all_ones_qnan, true);
    test_arith(f, mode, "FADD 1+SNaN", X87::OP_add, one, snan_to_all_ones, all_ones_qnan, true);
    test_arith(f, mode, "FDIVR SNaN", X87::OP_divr, snan_to_all_ones, one, all_ones_qnan, true);

    test_arith(f, mode, "FDIV 0/0", X87::OP_div, zero, zero, indefinite, true);
    test_arith(f, mode, "FADD inf+-inf", X87::OP_add, plus_inf, minus_inf, indefinite, true);
    test_arith(f, mode, "FMUL 0*inf", X87::OP_mul, zero, plus_inf, indefinite, true);

    f.sw = 0;
    expect("FSQRT -1", mode, f, f.sqrt(X87::core::xv(minus_one)).x, indefinite, true);
    f.sw = 0;
    expect("FSQRT all-ones QNaN", mode, f, f.sqrt(X87::core::xv(all_ones_qnan)).x, all_ones_qnan, false);
    f.sw = 0;
    expect("FSQRT SNaN", mode, f, f.sqrt(X87::core::xv(snan_to_all_ones)).x, all_ones_qnan, true);

    for (const bool ieee : {false, true}) {
        const char *name = ieee ? "FPREM1" : "FPREM";
        char what[64];
        f.sw = 0;
        std::snprintf(what, sizeof what, "%s inf,1", name);
        expect(what, mode, f, f.prem(X87::core::xv(plus_inf), X87::core::xv(one), ieee).x, indefinite, true);
        f.sw = 0;
        std::snprintf(what, sizeof what, "%s 1,0", name);
        expect(what, mode, f, f.prem(X87::core::xv(one), X87::core::xv(zero), ieee).x, indefinite, true);
        f.sw = 0;
        std::snprintf(what, sizeof what, "%s all-ones QNaN,1", name);
        expect(what, mode, f, f.prem(X87::core::xv(all_ones_qnan), X87::core::xv(one), ieee).x,
               all_ones_qnan, false);
        f.sw = 0;
        std::snprintf(what, sizeof what, "%s 1,SNaN", name);
        expect(what, mode, f, f.prem(X87::core::xv(one), X87::core::xv(snan_to_all_ones), ieee).x,
               all_ones_qnan, true);
    }
}

// With two NaN operands the x87 returns the QNaN over an SNaN, else the larger significand (the
// positive NaN on a tie), quieted, whichever operand it is.
void test_two_nans(u8 mode) {
    X87::core f;
    f.set_mode(mode);
    f.init();

    struct pair { const char *name; floatx80 a, b, want; bool ie; } pairs[] = {
        {"QNaN,QNaN", qnan_small, qnan_large, qnan_large, false},
        {"SNaN,SNaN", snan_small, snan_large, snan_large_quiet, true},
        {"SNaN,QNaN", snan_large, qnan_small, qnan_small, true},
        {"tie", qnan_tie_minus, qnan_tie_plus, qnan_tie_plus, false},
    };
    struct form { const char *name; u32 op; } forms[] = {
        {"FADD", X87::OP_add}, {"FMUL", X87::OP_mul}, {"FSUB", X87::OP_sub},
        {"FSUBR", X87::OP_subr}, {"FDIV", X87::OP_div}, {"FDIVR", X87::OP_divr},
    };
    char what[64];
    for (const auto &p : pairs) {
        for (const bool swap : {false, true}) {
            const floatx80 a = swap ? p.b : p.a, b = swap ? p.a : p.b;
            for (const auto &fm : forms) {
                std::snprintf(what, sizeof what, "%s %s%s", fm.name, p.name, swap ? " swapped" : "");
                test_arith(f, mode, what, fm.op, a, b, p.want, p.ie);
            }
            for (const bool ieee : {false, true}) {
                f.sw = 0;
                std::snprintf(what, sizeof what, "%s %s%s", ieee ? "FPREM1" : "FPREM", p.name,
                              swap ? " swapped" : "");
                expect(what, mode, f, f.prem(X87::core::xv(a), X87::core::xv(b), ieee).x, p.want, p.ie);
            }
            f.sw = 0;
            std::snprintf(what, sizeof what, "FSCALE %s%s", p.name, swap ? " swapped" : "");
            expect(what, mode, f, f.scale(X87::core::xv(a), X87::core::xv(b)).x, p.want, p.ie);
        }
    }

    // FSCALE with one NaN: the NaN is the result, including a NaN scale factor in ST(1).
    f.sw = 0;
    expect("FSCALE 1,QNaN", mode, f, f.scale(X87::core::xv(one), X87::core::xv(qnan_large)).x,
           qnan_large, false);
    f.sw = 0;
    expect("FSCALE 1,SNaN", mode, f, f.scale(X87::core::xv(one), X87::core::xv(snan_large)).x,
           snan_large_quiet, true);
    f.sw = 0;
    expect("FSCALE SNaN,0", mode, f, f.scale(X87::core::xv(snan_large), X87::core::xv(zero)).x,
           snan_large_quiet, true);
    f.sw = 0;
    expect("FSCALE 1,2", mode, f, f.scale(X87::core::xv(one), X87::core::xv(two)).x,
           x80(0x4001, 0x8000000000000000ULL), false);
}

// Pushes ST(1) (for two operands) and ST(0), runs the instruction, and checks its results, the
// stack depth after it, IE, and that neither PE nor C2 is set: a NaN or invalid result is exact.
template<typename Op>
void stack_case(u8 mode, const char *what, int operands, floatx80 st0, floatx80 st1, Op op,
                int results, floatx80 want0, floatx80 want1, bool want_ie) {
    X87::core f;
    f.set_mode(mode);
    f.init();
    if (operands == 2) f.push(X87::core::xv(st1));
    f.push(X87::core::xv(st0));
    const u8 want_top = static_cast<u8>((f.top + operands - results) & 7);
    f.sw = 0;
    op(f);
    char name[96];
    std::snprintf(name, sizeof name, "%s ST(0)", what);
    expect(name, mode, f, f.get(0).x, want0, want_ie);
    if (results == 2) {
        std::snprintf(name, sizeof name, "%s ST(1)", what);
        expect(name, mode, f, f.get(1).x, want1, want_ie);
    }
    ++checks;
    if (f.top != want_top || (f.sw & (X87::SW_PE | X87::SW_C2))) {
        ++failures;
        std::printf("FAIL %s mode=%u: top %u (want %u), sw %04x (PE and C2 must be clear)\n", what,
                    mode, f.top, want_top, f.sw);
    }
}

// The transcendentals (and FXTRACT) in the extended modes: a NaN operand is the result, quieted,
// rather than the indefinite that host long-double math makes of it; FSIN/FCOS/FSINCOS/FPTAN of
// an infinity is an invalid operation, not an unreduced argument.
void test_transcendental_nans(u8 mode) {
    const floatx80 none{};
    const auto f2xm1 = [](X87::core &f) { f.f2xm1(); };
    const auto fsin = [](X87::core &f) { f.fsin(); };
    const auto fcos = [](X87::core &f) { f.fcos(); };
    const auto fsincos = [](X87::core &f) { f.fsincos(); };
    const auto fptan = [](X87::core &f) { f.fptan(); };
    const auto fxtract = [](X87::core &f) { f.fxtract(); };
    const auto fyl2x = [](X87::core &f) { f.fyl2x(false); };
    const auto fyl2xp1 = [](X87::core &f) { f.fyl2x(true); };
    const auto fpatan = [](X87::core &f) { f.fpatan(); };

    stack_case(mode, "F2XM1 QNaN", 1, qnan_large, none, f2xm1, 1, qnan_large, none, false);
    stack_case(mode, "F2XM1 SNaN", 1, snan_large, none, f2xm1, 1, snan_large_quiet, none, true);

    stack_case(mode, "FSIN QNaN", 1, qnan_large, none, fsin, 1, qnan_large, none, false);
    stack_case(mode, "FSIN SNaN", 1, snan_large, none, fsin, 1, snan_large_quiet, none, true);
    stack_case(mode, "FSIN +inf", 1, plus_inf, none, fsin, 1, indefinite, none, true);
    stack_case(mode, "FCOS QNaN", 1, qnan_small, none, fcos, 1, qnan_small, none, false);
    stack_case(mode, "FCOS -inf", 1, minus_inf, none, fcos, 1, indefinite, none, true);

    stack_case(mode, "FSINCOS QNaN", 1, qnan_large, none, fsincos, 2, qnan_large, qnan_large, false);
    stack_case(mode, "FSINCOS SNaN", 1, snan_large, none, fsincos, 2, snan_large_quiet,
               snan_large_quiet, true);
    stack_case(mode, "FSINCOS -inf", 1, minus_inf, none, fsincos, 2, indefinite, indefinite, true);

    // ST(1) holds the tangent; the 1.0 is pushed regardless.
    stack_case(mode, "FPTAN QNaN", 1, qnan_large, none, fptan, 2, one, qnan_large, false);
    stack_case(mode, "FPTAN SNaN", 1, snan_large, none, fptan, 2, one, snan_large_quiet, true);
    stack_case(mode, "FPTAN +inf", 1, plus_inf, none, fptan, 2, one, indefinite, true);

    stack_case(mode, "FXTRACT QNaN", 1, qnan_large, none, fxtract, 2, qnan_large, qnan_large, false);
    stack_case(mode, "FXTRACT SNaN", 1, snan_large, none, fxtract, 2, snan_large_quiet,
               snan_large_quiet, true);

    stack_case(mode, "FYL2X QNaN,QNaN", 2, qnan_small, qnan_large, fyl2x, 1, qnan_large, none, false);
    stack_case(mode, "FYL2X 1,SNaN", 2, one, snan_large, fyl2x, 1, snan_large_quiet, none, true);
    stack_case(mode, "FYL2X +inf,0", 2, plus_inf, zero, fyl2x, 1, indefinite, none, true);
    stack_case(mode, "FYL2X 1,+inf", 2, one, plus_inf, fyl2x, 1, indefinite, none, true);
    stack_case(mode, "FYL2X 0,0", 2, zero, zero, fyl2x, 1, indefinite, none, true);
    stack_case(mode, "FYL2XP1 QNaN,2", 2, qnan_large, two, fyl2xp1, 1, qnan_large, none, false);
    stack_case(mode, "FPATAN 1,QNaN", 2, one, qnan_small, fpatan, 1, qnan_small, none, false);
    stack_case(mode, "FPATAN SNaN,SNaN", 2, snan_small, snan_large, fpatan, 1, snan_large_quiet,
               none, true);

    // Ordinary operands still take the computed path.
    X87::core f;
    f.set_mode(mode);
    f.init();
    f.push(X87::core::xv(zero));
    f.fptan();
    expect("FPTAN 0 ST(0)", mode, f, f.get(0).x, one, false);
    expect("FPTAN 0 ST(1)", mode, f, f.get(1).x, zero, false);
}

} // namespace

int main() {
    for (const u8 mode : {X87::core::EXACT, X87::core::GUARDED_HOST}) {
        test_nan_results(mode);
        test_two_nans(mode);
        test_transcendental_nans(mode);
    }
    std::printf("x87 unit: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
