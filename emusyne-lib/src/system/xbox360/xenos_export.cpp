// A vertex shader's memory exports, run on the CPU (xenos_export.h).
#include "xenos_export.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_set>

#include "helpers/report_unmodelled.h"
#include "xenos_draw.h"
#include "xenos_dump.h"

namespace XBOX360::XENOS {

namespace {

namespace U = UCODE;
using vec = std::array<float, 4>;

constexpr float FLT_MAX_X = 3.402823466e+38f;
constexpr u32 SOURCE_DMA = 0, SOURCE_AUTO_INDEX = 2;
constexpr u32 EXPORT_ADDRESS = 32, EXPORT_DATA = 33, EXPORT_ELEMENTS = 5;
constexpr u32 RAM_MASK = 0x1fffffff;

bool fail(char *why, size_t why_size, const char *what, u32 value) {
    std::snprintf(why, why_size, "Xenos memory export: %s (%08x): not modelled yet", what, value);
    return false;
}

// The GPU's swaps of a word (VGT_DMA_SIZE's, a fetch constant's endian): 8 in 16, 8 in 32, 16 in 32.
u32 swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

float as_float(u32 bits) { return std::bit_cast<float>(bits); }
u32 bits_of(float f) { return std::bit_cast<u32>(f); }

float half_to_float(u32 h) {
    const u32 sign = (h >> 15) & 1, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
    float v;
    if (exponent == 0) v = std::ldexp(static_cast<float>(mantissa), -24);
    else if (exponent == 31) v = mantissa ? NAN : INFINITY;
    else v = std::ldexp(static_cast<float>(mantissa | 0x400), static_cast<int>(exponent) - 25);
    return sign ? -v : v;
}

// To a half float, rounded to nearest even (as GLSL's packHalf2x16 on the hosts used).
u32 float_to_half(float f) {
    const u32 b = bits_of(f), sign = (b >> 16) & 0x8000;
    const float a = std::fabs(f);
    if (std::isnan(f)) return sign | 0x7e00;
    if (a >= 65520.0f) return sign | 0x7c00;
    if (a < 0x1.0p-24f * 0.5f) return sign;
    int e;
    const float m = std::frexp(a, &e); // a = m * 2^e, m in [0.5, 1)
    if (e - 1 < -14) {
        // Denormal: a / 2^-24 rounded.
        return sign | static_cast<u32>(std::nearbyint(std::ldexp(a, 24)));
    }
    u32 mant = static_cast<u32>(std::nearbyint(std::ldexp(m, 11))); // 1024..2048
    int exponent = e - 1 + 15;
    if (mant == 2048) mant = 1024, ++exponent;
    if (exponent >= 31) return sign | 0x7c00;
    return sign | static_cast<u32>(exponent) << 10 | (mant & 0x3ff);
}

// xenos_ops.glsl's operations.
float mul_legacy(float a, float b) { return a == 0.0f || b == 0.0f ? 0.0f : a * b; }
float dot_legacy(const vec &a, const vec &b, u32 n) {
    const float x = mul_legacy(a[0], b[0]), y = mul_legacy(a[1], b[1]), z = mul_legacy(a[2], b[2]), w = mul_legacy(a[3], b[3]);
    return n == 2 ? x + y : n == 3 ? x + y + z : x + y + z + w;
}
vec splat(float v) { return {v, v, v, v}; }
float fract(float v) { return v - std::floor(v); }
float clamp_infinity(float t, float to) { return std::isinf(t) ? (t < 0.0f ? -to : to) : t; }
bool finite(float v) { return !std::isinf(v) && !std::isnan(v); }
float saturate(float v) { return std::clamp(v, 0.0f, 1.0f); }

bool vector_op(u32 op, const vec &a, const vec &b, const vec &c, vec &out) {
    const auto each = [&](auto f) {
        for (u32 i = 0; i < 4; ++i) out[i] = f(a[i], b[i], c[i]);
    };
    switch (op) {
        case U::V_ADD: each([](float x, float y, float) { return x + y; }); return true;
        case U::V_MUL: each([](float x, float y, float) { return mul_legacy(x, y); }); return true;
        case U::V_MAX: each([](float x, float y, float) { return x >= y ? x : y; }); return true;
        case U::V_MIN: each([](float x, float y, float) { return x < y ? x : y; }); return true;
        case U::V_SEQ: each([](float x, float y, float) { return x == y ? 1.0f : 0.0f; }); return true;
        case U::V_SGT: each([](float x, float y, float) { return x > y ? 1.0f : 0.0f; }); return true;
        case U::V_SGE: each([](float x, float y, float) { return x >= y ? 1.0f : 0.0f; }); return true;
        case U::V_SNE: each([](float x, float y, float) { return x != y ? 1.0f : 0.0f; }); return true;
        case U::V_FRC: each([](float x, float, float) { return fract(x); }); return true;
        case U::V_TRUNC: each([](float x, float, float) { return std::trunc(x); }); return true;
        case U::V_FLOOR: each([](float x, float, float) { return std::floor(x); }); return true;
        case U::V_MAD: each([](float x, float y, float z) { return mul_legacy(x, y) + z; }); return true;
        case U::V_CND_EQ: each([](float x, float y, float z) { return x == 0.0f ? y : z; }); return true;
        case U::V_CND_GE: each([](float x, float y, float z) { return x >= 0.0f ? y : z; }); return true;
        case U::V_CND_GT: each([](float x, float y, float z) { return x > 0.0f ? y : z; }); return true;
        case U::V_DP4: out = splat(dot_legacy(a, b, 4)); return true;
        case U::V_DP3: out = splat(dot_legacy(a, b, 3)); return true;
        case U::V_DP2ADD: out = splat(dot_legacy(a, b, 2) + c[0]); return true;
        case 18: { // cube
            const float x = a[2], y = a[3], z = a[0], mx = std::fabs(x), my = std::fabs(y), mz = std::fabs(z);
            if (mz >= mx && mz >= my) out = {-y, z < 0.0f ? -x : x, 2.0f * mz, z < 0.0f ? 5.0f : 4.0f};
            else if (my >= mx) out = {y < 0.0f ? -z : z, x, 2.0f * my, y < 0.0f ? 3.0f : 2.0f};
            else out = {-y, x < 0.0f ? z : -z, 2.0f * mx, x < 0.0f ? 1.0f : 0.0f};
            return true;
        }
        case U::V_MAX4: out = splat(std::max(std::max(a[0], a[1]), std::max(a[2], a[3]))); return true;
        case U::V_DST: out = {1.0f, mul_legacy(a[1], b[1]), a[2], b[3]}; return true;
        case U::V_MAXA: each([](float x, float y, float) { return x >= y ? x : y; }); return true;
        case 20: out = a[0] == 0.0f && b[0] == 0.0f ? splat(0.0f) : splat(a[0] + 1.0f); return true;
        case 21: out = a[0] == 0.0f && b[0] != 0.0f ? splat(0.0f) : splat(a[0] + 1.0f); return true;
        case 22: out = a[0] == 0.0f && b[0] > 0.0f ? splat(0.0f) : splat(a[0] + 1.0f); return true;
        case 23: out = a[0] == 0.0f && b[0] >= 0.0f ? splat(0.0f) : splat(a[0] + 1.0f); return true;
        default: return false;
    }
}

// p0 after the vector predicate pushes (20-23).
float vector_predicate(u32 op, const vec &a, const vec &b) {
    switch (op) {
        case 20: return a[3] == 0.0f && b[3] == 0.0f ? 1.0f : 0.0f;
        case 21: return a[3] == 0.0f && b[3] != 0.0f ? 1.0f : 0.0f;
        case 22: return a[3] == 0.0f && b[3] > 0.0f ? 1.0f : 0.0f;
        default: return a[3] == 0.0f && b[3] >= 0.0f ? 1.0f : 0.0f;
    }
}

bool scalar_op(u32 op, float a, float b, float ps, float &out) {
    switch (op) {
        case 0: out = a + b; return true;
        case 1: out = a + ps; return true;
        case 2: out = mul_legacy(a, b); return true;
        case 3: out = mul_legacy(a, ps); return true;
        case 4: out = ps == -FLT_MAX_X || !finite(ps) || !finite(b) || b <= 0.0f ? -FLT_MAX_X : mul_legacy(a, ps); return true;
        case 5: out = a >= b ? a : b; return true;
        case 6: out = a < b ? a : b; return true;
        case 7: out = a == 0.0f ? 1.0f : 0.0f; return true;
        case 8: out = a > 0.0f ? 1.0f : 0.0f; return true;
        case 9: out = a >= 0.0f ? 1.0f : 0.0f; return true;
        case 10: out = a != 0.0f ? 1.0f : 0.0f; return true;
        case 11: out = a - std::floor(a); return true;
        case 12: out = std::trunc(a); return true;
        case 13: out = std::floor(a); return true;
        case 14: out = a == 0.0f ? 1.0f : std::exp2(a); return true;
        case 15: {
            const float t = a == 1.0f ? 0.0f : std::log2(a);
            out = std::isinf(t) && t < 0.0f ? -FLT_MAX_X : t;
            return true;
        }
        case 16: out = a == 1.0f ? 0.0f : std::log2(a); return true;
        case 17: out = clamp_infinity(a == 1.0f ? 1.0f : 1.0f / a, FLT_MAX_X); return true;
        case 18: out = clamp_infinity(a == 1.0f ? 1.0f : 1.0f / a, 0.0f); return true;
        case 19: out = a == 1.0f ? 1.0f : 1.0f / a; return true;
        case 20: out = clamp_infinity(a == 1.0f ? 1.0f : 1.0f / std::sqrt(a), FLT_MAX_X); return true;
        case 21: out = clamp_infinity(a == 1.0f ? 1.0f : 1.0f / std::sqrt(a), 0.0f); return true;
        case 22: out = a == 1.0f ? 1.0f : 1.0f / std::sqrt(a); return true;
        case 23: case 24: out = a >= b ? a : b; return true;
        case 25: out = a - b; return true;
        case 26: out = a - ps; return true;
        case 27: out = a == 0.0f ? 0.0f : 1.0f; return true;
        case 28: out = a != 0.0f ? 0.0f : 1.0f; return true;
        case 29: out = a > 0.0f ? 0.0f : 1.0f; return true;
        case 30: out = a >= 0.0f ? 0.0f : 1.0f; return true;
        case 31: out = a == 1.0f ? 0.0f : a == 0.0f ? 1.0f : a; return true;
        case 32: out = a - 1.0f <= 0.0f ? 0.0f : a - 1.0f; return true;
        case 33: out = FLT_MAX_X; return true;
        case 34: out = a == 0.0f ? 0.0f : a; return true;
        case 40: out = std::sqrt(a); return true;
        case 42: case 43: out = mul_legacy(a, b); return true;
        case 44: case 45: out = a + b; return true;
        case 46: case 47: out = a - b; return true;
        case 48: out = std::sin(a); return true;
        case 49: out = std::cos(a); return true;
        default: return false;
    }
}

// p0 after the scalar predicate operations (27-34).
float scalar_predicate(u32 op, float a) {
    switch (op) {
        case 27: return a == 0.0f ? 1.0f : 0.0f;
        case 28: return a != 0.0f ? 1.0f : 0.0f;
        case 29: return a > 0.0f ? 1.0f : 0.0f;
        case 30: return a >= 0.0f ? 1.0f : 0.0f;
        case 31: return a == 1.0f ? 1.0f : 0.0f;
        case 32: return a - 1.0f <= 0.0f ? 1.0f : 0.0f;
        case 33: return 0.0f;
        default: return a == 0.0f ? 1.0f : 0.0f;
    }
}

// xenos.vert's packed components: unsigned or signed (flags bit 1), normalised unless integer (bit 2).
float packed(u32 u, u32 bits, u32 flags) {
    if (flags & 2) {
        const i32 s = static_cast<i32>(u << (32 - bits)) >> (32 - bits);
        return (flags & 4) ? static_cast<float>(s) : std::max(static_cast<float>(s) / static_cast<float>((1u << (bits - 1)) - 1), -1.0f);
    }
    return (flags & 4) ? static_cast<float>(u) : static_cast<float>(u) / static_cast<float>((1ull << bits) - 1);
}
float int32(u32 w, u32 flags) {
    if (flags & 2) {
        const float s = static_cast<float>(static_cast<i32>(w));
        return (flags & 4) ? s : std::max(s / 2147483647.0f, -1.0f);
    }
    return (flags & 4) ? static_cast<float>(w) : static_cast<float>(w) / 4294967295.0f;
}

struct machine {
    const export_run &r;
    std::vector<std::pair<u32, u32>> &written;
    char *why;
    size_t why_size;
    std::array<vec, 64> reg{};
    float ps{}, p0{}, a0{};
    vec ea{};
    std::array<vec, EXPORT_ELEMENTS> em{};
    bool ea_written{};
    std::array<u32, EXPORT_ELEMENTS> em_mask{};
    // The last page an export's write found holding nothing kept on the GPU (export_run::touch).
    u32 clean_page{~0u};
    // The position export and the first interpolator (a probe's).
    vec position{}, interp0{};

