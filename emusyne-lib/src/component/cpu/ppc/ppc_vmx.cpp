#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

#include "helpers/report_unmodelled.h"
#include "ppc_vmx.h"

// The vector unit: Book I's vector facility as the Xenon has it (Power ISA 3.1B Book I chapter 6
// for its instructions; the Xenon's lvlx/lvrx/stvlx/stvrx family) and the Xenon's VMX128 extension
// (128 registers, its own encodings and instructions). VMX128 has no public specification: its
// encodings and the meaning of its own instructions (the multiply-adds that reuse vD, the dot
// products, vpermwi128, vrlimi128, the Direct3D packs) are Xenia's (src/xenia/cpu/ppc, its x64
// backend's PACK and UNPACK; BSD; documentation only).
//
// Accuracy is a JIT's (2026-12-02, the owner's rule: exact only where a JIT gets it for free, else
// Xenia's level), with an ARM64 host's NEON in mind:
// - Integer results are exact, and the saturating instructions set VSCR[SAT] as Book I says: NEON's
//   saturating instructions set FPSR.QC as they go, so a JIT gets SAT for nothing. (Xenia never
//   sets it, and leaves mfvscr and mtvscr unimplemented: it runs no kernel that saves the VSCR.)
// - Floating point is the host's single precision, rounded to nearest whatever the FPSCR says, as
//   Book I has it. VSCR[NJ] flushes denormal operands and results to zeros of their sign (Book I's
//   non-Java mode; NEON's FPCR.FZ, a mode a JIT sets once). The multiply-adds round the product
//   to single before adding (Xenia's vmaddfp test expects that rounding; Xenia turned its fused
//   form off for it, and the Xenon emulator does the same; Book I 3.1 fuses them, so the Xenon's
//   unit is taken to differ). NaNs are the host's.
// - The estimates vrefp and vrsqrtefp are the host's exact functions (vexptefp and vlogefp: a shared
//   polynomial, estimate_exp2 and estimate_log2), not the
//   hardware's 12-bit estimates (as Xenia, and as this core's fres and frsqrte).
// - Where Book I leaves results undefined, Xenia's choice: lvebx, lvehx and lvewx load the whole
//   aligned quadword (the element lands where Book I puts it).
namespace PPC::vmx {
namespace {

using V = vr128;
constexpr u32 NJ = 1u << 16, SAT = 1u;

// ---- Operand fields ----

// Book I's VX, VA and VC forms.
inline u32 vd(u32 op) { return (op >> 21) & 31; }
inline u32 va(u32 op) { return (op >> 16) & 31; }
inline u32 vb(u32 op) { return (op >> 11) & 31; }
inline u32 vc(u32 op) { return (op >> 6) & 31; }
// VMX128: vD's low five bits in 21-25 and its high two in 2-3; vA's in 16-20, 5 and 10; vB's in
// 11-15 and 0-1.
inline u32 d128(u32 op) { return ((op >> 21) & 31) | (((op >> 2) & 3) << 5); }
inline u32 a128(u32 op) { return ((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6); }
inline u32 b128(u32 op) { return ((op >> 11) & 31) | ((op & 3) << 5); }
inline u32 ra(u32 op) { return (op >> 16) & 31; }
inline u32 rb(u32 op) { return (op >> 11) & 31; }
inline i32 simm5(u32 field) { return static_cast<i32>(field << 27) >> 27; }

// MSR[VEC] clear: the Vector Unavailable interrupt (0xF20), the instruction not run.
bool available(core &c) {
    if (c.regs.msr & MSR_VEC) return true;
    c.interrupt(VEC_VMX_UNAVAILABLE, c.cia, 0);
    return false;
}

// ---- Elements ----

template <class T> constexpr int lanes = 16 / static_cast<int>(sizeof(T));

template <class T> T get(const V &v, int i) {
    using U = std::make_unsigned_t<T>;
    if constexpr (sizeof(T) == 4) return static_cast<T>(v.w[i]);
    else if constexpr (sizeof(T) == 2) return static_cast<T>(static_cast<U>(v.w[i >> 1] >> (16 - 16 * (i & 1))));
    else return static_cast<T>(static_cast<U>(v.w[i >> 2] >> (24 - 8 * (i & 3))));
}
template <class T> void put(V &v, int i, T x) {
    using U = std::make_unsigned_t<T>;
    const u32 u = static_cast<U>(x);
    if constexpr (sizeof(T) == 4) v.w[i] = u;
    else if constexpr (sizeof(T) == 2) {
        const int s = 16 - 16 * (i & 1);
        v.w[i >> 1] = (v.w[i >> 1] & ~(0xffffu << s)) | (u << s);
    } else {
        const int s = 24 - 8 * (i & 3);
        v.w[i >> 2] = (v.w[i >> 2] & ~(0xffu << s)) | (u << s);
    }
}
inline u8 byte(const V &v, int i) { return get<u8>(v, i); }

// A value clamped to T's range; VSCR[SAT] set where it had to be.
template <class T> T saturate(core &c, i64 x) {
    constexpr i64 lo = std::numeric_limits<T>::min(), hi = std::numeric_limits<T>::max();
    if (x < lo) {
        c.regs.vscr |= SAT;
        return static_cast<T>(lo);
    }
    if (x > hi) {
        c.regs.vscr |= SAT;
        return static_cast<T>(hi);
    }
    return static_cast<T>(x);
}

template <class T, class F> V each2(const V &a, const V &b, F f) {
    V r{};
    for (int i = 0; i < lanes<T>; ++i) put<T>(r, i, f(get<T>(a, i), get<T>(b, i)));
    return r;
}
template <class T, class F> V each1(const V &b, F f) {
    V r{};
    for (int i = 0; i < lanes<T>; ++i) put<T>(r, i, f(get<T>(b, i)));
    return r;
}

// ---- Floating point ----

inline float fl(u32 x) { return std::bit_cast<float>(x); }
inline u32 bits(float f) { return std::bit_cast<u32>(f); }
inline bool denormal(u32 x) { return (x & 0x7f800000u) == 0 && (x & 0x007fffffu) != 0; }
inline bool nan(u32 x) { return (x & 0x7fffffffu) > 0x7f800000u; }
// Non-Java mode: a denormal becomes a zero of its sign, going in and coming out.
inline u32 nj(const core &c, u32 x) { return ((c.regs.vscr & NJ) && denormal(x)) ? x & 0x80000000u : x; }
inline float in(const core &c, const V &v, int i) { return fl(nj(c, v.w[i])); }
inline u32 out(const core &c, float f) { return nj(c, bits(f)); }

template <class F> V fp2(const core &c, const V &a, const V &b, F f) {
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = out(c, f(in(c, a, i), in(c, b, i)));
    return r;
}
template <class F> V fp1(const core &c, const V &b, F f) {
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = out(c, f(in(c, b, i)));
    return r;
}
// vexptefp's and vlogefp's estimates (2026-12-06): one algorithm, here and in the JIT's NEON
// (ppc_jit.cpp emit_vmx), operation for operation, so the two tiers agree bit for bit (rule 7) and
// native code needs no call (rule 2). Cephes' single-precision exp2f and log2f polynomials: 2^x
// within 0.64 ulp, log2 within 6e-8 (the architecture asks 1/16 and 1/32). Each multiply-add is a
// fused one (fmaf, fmla), everything else one rounding at a time: no contraction here.
inline float estimate_exp2(float x) {
#pragma clang fp contract(off)
    const u32 xb = bits(x);
    if (nan(xb)) return fl(xb | 0x00400000u);
    if (x >= 128.0f) return fl(0x7f800000u);
    if (x < -126.0f) return 0.0f; // below the normal range (Java mode's denormals not given)
    const float n = std::floor(x + 0.5f);
    const float f = x - n; // in [-0.5, 0.5], exact
    float q = 1.535336188319500E-4f;
    q = std::fmaf(q, f, 1.339887440266574E-3f);
    q = std::fmaf(q, f, 9.618437357674640E-3f);
    q = std::fmaf(q, f, 5.550332471162809E-2f);
    q = std::fmaf(q, f, 2.402264791363012E-1f);
    q = std::fmaf(q, f, 6.931472028550421E-1f);
    const float p = std::fmaf(q, f, 1.0f);
    return fl(bits(p) + (static_cast<u32>(static_cast<i32>(n)) << 23));
}
inline float estimate_log2(float x) {
#pragma clang fp contract(off)
    u32 xb = bits(x);
    if (nan(xb)) return fl(xb | 0x00400000u);
    if (xb == 0x7f800000u) return x;
    if (!(xb & 0x7fffffffu)) return fl(0xff800000u); // a zero: -inf
    if (xb & 0x80000000u) return fl(0x7fc00000u);   // below zero: the default NaN
    i32 adjust = 0;
    if (!(xb & 0x7f800000u)) xb = bits(x * 8388608.0f), adjust = -23; // a denormal (Java mode only)
    i32 e = static_cast<i32>((xb >> 23) & 0xff) - 127 + adjust;
    u32 mb = (xb & 0x007fffffu) | 0x3f800000u;
    if (mb > 0x3fb504f3u) mb -= 0x00800000u, ++e; // the mantissa in [sqrt(1/2), sqrt(2)]
    const float t = fl(mb) - 1.0f;
    const float z = t * t;
    float q = 7.0376836292E-2f;
    q = std::fmaf(q, t, -1.1514610310E-1f);
    q = std::fmaf(q, t, 1.1676998740E-1f);
    q = std::fmaf(q, t, -1.2420140846E-1f);
    q = std::fmaf(q, t, 1.4249322787E-1f);
    q = std::fmaf(q, t, -1.6668057665E-1f);
    q = std::fmaf(q, t, 2.0000714765E-1f);
    q = std::fmaf(q, t, -2.4999993993E-1f);
    q = std::fmaf(q, t, 3.3333331174E-1f);
    float y = t * (z * q);
    y = std::fmaf(z, -0.5f, y);
    constexpr float LOG2EA = 0.44269504088896340736f;
    float w = y * LOG2EA;
    w = std::fmaf(t, LOG2EA, w);
    w = w + y;
    w = w + t;
    return w + static_cast<float>(e);
}

template <class F> V fp3(const core &c, const V &a, const V &b, const V &d, F f) {
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = out(c, f(in(c, a, i), in(c, b, i), in(c, d, i)));
    return r;
}

// The vector multiply-adds: the product rounded to single (a denormal one flushed as any result is: a host's flush mode
// does it to a multiply by itself), then the sum.
inline float madd(const core &c, float x, float y, float z) { return fl(out(c, x * y)) + z; }

// Book I's vmaxfp and vminfp: a NaN operand gives that NaN, quieted; +0 is above -0.
float fmax_vmx(float a, float b) {
    if (std::isnan(a)) return fl(bits(a) | 0x00400000u);
    if (std::isnan(b)) return fl(bits(b) | 0x00400000u);
    if (a == b) return std::signbit(a) ? b : a;
    return a > b ? a : b;
}
float fmin_vmx(float a, float b) {
    if (std::isnan(a)) return fl(bits(a) | 0x00400000u);
    if (std::isnan(b)) return fl(bits(b) | 0x00400000u);
    if (a == b) return std::signbit(a) ? a : b;
    return a < b ? a : b;
}

// vctsxs/vctuxs (Book I's si32_ and ui32_CONVERT_FROM_BFP32): x * 2^scale, toward zero, saturated.
u32 to_signed(core &c, u32 x, u32 scale) {
    if (nan(x)) return 0;
    const double v = std::trunc(static_cast<double>(fl(x)) * std::ldexp(1.0, static_cast<int>(scale)));
    if (v > 2147483647.0) return c.regs.vscr |= SAT, 0x7fffffffu;
    if (v < -2147483648.0) return c.regs.vscr |= SAT, 0x80000000u;
    return static_cast<u32>(static_cast<i32>(v));
}
u32 to_unsigned(core &c, u32 x, u32 scale) {
    if (nan(x)) return 0;
    const double v = std::trunc(static_cast<double>(fl(x)) * std::ldexp(1.0, static_cast<int>(scale)));
    if (v > 4294967295.0) return c.regs.vscr |= SAT, 0xffffffffu;
    if (v < 0) return c.regs.vscr |= SAT, 0u;
    return static_cast<u32>(v);
}

// ---- Memory ----

u64 ea_mode(const core &c, u64 ea) { return c.mode64() ? ea : (ea & 0xffffffffull); }
u64 x_ea(const core &c, u32 a, u32 b) { return ea_mode(c, (a ? c.regs.gpr[a] : 0) + c.regs.gpr[b]); }

V load_quad(core &c, u64 ea) {
    ea &= ~15ull;
    V r{};
    const u64 hi = c.read(ea, 8), lo = c.read(ea + 8, 8);
    r.w[0] = static_cast<u32>(hi >> 32);
    r.w[1] = static_cast<u32>(hi);
    r.w[2] = static_cast<u32>(lo >> 32);
    r.w[3] = static_cast<u32>(lo);
    return r;
}
void store_quad(core &c, u64 ea, const V &v) {
    ea &= ~15ull;
    c.write(ea, 8, (static_cast<u64>(v.w[0]) << 32) | v.w[1]);
    c.write(ea + 8, 8, (static_cast<u64>(v.w[2]) << 32) | v.w[3]);
}

// ---- The instructions, by register numbers (shared by the 32- and 128-register forms) ----

using I = core &;

void lvx_(I c, u32 d, u32 a, u32 b) { c.regs.vr[d] = load_quad(c, x_ea(c, a, b)); }
void stvx_(I c, u32 s, u32 a, u32 b) { store_quad(c, x_ea(c, a, b), c.regs.vr[s]); }
// lvsl/lvsr: the permute control for a shift by the address's low four bits.
void lvsl_(I c, u32 d, u32 a, u32 b) {
    const u32 sh = x_ea(c, a, b) & 15;
    V r{};
    for (int i = 0; i < 16; ++i) put<u8>(r, i, static_cast<u8>(sh + i));
    c.regs.vr[d] = r;
}
void lvsr_(I c, u32 d, u32 a, u32 b) {
    const u32 sh = x_ea(c, a, b) & 15;
    V r{};
    for (int i = 0; i < 16; ++i) put<u8>(r, i, static_cast<u8>(16 - sh + i));
    c.regs.vr[d] = r;
}
// lvlx: the bytes from the address to the end of its quadword, at the left; zeros after.
void lvlx_(I c, u32 d, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b);
    const V q = load_quad(c, ea);
    const int sh = static_cast<int>(ea & 15);
    V r{};
    for (int i = 0; i + sh < 16; ++i) put<u8>(r, i, byte(q, i + sh));
    c.regs.vr[d] = r;
}
// lvrx: the bytes of the quadword before the address, at the right; zeros before (all zeros when
// the address is aligned).
void lvrx_(I c, u32 d, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b);
    const int sh = static_cast<int>(ea & 15);
    V r{};
    if (sh) {
        const V q = load_quad(c, ea);
        for (int i = 0; i < sh; ++i) put<u8>(r, 16 - sh + i, byte(q, i));
    }
    c.regs.vr[d] = r;
}
void stvlx_(I c, u32 s, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b);
    const V v = c.regs.vr[s];
    for (int i = 0; i < 16 - static_cast<int>(ea & 15); ++i) c.write(ea + i, 1, byte(v, i));
}
void stvrx_(I c, u32 s, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b);
    const int sh = static_cast<int>(ea & 15);
    const V v = c.regs.vr[s];
    for (int i = 0; i < sh; ++i) c.write((ea & ~15ull) + i, 1, byte(v, 16 - sh + i));
}
void stvebx_(I c, u32 s, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b);
    c.write(ea, 1, byte(c.regs.vr[s], static_cast<int>(ea & 15)));
}
void stvehx_(I c, u32 s, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b) & ~1ull;
    c.write(ea, 2, get<u16>(c.regs.vr[s], static_cast<int>((ea & 15) >> 1)));
}
void stvewx_(I c, u32 s, u32 a, u32 b) {
    const u64 ea = x_ea(c, a, b) & ~3ull;
    c.write(ea, 4, c.regs.vr[s].w[(ea & 15) >> 2]);
}

