// A vertex shader's memory exports, run on the CPU (xenos_export.h).
#include "xenos_export.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_set>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_draw.h"
#include "xenos_dump.h"
#include "xenos_texture.h"
#include "xenos_tiling.h"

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
    float ps{}, p0{}, a0{}, aL{};
    vec ea{};
    std::array<vec, EXPORT_ELEMENTS> em{};
    bool ea_written{};
    std::array<u32, EXPORT_ELEMENTS> em_mask{};
    // The last page an export's write found holding nothing kept on the GPU (export_run::touch).
    u32 clean_page{~0u};
    // Reads of a stream or texture too large to be asked for whole (WHOLE_MOST) ask for each page as they come to it; the
    // pages found clean (by their low bits), and whether one could not be had.
    mutable std::array<u32, 64> read_pages = [] {
        std::array<u32, 64> none;
        none.fill(~0u);
        return none;
    }();
    mutable bool refused{};
    bool by_page{};
    void about_to_read(u64 at) const {
        if (!by_page) return;
        const u32 page = static_cast<u32>(at >> 12);
        u32 &known = read_pages[page & 63];
        if (known == page) return;
        known = page;
        if (!r.touch(r.touch_context, page << 12, 0x1000, why, why_size)) refused = true;
    }
    // An export open (eA and eM0-eM4 as written): kept in `collect`, where set, not made (a check's).
    struct made {
        vec ea;
        std::array<vec, EXPORT_ELEMENTS> em;
        std::array<u32, EXPORT_ELEMENTS> mask;
        bool ea_written;
    };
    std::vector<made> *collect{};
    // The position export and the first interpolator (a probe's).
    vec position{}, interp0{};

    vec constant(u32 index) const {
        const u32 *c = r.file + 0x4000 + 4 * index;
        return {as_float(c[0]), as_float(c[1]), as_float(c[2]), as_float(c[3])};
    }

    vec source(const U::alu::source &s) const {
        // A constant addressed by a0, or by the loop's aL, wraps within the 256 (as xenos_ops.glsl's).
        vec v = s.temporary ? reg[s.index]
                            : constant(s.relative ? static_cast<u32>(static_cast<i32>(s.index) + static_cast<i32>(s.loop_relative ? aL : a0)) & 255u
                                                  : s.index);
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
        about_to_read(p);
        u32 w;
        std::memcpy(&w, r.ram + p, 4);
        return swap(w, endian);
    }

    bool vertex_fetch(const U::vertex_fetch &f, float index, vec &out) const {
        const u32 d0 = r.file[0x4800 + 2 * f.slot], d1 = r.file[0x4800 + 2 * f.slot + 1];
        if ((d0 & 3) != 3) return fail(why, why_size, "a memory export shader's vertex fetch constant not of the vertex type", d0);
        const u32 words = (d1 >> 2) & 0xffffff, endian = d1 & 3;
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

    // A 2D texture fetch, as the renderer's (xenos_ops.glsl xenos_texture_2d, xenos_texel_signs): the base level
    // only, point or bilinear by the constant's filters, its clamp modes, signs, exponent adjust and swizzle.
    // Fable II's grass or particle exports fetch an 18x18 8-bit (alpha) texture so, unnormalised.
    struct texture_layout {
        u32 address, pitch, width, height, format, endian, log2;
        bool tiled;
    };
    static bool texture_supported(u32 format) {
        return format == TF_8 || format == TF_8_8 || format == TF_8_8_8_8 || format == TF_32_FLOAT || format == TF_32_32_FLOAT ||
               format == TF_32_32_32_32_FLOAT || format == TF_16_FLOAT || format == TF_16_16_FLOAT || format == TF_16_16_16_16_FLOAT;
    }
    bool texture_of(u32 slot, texture_layout &t) const {
        const u32 *c = r.file + 0x4800 + 6 * slot;
        if ((c[0] & 3) != 2) return fail(why, why_size, "a memory export shader's texture fetch constant not of the texture type", c[0]);
        if (((c[5] >> 9) & 3) != 1 || ((c[1] >> 10) & 1))
            return fail(why, why_size, "a memory export shader's texture fetch of other than a 2D texture", c[5]);
        t.format = c[1] & 0x3f;
        if (!texture_supported(t.format)) return fail(why, why_size, "a memory export shader's texture fetch format", t.format);
        t.address = c[1] & ~0xfffu;
        t.endian = (c[1] >> 6) & 3;
        t.pitch = ((c[0] >> 22) & 0x1ff) * 32;
        t.width = (c[2] & 0x1fff) + 1;
        t.height = ((c[2] >> 13) & 0x1fff) + 1;
        t.tiled = c[0] >> 31;
        t.log2 = texel_bytes_log2(t.format);
        if (!t.pitch || t.width > t.pitch) return fail(why, why_size, "a memory export shader's texture wider than its pitch", c[0]);
        u32 bx = 0, by = 0;
        if (((c[5] >> 11) & 1) && packed_place(t.width, t.height, 0, 1, bx, by))
            return fail(why, why_size, "a memory export shader's texture in a packed mip tail", c[5]);
        return true;
    }
    // The texel at (x, y) inside the texture, its components as the host image holds them (0-1 or floats).
    vec texel(const texture_layout &t, u32 x, u32 y) const {
        const u32 element = t.tiled ? tiled_offset_2d(x, y, t.pitch, t.log2) : y * t.pitch + x;
        const u64 at = (u64{t.address} + (u64{element} << t.log2)) & RAM_MASK;
        const auto word = [&](u64 a) {
            a &= RAM_MASK & ~3ull;
            u32 w = 0;
            if (a + 4 <= r.ram_size) about_to_read(a), std::memcpy(&w, r.ram + a, 4);
            return swap(w, t.endian);
        };
        const u32 w0 = word(at), shift = 8 * static_cast<u32>(at & 3);
        switch (t.format) {
            case TF_8: return {((w0 >> shift) & 0xff) / 255.0f, 0.0f, 0.0f, 1.0f};
            case TF_8_8: return {((w0 >> shift) & 0xff) / 255.0f, ((w0 >> (shift + 8)) & 0xff) / 255.0f, 0.0f, 1.0f};
            case TF_8_8_8_8: return {(w0 & 0xff) / 255.0f, ((w0 >> 8) & 0xff) / 255.0f, ((w0 >> 16) & 0xff) / 255.0f, (w0 >> 24) / 255.0f};
            case TF_16_FLOAT: return {half_to_float((w0 >> shift) & 0xffff), 0.0f, 0.0f, 1.0f};
            case TF_16_16_FLOAT: return {half_to_float(w0 & 0xffff), half_to_float(w0 >> 16), 0.0f, 1.0f};
            case TF_16_16_16_16_FLOAT: {
                const u32 w1 = word(at + 4);
                return {half_to_float(w0 & 0xffff), half_to_float(w0 >> 16), half_to_float(w1 & 0xffff), half_to_float(w1 >> 16)};
            }
            case TF_32_FLOAT: return {as_float(w0), 0.0f, 0.0f, 1.0f};
            case TF_32_32_FLOAT: return {as_float(w0), as_float(word(at + 4)), 0.0f, 1.0f};
            default: return {as_float(w0), as_float(word(at + 4)), as_float(word(at + 8)), as_float(word(at + 12))};
        }
    }
    // A texel coordinate by a clamp mode (Xenia's ClampMode; the renderer's host modes: mirror clamp as
    // mirrored repeat, half way as to the edge); false where it falls on the border.
    static bool address(i32 &v, u32 size, u32 mode) {
        const i32 n = static_cast<i32>(size);
        switch (mode) {
            case 0: v = ((v % n) + n) % n; return true;
            case 1: case 3: case 5: {
                const i32 m = ((v % (2 * n)) + 2 * n) % (2 * n);
                v = m < n ? m : 2 * n - 1 - m;
                return true;
            }
            case 6: case 7: return v >= 0 && v < n;
            default: v = std::clamp(v, 0, n - 1); return true;
        }
    }
    bool texture_fetch(const U::texture_fetch &f, const vec &src, vec &out) const {
        if (f.query != 0) return fail(why, why_size, "a memory export shader's texture fetch query (LOD, weights, gradients)", f.query);
        if (f.dimension != 1) return fail(why, why_size, "a memory export shader's texture fetch of other than a 2D texture", f.dimension);
        texture_layout t;
        if (!texture_of(f.slot, t)) return false;
        const u32 *c = r.file + 0x4800 + 6 * f.slot;
        float u = src[f.src_swizzle[0] & 3], v = src[f.src_swizzle[1] & 3];
        if (!f.denormalized) u *= static_cast<float>(t.width), v *= static_cast<float>(t.height);
        u += 0.5f * f.offset[0];
        v += 0.5f * f.offset[1];
        // The level: the constant's bias and the fetch's (a vertex shader's LOD is explicit); the base level
        // whatever it is (the mip chain is not read here), magnifying at or below 0.
        const float lod = static_cast<float>(static_cast<i32>(c[4] << 10) >> 22) / 32.0f + f.lod_bias / 16.0f;
        if (lod > 0.0f && ((c[4] >> 6) & 0xf) > 0)
            report_unmodelled("xenos memory export", "a texture fetch above its base level: the base level read", static_cast<u32>(lod * 16));
        const u32 filter = lod > 0.0f ? (c[3] >> 21) & 3 : (c[3] >> 19) & 3;
        if (filter > 1) return fail(why, why_size, "a memory export shader's texture filter other than point and linear", c[3]);
        const u32 clamp_x = (c[0] >> 10) & 7, clamp_y = (c[0] >> 13) & 7, border = c[5] & 3;
        const vec border_colour = border == 1 ? vec{0, 0, 0, 1} : border == 2 ? vec{1, 1, 1, 1} : vec{0, 0, 0, 0};
        // (All its components signed: each texel given its sign before the filter, as the renderer's: texture_signed_bytes.)
        const bool signed_texels = texture_signed_bytes(c);
        const auto at = [&](i32 x, i32 y) {
            if (!address(x, t.width, clamp_x) || !address(y, t.height, clamp_y)) return border_colour;
            vec v = texel(t, static_cast<u32>(x), static_cast<u32>(y));
            if (signed_texels)
                for (float &n : v) {
                    const float byte = std::floor(n * 255.0f + 0.5f);
                    n = std::max((byte >= 128.0f ? byte - 256.0f : byte) / 127.0f, -1.0f);
                }
            return v;
        };
        vec s;
        if (filter == 0) {
            s = at(static_cast<i32>(std::floor(u)), static_cast<i32>(std::floor(v)));
        } else {
            const float x = u - 0.5f, y = v - 0.5f, x0 = std::floor(x), y0 = std::floor(y), fx = x - x0, fy = y - y0;
            const i32 ix = static_cast<i32>(x0), iy = static_cast<i32>(y0);
            const vec a = at(ix, iy), b = at(ix + 1, iy), cc = at(ix, iy + 1), d = at(ix + 1, iy + 1);
            for (u32 i = 0; i < 4; ++i) s[i] = (a[i] * (1 - fx) + b[i] * fx) * (1 - fy) + (cc[i] * (1 - fx) + d[i] * fx) * fy;
        }
        // The format's missing components (xenos_format_channels), then its signs and exponent adjust.
        if (t.format == TF_8 || t.format == TF_16_FLOAT || t.format == TF_32_FLOAT) s = {s[0], s[0], s[0], s[0]};
        else if (t.format == TF_8_8 || t.format == TF_16_16_FLOAT || t.format == TF_32_32_FLOAT) s = {s[0], s[1], s[1], s[1]};
        const i32 adjust = static_cast<i32>(c[3] << 13) >> 26;
        const float scale = std::ldexp(1.0f, adjust);
        const u32 signs = (c[0] >> 2) & 0xff;
        const bool integer = c[3] & 1;
        if (!signed_texels && (t.format == TF_8 || t.format == TF_8_8 || t.format == TF_8_8_8_8)) {
            for (u32 i = 0; i < 4; ++i) {
                const u32 m = (signs >> (2 * i)) & 3;
                const float byte = std::floor(s[i] * 255.0f + 0.5f);
                if (m == 0 && integer) {
                    s[i] = byte;
                } else if (m == 1) {
                    const float sv = byte >= 128.0f ? byte - 256.0f : byte;
                    s[i] = integer ? sv : std::max(sv / 127.0f, -1.0f);
                } else if (m == 2) {
                    s[i] = s[i] * 2.0f - 1.0f;
                } else if (m == 3) {
                    const float g = std::clamp(s[i], 0.0f, 1.0f) * 255.0f;
                    s[i] = g < 64.0f ? g / 1024.0f : g < 96.0f ? (g - 32.0f) / 512.0f : g < 192.0f ? (g - 64.0f) / 256.0f : (g - 128.0f) / 128.0f;
                }
            }
        }
        for (float &x : s) x *= scale;
        // The constant's swizzle (dword 3 bits 1-12).
        const u32 swizzle = c[3] >> 1;
        for (u32 i = 0; i < 4; ++i) {
            const u32 k = (swizzle >> (3 * i)) & 7;
            out[i] = k < 4 ? s[k] : k == 5 ? 1.0f : 0.0f;
        }
        return true;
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
        if (collect) {
            if (any) collect->push_back({ea, em, em_mask, ea_written});
            em_mask.fill(0);
            ea_written = false;
            return true;
        }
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

    // A loop open, innermost last: its loop_start's step, its iteration, the enclosing loop's aL. The rules
    // are xenos_ops.glsl's (xenos_loop_runs, xenos_loop_address, xenos_loop_next).
    struct open_loop {
        size_t start;
        float i, outer;
    };
    float loop_count(const U::step &st) const { return st.loop >= U::LOOP_COUNT ? 256.0f : static_cast<float>(r.file[U::LOOP_BASE + st.loop] & 255u); }
    float loop_address(const U::step &st, const open_loop &l) const {
        if (st.loop >= U::LOOP_COUNT) return l.outer; // a do-while: the enclosing loop's aL
        const u32 c = r.file[U::LOOP_BASE + st.loop];
        return (st.repeat ? l.outer : static_cast<float>((c >> 8) & 255u)) + l.i * static_cast<float>(static_cast<i32>(c << 8) >> 24);
    }

    bool vertex(u32 index) {
        reg.fill({});
        reg[0] = {static_cast<float>(index), 0.0f, 0.0f, 0.0f};
        ps = p0 = a0 = aL = 0.0f;
        ea = {};
        em.fill({});
        ea_written = false;
        em_mask.fill(0);
        std::array<float, 16> saved{};
        const auto &steps = r.vs->steps;
        std::array<open_loop, 4> loops{}; // the parse nests no deeper
        u32 depth = 0;
        for (size_t n = 0; n < steps.size(); ++n) {
            const auto &st = steps[n];
            // A loop none of whose iterations run: on to its loop_end (the next step after it is next).
            const auto past_loop = [&] {
                for (u32 inner = 0; ++n < steps.size();) {
                    if (steps[n].what == U::step::kind::loop_start) ++inner;
                    else if (steps[n].what == U::step::kind::loop_end && !inner--) break;
                }
            };
            if (!U::runs(st, r.met)) {
                if (st.what == U::step::kind::loop_start) past_loop();
                continue;
            }
            if (st.what == U::step::kind::save_predicate) {
                // Where the jumps over it were taken (or none reaches it), its range's neutral value.
                bool off = st.never;
                for (u32 k = 0; k < 16; ++k)
                    if (((st.saved >> k) & 1) && saved[k] != (((st.saved_want >> k) & 1) ? 1.0f : 0.0f)) off = true;
                saved[st.save & 15] = off ? static_cast<float>(st.neutral) : p0;
                continue;
            }
            bool skipped = false;
            for (u32 left = st.saved & 0xffffu; left; left &= left - 1) {
                const u32 k = static_cast<u32>(std::countr_zero(left));
                if (saved[k] != (((st.saved_want >> k) & 1) ? 1.0f : 0.0f)) {
                    skipped = true;
                    break;
                }
            }
            if (skipped) {
                if (st.what == U::step::kind::loop_start) past_loop();
                continue;
            }
            if (st.predicated && p0 != (st.condition ? 1.0f : 0.0f)) continue;
            switch (st.what) {
                case U::step::kind::vertex_fetch: {
                    vec fetched;
                    if (!vertex_fetch(st.vfetch, reg[st.vfetch.src_reg][st.vfetch.src_component], fetched)) return false;
                    vec &d = reg[st.vfetch.dst_reg];
                    const vec old = d;
                    for (u32 i = 0; i < 4; ++i) {
                        const u8 s = st.vfetch.dst_swizzle[i];
                        d[i] = s < 4 ? fetched[s] : s == U::ZERO ? 0.0f : s == U::ONE ? 1.0f : old[i];
                    }
                } break;
                case U::step::kind::texture_fetch: {
                    vec fetched{};
                    if (!r.no_textures && !texture_fetch(st.tfetch, reg[st.tfetch.src_reg], fetched)) return false;
                    vec &d = reg[st.tfetch.dst_reg];
                    const vec old = d;
                    for (u32 i = 0; i < 4; ++i) {
                        const u8 sel = st.tfetch.dst_swizzle[i];
                        d[i] = sel < 4 ? fetched[sel] : sel == U::ZERO ? 0.0f : sel == U::ONE ? 1.0f : old[i];
                    }
                } break;
                case U::step::kind::alu:
                    if (!alu(st.op)) return false;
                    break;
                case U::step::kind::export_end:
                    if (!export_end()) return false;
                    break;
                case U::step::kind::save_predicate: break; // kept above
                case U::step::kind::loop_start: {
                    if (loop_count(st) == 0.0f) {
                        past_loop();
                        break;
                    }
                    if (depth == loops.size()) return fail(why, why_size, "a memory export shader's fifth nested loop", st.loop);
                    open_loop &l = loops[depth++];
                    l = {n, 0.0f, aL};
                    aL = loop_address(st, l);
                } break;
                case U::step::kind::loop_end: {
                    if (!depth) return fail(why, why_size, "a memory export shader's loop_end outside a loop", st.loop);
                    open_loop &l = loops[depth - 1];
                    const U::step &start = steps[l.start];
                    l.i = st.loop_break && p0 == (st.condition ? 1.0f : 0.0f) ? 256.0f : l.i + 1.0f;
                    if (l.i < loop_count(start)) {
                        aL = loop_address(start, l);
                        n = l.start; // its body again
                    } else {
                        aL = l.outer;
                        --depth;
                    }
                } break;
            }
        }
        return true;
    }
};

// A draw's vertices run together, up to LANES at a time: each step decoded once, its operation done for every vertex it
// runs for (`live`, less those its predicates leave out), one bit a vertex. As the Xenos runs them, whose vertices of one
// batch cannot see each other's exports either: the exports are made at the end, vertex by vertex. The operations are the
// machine's own above, so the results are the same bits. Halo 3 updates its particles by ~40 draws of 16 a picture through
// a program of ~1,000 steps with a loop: one vertex at a time took 39 us each, two thirds of its picture.
constexpr u32 LANES = 16;
using lane_vec = std::array<vec, LANES>;
using lane_float = std::array<float, LANES>;

using vector_lanes = bool (*)(const lane_vec &, const lane_vec &, const lane_vec &, lane_vec &, u32);
template<u32 OP> bool vector_lanes_of(const lane_vec &a, const lane_vec &b, const lane_vec &c, lane_vec &out, u32 count) {
    bool ok = true;
    for (u32 l = 0; l < count; ++l) ok &= vector_op(OP, a[l], b[l], c[l], out[l]);
    return ok;
}
using scalar_lanes = bool (*)(const lane_float &, const lane_float &, const lane_float &, lane_float &, u32);
template<u32 OP> bool scalar_lanes_of(const lane_float &a, const lane_float &b, const lane_float &ps, lane_float &out, u32 count) {
    bool ok = true;
    for (u32 l = 0; l < count; ++l) ok &= scalar_op(OP, a[l], b[l], ps[l], out[l]);
    return ok;
}
template<size_t... OP> constexpr std::array<vector_lanes, sizeof...(OP)> vector_table(std::index_sequence<OP...>) { return {&vector_lanes_of<OP>...}; }
template<size_t... OP> constexpr std::array<scalar_lanes, sizeof...(OP)> scalar_table(std::index_sequence<OP...>) { return {&scalar_lanes_of<OP>...}; }
constexpr auto VECTOR_LANES = vector_table(std::make_index_sequence<U::V_COUNT>{});
constexpr auto SCALAR_LANES = scalar_table(std::make_index_sequence<U::S_COUNT>{});

struct lane_machine {
    // Kept from draw to draw (its registers are 16 KB).
    struct storage {
        std::array<lane_vec, 64> reg;
        lane_float ps, a0;
        u32 p0; // a bit a vertex, as `saved`
        std::array<u32, 16> saved;
        lane_vec ea;
        std::array<lane_vec, EXPORT_ELEMENTS> em;
        u32 ea_written;
        std::array<std::array<u32, EXPORT_ELEMENTS>, LANES> em_mask;
        std::array<std::vector<machine::made>, LANES> made;
    };
    machine &m; // its fetches, constants and exports
    storage &s;
    u32 count{};
    std::array<lane_vec, 64> &reg = s.reg;
    lane_float &ps = s.ps, &a0 = s.a0;
    u32 &p0 = s.p0;
    std::array<u32, 16> &saved = s.saved;
    lane_vec &ea = s.ea;
    std::array<lane_vec, EXPORT_ELEMENTS> &em = s.em;
    u32 &ea_written = s.ea_written;
    std::array<std::array<u32, EXPORT_ELEMENTS>, LANES> &em_mask = s.em_mask;
    std::array<std::vector<machine::made>, LANES> &made = s.made;

    // Whether the program's loops are such that every vertex in one leaves it by its loop_end: a loop's start and end
    // under the same conditions, which its body does not change. (Every program seen; another runs a vertex at a time.)
    static bool runs_together(const U::program &p) {
        std::vector<size_t> open;
        for (size_t n = 0; n < p.steps.size(); ++n) {
            const auto &st = p.steps[n];
            if (st.what == U::step::kind::save_predicate)
                for (const size_t s : open)
                    if ((p.steps[s].saved >> (st.save & 15)) & 1) return false;
            if (st.what == U::step::kind::loop_start) {
                if (st.predicated || open.size() == 4) return false;
                open.push_back(n);
            } else if (st.what == U::step::kind::loop_end) {
                if (st.predicated || open.empty()) return false;
                const auto &start = p.steps[open.back()];
                if (start.guard != st.guard || start.saved != st.saved || start.saved_want != st.saved_want) return false;
                open.pop_back();
            }
        }
        return open.empty();
    }

    // An operand for every vertex, its modifiers and swizzle applied.
    void source(const U::alu::source &s, lane_vec &out) const {
        if (!s.temporary && !(s.relative && !s.loop_relative)) {
            const vec v = m.source(s); // the same for all (aL is the machine's)
            for (u32 l = 0; l < count; ++l) out[l] = v;
            return;
        }
        const auto from = [&](u32 l) {
            return s.temporary ? reg[s.index][l] : m.constant(static_cast<u32>(static_cast<i32>(s.index) + static_cast<i32>(a0[l])) & 255u);
        };
#if defined(__ARM_NEON)
        alignas(16) u8 order[16];
        for (u32 i = 0; i < 4; ++i)
            for (u32 k = 0; k < 4; ++k) order[4 * i + k] = static_cast<u8>(4 * (s.swizzle[i] & 3) + k);
        const uint8x16_t table = vld1q_u8(order);
        const uint32x4_t keep = vdupq_n_u32(s.absolute ? 0x7fffffffu : ~0u), flip = vdupq_n_u32(s.negate ? 0x80000000u : 0u);
        for (u32 l = 0; l < count; ++l) {
            const vec v = from(l);
            const uint32x4_t w = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_f32(vld1q_f32(v.data())), table));
            vst1q_f32(out[l].data(), vreinterpretq_f32_u32(veorq_u32(vandq_u32(w, keep), flip)));
        }
#else
        for (u32 l = 0; l < count; ++l) {
            const vec v = from(l);
            for (u32 i = 0; i < 4; ++i) {
                float f = v[s.swizzle[i] & 3];
                if (s.absolute) f = std::fabs(f);
                out[l][i] = s.negate ? -f : f;
            }
        }
#endif
    }
    void operand(const U::alu::source &s, lane_float &out) const {
        if (!s.temporary && !(s.relative && !s.loop_relative)) {
            out.fill(m.source(s)[s.component]);
            return;
        }
        const u32 c = s.swizzle[s.component & 3] & 3;
        for (u32 l = 0; l < count; ++l) {
            float f = s.temporary ? reg[s.index][l][c] : m.constant(static_cast<u32>(static_cast<i32>(s.index) + static_cast<i32>(a0[l])) & 255u)[c];
            if (s.absolute) f = std::fabs(f);
            out[l] = s.negate ? -f : f;
        }
    }

    static void masked(lane_vec &to, const lane_vec &value, u32 mask, u32 active) {
        if (!mask) return;
        for (u32 left = active; left; left &= left - 1) {
            const u32 l = static_cast<u32>(std::countr_zero(left));
            if (mask == 0xf) to[l] = value[l];
            else
                for (u32 i = 0; i < 4; ++i) to[l][i] = mask & (1u << i) ? value[l][i] : to[l][i];
        }
    }

    bool alu(const U::alu &a, u32 active) {
        const u32 vector_mask = a.exporting ? a.vector_mask & ~a.scalar_mask : a.vector_mask;
        const u32 scalar_mask = a.exporting ? a.scalar_mask & ~a.vector_mask : a.scalar_mask;
        const u32 one_mask = a.exporting ? a.vector_mask & a.scalar_mask : 0u;
        const u32 zero_mask = a.exporting && a.export_zero ? 0xfu & ~(a.vector_mask | a.scalar_mask) : 0u;
        const auto each = [&](auto f) {
            for (u32 left = active; left; left &= left - 1) f(static_cast<u32>(std::countr_zero(left)));
        };
        const auto bit = [](float is_one, u32 l) { return is_one == 1.0f ? 1u << l : 0u; };
        lane_vec v;
        u32 p_next = p0;
        lane_float a0_next = a0;
        if (vector_mask || U::vector_sets_predicate(a.vector_op) || a.vector_op == U::V_MAXA) {
            const u32 n = U::vector_sources(a.vector_op);
            lane_vec s1{}, s2{}, s3{};
            if (n >= 1) source(a.src[0], s1);
            if (n >= 2) source(a.src[1], s2);
            if (n >= 3) source(a.src[2], s3);
            if (a.vector_op >= U::V_COUNT || !VECTOR_LANES[a.vector_op](s1, s2, s3, v, count))
                return fail(m.why, m.why_size, "a memory export shader's vector operation", a.vector_op);
            if (a.vector_clamp)
                for (u32 l = 0; l < count; ++l)
                    for (float &f : v[l]) f = saturate(f);
            if (U::vector_sets_predicate(a.vector_op))
                each([&](u32 l) { p_next = (p_next & ~(1u << l)) | bit(vector_predicate(a.vector_op, s1[l], s2[l]), l); });
            if (a.vector_op == U::V_MAXA) each([&](u32 l) { a0_next[l] = std::clamp(std::floor(s1[l][3] + 0.5f), -256.0f, 255.0f); });
        }
        if (a.scalar_op != U::S_RETAIN_PREV) {
            lane_float sa{}, sb{}, scalar;
            if (a.scalar_operands >= 1) operand(a.scalar_a, sa);
            if (a.scalar_operands >= 2) operand(a.scalar_b, sb);
            if (a.scalar_op >= U::S_COUNT || !SCALAR_LANES[a.scalar_op](sa, sb, ps, scalar, count))
                return fail(m.why, m.why_size, "a memory export shader's scalar operation", a.scalar_op);
            if (U::scalar_sets_predicate(a.scalar_op))
                each([&](u32 l) { p_next = (p_next & ~(1u << l)) | bit(scalar_predicate(a.scalar_op, sa[l]), l); });
            if (a.scalar_op == U::S_MAXAS) each([&](u32 l) { a0_next[l] = std::clamp(std::floor(sa[l] + 0.5f), -256.0f, 255.0f); });
            if (a.scalar_op == U::S_MAXASF) each([&](u32 l) { a0_next[l] = std::clamp(std::floor(sa[l]), -256.0f, 255.0f); });
            each([&](u32 l) { ps[l] = scalar[l]; });
        }
        p0 = p_next;
        a0 = a0_next;
        lane_vec sv;
        if (scalar_mask)
            for (u32 l = 0; l < count; ++l) sv[l] = splat(a.scalar_clamp ? saturate(ps[l]) : ps[l]);
        if (!a.exporting) {
            masked(reg[a.vector_dest], v, vector_mask, active);
            masked(reg[a.scalar_dest], sv, scalar_mask, active);
            return true;
        }
        // The position and interpolators: the renderer's.
        lane_vec *e = nullptr;
        if (a.vector_dest == EXPORT_ADDRESS) {
            e = &ea;
            ea_written |= active;
        } else if (a.vector_dest >= EXPORT_DATA && a.vector_dest < EXPORT_DATA + EXPORT_ELEMENTS) {
            e = &em[a.vector_dest - EXPORT_DATA];
            each([&](u32 l) { em_mask[l][a.vector_dest - EXPORT_DATA] |= vector_mask | scalar_mask | one_mask | zero_mask; });
        }
        if (!e) return true;
        masked(*e, v, vector_mask, active);
        masked(*e, sv, scalar_mask, active);
        if (one_mask || zero_mask)
            each([&](u32 l) {
                for (u32 i = 0; i < 4; ++i)
                    if ((one_mask | zero_mask) >> i & 1) (*e)[l][i] = one_mask >> i & 1 ? 1.0f : 0.0f;
            });
        return true;
    }

    void fetched(const std::array<u8, 4> &swizzle, vec &d, const vec &from) const {
        for (u32 i = 0; i < 4; ++i) d[i] = swizzle[i] < 4 ? from[swizzle[i]] : swizzle[i] == U::ZERO ? 0.0f : swizzle[i] == U::ONE ? 1.0f : d[i];
    }

    // The steps for the vertices `indices`: their exports into `made`, none of them in RAM yet.
    bool run(std::span<const u32> indices) {
        count = static_cast<u32>(indices.size());
        for (auto &r : reg) r.fill({});
        for (u32 l = 0; l < count; ++l) reg[0][l] = {static_cast<float>(indices[l]), 0.0f, 0.0f, 0.0f};
        ps.fill(0.0f), a0.fill(0.0f), ea.fill({});
        for (auto &e : em) e.fill({});
        for (auto &e : em_mask) e.fill(0);
        for (auto &e : made) e.clear();
        saved.fill(0);
        p0 = ea_written = 0;
        m.aL = 0.0f;
        struct open {
            machine::open_loop loop;
            u32 entered; // live as it began: live again after it
        };
        std::array<open, 4> loops{};
        u32 depth = 0, live = (1u << count) - 1;
        const auto &steps = m.r.vs->steps;
        for (size_t n = 0; n < steps.size(); ++n) {
            const auto &st = steps[n];
            const auto past_loop = [&] {
                for (u32 inner = 0; ++n < steps.size();) {
                    if (steps[n].what == U::step::kind::loop_start) ++inner;
                    else if (steps[n].what == U::step::kind::loop_end && !inner--) break;
                }
            };
            if (!U::runs(st, m.r.met)) {
                if (st.what == U::step::kind::loop_start) past_loop();
                continue;
            }
            u32 active = live;
            for (u32 left = st.saved; left; left &= left - 1) {
                const u32 k = static_cast<u32>(std::countr_zero(left));
                active &= (st.saved_want >> k) & 1 ? saved[k] : ~saved[k];
            }
            if (st.what == U::step::kind::save_predicate) {
                const u32 on = st.never ? 0u : active; // elsewhere its range's neutral value
                u32 &to = saved[st.save & 15];
                to = (to & ~live) | (p0 & on) | (st.neutral ? live & ~on : 0u);
                continue;
            }
            if (st.what == U::step::kind::loop_start) {
                const float iterations = m.loop_count(st);
                if (!active || iterations == 0.0f) {
                    past_loop();
                    continue;
                }
                open &l = loops[depth++]; // no deeper than 4 (runs_together)
                l = {{n, 0.0f, m.aL}, live};
                live = active;
                m.aL = m.loop_address(st, l.loop);
                continue;
            }
            if (st.what == U::step::kind::loop_end) {
                open &l = loops[depth - 1];
                const auto &start = steps[l.loop.start];
                if (st.loop_break) live &= st.condition ? ~p0 : p0;
                l.loop.i += 1.0f;
                if (live && l.loop.i < m.loop_count(start)) {
                    m.aL = m.loop_address(start, l.loop);
                    n = l.loop.start;
                } else {
                    m.aL = l.loop.outer;
                    live = l.entered;
                    --depth;
                }
                continue;
            }
            if (st.predicated) active &= st.condition ? p0 : ~p0;
            if (!active) continue;
            if (st.what == U::step::kind::alu) {
                if (!alu(st.op, active)) return false;
                continue;
            }
            for (u32 left = active; left; left &= left - 1) {
                const u32 l = static_cast<u32>(std::countr_zero(left));
                vec from;
                if (st.what == U::step::kind::vertex_fetch) {
                    if (!m.vertex_fetch(st.vfetch, reg[st.vfetch.src_reg][l][st.vfetch.src_component], from)) return false;
                    fetched(st.vfetch.dst_swizzle, reg[st.vfetch.dst_reg][l], from);
                } else if (st.what == U::step::kind::texture_fetch) {
                    if (!m.texture_fetch(st.tfetch, reg[st.tfetch.src_reg][l], from)) return false;
                    fetched(st.tfetch.dst_swizzle, reg[st.tfetch.dst_reg][l], from);
                } else { // export_end
                    machine::made e{ea[l], {}, em_mask[l], (ea_written >> l & 1) != 0};
                    for (u32 k = 0; k < EXPORT_ELEMENTS; ++k) e.em[k] = em[k][l];
                    if (std::any_of(e.mask.begin(), e.mask.end(), [](u32 k) { return k != 0; })) made[l].push_back(e);
                    em_mask[l].fill(0);
                    ea_written &= ~(1u << l);
                }
            }
        }
        return true;
    }
};