    vec constant(u32 index) const {
        const u32 *c = r.file + 0x4000 + 4 * index;
        return {as_float(c[0]), as_float(c[1]), as_float(c[2]), as_float(c[3])};
    }

    vec source(const U::alu::source &s) const {
        // A constant addressed by a0 wraps within the 256 (as xenos_ops.glsl's).
        vec v = s.temporary ? reg[s.index]
                            : constant(s.relative ? static_cast<u32>(static_cast<i32>(s.index) + static_cast<i32>(a0)) & 255u : s.index);
        if (s.absolute)
            for (float &f : v) f = std::fabs(f);
        const vec o = v;
        for (u32 i = 0; i < 4; ++i) v[i] = o[s.swizzle[i]];
        if (s.negate)
            for (float &f : v) f = -f;
        return v;
    }

    u32 vertex_word(u32 d0, u32 words, u32 at, u32 endian) const {
        if (at >= words) return 0;
        const u64 p = ((d0 & ~3u) + 4ull * at) & RAM_MASK;
        if (p + 4 > r.ram_size) return 0;
        u32 w;
        std::memcpy(&w, r.ram + p, 4);
        return swap(w, endian);
    }

    bool vertex_fetch(const U::vertex_fetch &f, vec &out) {
        const u32 d0 = r.file[0x4800 + 2 * f.slot], d1 = r.file[0x4800 + 2 * f.slot + 1];
        if ((d0 & 3) != 3) return fail(why, why_size, "a memory export shader's vertex fetch constant not of the vertex type", d0);
        const u32 words = (d1 >> 2) & 0xffffff, endian = d1 & 3;
        const float index = reg[f.src_reg][f.src_component];
        const float fi = f.index_rounded ? std::floor(index + 0.5f) : std::floor(index);
        const u32 at = static_cast<u32>(static_cast<i32>(fi)) * f.stride + f.offset;
        const u32 flags = (f.is_signed ? 2u : 0u) | (f.integer ? 4u : 0u);
        const auto w = [&](u32 k) { return vertex_word(d0, words, at + k, endian); };
        const u32 w0 = w(0);
        switch (f.format) {
            case 36: out = {as_float(w0), 0.0f, 0.0f, 1.0f}; return true;
            case 37: out = {as_float(w0), as_float(w(1)), 0.0f, 1.0f}; return true;
            case 57: out = {as_float(w0), as_float(w(1)), as_float(w(2)), 1.0f}; return true;
            case 38: out = {as_float(w0), as_float(w(1)), as_float(w(2)), as_float(w(3))}; return true;
            case 7: out = {packed(w0 & 0x3ff, 10, flags), packed((w0 >> 10) & 0x3ff, 10, flags), packed((w0 >> 20) & 0x3ff, 10, flags), packed(w0 >> 30, 2, flags)}; return true;
            case 16: out = {packed(w0 & 0x7ff, 11, flags), packed((w0 >> 11) & 0x7ff, 11, flags), packed(w0 >> 22, 10, flags), 1.0f}; return true;
            case 17: out = {packed(w0 & 0x3ff, 10, flags), packed((w0 >> 10) & 0x7ff, 11, flags), packed(w0 >> 21, 11, flags), 1.0f}; return true;
            case 25: out = {packed(w0 & 0xffff, 16, flags), packed(w0 >> 16, 16, flags), 0.0f, 1.0f}; return true;
            case 26: {
                const u32 w1 = w(1);
                out = {packed(w0 & 0xffff, 16, flags), packed(w0 >> 16, 16, flags), packed(w1 & 0xffff, 16, flags), packed(w1 >> 16, 16, flags)};
                return true;
            }
            case 31: out = {half_to_float(w0 & 0xffff), half_to_float(w0 >> 16), 0.0f, 1.0f}; return true;
            case 32: {
                const u32 w1 = w(1);
                out = {half_to_float(w0 & 0xffff), half_to_float(w0 >> 16), half_to_float(w1 & 0xffff), half_to_float(w1 >> 16)};
                return true;
            }
            case 33: out = {int32(w0, flags), 0.0f, 0.0f, 1.0f}; return true;
            case 34: out = {int32(w0, flags), int32(w(1), flags), 0.0f, 1.0f}; return true;
            case 35: out = {int32(w0, flags), int32(w(1), flags), int32(w(2), flags), int32(w(3), flags)}; return true;
            case 6: out = {packed(w0 & 0xff, 8, flags), packed((w0 >> 8) & 0xff, 8, flags), packed((w0 >> 16) & 0xff, 8, flags), packed(w0 >> 24, 8, flags)}; return true;
            default: return fail(why, why_size, "a memory export shader's vertex fetch format", f.format);
        }
    }