// Integer arithmetic.
template <class T> V add_mod(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return static_cast<T>(x + y); });
}
template <class T> V sub_mod(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return static_cast<T>(x - y); });
}
template <class T> V add_sat(core &c, const V &a, const V &b) {
    return each2<T>(a, b, [&](T x, T y) { return saturate<T>(c, static_cast<i64>(x) + static_cast<i64>(y)); });
}
template <class T> V sub_sat(core &c, const V &a, const V &b) {
    return each2<T>(a, b, [&](T x, T y) { return saturate<T>(c, static_cast<i64>(x) - static_cast<i64>(y)); });
}
template <class T> V avg(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return static_cast<T>((static_cast<i64>(x) + static_cast<i64>(y) + 1) >> 1); });
}
template <class T> V vmax(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return x > y ? x : y; });
}
template <class T> V vmin(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return x < y ? x : y; });
}
template <class T> V cmp_eq(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return static_cast<T>(x == y ? -1 : 0); });
}
template <class T> V cmp_gt(const V &a, const V &b) {
    return each2<T>(a, b, [](T x, T y) { return static_cast<T>(x > y ? -1 : 0); });
}
// Rotates and shifts by each element of b, modulo the element's width.
template <class T> V rotl(const V &a, const V &b) {
    using U = std::make_unsigned_t<T>;
    return each2<U>(a, b, [](U x, U y) { return std::rotl(x, static_cast<int>(y % (8 * sizeof(U)))); });
}
template <class T> V shl(const V &a, const V &b) {
    using U = std::make_unsigned_t<T>;
    return each2<U>(a, b, [](U x, U y) { return static_cast<U>(x << (y % (8 * sizeof(U)))); });
}
template <class T> V shr(const V &a, const V &b) {
    using U = std::make_unsigned_t<T>;
    return each2<U>(a, b, [](U x, U y) { return static_cast<U>(x >> (y % (8 * sizeof(U)))); });
}
template <class T> V sra(const V &a, const V &b) {
    using S = std::make_signed_t<T>;
    using U = std::make_unsigned_t<T>;
    return each2<S>(a, b, [](S x, S y) { return static_cast<S>(x >> (static_cast<U>(y) % (8 * sizeof(S)))); });
}

// Merges: the high (first) or low halves of a and b, interleaved.
template <class T> V merge(const V &a, const V &b, bool low) {
    V r{};
    const int half = lanes<T> / 2, from = low ? half : 0;
    for (int i = 0; i < half; ++i) {
        put<T>(r, 2 * i, get<T>(a, from + i));
        put<T>(r, 2 * i + 1, get<T>(b, from + i));
    }
    return r;
}
template <class T> V splat(const V &b, u32 element) {
    const T x = get<T>(b, static_cast<int>(element % lanes<T>));
    V r{};
    for (int i = 0; i < lanes<T>; ++i) put<T>(r, i, x);
    return r;
}
template <class T> V splat_imm(i32 x) {
    V r{};
    for (int i = 0; i < lanes<T>; ++i) put<T>(r, i, static_cast<T>(x));
    return r;
}