void compare_exports(const std::vector<machine::made> &alone, const std::vector<machine::made> &together, u32 index) {
    static std::atomic<u64> compared{}, differ{};
    const auto same = [](const vec &a, const vec &b) {
        for (u32 i = 0; i < 4; ++i)
            if (bits_of(a[i]) != bits_of(b[i]) && !(std::isnan(a[i]) && std::isnan(b[i]))) return false;
        return true;
    };
    bool equal = alone.size() == together.size();
    for (size_t n = 0; equal && n < alone.size(); ++n) {
        equal = alone[n].mask == together[n].mask && alone[n].ea_written == together[n].ea_written && same(alone[n].ea, together[n].ea);
        for (u32 e = 0; equal && e < EXPORT_ELEMENTS; ++e) equal = !alone[n].mask[e] || same(alone[n].em[e], together[n].em[e]);
    }
    const u64 n = compared.fetch_add(1) + 1;
    if (!equal && differ.fetch_add(1) < 20) std::fprintf(stderr, "[xenos export] check: vertex %u's exports differ together and alone\n", index);
    if (n >= 1024 && !(n & (n - 1)))
        std::fprintf(stderr, "[xenos export] check: %llu vertices compared, %llu differ\n", static_cast<unsigned long long>(n),
                     static_cast<unsigned long long>(differ.load()));
}

} // namespace