    // A component to a fixed-point field of `bits`, by the stream's number format.
    bool fixed(float v, u32 bits, u32 number, u32 &out) {
        const double m = static_cast<double>((1ull << bits) - 1), ms = static_cast<double>((1ull << (bits - 1)) - 1);
        const double x = std::isnan(v) ? 0.0 : static_cast<double>(v);
        switch (number) {
            case 0: out = static_cast<u32>(std::nearbyint(std::clamp(x, 0.0, 1.0) * m)); return true;
            case 1: out = static_cast<u32>(static_cast<i64>(std::nearbyint(std::clamp(x, -1.0, 1.0) * ms))) & static_cast<u32>(m); return true;
            case 2: out = static_cast<u32>(std::nearbyint(std::clamp(x, 0.0, m))); return true;
            case 3: out = static_cast<u32>(static_cast<i64>(std::nearbyint(std::clamp(x, -ms - 1.0, ms)))) & static_cast<u32>(m); return true;
            default: return fail(why, why_size, "a memory export's number format for a fixed-point format", number);
        }
    }

    // One element: eM`e`'s value packed as the stream says, swapped, at its place.
    bool export_element(u32 e) {
        const u32 x = bits_of(ea[0]), y = bits_of(ea[1]), z = bits_of(ea[2]), w = bits_of(ea[3]);
        // The index: dropped where its sign is set or its exponent is not 23 (the sequencer
        // specification, by Xenia's notes).
        if ((y >> 23) != 150) {
            report_unmodelled("Xenos memory export", "an element whose index is negative or not of exponent 23: dropped (by the sequencer specification)");
            return true;
        }
        const u32 index = (y & 0x7fffff) + e, count = w & 0x7fffff;
        if (index >= count) {
            report_unmodelled("Xenos memory export", "an element past its stream's count: dropped (by the sequencer specification)");
            return true;
        }
        const u32 endian = z & 7, format = (z >> 8) & 0x3f, number = (z >> 16) & 7;
        vec v = em[e];
        if ((z >> 19) & 1) std::swap(v[0], v[2]);
        std::array<u32, 4> d{};
        u32 size = 0;
        u32 c[4];
        switch (format) {
            case 2: // 8
                if (!fixed(v[0], 8, number, c[0])) return false;
                d[0] = c[0], size = 1;
                break;
            case 6: // 8:8:8:8, x the low byte
                for (u32 i = 0; i < 4; ++i)
                    if (!fixed(v[i], 8, number, c[i])) return false;
                d[0] = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24, size = 4;
                break;
            case 7: // 2:10:10:10, x the low ten bits
                for (u32 i = 0; i < 4; ++i)
                    if (!fixed(v[i], i == 3 ? 2 : 10, number, c[i])) return false;
                d[0] = c[0] | c[1] << 10 | c[2] << 20 | c[3] << 30, size = 4;
                break;
            case 24: // 16
                if (!fixed(v[0], 16, number, c[0])) return false;
                d[0] = c[0], size = 2;
                break;
            case 25: // 16:16, x the low half
                for (u32 i = 0; i < 2; ++i)
                    if (!fixed(v[i], 16, number, c[i])) return false;
                d[0] = c[0] | c[1] << 16, size = 4;
                break;
            case 26: // 16:16:16:16
                for (u32 i = 0; i < 4; ++i)
                    if (!fixed(v[i], 16, number, c[i])) return false;
                d[0] = c[0] | c[1] << 16, d[1] = c[2] | c[3] << 16, size = 8;
                break;
            case 30: d[0] = float_to_half(v[0]), size = 2; break;
            case 31: d[0] = float_to_half(v[0]) | float_to_half(v[1]) << 16, size = 4; break;
            case 32: d[0] = float_to_half(v[0]) | float_to_half(v[1]) << 16, d[1] = float_to_half(v[2]) | float_to_half(v[3]) << 16, size = 8; break;
            case 36: d[0] = bits_of(v[0]), size = 4; break;
            case 37: d[0] = bits_of(v[0]), d[1] = bits_of(v[1]), size = 8; break;
            case 38: for (u32 i = 0; i < 4; ++i) d[i] = bits_of(v[i]); size = 16; break;
            default: return fail(why, why_size, "a memory export's format", format);
        }
        // The endian swap: within each word (8 in 16, 8 in 32, 16 in 32), or 8 in 64 and 8 in 128
        // (each word's bytes and the words' order).
        std::array<u8, 16> bytes{};
        if (size < 4) {
            if (endian > 1 || (endian == 1 && size == 1)) return fail(why, why_size, "a memory export's endian swap of a sub-word element", endian);
            u32 v0 = d[0];
            if (endian == 1) v0 = ((v0 & 0xff) << 8) | ((v0 >> 8) & 0xff);
            for (u32 i = 0; i < size; ++i) bytes[i] = static_cast<u8>(v0 >> (8 * i));
        } else {
            const u32 n = size / 4;
            std::array<u32, 4> s{};
            if (endian <= 3) {
                for (u32 i = 0; i < n; ++i) s[i] = swap(d[i], endian);
            } else if (endian == 4 || endian == 5) {
                const u32 group = endian == 4 ? 2 : 4;
                if (n % group) return fail(why, why_size, "a memory export's 64- or 128-bit swap of a smaller element", endian);
                for (u32 i = 0; i < n; ++i) s[i] = std::byteswap(d[(i / group) * group + (group - 1 - i % group)]);
            } else {
                return fail(why, why_size, "a memory export's endian", endian);
            }
            for (u32 i = 0; i < n; ++i)
                for (u32 k = 0; k < 4; ++k) bytes[4 * i + k] = static_cast<u8>(s[i] >> (8 * k));
        }
        const u64 at = (4ull * (x & 0x3fffffff) + u64{index} * size) & RAM_MASK;
        if (at + size > r.ram_size) return fail(why, why_size, "a memory export outside RAM", static_cast<u32>(at));
        if (r.trial) {
            r.trial->push_back({x, z, w, size});
            return true;
        }
        if (r.touch && ((at >> 12) != clean_page || ((at + size - 1) >> 12) != clean_page)) {
            if (!r.touch(r.touch_context, static_cast<u32>(at), size, why, why_size)) return false;
            if ((at >> 12) == ((at + size - 1) >> 12)) clean_page = static_cast<u32>(at >> 12);
        }
        std::memcpy(r.ram + at, bytes.data(), size);
        if (!written.empty() && written.back().first + written.back().second == at) written.back().second += size;
        else written.emplace_back(static_cast<u32>(at), size);
        return true;
    }