// Packs: a's elements then b's, each narrowed to N. In signed or unsigned, out saturated or
// modulo.
template <class From, class To, bool Saturate> V pack(core &c, const V &a, const V &b) {
    V r{};
    constexpr int n = lanes<From>;
    for (int i = 0; i < 2 * n; ++i) {
        const From x = i < n ? get<From>(a, i) : get<From>(b, i - n);
        put<To>(r, i, Saturate ? saturate<To>(c, static_cast<i64>(x)) : static_cast<To>(x));
    }
    return r;
}
// Unpacks: the high or low half of b's elements, sign-extended to twice their width.
template <class From, class To> V unpack(const V &b, bool low) {
    V r{};
    constexpr int n = lanes<To>;
    for (int i = 0; i < n; ++i) put<To>(r, i, static_cast<To>(get<From>(b, (low ? n : 0) + i)));
    return r;
}
// The 1:5:5:5 pixel pack and unpack.
V pkpx(const V &a, const V &b) {
    V r{};
    for (int i = 0; i < 8; ++i) {
        const u32 w = i < 4 ? a.w[i] : b.w[i - 4];
        put<u16>(r, i, static_cast<u16>(((w >> 24) & 1) << 15 | ((w >> 19) & 0x1f) << 10 | ((w >> 11) & 0x1f) << 5 | ((w >> 3) & 0x1f)));
    }
    return r;
}
V upkpx(const V &b, bool low) {
    V r{};
    for (int i = 0; i < 4; ++i) {
        const u16 h = get<u16>(b, (low ? 4 : 0) + i);
        r.w[i] = ((h & 0x8000) ? 0xff000000u : 0) | ((h >> 10) & 0x1fu) << 16 | ((h >> 5) & 0x1fu) << 8 | (h & 0x1fu);
    }
    return r;
}

// Products of the even or odd elements, at twice the width.
template <class T, class W> V mul_half(const V &a, const V &b, bool odd) {
    V r{};
    for (int i = 0; i < lanes<W>; ++i) {
        const int e = 2 * i + (odd ? 1 : 0);
        put<W>(r, i, static_cast<W>(static_cast<W>(get<T>(a, e)) * static_cast<W>(get<T>(b, e))));
    }
    return r;
}

// Whole-register shifts: by bits (vsl, vsr: b's last byte's low three bits; Book I has every byte
// give the same count) and by octets (vslo, vsro: its bits 1-4).
V shift_bits(const V &a, u32 n, bool left) {
    n &= 7;
    if (!n) return a;
    V r{};
    for (int i = 0; i < 16; ++i) {
        u32 x;
        if (left) x = (static_cast<u32>(byte(a, i)) << n) | (i < 15 ? byte(a, i + 1) >> (8 - n) : 0);
        else x = (static_cast<u32>(byte(a, i)) >> n) | (i > 0 ? static_cast<u32>(byte(a, i - 1)) << (8 - n) : 0);
        put<u8>(r, i, static_cast<u8>(x));
    }
    return r;
}
V shift_octets(const V &a, u32 n, bool left) {
    V r{};
    for (int i = 0; i < 16; ++i) {
        const int from = left ? i + static_cast<int>(n) : i - static_cast<int>(n);
        put<u8>(r, i, (from >= 0 && from < 16) ? byte(a, from) : 0);
    }
    return r;
}
V sldoi(const V &a, const V &b, u32 sh) {
    V r{};
    for (int i = 0; i < 16; ++i) {
        const int j = i + static_cast<int>(sh & 15);
        put<u8>(r, i, j < 16 ? byte(a, j) : byte(b, j - 16));
    }
    return r;
}
V perm(const V &a, const V &b, const V &control) {
    V r{};
    for (int i = 0; i < 16; ++i) {
        const int j = byte(control, i) & 31;
        put<u8>(r, i, j < 16 ? byte(a, j) : byte(b, j - 16));
    }
    return r;
}
V sel(const V &a, const V &b, const V &mask) {
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = (a.w[i] & ~mask.w[i]) | (b.w[i] & mask.w[i]);
    return r;
}

// CR6 for a compare's record form: all true in bit 3 (LT's place), none true in bit 1 (EQ's).
void record_cr6(core &c, const V &r) {
    bool all = true, none = true;
    for (u32 w : r.w) {
        all = all && w == 0xffffffffu;
        none = none && w == 0;
    }
    c.regs.crf[6] = static_cast<u8>((all ? 8 : 0) | (none ? 2 : 0));
}
template <class F> V fcmp(const core &c, const V &a, const V &b, F f) {
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = f(in(c, a, i), in(c, b, i)) ? 0xffffffffu : 0;
    return r;
}
// vcmpbfp: bit 0 when a > b (not within), bit 1 when a < -b; a NaN sets both. Its record form
// sets CR6 bit 1 (EQ's place) when every element was within bounds.
void cmpbfp_(I c, u32 d, u32 a_, u32 b_, bool rc) {
    const V a = c.regs.vr[a_], b = c.regs.vr[b_];
    V r{};
    for (int i = 0; i < 4; ++i) {
        const float x = in(c, a, i), y = in(c, b, i);
        const bool le = x <= y, ge = x >= -y;
        r.w[i] = (le ? 0 : 0x80000000u) | (ge ? 0 : 0x40000000u);
    }
    c.regs.vr[d] = r;
    if (rc) c.regs.crf[6] = static_cast<u8>((r.w[0] | r.w[1] | r.w[2] | r.w[3]) ? 0 : 2);
}

// vrlimi128: b rotated left by z words, then the words IMM selects (bit 3 x ... bit 0 w) put into d.
V rlimi(const V &d, const V &b, u32 mask, u32 z) {
    V r = d;
    for (int i = 0; i < 4; ++i)
        if (mask & (8u >> i)) r.w[i] = b.w[(i + z) & 3];
    return r;
}

// ---- VMX128's Direct3D packs (vpkd3d128, vupkd3d128) ----
//
// Xenia's (x64 backend PACK/UNPACK, documentation only). The packs take floats biased so the value
// sits in the mantissa (3.0 + n * 2^-22 for D3DCOLOR's 0-255, SHORT's -32767-32767 and the packed
// formats' signed fields; FLOAT16 converts properly), clamp them, and pack the low bits into word 3
// (32-bit formats) or words 2-3 (64-bit ones); the unpacks undo it.
enum d3d : u32 { D3DCOLOR, NORMSHORT2, NORMPACKED32, FLOAT16_2, NORMSHORT4, FLOAT16_4, NORMPACKED64 };

// x86's maxps then minps on the raw floats: a NaN becomes lo.
u32 clamp_bias(u32 x, u32 lo, u32 hi) {
    const float f = fl(x), l = fl(lo), h = fl(hi);
    const float m = f > l ? f : l;
    return bits(m < h ? m : h);
}

// IEEE half from single, rounded toward zero (Xenia: F16C with that mode).
u16 to_half(u32 x) {
    const u32 sign = (x >> 16) & 0x8000u;
    const int exp = static_cast<int>((x >> 23) & 0xff);
    const u32 mant = x & 0x7fffffu;
    if (exp == 0xff) return static_cast<u16>(sign | 0x7c00u | (mant ? 0x200u | (mant >> 13) : 0));
    const int e = exp - 127 + 15;
    if (e >= 31) return static_cast<u16>(sign | 0x7bffu); // toward zero: the largest finite
    if (e <= 0) {
        if (e < -10) return static_cast<u16>(sign);
        const u32 m = mant | 0x800000u;
        return static_cast<u16>(sign | (m >> (14 - e)));
    }
    return static_cast<u16>(sign | (static_cast<u32>(e) << 10) | (mant >> 13));
}
u32 from_half(u16 h) {
    const u32 sign = static_cast<u32>(h & 0x8000u) << 16;
    const u32 exp = (h >> 10) & 0x1f, mant = h & 0x3ffu;
    if (exp == 0x1f) return sign | 0x7f800000u | (mant << 13);
    if (exp == 0) {
        if (!mant) return sign;
        return bits(std::ldexp(static_cast<float>(mant), -24)) | sign;
    }
    return sign | ((exp - 15 + 127) << 23) | (mant << 13);
}

bool pack_d3d(core &c, u32 type, const V &s, V &p) {
    p = V{};
    switch (type) {
        case D3DCOLOR: {
            u32 b[4];
            for (int i = 0; i < 4; ++i) b[i] = clamp_bias(s.w[i], 0x40400000u, 0x404000ffu) & 0xff;
            p.w[3] = b[3] << 24 | b[0] << 16 | b[1] << 8 | b[2];
            return true;
        }
        case NORMSHORT2:
        case NORMSHORT4: {
            u32 h[4];
            for (int i = 0; i < 4; ++i) h[i] = clamp_bias(s.w[i], 0x403f8001u, 0x40407fffu) & 0xffff;
            if (type == NORMSHORT2) p.w[3] = h[0] << 16 | h[1];
            else p.w[2] = h[0] << 16 | h[1], p.w[3] = h[2] << 16 | h[3];
            return true;
        }
        case NORMPACKED32: {
            u32 v = 0;
            for (int i = 0; i < 3; ++i) v |= (clamp_bias(s.w[i], 0x403ffe01u, 0x404001ffu) & 0x3ff) << (10 * i);
            v |= (clamp_bias(s.w[3], 0x40400000u, 0x40400003u) & 3) << 30;
            p.w[3] = v;
            return true;
        }
        case FLOAT16_2:
            p.w[3] = static_cast<u32>(to_half(s.w[0])) << 16 | to_half(s.w[1]);
            return true;
        case FLOAT16_4:
            p.w[2] = static_cast<u32>(to_half(s.w[0])) << 16 | to_half(s.w[1]);
            p.w[3] = static_cast<u32>(to_half(s.w[2])) << 16 | to_half(s.w[3]);
            return true;
        case NORMPACKED64: {
            u64 v = 0;
            for (int i = 0; i < 3; ++i) v |= static_cast<u64>(clamp_bias(s.w[i], 0x40380001u, 0x4047ffffu) & 0xfffff) << (20 * i);
            v |= static_cast<u64>(clamp_bias(s.w[3], 0x40400000u, 0x4040000fu) & 0xf) << 60;
            p.w[2] = static_cast<u32>(v >> 32);
            p.w[3] = static_cast<u32>(v);
            return true;
        }
    }
    c.stop("vpkd3d128 with Direct3D type %u: Xenia names none there", type);
    return false;
}

u32 biased(i32 n, u32 base) { return static_cast<u32>(static_cast<i32>(base) + n); }
inline i32 sext(u32 x, int width) { return static_cast<i32>(x << (32 - width)) >> (32 - width); }
constexpr u32 THREE = 0x40400000u, ONE = 0x3f800000u, QNAN = 0x7fc00000u;

