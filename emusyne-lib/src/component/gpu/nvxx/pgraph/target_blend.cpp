#include "target_blend.h"
#include "../render_batch.h"
#include <algorithm>
#include <limits>

namespace NVxx {
namespace {

struct interval {
    f32 lo{}, hi{};
    bool zero() const { return lo == 0.f && hi == 0.f; }
};
interval operator+(interval a, interval b) { return {a.lo + b.lo, a.hi + b.hi}; }

interval operator*(interval a, interval b) {
    if (a.zero() || b.zero()) return {};
    const f32 p[4] = {a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
    return {*std::min_element(p, p + 4), *std::max_element(p, p + 4)};
}

interval hull(interval a, interval b) { return {std::min(a.lo, b.lo), std::max(a.hi, b.hi)}; }
bool within(interval a, f32 lo, f32 hi) { return a.lo >= lo && a.hi <= hi; }

struct form {
    interval k{}, a{}, m{};
    bool bad{};
    bool depends() const { return !a.zero() || !m.zero(); }
    interval range() const {
        return k + interval{std::min(0.f, a.lo), std::max(0.f, a.hi)} + interval{std::min(0.f, m.lo), std::max(0.f, m.hi)};
    }
};
form constant(f32 lo, f32 hi) { return {{lo, hi}}; }
form failed() { return {.bad = true}; }
form operator+(const form &x, const form &y) { return {x.k + y.k, x.a + y.a, x.m + y.m, x.bad || y.bad}; }
form scaled(const form &x, interval s) { return {x.k * s, x.a * s, x.m * s, x.bad}; }

form operator*(const form &x, const form &y) {
    if (x.bad || y.bad || (x.depends() && y.depends())) return failed();
    return x.depends() ? scaled(x, y.k) : scaled(y, x.k);
}

form affine(const form &x, f32 scale, f32 offset) { return scaled(x, {scale, scale}) + constant(offset, offset); }

form clamped(const form &x, f32 lo, f32 hi) {
    if (x.bad) return x;
    if (!x.depends()) return constant(std::clamp(x.k.lo, lo, hi), std::clamp(x.k.hi, lo, hi));
    return within(x.range(), lo, hi) ? x : failed();
}

form either(const form &x, const form &y) { return {hull(x.k, y.k), hull(x.a, y.a), hull(x.m, y.m), x.bad || y.bad}; }

constexpr f32 infinity = std::numeric_limits<f32>::infinity();

struct value {
    form rgb, alpha;
};
value operator+(const value &x, const value &y) { return {x.rgb + y.rgb, x.alpha + y.alpha}; }
value operator*(const value &x, const value &y) { return {x.rgb * y.rgb, x.alpha * y.alpha}; }
value clamped(const value &x, f32 lo, f32 hi) { return {clamped(x.rgb, lo, hi), clamped(x.alpha, lo, hi)}; }
value affine(const value &x, f32 scale, f32 offset) { return {affine(x.rgb, scale, offset), affine(x.alpha, scale, offset)}; }
value either(const value &x, const value &y) { return {either(x.rgb, y.rgb), either(x.alpha, y.alpha)}; }
value both(f32 lo, f32 hi) { return {constant(lo, hi), constant(lo, hi)}; }
form alpha_as_colour(const form &alpha) { return alpha; }
form blue_as_alpha(const form &rgb) { return rgb.m.zero() ? form{rgb.k, rgb.a, {}, rgb.bad} : failed(); }

// A combiner constant (A8R8G8B8).
value argb(u32 c) {
    const f32 r = static_cast<f32>((c >> 16) & 255) / 255.f, g = static_cast<f32>((c >> 8) & 255) / 255.f, b = static_cast<f32>(c & 255) / 255.f;
    const f32 a = static_cast<f32>(c >> 24) / 255.f;
    return {constant(std::min({r, g, b}), std::max({r, g, b})), constant(a, a)};
}

struct combiners {
    static constexpr f32 half = 128.f / 255.f; // a console's half in the bias mappings
    const graphics::draw_capture_t &draw;
    value regs[16]{};
    value c0, c1;

    value &reg(u32 i) { return regs[i & 15]; }
    // An input: the register's alpha in every channel (code bit 4), else its blue in alpha's
    // portion, then the mapping in bits 7:5.
    value input(u32 code, bool alpha_portion) {
        value x;
        const u32 r = code & 15;
        const value &source = r == 1 ? c0 : r == 2 ? c1 : regs[r];
        if (code & 0x10) x = {alpha_as_colour(source.alpha), source.alpha};
        else if (alpha_portion) {
            const form blue = blue_as_alpha(source.rgb);
            x = {blue, blue};
        } else x = source;
        switch (code & 0xe0) {
            case 0x00: return clamped(x, 0.f, infinity);
            case 0x20: return affine(clamped(x, 0.f, 1.f), -1.f, 1.f);
            case 0x40: return affine(clamped(x, 0.f, infinity), 2.f, -1.f);
            case 0x60: return affine(clamped(x, 0.f, infinity), -2.f, 1.f);
            case 0x80: return affine(clamped(x, 0.f, infinity), 1.f, -half);
            case 0xa0: return affine(clamped(x, 0.f, infinity), -1.f, half);
            case 0xe0: return affine(x, -1.f, 0.f);
            default: return x;
        }
    }

    static value mapped(const value &x, u32 m) {
        switch (m) {
            case 0x08: return affine(x, 1.f, -half);
            case 0x10: return affine(x, 2.f, 0.f);
            case 0x18: return affine(x, 2.f, -2.f * half);
            case 0x20: return affine(x, 4.f, 0.f);
            case 0x30: return affine(x, .5f, 0.f);
            default: return x;
        }
    }

    static value dotted(const value &x, const value &y) {
        if (x.rgb.depends() || y.rgb.depends() || x.rgb.bad || y.rgb.bad) return {failed(), failed()};
        const interval p = x.rgb.k * y.rgb.k, sum = p + p + p;
        return {form{sum}, form{sum}};
    }

    void write_rgb(u32 d, const form &f) {
        if (d == 4 || d == 5 || (d >= 8 && d <= 13)) regs[d].rgb = f;
    }

    void write_alpha(u32 d, const form &f) {
        if (d == 4 || d == 5 || (d >= 8 && d <= 13)) regs[d].alpha = f;
    }

    value spare_sum(bool invert_v1, bool invert_r0, bool clamp) {
        const value v1 = invert_v1 ? affine(regs[5], -1.f, 1.f) : regs[5];
        const value r0 = invert_r0 ? affine(regs[12], -1.f, 1.f) : regs[12];
        return clamp ? clamped(v1 + r0, 0.f, 1.f) : v1 + r0;
    }

    void stage(u32 n) {
        const u32 flags = draw.combiner_control >> 8, ci = draw.color_icw[n], co = draw.color_ocw[n];
        const u32 ai = draw.alpha_icw[n], ao = draw.alpha_ocw[n];
        regs[14] = spare_sum(flags & 0x40, flags & 0x20, flags & 0x80);
        c0 = argb(draw.factor0[(flags & 0x10) ? n : 0]);
        c1 = argb(draw.factor1[(flags & 0x100) ? n : 0]);
        regs[15] = both(0.f, 0.f);
        const value ca = input(ci >> 24, false), cb = input(ci >> 16, false), cc = input(ci >> 8, false), cd = input(ci, false);
        const value aa = input(ai >> 24, true), ab = input(ai >> 16, true), ac = input(ai >> 8, true), ad = input(ai, true);
        const u32 cof = co >> 12, aof = ao >> 12;
        const value abraw = (cof & 2) ? dotted(ca, cb) : ca * cb, cdraw = (cof & 1) ? dotted(cc, cd) : cc * cd;
        // A mux chooses by r0's alpha.
        const bool chooser_free = !regs[12].alpha.depends() && !regs[12].alpha.bad;
        const value cmux = (cof & 4) ? (chooser_free ? either(abraw, cdraw) : value{failed(), failed()}) : abraw + cdraw;
        const value amux_raw = (aof & 4) ? (chooser_free ? either(aa * ab, ac * ad) : value{failed(), failed()})
                                         : aa * ab + ac * ad;
        const value abo = clamped(mapped(abraw, cof & 0x38), -1.f, 1.f), cdo = clamped(mapped(cdraw, cof & 0x38), -1.f, 1.f);
        const value muxo = clamped(mapped(cmux, cof & 0x38), -1.f, 1.f);
        const value aab = clamped(mapped(aa * ab, aof & 0x38), -1.f, 1.f), aad = clamped(mapped(ac * ad, aof & 0x38), -1.f, 1.f);
        const value amux = clamped(mapped(amux_raw, aof & 0x38), -1.f, 1.f);
        const u32 dab = (co >> 4) & 15, dcd = co & 15;
        write_rgb(dab, abo.rgb);
        if (cof & 0x80) write_alpha(dab, blue_as_alpha(abo.rgb));
        write_rgb(dcd, cdo.rgb);
        if (cof & 0x40) write_alpha(dcd, blue_as_alpha(cdo.rgb));
        write_rgb((co >> 8) & 15, muxo.rgb);
        write_alpha((ao >> 4) & 15, aab.alpha);
        write_alpha(ao & 15, aad.alpha);
        write_alpha((ao >> 8) & 15, amux.alpha);
    }
};

} // namespace

// A8R8G8B8 read from an A8R8G8B8 target, every channel unsigned, by a PROJECT2D stage.
bool reads_target_pixel(const graphics::draw_capture_t &draw, u32 stage) {
    if (stage > 3) return false;
    const graphics::tex_stage_t &read = draw.stages[stage];
    const u32 color = (read.format >> 8) & 0xff;
    return (color == 0x06 || color == 0x12) && (draw.surface_state.format & 0xf) == 8 && !(read.filter >> 28) &&
           ((draw.stage_program >> (stage * 5)) & 31) == 1;
}

target_blend target_blend_of(const graphics::draw_capture_t &draw, u32 stage) {
    if (draw.rs.blend_enable || !reads_target_pixel(draw, stage)) return target_blend::none;
    // A colour key or alpha kill, which test the pixel.
    if (draw.stages[stage].control0 & 7) return target_blend::none;
    const u32 program = draw.stage_program;
    // Takes its input stage's texel: the modes from BUMPENVMAP on.
    for (u32 later = stage + 1; later < 4; ++later)
        if (((program >> (later * 5)) & 31) >= 6) return target_blend::none;

    combiners combiner{draw};
    combiner.regs[3] = both(0.f, 1.f); // fog
    combiner.regs[4] = combiner.regs[5] = both(0.f, 1.f); // the vertex colours
    for (u32 st = 0; st < 4; ++st) {
        const u32 mode = (program >> (st * 5)) & 31;
        const bool signed_channels = (draw.stages[st].filter >> 28) != 0;
        if (st == stage) combiner.regs[8 + st] = {form{{}, {}, {1.f, 1.f}}, form{{}, {1.f, 1.f}, {}}};
        else if (!mode) combiner.regs[8 + st] = {constant(0.f, 0.f), constant(1.f, 1.f)};
        else combiner.regs[8 + st] = signed_channels ? both(-1.f, 1.f) : both(0.f, 1.f);
    }
    combiner.regs[12] = {constant(0.f, 0.f), (program & 31) ? combiner.regs[8].alpha : constant(1.f, 1.f)};
    combiner.regs[13] = both(0.f, 0.f);
    const u32 stages = std::min<u32>(draw.combiner_control & 0xff, 8);
    for (u32 n = 0; n < stages; ++n) combiner.stage(n);
    // Both final words 0 make every input register 0: a console draws 0, alpha 0 too.
    value out = both(0.f, 0.f);
    if (draw.final0 || draw.final1) {
        const u32 f0 = draw.final0, f1 = draw.final1;
        combiner.regs[14] = combiner.spare_sum(f1 & 0x40, f1 & 0x20, f1 & 0x80);
        combiner.c0 = argb(draw.final_factor0);
        combiner.c1 = argb(draw.final_factor1);
        combiner.regs[15] = both(0.f, 0.f);
        combiner.regs[15] = combiner.input(f1 >> 24, false) * combiner.input(f1 >> 16, false);
        const value a = combiner.input(f0 >> 24, false), b = combiner.input(f0 >> 16, false);
        const value cv = combiner.input(f0 >> 8, false), d = combiner.input(f0, false);
        out.rgb = (d.rgb + cv.rgb * affine(a.rgb, -1.f, 1.f)) + b.rgb * a.rgb;
        out.alpha = combiner.input(f1 >> 8, true).alpha;
    }
    const form &rgb = out.rgb, &alpha = out.alpha;
    if (rgb.bad || alpha.bad || !alpha.m.zero()) return target_blend::none;
    if (!rgb.depends() && !alpha.depends()) return target_blend::one;
    // The alpha test compares the shader's alpha.
    if (draw.rs.alpha_test_enable && alpha.depends()) return target_blend::none;
    // The blender clamps its sources into [0, 1] before it multiplies them.
    if (!within(alpha.k, 0.f, 1.f) || !within(alpha.a, 0.f, 1.f) || !within(rgb.m, 0.f, 1.f)) return target_blend::none;
    if (rgb.k.zero() && within(rgb.a, 0.f, 1.f)) return target_blend::dst_alpha;
    if (rgb.a.zero() && within(rgb.k, 0.f, 1.f)) return target_blend::one;
    return target_blend::none;
}

} // namespace NVxx