    bool export_end() {
        bool any = false;
        for (u32 e = 0; e < EXPORT_ELEMENTS; ++e) any |= em_mask[e] != 0;
        if (any && !ea_written) {
            report_unmodelled("Xenos memory export", "eM written with no eA since the last export: dropped");
        } else if (any) {
            for (u32 e = 0; e < EXPORT_ELEMENTS; ++e)
                if (em_mask[e] && !export_element(e)) return false;
        }
        em_mask.fill(0);
        ea_written = false;
        return true;
    }

    bool alu(const U::alu &a) {
        const u32 vector_mask = a.exporting ? a.vector_mask & ~a.scalar_mask : a.vector_mask;
        const u32 scalar_mask = a.exporting ? a.scalar_mask & ~a.vector_mask : a.scalar_mask;
        const u32 one_mask = a.exporting ? a.vector_mask & a.scalar_mask : 0u;
        const u32 zero_mask = a.exporting && a.export_zero ? 0xfu & ~(a.vector_mask | a.scalar_mask) : 0u;
        vec v{};
        const bool sets_predicate = U::vector_sets_predicate(a.vector_op);
        float p_next = p0, a0_next = a0;
        if (vector_mask || sets_predicate || a.vector_op == U::V_MAXA) {
            const u32 n = U::vector_sources(a.vector_op);
            const vec zero{};
            const vec s1 = n >= 1 ? source(a.src[0]) : zero, s2 = n >= 2 ? source(a.src[1]) : zero, s3 = n >= 3 ? source(a.src[2]) : zero;
            if (!vector_op(a.vector_op, s1, s2, s3, v)) return fail(why, why_size, "a memory export shader's vector operation", a.vector_op);
            if (a.vector_clamp)
                for (float &f : v) f = saturate(f);
            if (sets_predicate) p_next = vector_predicate(a.vector_op, s1, s2);
            if (a.vector_op == U::V_MAXA) a0_next = std::clamp(std::floor(s1[3] + 0.5f), -256.0f, 255.0f);
        }
        float scalar = ps;
        if (a.scalar_op != U::S_RETAIN_PREV) {
            const auto operand = [&](const U::alu::source &o) { return source(o)[o.component]; };
            const float sa = a.scalar_operands >= 1 ? operand(a.scalar_a) : 0.0f, sb = a.scalar_operands >= 2 ? operand(a.scalar_b) : 0.0f;
            if (!scalar_op(a.scalar_op, sa, sb, ps, scalar)) return fail(why, why_size, "a memory export shader's scalar operation", a.scalar_op);
            if (U::scalar_sets_predicate(a.scalar_op)) p_next = scalar_predicate(a.scalar_op, sa);
            if (a.scalar_op == U::S_MAXAS) a0_next = std::clamp(std::floor(sa + 0.5f), -256.0f, 255.0f);
            if (a.scalar_op == U::S_MAXASF) a0_next = std::clamp(std::floor(sa), -256.0f, 255.0f);
            ps = scalar;
        }
        p0 = p_next;
        a0 = a0_next;
        const vec sv = splat(a.scalar_clamp ? saturate(scalar) : scalar);
        const auto masked = [](vec &to, const vec &value, u32 mask) {
            for (u32 i = 0; i < 4; ++i)
                if (mask & (1u << i)) to[i] = value[i];
        };
        if (a.exporting) {
            vec *e = nullptr;
            if (a.vector_dest == EXPORT_ADDRESS) {
                e = &ea;
                ea_written = true;
            } else if (a.vector_dest >= EXPORT_DATA && a.vector_dest < EXPORT_DATA + EXPORT_ELEMENTS) {
                e = &em[a.vector_dest - EXPORT_DATA];
                em_mask[a.vector_dest - EXPORT_DATA] |= vector_mask | scalar_mask | one_mask | zero_mask;
            } else if (a.vector_dest == 62 && r.probe) {
                e = &position;
            } else if (a.vector_dest == 0 && r.probe_interp) {
                e = &interp0;
            }
            // The position and interpolators: the renderer's.
            if (e) {
                masked(*e, v, vector_mask);
                masked(*e, sv, scalar_mask);
                masked(*e, splat(1.0f), one_mask);
                masked(*e, splat(0.0f), zero_mask);
            }
        } else {
            if (vector_mask) masked(reg[a.vector_dest], v, vector_mask);
            if (scalar_mask) masked(reg[a.scalar_dest], sv, scalar_mask);
        }
        return true;
    }