bool unpack_d3d(core &c, u32 type, const V &s, V &r) {
    r = V{};
    switch (type) {
        case D3DCOLOR: {
            const u32 w = s.w[3];
            r.w[0] = ONE | ((w >> 16) & 0xff);
            r.w[1] = ONE | ((w >> 8) & 0xff);
            r.w[2] = ONE | (w & 0xff);
            r.w[3] = ONE | (w >> 24);
            return true;
        }
        case NORMSHORT2:
        case NORMSHORT4: {
            // A field of -32768 gives a quiet NaN (Xenia: "negative overflow").
            auto field = [](u32 h) {
                const u32 v = biased(sext(h, 16), THREE);
                return v == 0x403f8000u ? QNAN : v;
            };
            if (type == NORMSHORT2) {
                r.w[0] = field(s.w[3] >> 16);
                r.w[1] = field(s.w[3] & 0xffff);
                r.w[2] = 0;
                r.w[3] = ONE;
            } else {
                r.w[0] = field(s.w[2] >> 16);
                r.w[1] = field(s.w[2] & 0xffff);
                r.w[2] = field(s.w[3] >> 16);
                r.w[3] = field(s.w[3] & 0xffff);
            }
            return true;
        }
        case NORMPACKED32: {
            const u32 w = s.w[3];
            for (int i = 0; i < 3; ++i) {
                const u32 v = biased(sext((w >> (10 * i)) & 0x3ff, 10), THREE);
                r.w[i] = v == 0x403ffe00u ? QNAN : v;
            }
            r.w[3] = ONE + (w >> 30);
            return true;
        }
        case FLOAT16_2:
            r.w[0] = from_half(static_cast<u16>(s.w[3] >> 16));
            r.w[1] = from_half(static_cast<u16>(s.w[3]));
            r.w[2] = 0;
            r.w[3] = ONE;
            return true;
        case FLOAT16_4:
            r.w[0] = from_half(static_cast<u16>(s.w[2] >> 16));
            r.w[1] = from_half(static_cast<u16>(s.w[2]));
            r.w[2] = from_half(static_cast<u16>(s.w[3] >> 16));
            r.w[3] = from_half(static_cast<u16>(s.w[3]));
            return true;
        case NORMPACKED64: {
            const u64 q = static_cast<u64>(s.w[2]) << 32 | s.w[3];
            for (int i = 0; i < 3; ++i) {
                const u32 v = biased(sext(static_cast<u32>((q >> (20 * i)) & 0xfffff), 20), THREE);
                r.w[i] = v == 0x40380000u ? QNAN : v;
            }
            r.w[3] = ONE + static_cast<u32>(q >> 60);
            return true;
        }
    }
    c.stop("vupkd3d128 with Direct3D type %u: Xenia names none there", type);
    return false;
}

// vpkd3d128's placement: pack (IMM's low two bits) and shift (z) pick which words of vD the
// packed words replace (Xenia's permute controls; pack 0 has none there).
bool place_d3d(core &c, u32 pack, u32 shift, V &d, const V &p) {
    switch (pack) {
        case 1: // one word, from p.w[3]
            d.w[3 - shift] = p.w[3];
            return true;
        case 2:
        case 3:
            switch (shift) {
                case 0: d.w[2] = p.w[2], d.w[3] = p.w[3]; return true;
                case 1: d.w[1] = p.w[2], d.w[2] = p.w[3]; return true;
                case 2: d.w[0] = p.w[2], d.w[1] = p.w[3]; return true;
                case 3:
                    if (pack == 2) d.w[0] = p.w[3];
                    else d.w[3] = p.w[2];
                    return true;
            }
    }
    c.stop("vpkd3d128 with pack %u: Xenia gives it no placement", pack);
    return false;
}

// ---- Opcode handlers ----

#define VX_OP(name, body)                                                                             \
    void op_##name(core &c, u32 op) {                                                                 \
        if (!available(c)) return;                                                                    \
        const V a = c.regs.vr[va(op)], b = c.regs.vr[vb(op)];                                         \
        (void)a;                                                                                      \
        (void)b;                                                                                      \
        c.regs.vr[vd(op)] = (body);                                                                   \
    }
#define VX128_OP(name, body)                                                                          \
    void op_##name(core &c, u32 op) {                                                                 \
        if (!available(c)) return;                                                                    \
        const V a = c.regs.vr[a128(op)], b = c.regs.vr[b128(op)], d = c.regs.vr[d128(op)];            \
        (void)a;                                                                                      \
        (void)b;                                                                                      \
        (void)d;                                                                                      \
        c.regs.vr[d128(op)] = (body);                                                                 \
    }
#define VA_OP(name, body)                                                                             \
    void op_##name(core &c, u32 op) {                                                                 \
        if (!available(c)) return;                                                                    \
        const V a = c.regs.vr[va(op)], b = c.regs.vr[vb(op)], cc = c.regs.vr[vc(op)];                 \
        c.regs.vr[vd(op)] = (body);                                                                   \
    }
#define MEM_OP(name, impl)                                                                            \
    void op_##name(core &c, u32 op) {                                                                 \
        if (available(c)) impl(c, vd(op), ra(op), rb(op));                                            \
    }                                                                                                 \
    void op_##name##128(core &c, u32 op) {                                                            \
        if (available(c)) impl(c, d128(op), ra(op), rb(op));                                          \
    }

// Loads and stores. The l forms (LRU hints) are the plain ones here.
MEM_OP(lvx, lvx_)
MEM_OP(lvxl, lvx_)
MEM_OP(stvx, stvx_)
MEM_OP(stvxl, stvx_)
MEM_OP(lvsl, lvsl_)
MEM_OP(lvsr, lvsr_)
MEM_OP(lvlx, lvlx_)
MEM_OP(lvlxl, lvlx_)
MEM_OP(lvrx, lvrx_)
MEM_OP(lvrxl, lvrx_)
MEM_OP(stvlx, stvlx_)
MEM_OP(stvlxl, stvlx_)
MEM_OP(stvrx, stvrx_)
MEM_OP(stvrxl, stvrx_)
MEM_OP(lvewx, lvx_)
MEM_OP(stvewx, stvewx_)
void op_lvebx(core &c, u32 op) {
    if (available(c)) lvx_(c, vd(op), ra(op), rb(op));
}
void op_lvehx(core &c, u32 op) {
    if (available(c)) lvx_(c, vd(op), ra(op), rb(op));
}
void op_stvebx(core &c, u32 op) {
    if (available(c)) stvebx_(c, vd(op), ra(op), rb(op));
}
void op_stvehx(core &c, u32 op) {
    if (available(c)) stvehx_(c, vd(op), ra(op), rb(op));
}

// The VSCR.
void op_mfvscr(core &c, u32 op) {
    if (!available(c)) return;
    V r{};
    r.w[3] = c.regs.vscr;
    c.regs.vr[vd(op)] = r;
}
void op_mtvscr(core &c, u32 op) {
    if (!available(c)) return;
    c.regs.vscr = c.regs.vr[vb(op)].w[3] & (NJ | SAT);
}

// Integer add and subtract.
VX_OP(vaddubm, add_mod<u8>(a, b))
VX_OP(vadduhm, add_mod<u16>(a, b))
VX_OP(vadduwm, add_mod<u32>(a, b))
VX_OP(vaddubs, add_sat<u8>(c, a, b))
VX_OP(vadduhs, add_sat<u16>(c, a, b))
VX_OP(vadduws, add_sat<u32>(c, a, b))
VX_OP(vaddsbs, add_sat<i8>(c, a, b))
VX_OP(vaddshs, add_sat<i16>(c, a, b))
VX_OP(vaddsws, add_sat<i32>(c, a, b))
VX_OP(vaddcuw, each2<u32>(a, b, [](u32 x, u32 y) { return static_cast<u32>((static_cast<u64>(x) + y) >> 32); }))
VX_OP(vsububm, sub_mod<u8>(a, b))
VX_OP(vsubuhm, sub_mod<u16>(a, b))
VX_OP(vsubuwm, sub_mod<u32>(a, b))
VX_OP(vsububs, sub_sat<u8>(c, a, b))
VX_OP(vsubuhs, sub_sat<u16>(c, a, b))
VX_OP(vsubuws, sub_sat<u32>(c, a, b))
VX_OP(vsubsbs, sub_sat<i8>(c, a, b))
VX_OP(vsubshs, sub_sat<i16>(c, a, b))
VX_OP(vsubsws, sub_sat<i32>(c, a, b))
VX_OP(vsubcuw, each2<u32>(a, b, [](u32 x, u32 y) { return x >= y ? 1u : 0u; }))
VX_OP(vavgub, avg<u8>(a, b))
VX_OP(vavguh, avg<u16>(a, b))
VX_OP(vavguw, avg<u32>(a, b))
VX_OP(vavgsb, avg<i8>(a, b))
VX_OP(vavgsh, avg<i16>(a, b))
VX_OP(vavgsw, avg<i32>(a, b))
VX_OP(vmaxub, vmax<u8>(a, b))
VX_OP(vmaxuh, vmax<u16>(a, b))
VX_OP(vmaxuw, vmax<u32>(a, b))
VX_OP(vmaxsb, vmax<i8>(a, b))
VX_OP(vmaxsh, vmax<i16>(a, b))
VX_OP(vmaxsw, vmax<i32>(a, b))
VX_OP(vminub, vmin<u8>(a, b))
VX_OP(vminuh, vmin<u16>(a, b))
VX_OP(vminuw, vmin<u32>(a, b))
VX_OP(vminsb, vmin<i8>(a, b))
VX_OP(vminsh, vmin<i16>(a, b))
VX_OP(vminsw, vmin<i32>(a, b))

// Multiplies.
VX_OP(vmuleub, (mul_half<u8, u16>(a, b, false)))
VX_OP(vmuleuh, (mul_half<u16, u32>(a, b, false)))
VX_OP(vmulesb, (mul_half<i8, i16>(a, b, false)))
VX_OP(vmulesh, (mul_half<i16, i32>(a, b, false)))
VX_OP(vmuloub, (mul_half<u8, u16>(a, b, true)))
VX_OP(vmulouh, (mul_half<u16, u32>(a, b, true)))
VX_OP(vmulosb, (mul_half<i8, i16>(a, b, true)))
VX_OP(vmulosh, (mul_half<i16, i32>(a, b, true)))

