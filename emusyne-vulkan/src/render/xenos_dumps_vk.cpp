// XBOX360_RESOLVE_DUMP and XBOX360_TARGET_DUMP: a resolve's picture and a draw's targets written out.
#include "render/xenos_renderer_vk.h"

#ifdef JSM_VULKAN
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "helpers/test_env.h"
#include "render/xenos_shader_interp.h"
#include "vma/vk_mem_alloc.h"
#include "render/xenos_renderer_internal.h"

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"

// XBOX360_RESOLVE_DUMP=folder: a traced resolve's rectangle as a PPM there, in resolve order: an
// 8:8:8:8 target's red, green and blue (its alpha beside it, a PGM); a 32-bit float target's value
// as grey (0 to 1).
void xenos_renderer::dump_resolve(const readback &c, const u32 *pixels) {
    static const char *folder = test_env("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    const bool is_float = c.is_float;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u%s.ppm", folder, dumped_resolves++, c.address,
                  c.rect_w, c.rect_h, c.rect_x, c.rect_y, is_float ? "_f32" : "");
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> row(size_t{c.rect_w} * 3);
    for (u32 y = 0; y < c.rect_h; ++y) {
        for (u32 x = 0; x < c.rect_w; ++x) {
            const u32 v = pixels[y * c.rect_w + x];
            if (is_float) {
                const u8 g = static_cast<u8>(std::clamp(std::bit_cast<float>(v), 0.0f, 1.0f) * 255.0f + 0.5f);
                row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = g;
            } else {
                row[3 * x] = v & 0xff;
                row[3 * x + 1] = (v >> 8) & 0xff;
                row[3 * x + 2] = (v >> 16) & 0xff;
            }
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    if (is_float) return;
    // An 8:8:8:8 target's alpha beside it, as grey.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) alpha[i] = static_cast<u8>(pixels[i] >> 24);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}

// XBOX360_RESOLVE_DUMP: a 64-bit target's traced resolve as a PPM of its red, green and blue (each
// half times the resolve's 2^bias, 0 to 1), its alpha beside it as a PGM.
void xenos_renderer::dump_wide_resolve(const readback &c, const u16 *halves, float scale) {
    static const char *folder = test_env("XBOX360_RESOLVE_DUMP");
    if (!folder) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_f16.ppm", folder, dumped_resolves++, c.address, c.rect_w, c.rect_h,
                  c.rect_x, c.rect_y);
    FILE *f = std::fopen(path, "wb");
    if (!f) return;
    const auto unit = [&](u16 h) {
        const float v = half_to_float(h) * scale;
        return static_cast<u8>(std::clamp(std::isnan(v) ? 0.0f : v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    std::fprintf(f, "P6\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::vector<u8> rgb(size_t{c.rect_w} * c.rect_h * 3), alpha(size_t{c.rect_w} * c.rect_h);
    for (size_t i = 0; i < alpha.size(); ++i) {
        for (int k = 0; k < 3; ++k) rgb[3 * i + k] = unit(halves[4 * i + k]);
        alpha[i] = unit(halves[4 * i + 3]);
    }
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
    // The halves themselves (four a pixel, the host's order), for a look at NaNs and infinities.
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u.f16", folder, dumped_resolves - 1, c.address, c.rect_w, c.rect_h, c.rect_x,
                  c.rect_y);
    if ((f = std::fopen(path, "wb"))) {
        std::fwrite(halves, 2, alpha.size() * 4, f);
        std::fclose(f);
    }
    std::snprintf(path, sizeof path, "%s/r%05u_%08x_%ux%u_at%u_%u_f16_alpha.pgm", folder, dumped_resolves - 1, c.address, c.rect_w,
                  c.rect_h, c.rect_x, c.rect_y);
    if (!(f = std::fopen(path, "wb"))) return;
    std::fprintf(f, "P5\n%u %u\n255\n", c.rect_w, c.rect_h);
    std::fwrite(alpha.data(), 1, alpha.size(), f);
    std::fclose(f);
}

// The dumps' files: d<draw>_depth.pgm (the depth from its least to its greatest value present, the
// range printed; d<draw>_depth.f32 its values), d<draw>_stencil.pgm (as stored), d<draw>_colour.ppm.
// XBOX360_TARGET_DUMP_RECT=x0,y0,x1,y1: every file cropped to that rectangle (to dump each of many draws).
void xenos_renderer::write_dumps(in_flight &slot) {
    const char *e = test_env("XBOX360_TARGET_DUMP");
    const std::string folder = e ? std::string(e, std::strcspn(e, ",")) : std::string(".");
    static const std::array<u32, 4> rect = [] {
        std::array<u32, 4> r{0, 0, ~0u, ~0u};
        if (const char *c = test_env("XBOX360_TARGET_DUMP_RECT"))
            for (u32 i = 0; i < 4 && *c; ++i) {
                char *end{};
                r[i] = static_cast<u32>(std::strtoul(c, &end, 10));
                c = *end == ',' ? end + 1 : end;
            }
        return r;
    }();
    // Rows [y0, y1) and columns [x0, x1) of a w x h image of `bpp` bytes a pixel; its size in cw, ch.
    const auto crop = [&](const u8 *px, u32 w, u32 h, size_t bpp, u32 &cw, u32 &ch) {
        const u32 x0 = std::min(rect[0], w), y0 = std::min(rect[1], h), x1 = std::clamp(rect[2], x0, w), y1 = std::clamp(rect[3], y0, h);
        cw = x1 - x0, ch = y1 - y0;
        std::vector<u8> out(size_t{cw} * ch * bpp);
        for (u32 y = 0; y < ch; ++y) std::memcpy(out.data() + size_t{y} * cw * bpp, px + (size_t{y0 + y} * w + x0) * bpp, size_t{cw} * bpp);
        return out;
    };
    const auto write_raw = [&](const std::string &name, const void *px, u32 w, u32 h, size_t bpp) {
        u32 cw, ch;
        const std::vector<u8> out = crop(static_cast<const u8 *>(px), w, h, bpp, cw, ch);
        if (FILE *f = std::fopen((folder + "/" + name).c_str(), "wb")) {
            std::fwrite(out.data(), 1, out.size(), f);
            std::fclose(f);
        }
    };
    for (auto &d : slot.dumps) {
        const auto write = [&](const std::string &name, const char *magic, u32 w, u32 h, const std::vector<u8> &px) {
            u32 cw, ch;
            const std::vector<u8> out = crop(px.data(), w, h, px.size() / (size_t{w} * h), cw, ch);
            if (FILE *f = std::fopen((folder + "/" + name).c_str(), "wb")) {
                std::fprintf(f, "%s\n%u %u\n255\n", magic, cw, ch);
                std::fwrite(out.data(), 1, out.size(), f);
                std::fclose(f);
            }
        };
        if (d.depth.handle) {
            vmaInvalidateAllocation(vk->allocator, d.depth.allocation, 0, VK_WHOLE_SIZE);
            vmaInvalidateAllocation(vk->allocator, d.stencil.allocation, 0, VK_WHOLE_SIZE);
            const size_t n = size_t{d.width} * d.height;
            const float *z = static_cast<const float *>(d.depth.mapped);
            const u8 *s = static_cast<const u8 *>(d.stencil.mapped);
            float lo = 1e30f, hi = -1e30f;
            u32 counts[256]{};
            for (size_t i = 0; i < n; ++i) lo = std::min(lo, z[i]), hi = std::max(hi, z[i]), ++counts[s[i]];
            std::vector<u8> zp(n), sp(s, s + n);
            for (size_t i = 0; i < n; ++i) zp[i] = hi > lo ? static_cast<u8>((z[i] - lo) / (hi - lo) * 255.0f + 0.5f) : 0;
            write("d" + std::to_string(d.draw) + "_depth.pgm", "P5", d.width, d.height, zp);
            write("d" + std::to_string(d.draw) + "_stencil.pgm", "P5", d.width, d.height, sp);
            // The depth's values themselves: d<draw>_depth.f32, 32-bit floats row by row (host order).
            write_raw("d" + std::to_string(d.draw) + "_depth.f32", z, d.width, d.height, sizeof(float));
            std::fprintf(stderr, "[xenos dump] draw %u depth %ux%u from %g to %g; stencil", d.draw, d.width, d.height, lo, hi);
            for (u32 v = 0, shown = 0; v < 256 && shown < 6; ++v)
                if (counts[v]) std::fprintf(stderr, " %u:%u", v, counts[v]), ++shown;
            std::fprintf(stderr, "\n");
            free_buffer(d.depth);
            free_buffer(d.stencil);
        }
        if (d.colour.handle) {
            vmaInvalidateAllocation(vk->allocator, d.colour.allocation, 0, VK_WHOLE_SIZE);
            const size_t n = size_t{d.colour_width} * d.colour_height;
            const u8 *p = static_cast<const u8 *>(d.colour.mapped);
            std::vector<u8> rgb(3 * n);
            if (d.colour_f32) {
                // Floats as 0-1 to 0-255 (clamped), and the values themselves: d<draw>_colour.f32, four
                // floats a pixel row by row.
                const float *v = static_cast<const float *>(d.colour.mapped);
                for (size_t i = 0; i < 3 * n; ++i) rgb[i] = static_cast<u8>(std::clamp(v[4 * (i / 3) + i % 3], 0.0f, 1.0f) * 255.0f + 0.5f);
                write_raw("d" + std::to_string(d.draw) + "_colour.f32", v, d.colour_width, d.colour_height, 16);
            } else if (d.colour_half) {
                // Halves as 0-1 to 0-255 (clamped; the HDR's brighter values white).
                const u16 *h = static_cast<const u16 *>(d.colour.mapped);
                const auto to_float = [](u16 v) {
                    const u32 sign = (v >> 15) & 1, e = (v >> 10) & 0x1f, m = v & 0x3ff;
                    const float f = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? 65504.0f : std::ldexp(static_cast<float>(m | 0x400), static_cast<int>(e) - 25);
                    return sign ? -f : f;
                };
                for (size_t i = 0; i < 3 * n; ++i) rgb[i] = static_cast<u8>(std::clamp(to_float(h[4 * (i / 3) + i % 3]), 0.0f, 1.0f) * 255.0f + 0.5f);
                // The values themselves, the brighter ones too: d<draw>_colour.f16, four halves a pixel row by
                // row (host order; 7e3 and 16:16(:16:16) float targets are held so).
                write_raw("d" + std::to_string(d.draw) + "_colour.f16", h, d.colour_width, d.colour_height, 8);
            } else if (d.colour_gamma16) {
                // An 8:8:8:8 gamma target held linear (gamma_as_linear): its values as EDRAM's bytes would hold
                // them, the piecewise-linear encoding (xenos_pixel_head.glsl xenos_linear_to_gamma).
                const u16 *h = static_cast<const u16 *>(d.colour.mapped);
                const auto encode = [](u16 v) {
                    const float x = v / 65535.0f;
                    const float g = x < 0.0625f ? x * 1024.0f : x < 0.125f ? x * 512.0f + 32.0f : x < 0.5f ? x * 256.0f + 64.0f : x * 128.0f + 128.0f;
                    return static_cast<u8>(std::min(g, 255.0f) + 0.5f);
                };
                for (size_t i = 0; i < 3 * n; ++i) rgb[i] = encode(h[4 * (i / 3) + i % 3]);
            } else if (d.colour_packed10) {
                // 10:10:10:2 words: each 10-bit value's top 8 bits.
                const u32 *w = static_cast<const u32 *>(d.colour.mapped);
                for (size_t i = 0; i < n; ++i)
                    for (u32 k = 0; k < 3; ++k) rgb[3 * i + k] = static_cast<u8>((w[i] >> (10 * k + 2)) & 0xff);
            } else {
                for (size_t i = 0; i < n; ++i) rgb[3 * i] = p[4 * i], rgb[3 * i + 1] = p[4 * i + 1], rgb[3 * i + 2] = p[4 * i + 2];
                // Its fourth byte too (d<draw>_colour_4th.pgm).
                std::vector<u8> fourth(n);
                for (size_t i = 0; i < n; ++i) fourth[i] = p[4 * i + 3];
                write("d" + std::to_string(d.draw) + "_colour_4th.pgm", "P5", d.colour_width, d.colour_height, fourth);
            }
            write("d" + std::to_string(d.draw) + "_colour.ppm", "P6", d.colour_width, d.colour_height, rgb);
            free_buffer(d.colour);
        }
    }
    slot.dumps.clear();
}
#endif