bool run_memory_exports(const export_run &r, std::vector<std::pair<u32, u32>> &written, u64 &vertices, char *why,
                        size_t why_size) {
    written.clear();
    vertices = 0;
    // XBOX360_EXPORT_LIST=1 (a debugging aid): each memory export shader's listing the first time it runs (the
    // first 40), the float constants it reads and its texture fetches' constants, as they are then.
    static const bool list = test_env("XBOX360_EXPORT_LIST") != nullptr;
    static std::unordered_set<const UCODE::program *> listed;
    if (list && !r.trial && listed.size() < 40 && listed.insert(r.vs).second) {
        std::vector<u32> used;
        const std::string text = UCODE::listing(*r.vs, r.met, &used);
        std::fprintf(stderr, "[xenos export list] shader %zu (draw initiator %08x):\n%s", listed.size(), r.initiator, text.c_str());
        for (const u32 c : used) {
            const u32 *v = r.file + 0x4000 + 4 * c;
            std::fprintf(stderr, "[xenos export list]   c%u: %g %g %g %g\n", c, as_float(v[0]), as_float(v[1]), as_float(v[2]), as_float(v[3]));
        }
        for (const auto &st : r.vs->steps)
            if (st.what == UCODE::step::kind::texture_fetch) {
                const u32 *c = r.file + 0x4800 + 6 * st.tfetch.slot;
                std::fprintf(stderr, "[xenos export list]   texture fetch slot %u: %08x %08x %08x %08x %08x %08x; first texels:", st.tfetch.slot, c[0], c[1],
                             c[2], c[3], c[4], c[5]);
                const u64 at = (c[1] & ~0xfffu) & RAM_MASK;
                for (u32 k = 0; k < 24 && at + k < r.ram_size; ++k) std::fprintf(stderr, " %02x", r.ram[at + k]);
                std::fprintf(stderr, "\n");
            }
    }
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
    // A dump's copy of the streams its vertex fetches read, whole; what the GPU holds newer there put into RAM first. Of one
    // larger than WHOLE_MOST only the pages read, as they are (machine::about_to_read): Just Cause 2's particles read a few
    // texels each of a 1280x720 surface, 5,900 draws in two minutes, and 24.8 GB had gone into RAM for them, the command
    // processor held 0.7 of each second. XBOX360_EXPORT_PAGES=0: whole, as before 2026-12-16.
    constexpr u32 WHOLE_MOST = 64 << 10;
    static const bool pages = !(test_env("XBOX360_EXPORT_PAGES") && test_env("XBOX360_EXPORT_PAGES")[0] == '0');
    bool by_page = false;
    const auto touch_whole = [&](u32 at, u32 bytes) {
        if (!r.touch) return true;
        if (pages && bytes > WHOLE_MOST) return by_page = true;
        return r.touch(r.touch_context, at, bytes, why, why_size);
    };
    if ((g_reads || r.touch) && !r.trial) {
        for (const auto &st : r.vs->steps) {
            if (st.what == UCODE::step::kind::vertex_fetch) {
                const u32 d0 = r.file[0x4800 + 2 * st.vfetch.slot], d1 = r.file[0x4800 + 2 * st.vfetch.slot + 1];
                const u32 at = (d0 & ~3u) & RAM_MASK, bytes = static_cast<u32>(std::min<u64>(4ull * ((d1 >> 2) & 0xffffff), RAM_MASK + 1ull - at));
                if (g_reads) note_read(at, bytes);
                if (!touch_whole(at, bytes)) return false;
            } else if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.query == 0) {
                const u32 *c = r.file + 0x4800 + 6 * st.tfetch.slot;
                if ((c[0] & 3) != 2) continue;
                const u32 format = c[1] & 0x3f, pitch = ((c[0] >> 22) & 0x1ff) * 32, height = ((c[2] >> 13) & 0x1fff) + 1;
                if (!pitch) continue;
                const u32 at = (c[1] & ~0xfffu) & RAM_MASK,
                          bytes = static_cast<u32>(std::min<u64>(surface_bytes(format, pitch, height, c[0] >> 31), RAM_MASK + 1ull - at));
                if (g_reads) note_read(at, bytes);
                if (!touch_whole(at, bytes)) return false;
            }
        }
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
    m.by_page = by_page;
    // XBOX360_EXPORT_SCALAR=1: a vertex at a time; XBOX360_EXPORT_CHECK=1: both, the exports compared (the first 20 that
    // differ told).
    static const bool scalar = test_env("XBOX360_EXPORT_SCALAR") != nullptr, compare = test_env("XBOX360_EXPORT_CHECK") != nullptr;
    if (!r.one_at_a_time && !scalar && !r.probe && !r.probe_interp && indices.size() > 1 && lane_machine::runs_together(*r.vs)) {
        static thread_local std::unique_ptr<lane_machine::storage> kept;
        if (!kept) kept = std::make_unique<lane_machine::storage>();
        lane_machine together{m, *kept};
        for (size_t at = 0; at < indices.size(); at += LANES) {
            const std::span<const u32> some(indices.data() + at, std::min<size_t>(LANES, indices.size() - at));
            if (!together.run(some) || m.refused) return false;
            if (compare)
                for (u32 l = 0; l < some.size(); ++l) {
                    std::vector<machine::made> alone;
                    m.collect = &alone;
                    const bool ran = m.vertex(some[l]);
                    m.collect = nullptr;
                    if (!ran) return false;
                    compare_exports(alone, together.s.made[l], some[l]);
                }
            for (u32 l = 0; l < some.size(); ++l)
                for (const auto &e : together.s.made[l]) {
                    m.ea = e.ea, m.em = e.em, m.em_mask = e.mask, m.ea_written = e.ea_written;
                    if (!m.export_end()) return false;
                }
            vertices += some.size();
        }
        return true;
    }
    for (const u32 i : indices) {
        if (r.probe && vertices >= r.probe_most) break;
        m.position = {};
        if (!m.vertex(i) || m.refused) return false;
        if (r.probe) r.probe->push_back({m.position[0], m.position[1], m.position[2], m.position[3]});
        if (r.probe_interp) r.probe_interp->push_back({m.interp0[0], m.interp0[1], m.interp0[2], m.interp0[3]});
        ++vertices;
    }
    return true;
}

} // namespace XBOX360::XENOS