// Multiply-adds and multiply-sums (VA form).
V mhadd(core &c, const V &a, const V &b, const V &cc, bool round) {
    V r{};
    for (int i = 0; i < 8; ++i) {
        const i64 p = static_cast<i64>(get<i16>(a, i)) * get<i16>(b, i) + (round ? 0x4000 : 0);
        put<i16>(r, i, saturate<i16>(c, (p >> 15) + get<i16>(cc, i)));
    }
    return r;
}
VA_OP(vmhaddshs, mhadd(c, a, b, cc, false))
VA_OP(vmhraddshs, mhadd(c, a, b, cc, true))
VA_OP(vmladduhm, ([&] {
          V r{};
          for (int i = 0; i < 8; ++i)
              put<u16>(r, i, static_cast<u16>(get<u16>(a, i) * get<u16>(b, i) + get<u16>(cc, i)));
          return r;
      }()))
template <class TA, class TB> V msum(core &c, const V &a, const V &b, const V &cc, bool saturating, bool sign) {
    V r{};
    constexpr int per = 4 / static_cast<int>(sizeof(TA));
    for (int i = 0; i < 4; ++i) {
        i64 s = sign ? static_cast<i64>(static_cast<i32>(cc.w[i])) : static_cast<i64>(cc.w[i]);
        for (int k = 0; k < per; ++k)
            s += static_cast<i64>(get<TA>(a, i * per + k)) * static_cast<i64>(get<TB>(b, i * per + k));
        if (!saturating) r.w[i] = static_cast<u32>(s);
        else r.w[i] = sign ? static_cast<u32>(saturate<i32>(c, s)) : saturate<u32>(c, s);
    }
    return r;
}
VA_OP(vmsumubm, (msum<u8, u8>(c, a, b, cc, false, false)))
VA_OP(vmsummbm, (msum<i8, u8>(c, a, b, cc, false, true)))
VA_OP(vmsumuhm, (msum<u16, u16>(c, a, b, cc, false, false)))
VA_OP(vmsumuhs, (msum<u16, u16>(c, a, b, cc, true, false)))
VA_OP(vmsumshm, (msum<i16, i16>(c, a, b, cc, false, true)))
VA_OP(vmsumshs, (msum<i16, i16>(c, a, b, cc, true, true)))

// Sums across.
VX_OP(vsum4ubs, ([&] {
          V r{};
          for (int i = 0; i < 4; ++i) {
              i64 s = b.w[i];
              for (int k = 0; k < 4; ++k) s += get<u8>(a, 4 * i + k);
              r.w[i] = saturate<u32>(c, s);
          }
          return r;
      }()))
VX_OP(vsum4sbs, ([&] {
          V r{};
          for (int i = 0; i < 4; ++i) {
              i64 s = static_cast<i32>(b.w[i]);
              for (int k = 0; k < 4; ++k) s += get<i8>(a, 4 * i + k);
              r.w[i] = static_cast<u32>(saturate<i32>(c, s));
          }
          return r;
      }()))
VX_OP(vsum4shs, ([&] {
          V r{};
          for (int i = 0; i < 4; ++i) {
              const i64 s = static_cast<i64>(static_cast<i32>(b.w[i])) + get<i16>(a, 2 * i) + get<i16>(a, 2 * i + 1);
              r.w[i] = static_cast<u32>(saturate<i32>(c, s));
          }
          return r;
      }()))
VX_OP(vsum2sws, ([&] {
          V r{};
          for (int i = 0; i < 2; ++i) {
              const i64 s = static_cast<i64>(static_cast<i32>(a.w[2 * i])) + static_cast<i32>(a.w[2 * i + 1]) +
                            static_cast<i32>(b.w[2 * i + 1]);
              r.w[2 * i + 1] = static_cast<u32>(saturate<i32>(c, s));
          }
          return r;
      }()))
VX_OP(vsumsws, ([&] {
          V r{};
          i64 s = static_cast<i32>(b.w[3]);
          for (int i = 0; i < 4; ++i) s += static_cast<i32>(a.w[i]);
          r.w[3] = static_cast<u32>(saturate<i32>(c, s));
          return r;
      }()))

// Logical.
VX_OP(vand, (each2<u32>(a, b, [](u32 x, u32 y) { return x & y; })))
VX_OP(vandc, (each2<u32>(a, b, [](u32 x, u32 y) { return x & ~y; })))
VX_OP(vor, (each2<u32>(a, b, [](u32 x, u32 y) { return x | y; })))
VX_OP(vnor, (each2<u32>(a, b, [](u32 x, u32 y) { return ~(x | y); })))
VX_OP(vxor, (each2<u32>(a, b, [](u32 x, u32 y) { return x ^ y; })))
VA_OP(vsel, sel(a, b, cc))

// Rotates and shifts.
VX_OP(vrlb, rotl<u8>(a, b))
VX_OP(vrlh, rotl<u16>(a, b))
VX_OP(vrlw, rotl<u32>(a, b))
VX_OP(vslb, shl<u8>(a, b))
VX_OP(vslh, shl<u16>(a, b))
VX_OP(vslw, shl<u32>(a, b))
VX_OP(vsrb, shr<u8>(a, b))
VX_OP(vsrh, shr<u16>(a, b))
VX_OP(vsrw, shr<u32>(a, b))
VX_OP(vsrab, sra<u8>(a, b))
VX_OP(vsrah, sra<u16>(a, b))
VX_OP(vsraw, sra<u32>(a, b))
VX_OP(vsl, shift_bits(a, byte(b, 15), true))
VX_OP(vsr, shift_bits(a, byte(b, 15), false))
VX_OP(vslo, shift_octets(a, (byte(b, 15) >> 3) & 15, true))
VX_OP(vsro, shift_octets(a, (byte(b, 15) >> 3) & 15, false))
void op_vsldoi(core &c, u32 op) {
    if (available(c)) c.regs.vr[vd(op)] = sldoi(c.regs.vr[va(op)], c.regs.vr[vb(op)], (op >> 6) & 15);
}
VA_OP(vperm, perm(a, b, cc))

// Merges, splats.
VX_OP(vmrghb, merge<u8>(a, b, false))
VX_OP(vmrghh, merge<u16>(a, b, false))
VX_OP(vmrghw, merge<u32>(a, b, false))
VX_OP(vmrglb, merge<u8>(a, b, true))
VX_OP(vmrglh, merge<u16>(a, b, true))
VX_OP(vmrglw, merge<u32>(a, b, true))
VX_OP(vspltb, splat<u8>(b, va(op)))
VX_OP(vsplth, splat<u16>(b, va(op)))
VX_OP(vspltw, splat<u32>(b, va(op)))
VX_OP(vspltisb, splat_imm<u8>(simm5(va(op))))
VX_OP(vspltish, splat_imm<u16>(simm5(va(op))))
VX_OP(vspltisw, splat_imm<u32>(simm5(va(op))))

// Packs and unpacks.
VX_OP(vpkuhum, (pack<u16, u8, false>(c, a, b)))
VX_OP(vpkuwum, (pack<u32, u16, false>(c, a, b)))
VX_OP(vpkuhus, (pack<u16, u8, true>(c, a, b)))
VX_OP(vpkuwus, (pack<u32, u16, true>(c, a, b)))
VX_OP(vpkshus, (pack<i16, u8, true>(c, a, b)))
VX_OP(vpkswus, (pack<i32, u16, true>(c, a, b)))
VX_OP(vpkshss, (pack<i16, i8, true>(c, a, b)))
VX_OP(vpkswss, (pack<i32, i16, true>(c, a, b)))
VX_OP(vpkpx, pkpx(a, b))
VX_OP(vupkhsb, (unpack<i8, i16>(b, false)))
VX_OP(vupklsb, (unpack<i8, i16>(b, true)))
VX_OP(vupkhsh, (unpack<i16, i32>(b, false)))
VX_OP(vupklsh, (unpack<i16, i32>(b, true)))
VX_OP(vupkhpx, upkpx(b, false))
VX_OP(vupklpx, upkpx(b, true))

// Integer compares (VC form: Rc in bit 10).
#define VC_OP(name, body)                                                                             \
    void op_##name(core &c, u32 op) {                                                                 \
        if (!available(c)) return;                                                                    \
        const V a = c.regs.vr[va(op)], b = c.regs.vr[vb(op)];                                         \
        const V r = (body);                                                                           \
        c.regs.vr[vd(op)] = r;                                                                        \
        if (op & 0x400) record_cr6(c, r);                                                             \
    }
VC_OP(vcmpequb, cmp_eq<u8>(a, b))
VC_OP(vcmpequh, cmp_eq<u16>(a, b))
VC_OP(vcmpequw, cmp_eq<u32>(a, b))
VC_OP(vcmpgtub, cmp_gt<u8>(a, b))
VC_OP(vcmpgtuh, cmp_gt<u16>(a, b))
VC_OP(vcmpgtuw, cmp_gt<u32>(a, b))
VC_OP(vcmpgtsb, cmp_gt<i8>(a, b))
VC_OP(vcmpgtsh, cmp_gt<i16>(a, b))
VC_OP(vcmpgtsw, cmp_gt<i32>(a, b))
VC_OP(vcmpeqfp, fcmp(c, a, b, [](float x, float y) { return x == y; }))
VC_OP(vcmpgefp, fcmp(c, a, b, [](float x, float y) { return x >= y; }))
VC_OP(vcmpgtfp, fcmp(c, a, b, [](float x, float y) { return x > y; }))
void op_vcmpbfp(core &c, u32 op) {
    if (available(c)) cmpbfp_(c, vd(op), va(op), vb(op), op & 0x400);
}