    bool vertex(u32 index) {
        reg.fill({});
        reg[0] = {static_cast<float>(index), 0.0f, 0.0f, 0.0f};
        ps = p0 = a0 = 0.0f;
        ea = {};
        em.fill({});
        ea_written = false;
        em_mask.fill(0);
        std::array<float, 16> saved{};
        for (const auto &st : r.vs->steps) {
            if (!U::runs(st, r.met)) continue;
            if (st.what == U::step::kind::save_predicate) {
                // Where the jumps over it were taken (or none reaches it), its range's neutral value.
                bool off = st.never;
                for (u32 k = 0; k < 16; ++k)
                    if (((st.saved >> k) & 1) && saved[k] != (((st.saved_want >> k) & 1) ? 1.0f : 0.0f)) off = true;
                saved[st.save & 15] = off ? static_cast<float>(st.neutral) : p0;
                continue;
            }
            bool skipped = false;
            for (u32 k = 0; k < 16; ++k)
                if (((st.saved >> k) & 1) && saved[k] != (((st.saved_want >> k) & 1) ? 1.0f : 0.0f)) skipped = true;
            if (skipped) continue;
            if (st.predicated && p0 != (st.condition ? 1.0f : 0.0f)) continue;
            switch (st.what) {
                case U::step::kind::vertex_fetch: {
                    vec fetched;
                    if (!vertex_fetch(st.vfetch, fetched)) return false;
                    vec &d = reg[st.vfetch.dst_reg];
                    const vec old = d;
                    for (u32 i = 0; i < 4; ++i) {
                        const u8 s = st.vfetch.dst_swizzle[i];
                        d[i] = s < 4 ? fetched[s] : s == U::ZERO ? 0.0f : s == U::ONE ? 1.0f : old[i];
                    }
                } break;
                case U::step::kind::texture_fetch:
                    return fail(why, why_size, "a memory export shader's texture fetch", st.tfetch.slot);
                case U::step::kind::alu:
                    if (!alu(st.op)) return false;
                    break;
                case U::step::kind::export_end:
                    if (!export_end()) return false;
                    break;
                case U::step::kind::save_predicate: break; // kept above
                case U::step::kind::loop_start:
                case U::step::kind::loop_end:
                    // The parse refuses a memory export's loops.
                    return fail(why, why_size, "a memory export shader's loop", st.loop);
            }
        }
        return true;
    }
};

} // namespace

bool run_memory_exports(const export_run &r, std::vector<std::pair<u32, u32>> &written, u64 &vertices, char *why,
                        size_t why_size) {
    written.clear();
    vertices = 0;
    const u32 count = r.initiator >> 16, source = (r.initiator >> 6) & 3, base = r.file[CTX::VGT_INDX_OFFSET];
    std::vector<u32> indices;
    indices.reserve(count);
    if (source == SOURCE_AUTO_INDEX) {
        for (u32 i = 0; i < count; ++i) indices.push_back(base + i);
    } else if (source == SOURCE_DMA) {
        // As the renderer reads them (xenos_draw.cpp index_range): swapped as VGT_DMA_SIZE says, 24
        // bits, the reset index skipped where enabled, VGT_INDX_OFFSET added.
        const bool index_32 = (r.initiator >> 11) & 1;
        const u32 endian = r.dma_size >> 30, address = (r.dma_base & ~(index_32 ? 3u : 1u)) & RAM_MASK;
        const bool restart = (r.file[CTX::PA_SU_SC_MODE_CNTL] >> 21) & 1;
        const u32 reset = r.file[CTX::VGT_MULTI_PRIM_IB_RESET_INDX] & 0xffffff;
        std::unordered_set<u32> seen;
        note_read(address, index_32 ? 4ull * count : 4ull * ((count + 1) / 2));
        if (r.touch && !r.trial && !r.touch(r.touch_context, address, static_cast<u32>(index_32 ? 4ull * count : 4ull * ((count + 1) / 2)), why, why_size))
            return false;
        for (u32 i = 0; i < count; ++i) {
            const u64 at = index_32 ? address + 4ull * i : address + 4ull * (i / 2);
            if (at + 4 > r.ram_size) return fail(why, why_size, "a memory export draw's indices outside RAM", static_cast<u32>(at));
            u32 w;
            std::memcpy(&w, r.ram + at, 4);
            w = swap(w, endian);
            u32 v = index_32 ? w : (i & 1) ? w >> 16 : w & 0xffff;
            v &= 0xffffff;
            if (restart && v == reset) continue;
            if (seen.insert(v).second) indices.push_back(base + v);
        }
    } else {
        return fail(why, why_size, "a memory export draw's indices from the packet", r.initiator);
    }
    // A dump's copy of the streams its vertex fetches read, whole; what the GPU holds newer there
    // put into RAM first.
    if ((g_reads || r.touch) && !r.trial)
        for (const auto &st : r.vs->steps)
            if (st.what == UCODE::step::kind::vertex_fetch) {
                const u32 d0 = r.file[0x4800 + 2 * st.vfetch.slot], d1 = r.file[0x4800 + 2 * st.vfetch.slot + 1];
                const u32 at = (d0 & ~3u) & RAM_MASK, bytes = static_cast<u32>(std::min<u64>(4ull * ((d1 >> 2) & 0xffffff), RAM_MASK + 1ull - at));
                if (g_reads) note_read(at, bytes);
                if (r.touch && !r.touch(r.touch_context, at, bytes, why, why_size)) return false;
            }
    if (r.indices) *r.indices = indices;
    if (r.trial) {
        // The first and last vertex only, nothing read through the touch (what RAM holds is enough
        // for where the exports go: the stream constant's).
        machine m{r, written, why, why_size};
        for (size_t k = 0; k < indices.size(); k += std::max<size_t>(1, indices.size() - 1))
            if (!m.vertex(indices[k])) return false;
        vertices = std::min<u64>(indices.size(), 2);
        return true;
    }
    machine m{r, written, why, why_size};
    for (const u32 i : indices) {
        if (r.probe && vertices >= r.probe_most) break;
        m.position = {};
        if (!m.vertex(i)) return false;
        if (r.probe) r.probe->push_back({m.position[0], m.position[1], m.position[2], m.position[3]});
        if (r.probe_interp) r.probe_interp->push_back({m.interp0[0], m.interp0[1], m.interp0[2], m.interp0[3]});
        ++vertices;
    }
    return true;
}

} // namespace XBOX360::XENOS