// Floating point.
VX_OP(vaddfp, fp2(c, a, b, [](float x, float y) { return x + y; }))
VX_OP(vsubfp, fp2(c, a, b, [](float x, float y) { return x - y; }))
VX_OP(vmaxfp, fp2(c, a, b, fmax_vmx))
VX_OP(vminfp, fp2(c, a, b, fmin_vmx))
VA_OP(vmaddfp, fp3(c, a, cc, b, [&c](float x, float y, float z) { return madd(c, x, y, z); }))
VA_OP(vnmsubfp, fp3(c, a, cc, b, [&c](float x, float y, float z) { return -madd(c, x, y, -z); }))
VX_OP(vrefp, fp1(c, b, [](float x) { return 1.0f / x; }))
VX_OP(vrsqrtefp, fp1(c, b, [](float x) { return 1.0f / std::sqrt(x); }))
VX_OP(vexptefp, fp1(c, b, [](float x) { return estimate_exp2(x); }))
VX_OP(vlogefp, fp1(c, b, [](float x) { return estimate_log2(x); }))
VX_OP(vrfin, fp1(c, b, [](float x) { return std::nearbyint(x); }))
VX_OP(vrfiz, fp1(c, b, [](float x) { return std::trunc(x); }))
VX_OP(vrfip, fp1(c, b, [](float x) { return std::ceil(x); }))
VX_OP(vrfim, fp1(c, b, [](float x) { return std::floor(x); }))
V cfx(const core &c, const V &b, u32 scale, bool sign) {
    V r{};
    for (int i = 0; i < 4; ++i) {
        const float f = sign ? static_cast<float>(static_cast<i32>(b.w[i])) : static_cast<float>(b.w[i]);
        r.w[i] = out(c, std::ldexp(f, -static_cast<int>(scale)));
    }
    return r;
}
V ctx(core &c, const V &b, u32 scale, bool sign) {
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = sign ? to_signed(c, nj(c, b.w[i]), scale) : to_unsigned(c, nj(c, b.w[i]), scale);
    return r;
}
VX_OP(vcfsx, cfx(c, b, va(op), true))
VX_OP(vcfux, cfx(c, b, va(op), false))
VX_OP(vctsxs, ctx(c, b, va(op), true))
VX_OP(vctuxs, ctx(c, b, va(op), false))

// ---- VMX128's own forms ----

VX128_OP(vaddfp128, fp2(c, a, b, [](float x, float y) { return x + y; }))
VX128_OP(vsubfp128, fp2(c, a, b, [](float x, float y) { return x - y; }))
VX128_OP(vmulfp128, fp2(c, a, b, [](float x, float y) { return x * y; }))
VX128_OP(vmaxfp128, fp2(c, a, b, fmax_vmx))
VX128_OP(vminfp128, fp2(c, a, b, fmin_vmx))
// vD = vA * vB + vD; vmaddcfp128: vA * vD + vB; vnmsubfp128: -(vA * vB - vD).
VX128_OP(vmaddfp128, fp3(c, a, b, d, [&c](float x, float y, float z) { return madd(c, x, y, z); }))
VX128_OP(vmaddcfp128, fp3(c, a, d, b, [&c](float x, float y, float z) { return madd(c, x, y, z); }))
VX128_OP(vnmsubfp128, fp3(c, a, b, d, [&c](float x, float y, float z) { return -madd(c, x, y, -z); }))
// The dot products, splatted: products, then summed in pairs as x86's dpps and NEON's FADDP do.
V dot(const core &c, const V &a, const V &b, int n) {
    float p[4] = {};
    for (int i = 0; i < n; ++i) p[i] = fl(nj(c, bits(in(c, a, i) * in(c, b, i))));
    const u32 s = out(c, (p[0] + p[1]) + (p[2] + p[3]));
    V r{};
    for (u32 &w : r.w) w = s;
    return r;
}
VX128_OP(vmsum3fp128, dot(c, a, b, 3))
VX128_OP(vmsum4fp128, dot(c, a, b, 4))
VX128_OP(vand128, (each2<u32>(a, b, [](u32 x, u32 y) { return x & y; })))
VX128_OP(vandc128, (each2<u32>(a, b, [](u32 x, u32 y) { return x & ~y; })))
VX128_OP(vor128, (each2<u32>(a, b, [](u32 x, u32 y) { return x | y; })))
VX128_OP(vnor128, (each2<u32>(a, b, [](u32 x, u32 y) { return ~(x | y); })))
VX128_OP(vxor128, (each2<u32>(a, b, [](u32 x, u32 y) { return x ^ y; })))
VX128_OP(vsel128, sel(a, b, d))
VX128_OP(vslo128, shift_octets(a, (byte(b, 15) >> 3) & 15, true))
VX128_OP(vsro128, shift_octets(a, (byte(b, 15) >> 3) & 15, false))
VX128_OP(vpkuhum128, (pack<u16, u8, false>(c, a, b)))
VX128_OP(vpkuwum128, (pack<u32, u16, false>(c, a, b)))
VX128_OP(vpkuhus128, (pack<u16, u8, true>(c, a, b)))
VX128_OP(vpkuwus128, (pack<u32, u16, true>(c, a, b)))
VX128_OP(vpkshus128, (pack<i16, u8, true>(c, a, b)))
VX128_OP(vpkswus128, (pack<i32, u16, true>(c, a, b)))
VX128_OP(vpkshss128, (pack<i16, i8, true>(c, a, b)))
VX128_OP(vpkswss128, (pack<i32, i16, true>(c, a, b)))
VX128_OP(vrlw128, rotl<u32>(a, b))
VX128_OP(vslw128, shl<u32>(a, b))
VX128_OP(vsrw128, shr<u32>(a, b))
VX128_OP(vsraw128, sra<u32>(a, b))
VX128_OP(vmrghw128, merge<u32>(a, b, false))
VX128_OP(vmrglw128, merge<u32>(a, b, true))
// vupkhsb128 and vupklsb128 with vA 0x60 are the halfword unpacks (Xenia's reading); vA is
// otherwise 0.
void unpack128(core &c, u32 op, bool low) {
    if (!available(c)) return;
    const V b = c.regs.vr[b128(op)];
    const u32 a = a128(op);
    if (a == 0) c.regs.vr[d128(op)] = unpack<i8, i16>(b, low);
    else if (a == 0x60) c.regs.vr[d128(op)] = unpack<i16, i32>(b, low);
    else c.stop("vupk%csb128 with vA field 0x%x: neither the byte (0) nor the halfword (0x60) unpack", low ? 'l' : 'h', a);
}
void op_vupkhsb128(core &c, u32 op) { unpack128(c, op, false); }
void op_vupklsb128(core &c, u32 op) { unpack128(c, op, true); }

// VX128_R compares: Rc in bit 6.
#define VX128R_OP(name, body)                                                                         \
    void op_##name(core &c, u32 op) {                                                                 \
        if (!available(c)) return;                                                                    \
        const V a = c.regs.vr[a128(op)], b = c.regs.vr[b128(op)];                                     \
        const V r = (body);                                                                           \
        c.regs.vr[d128(op)] = r;                                                                      \
        if (op & 0x40) record_cr6(c, r);                                                              \
    }
VX128R_OP(vcmpeqfp128, fcmp(c, a, b, [](float x, float y) { return x == y; }))
VX128R_OP(vcmpgefp128, fcmp(c, a, b, [](float x, float y) { return x >= y; }))
VX128R_OP(vcmpgtfp128, fcmp(c, a, b, [](float x, float y) { return x > y; }))
VX128R_OP(vcmpequw128, cmp_eq<u32>(a, b))
void op_vcmpbfp128(core &c, u32 op) {
    if (available(c)) cmpbfp_(c, d128(op), a128(op), b128(op), op & 0x40);
}

// VX128_3: vD, vB, UIMM (bits 16-20).
#define VX128_3_OP(name, body)                                                                        \
    void op_##name(core &c, u32 op) {                                                                 \
        if (!available(c)) return;                                                                    \
        const V b = c.regs.vr[b128(op)];                                                              \
        const u32 uimm = (op >> 16) & 31;                                                             \
        (void)b;                                                                                      \
        (void)uimm;                                                                                   \
        c.regs.vr[d128(op)] = (body);                                                                 \
    }
VX128_3_OP(vrefp128, fp1(c, b, [](float x) { return 1.0f / x; }))
VX128_3_OP(vrsqrtefp128, fp1(c, b, [](float x) { return 1.0f / std::sqrt(x); }))
VX128_3_OP(vexptefp128, fp1(c, b, [](float x) { return estimate_exp2(x); }))
VX128_3_OP(vlogefp128, fp1(c, b, [](float x) { return estimate_log2(x); }))
VX128_3_OP(vrfin128, fp1(c, b, [](float x) { return std::nearbyint(x); }))
VX128_3_OP(vrfiz128, fp1(c, b, [](float x) { return std::trunc(x); }))
VX128_3_OP(vrfip128, fp1(c, b, [](float x) { return std::ceil(x); }))
VX128_3_OP(vrfim128, fp1(c, b, [](float x) { return std::floor(x); }))
VX128_3_OP(vcsxwfp128, cfx(c, b, uimm, true))
VX128_3_OP(vcuxwfp128, cfx(c, b, uimm, false))
VX128_3_OP(vcfpsxws128, ctx(c, b, uimm, true))
VX128_3_OP(vcfpuxws128, ctx(c, b, uimm, false))
VX128_3_OP(vspltw128, splat<u32>(b, uimm))
VX128_3_OP(vspltisw128, splat_imm<u32>(simm5(uimm)))
void op_vupkd3d128(core &c, u32 op) {
    if (!available(c)) return;
    V r;
    if (unpack_d3d(c, ((op >> 16) & 31) >> 2, c.regs.vr[b128(op)], r)) c.regs.vr[d128(op)] = r;
}

// VX128_2: vperm128, vC in bits 6-8 (v0-v7).
void op_vperm128(core &c, u32 op) {
    if (available(c)) c.regs.vr[d128(op)] = perm(c.regs.vr[a128(op)], c.regs.vr[b128(op)], c.regs.vr[(op >> 6) & 7]);
}
// VX128_5: vsldoi128, SH in bits 6-9.
void op_vsldoi128(core &c, u32 op) {
    if (available(c)) c.regs.vr[d128(op)] = sldoi(c.regs.vr[a128(op)], c.regs.vr[b128(op)], (op >> 6) & 15);
}
// VX128_P: vpermwi128, PERM's low five bits in 16-20 and its high three in 6-8: word i of vD is
// word (PERM >> (6 - 2i)) & 3 of vB.
void op_vpermwi128(core &c, u32 op) {
    if (!available(c)) return;
    const u32 p = ((op >> 16) & 31) | (((op >> 6) & 7) << 5);
    const V b = c.regs.vr[b128(op)];
    V r{};
    for (int i = 0; i < 4; ++i) r.w[i] = b.w[(p >> (6 - 2 * i)) & 3];
    c.regs.vr[d128(op)] = r;
}
// VX128_4: IMM in bits 16-20, z in 6-7.
void op_vrlimi128(core &c, u32 op) {
    if (!available(c)) return;
    const u32 d = d128(op);
    c.regs.vr[d] = rlimi(c.regs.vr[d], c.regs.vr[b128(op)], (op >> 16) & 15, (op >> 6) & 3);
}
void op_vpkd3d128(core &c, u32 op) {
    if (!available(c)) return;
    const u32 imm = (op >> 16) & 31, d = d128(op);
    V p, r = c.regs.vr[d];
    if (pack_d3d(c, imm >> 2, c.regs.vr[b128(op)], p) && place_d3d(c, imm & 3, (op >> 6) & 3, r, p)) c.regs.vr[d] = r;
}

#undef VX_OP
#undef VX128_OP
#undef VA_OP
#undef MEM_OP
#undef VC_OP
#undef VX128R_OP
#undef VX128_3_OP

// ---- The table ----
//
// Masks by form: VX (11-bit extended opcode), VC (10 bits, Rc in bit 10), VA (6 bits); X for the
// loads and stores (primary 31); and the VMX128 forms, whose opcode bits sit between their split
// register fields (Xenia's ppc_instr.h layouts). Order matters only within primary 4, where the
// VMX128 loads and stores (low two bits 11) come first, as Xenia decodes them.
constexpr u32 M_VX = 0xfc0007ffu, M_VC = 0xfc0003ffu, M_VA = 0xfc00003fu, M_X = 0xfc0007feu;
constexpr u32 M_128 = 0xfc0003d0u, M_128_1 = 0xfc0007f3u, M_128_2 = 0xfc000210u, M_128_3 = 0xfc0007f0u,
              M_128_4 = 0xfc000730u, M_128_5 = 0xfc000010u, M_128_R = 0xfc000390u, M_128_P = 0xfc000630u;

} // namespace

#define E(mask, match, name, fmt) {mask, match, #name, form::fmt, op_##name, op_id::name}
extern const op_entry table[] = {
    // VMX128 loads and stores (primary 4, VX128_1).
    E(M_128_1, 0x10000003u, lvsl128, v128_mem),
    E(M_128_1, 0x10000043u, lvsr128, v128_mem),
    E(M_128_1, 0x10000083u, lvewx128, v128_mem),
    E(M_128_1, 0x100000c3u, lvx128, v128_mem),
    E(M_128_1, 0x10000183u, stvewx128, v128_mem),
    E(M_128_1, 0x100001c3u, stvx128, v128_mem),
    E(M_128_1, 0x100002c3u, lvxl128, v128_mem),
    E(M_128_1, 0x100003c3u, stvxl128, v128_mem),
    E(M_128_1, 0x10000403u, lvlx128, v128_mem),
    E(M_128_1, 0x10000443u, lvrx128, v128_mem),
    E(M_128_1, 0x10000503u, stvlx128, v128_mem),
    E(M_128_1, 0x10000543u, stvrx128, v128_mem),
    E(M_128_1, 0x10000603u, lvlxl128, v128_mem),
    E(M_128_1, 0x10000643u, lvrxl128, v128_mem),
    E(M_128_1, 0x10000703u, stvlxl128, v128_mem),
    E(M_128_1, 0x10000743u, stvrxl128, v128_mem),
    // Book I's loads and stores (primary 31, X).
    E(M_X, 0x7c00000eu, lvebx, v_load),
    E(M_X, 0x7c00004eu, lvehx, v_load),
    E(M_X, 0x7c00008eu, lvewx, v_load),
    E(M_X, 0x7c00000cu, lvsl, v_load),
    E(M_X, 0x7c00004cu, lvsr, v_load),
    E(M_X, 0x7c0000ceu, lvx, v_load),
    E(M_X, 0x7c0002ceu, lvxl, v_load),
    E(M_X, 0x7c00040eu, lvlx, v_load),
    E(M_X, 0x7c00060eu, lvlxl, v_load),
    E(M_X, 0x7c00044eu, lvrx, v_load),
    E(M_X, 0x7c00064eu, lvrxl, v_load),
    E(M_X, 0x7c00010eu, stvebx, v_store),
    E(M_X, 0x7c00014eu, stvehx, v_store),
    E(M_X, 0x7c00018eu, stvewx, v_store),
    E(M_X, 0x7c0001ceu, stvx, v_store),
    E(M_X, 0x7c0003ceu, stvxl, v_store),
    E(M_X, 0x7c00050eu, stvlx, v_store),
    E(M_X, 0x7c00070eu, stvlxl, v_store),
    E(M_X, 0x7c00054eu, stvrx, v_store),
    E(M_X, 0x7c00074eu, stvrxl, v_store),
    // VX (primary 4).
    E(M_VX, 0x10000604u, mfvscr, v_d),
    E(M_VX, 0x10000644u, mtvscr, v_b),
    E(M_VX, 0x10000180u, vaddcuw, v_3),
    E(M_VX, 0x1000000au, vaddfp, v_3),
    E(M_VX, 0x10000300u, vaddsbs, v_3),
    E(M_VX, 0x10000340u, vaddshs, v_3),
    E(M_VX, 0x10000380u, vaddsws, v_3),
    E(M_VX, 0x10000000u, vaddubm, v_3),
    E(M_VX, 0x10000200u, vaddubs, v_3),
    E(M_VX, 0x10000040u, vadduhm, v_3),
    E(M_VX, 0x10000240u, vadduhs, v_3),
    E(M_VX, 0x10000080u, vadduwm, v_3),
    E(M_VX, 0x10000280u, vadduws, v_3),
    E(M_VX, 0x10000404u, vand, v_3),
    E(M_VX, 0x10000444u, vandc, v_3),
    E(M_VX, 0x10000502u, vavgsb, v_3),
    E(M_VX, 0x10000542u, vavgsh, v_3),
    E(M_VX, 0x10000582u, vavgsw, v_3),
    E(M_VX, 0x10000402u, vavgub, v_3),
    E(M_VX, 0x10000442u, vavguh, v_3),
    E(M_VX, 0x10000482u, vavguw, v_3),
    E(M_VX, 0x1000034au, vcfsx, v_uimm),
    E(M_VX, 0x1000030au, vcfux, v_uimm),
    E(M_VX, 0x100003cau, vctsxs, v_uimm),
    E(M_VX, 0x1000038au, vctuxs, v_uimm),
    E(M_VX, 0x1000018au, vexptefp, v_2),
    E(M_VX, 0x100001cau, vlogefp, v_2),
    E(M_VX, 0x1000040au, vmaxfp, v_3),
    E(M_VX, 0x10000102u, vmaxsb, v_3),
    E(M_VX, 0x10000142u, vmaxsh, v_3),
    E(M_VX, 0x10000182u, vmaxsw, v_3),
    E(M_VX, 0x10000002u, vmaxub, v_3),
    E(M_VX, 0x10000042u, vmaxuh, v_3),
    E(M_VX, 0x10000082u, vmaxuw, v_3),
    E(M_VX, 0x1000044au, vminfp, v_3),
    E(M_VX, 0x10000302u, vminsb, v_3),
    E(M_VX, 0x10000342u, vminsh, v_3),
    E(M_VX, 0x10000382u, vminsw, v_3),
    E(M_VX, 0x10000202u, vminub, v_3),
    E(M_VX, 0x10000242u, vminuh, v_3),
    E(M_VX, 0x10000282u, vminuw, v_3),
    E(M_VX, 0x1000000cu, vmrghb, v_3),
    E(M_VX, 0x1000004cu, vmrghh, v_3),
    E(M_VX, 0x1000008cu, vmrghw, v_3),
    E(M_VX, 0x1000010cu, vmrglb, v_3),
    E(M_VX, 0x1000014cu, vmrglh, v_3),
    E(M_VX, 0x1000018cu, vmrglw, v_3),
    E(M_VX, 0x10000308u, vmulesb, v_3),
    E(M_VX, 0x10000348u, vmulesh, v_3),
    E(M_VX, 0x10000208u, vmuleub, v_3),
    E(M_VX, 0x10000248u, vmuleuh, v_3),
    E(M_VX, 0x10000108u, vmulosb, v_3),
    E(M_VX, 0x10000148u, vmulosh, v_3),
    E(M_VX, 0x10000008u, vmuloub, v_3),
    E(M_VX, 0x10000048u, vmulouh, v_3),
    E(M_VX, 0x10000504u, vnor, v_3),
    E(M_VX, 0x10000484u, vor, v_3),
    E(M_VX, 0x1000030eu, vpkpx, v_3),
    E(M_VX, 0x1000018eu, vpkshss, v_3),
    E(M_VX, 0x1000010eu, vpkshus, v_3),
    E(M_VX, 0x100001ceu, vpkswss, v_3),
    E(M_VX, 0x1000014eu, vpkswus, v_3),
    E(M_VX, 0x1000000eu, vpkuhum, v_3),
    E(M_VX, 0x1000008eu, vpkuhus, v_3),
    E(M_VX, 0x1000004eu, vpkuwum, v_3),
    E(M_VX, 0x100000ceu, vpkuwus, v_3),
    E(M_VX, 0x1000010au, vrefp, v_2),
    E(M_VX, 0x100002cau, vrfim, v_2),
    E(M_VX, 0x1000020au, vrfin, v_2),
    E(M_VX, 0x1000028au, vrfip, v_2),
    E(M_VX, 0x1000024au, vrfiz, v_2),
    E(M_VX, 0x10000004u, vrlb, v_3),
    E(M_VX, 0x10000044u, vrlh, v_3),
    E(M_VX, 0x10000084u, vrlw, v_3),
    E(M_VX, 0x1000014au, vrsqrtefp, v_2),
    E(M_VX, 0x100001c4u, vsl, v_3),
    E(M_VX, 0x10000104u, vslb, v_3),
    E(M_VX, 0x10000144u, vslh, v_3),
    E(M_VX, 0x1000040cu, vslo, v_3),
    E(M_VX, 0x10000184u, vslw, v_3),
    E(M_VX, 0x1000020cu, vspltb, v_uimm),
    E(M_VX, 0x1000024cu, vsplth, v_uimm),
    E(M_VX, 0x1000030cu, vspltisb, v_simm),
    E(M_VX, 0x1000034cu, vspltish, v_simm),
    E(M_VX, 0x1000038cu, vspltisw, v_simm),
    E(M_VX, 0x1000028cu, vspltw, v_uimm),
    E(M_VX, 0x100002c4u, vsr, v_3),
    E(M_VX, 0x10000304u, vsrab, v_3),
    E(M_VX, 0x10000344u, vsrah, v_3),
    E(M_VX, 0x10000384u, vsraw, v_3),
    E(M_VX, 0x10000204u, vsrb, v_3),
    E(M_VX, 0x10000244u, vsrh, v_3),
    E(M_VX, 0x1000044cu, vsro, v_3),
    E(M_VX, 0x10000284u, vsrw, v_3),
    E(M_VX, 0x10000580u, vsubcuw, v_3),
    E(M_VX, 0x1000004au, vsubfp, v_3),
    E(M_VX, 0x10000700u, vsubsbs, v_3),
    E(M_VX, 0x10000740u, vsubshs, v_3),
    E(M_VX, 0x10000780u, vsubsws, v_3),
    E(M_VX, 0x10000400u, vsububm, v_3),
    E(M_VX, 0x10000600u, vsububs, v_3),
    E(M_VX, 0x10000440u, vsubuhm, v_3),
    E(M_VX, 0x10000640u, vsubuhs, v_3),
    E(M_VX, 0x10000480u, vsubuwm, v_3),
    E(M_VX, 0x10000680u, vsubuws, v_3),
    E(M_VX, 0x10000788u, vsumsws, v_3),
    E(M_VX, 0x10000688u, vsum2sws, v_3),
    E(M_VX, 0x10000708u, vsum4sbs, v_3),
    E(M_VX, 0x10000648u, vsum4shs, v_3),
    E(M_VX, 0x10000608u, vsum4ubs, v_3),
    E(M_VX, 0x1000034eu, vupkhpx, v_2),
    E(M_VX, 0x1000020eu, vupkhsb, v_2),
    E(M_VX, 0x1000024eu, vupkhsh, v_2),
    E(M_VX, 0x100003ceu, vupklpx, v_2),
    E(M_VX, 0x1000028eu, vupklsb, v_2),
    E(M_VX, 0x100002ceu, vupklsh, v_2),
    E(M_VX, 0x100004c4u, vxor, v_3),
    // VC (primary 4): the compares, Rc in bit 10.
    E(M_VC, 0x100003c6u, vcmpbfp, v_cmp),
    E(M_VC, 0x100000c6u, vcmpeqfp, v_cmp),
    E(M_VC, 0x10000006u, vcmpequb, v_cmp),
    E(M_VC, 0x10000046u, vcmpequh, v_cmp),
    E(M_VC, 0x10000086u, vcmpequw, v_cmp),
    E(M_VC, 0x100001c6u, vcmpgefp, v_cmp),
    E(M_VC, 0x100002c6u, vcmpgtfp, v_cmp),
    E(M_VC, 0x10000306u, vcmpgtsb, v_cmp),
    E(M_VC, 0x10000346u, vcmpgtsh, v_cmp),
    E(M_VC, 0x10000386u, vcmpgtsw, v_cmp),
    E(M_VC, 0x10000206u, vcmpgtub, v_cmp),
    E(M_VC, 0x10000246u, vcmpgtuh, v_cmp),
    E(M_VC, 0x10000286u, vcmpgtuw, v_cmp),
    // VA (primary 4).
    E(M_VA, 0x1000002eu, vmaddfp, v_4),
    E(M_VA, 0x10000020u, vmhaddshs, v_4),
    E(M_VA, 0x10000021u, vmhraddshs, v_4),
    E(M_VA, 0x10000022u, vmladduhm, v_4),
    E(M_VA, 0x10000025u, vmsummbm, v_4),
    E(M_VA, 0x10000028u, vmsumshm, v_4),
    E(M_VA, 0x10000029u, vmsumshs, v_4),
    E(M_VA, 0x10000024u, vmsumubm, v_4),
    E(M_VA, 0x10000026u, vmsumuhm, v_4),
    E(M_VA, 0x10000027u, vmsumuhs, v_4),
    E(M_VA, 0x1000002fu, vnmsubfp, v_4),
    E(M_VA, 0x1000002bu, vperm, v_4),
    E(M_VA, 0x1000002au, vsel, v_4),
    E(M_VA, 0x1000002cu, vsldoi, v_sh),
    // VX128_5 (primary 4): vsldoi128.
    E(M_128_5, 0x10000010u, vsldoi128, v128_sh),
    // Primary 5: VX128_2 then VX128.
    E(M_128_2, 0x14000000u, vperm128, v128_perm),
    E(M_128, 0x14000010u, vaddfp128, v128_3),
    E(M_128, 0x14000050u, vsubfp128, v128_3),
    E(M_128, 0x14000090u, vmulfp128, v128_3),
    E(M_128, 0x140000d0u, vmaddfp128, v128_3),
    E(M_128, 0x14000110u, vmaddcfp128, v128_3),
    E(M_128, 0x14000150u, vnmsubfp128, v128_3),
    E(M_128, 0x14000190u, vmsum3fp128, v128_3),
    E(M_128, 0x140001d0u, vmsum4fp128, v128_3),
    E(M_128, 0x14000200u, vpkshss128, v128_3),
    E(M_128, 0x14000210u, vand128, v128_3),
    E(M_128, 0x14000240u, vpkshus128, v128_3),
    E(M_128, 0x14000250u, vandc128, v128_3),
    E(M_128, 0x14000280u, vpkswss128, v128_3),
    E(M_128, 0x14000290u, vnor128, v128_3),
    E(M_128, 0x140002c0u, vpkswus128, v128_3),
    E(M_128, 0x140002d0u, vor128, v128_3),
    E(M_128, 0x14000300u, vpkuhum128, v128_3),
    E(M_128, 0x14000310u, vxor128, v128_3),
    E(M_128, 0x14000340u, vpkuhus128, v128_3),
    E(M_128, 0x14000350u, vsel128, v128_3),
    E(M_128, 0x14000380u, vpkuwum128, v128_3),
    E(M_128, 0x14000390u, vslo128, v128_3),
    E(M_128, 0x140003c0u, vpkuwus128, v128_3),
    E(M_128, 0x140003d0u, vsro128, v128_3),
    // Primary 6: VX128_P, VX128_4, VX128_3, VX128_R, VX128.
    E(M_128_P, 0x18000210u, vpermwi128, v128_permwi),
    E(M_128_4, 0x18000610u, vpkd3d128, v128_imm_z),
    E(M_128_4, 0x18000710u, vrlimi128, v128_imm_z),
    E(M_128_3, 0x18000230u, vcfpsxws128, v128_uimm),
    E(M_128_3, 0x18000270u, vcfpuxws128, v128_uimm),
    E(M_128_3, 0x180002b0u, vcsxwfp128, v128_uimm),
    E(M_128_3, 0x180002f0u, vcuxwfp128, v128_uimm),
    E(M_128_3, 0x18000330u, vrfim128, v128_2),
    E(M_128_3, 0x18000370u, vrfin128, v128_2),
    E(M_128_3, 0x180003b0u, vrfip128, v128_2),
    E(M_128_3, 0x180003f0u, vrfiz128, v128_2),
    E(M_128_3, 0x18000630u, vrefp128, v128_2),
    E(M_128_3, 0x18000670u, vrsqrtefp128, v128_2),
    E(M_128_3, 0x180006b0u, vexptefp128, v128_2),
    E(M_128_3, 0x180006f0u, vlogefp128, v128_2),
    E(M_128_3, 0x18000730u, vspltw128, v128_uimm),
    E(M_128_3, 0x18000770u, vspltisw128, v128_simm),
    E(M_128_3, 0x180007f0u, vupkd3d128, v128_uimm),
    E(M_128_R, 0x18000000u, vcmpeqfp128, v128_cmp),
    E(M_128_R, 0x18000080u, vcmpgefp128, v128_cmp),
    E(M_128_R, 0x18000100u, vcmpgtfp128, v128_cmp),
    E(M_128_R, 0x18000180u, vcmpbfp128, v128_cmp),
    E(M_128_R, 0x18000200u, vcmpequw128, v128_cmp),
    E(M_128, 0x18000050u, vrlw128, v128_3),
    E(M_128, 0x180000d0u, vslw128, v128_3),
    E(M_128, 0x18000150u, vsraw128, v128_3),
    E(M_128, 0x180001d0u, vsrw128, v128_3),
    E(M_128, 0x18000280u, vmaxfp128, v128_3),
    E(M_128, 0x180002c0u, vminfp128, v128_3),
    E(M_128, 0x18000300u, vmrghw128, v128_3),
    E(M_128, 0x18000340u, vmrglw128, v128_3),
    E(M_128, 0x18000380u, vupkhsb128, v128_2),
    E(M_128, 0x180003c0u, vupklsb128, v128_2),
};
#undef E
extern const size_t table_size = sizeof table / sizeof table[0];

} // namespace PPC::vmx
