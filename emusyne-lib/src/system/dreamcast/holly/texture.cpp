#include "dc_holly.h"
#include "texture_math.h"
#include <algorithm>
#include <cstring>

namespace DREAMCAST::HOLLY {
void decode_texture_to_rgba(const texture_source &source, const TCW &tcw, const TSP_WORD &tsp, u32 *out,
                            u32 mip_level) {
    const u8 *const vram = source.vram;
    const auto read8 = [vram](u32 off) -> u32 { return vram[off & 0x7fffffu]; };
    const auto read16 = [&](u32 off) -> u32 { return read8(off) | (read8(off + 1) << 8); };
    const u32 fmt = tcw.normal.pixel_format;
    const bool vq = tcw.normal.vq_compressed;
    const bool paletted = (fmt == 5 || fmt == 6);
    const bool twiddled = paletted ? true : (tcw.normal.scan_order == 0);
    const bool mip = tcw.normal.mipmapped;
    // Mipmapped textures are square and store a pyramid.
    const u32 w = mip ? ((8u << tsp.tex_u_size) >> mip_level) : (8u << tsp.tex_u_size);
    const u32 h = mip ? w : (8u << tsp.tex_v_size);
    // Stride-select textures store VRAM rows at TEXT_CONTROL.stride*32 texels, not w.
    const u32 row_stride = (!paletted && tcw.normal.stride_select && tcw.normal.scan_order)
                         ? (source.text_control & 0x1F) * 32 : w;
    const u32 cb_base = tcw.normal.tex_addr << 3; // VQ codebook base
    u32 data_base = cb_base;
    u32 vq_idx_base = cb_base + VQ_CODEBOOK_SIZE;
    if (mip) {
        u32 idx = (tsp.tex_u_size + 3) - mip_level;
        u32 bpp = (fmt == 5) ? 4 : (fmt == 6) ? 8 : 16;
        if (vq) vq_idx_base = cb_base + VQMipPoint[idx];
        else data_base = cb_base + OtherMipPoint[idx] * bpp / 8;
    }
    const u32 palette_select = tcw.palette.pal_select;
    auto to_byte = [](f32 value) -> u32 {
        i32 scaled = static_cast<i32>(value * 255.0f + 0.5f);
        return static_cast<u32>(scaled < 0 ? 0 : scaled > 255 ? 255 : scaled);
    };
    auto pack = [&](f32 a, f32 r, f32 g, f32 b) -> u32 { return (to_byte(a) << 24) | (to_byte(b) << 16) | (to_byte(g) << 8) | to_byte(r); };

    for (u32 y = 0; y < h; y++) {
        for (u32 x = 0; x < w; x++) {
            f32 a = 1, r = 0, g = 0, b = 0;
            if (paletted) {
                u32 off = twiddle(x, y, w, h), palette_index;
                if (fmt == 6) palette_index = (((palette_select & 0x30) << 4) | static_cast<u32>(read8(data_base + off))) & 0x3FF;
                else {
                    u32 byte = static_cast<u32>(read8(data_base + (off >> 1)));
                    palette_index = ((palette_select << 4) | ((byte >> ((off & 1) * 4)) & 0xF)) & 0x3FF;
                }
                u32 entry = source.palette[palette_index];
                switch (source.pal_ctrl & 3) {
                    case 0: a = (entry & 0x8000) ? 1.f : 0.f; r = ((entry >> 10) & 0x1F) / 31.f; g = ((entry >> 5) & 0x1F) / 31.f; b = (entry & 0x1F) / 31.f; break;
                    case 1: a = 1.f; r = ((entry >> 11) & 0x1F) / 31.f; g = ((entry >> 5) & 0x3F) / 63.f; b = (entry & 0x1F) / 31.f; break;
                    case 2: a = ((entry >> 12) & 0xF) / 15.f; r = ((entry >> 8) & 0xF) / 15.f; g = ((entry >> 4) & 0xF) / 15.f; b = (entry & 0xF) / 15.f; break;
                    default: a = ((entry >> 24) & 0xFF) / 255.f; r = ((entry >> 16) & 0xFF) / 255.f; g = ((entry >> 8) & 0xFF) / 255.f; b = (entry & 0xFF) / 255.f; break;
                }
            } else if (fmt == 3) { // YUV422: texel pair shares U,V: even=[Y0|U], odd=[Y1|V]. Can be VQ.
                u32 even_texel, odd_texel;
                if (vq) { // VQ-YUV422: even/odd of the pair live in the same 2x2 codebook block, sub 0/2 or 1/3
                    u32 idx = static_cast<u32>(read8(vq_idx_base + twiddle(x >> 1, y >> 1, w >> 1, h >> 1)));
                    u32 sub = (y & 1);
                    even_texel = read16(cb_base + idx * 8 + sub * 2);
                    odd_texel = read16(cb_base + idx * 8 + (sub | 2u) * 2);
                } else {
                    u32 even_x = x & ~1u, odd_x = x | 1u;
                    u32 even_offset = twiddled ? twiddle(even_x, y, w, h) : y * row_stride + even_x;
                    u32 odd_offset = twiddled ? twiddle(odd_x, y, w, h) : y * row_stride + odd_x;
                    even_texel = read16(data_base + even_offset * 2);
                    odd_texel = read16(data_base + odd_offset * 2);
                }
                f32 Y = (x & 1) ? (odd_texel >> 8) : (even_texel >> 8), red, green, blue;
                yuv_to_rgb(Y, even_texel & 0xFF, odd_texel & 0xFF, red, green, blue);
                a = 1.f;
                r = red / 255.f;
                g = green / 255.f;
                b = blue / 255.f;
            } else {
                u32 texel;
                if (vq) {
                    u32 idx = static_cast<u32>(read8(vq_idx_base + twiddle(x >> 1, y >> 1, w >> 1, h >> 1)));
                    u32 sub = (y & 1) | ((x & 1) << 1);
                    texel = read16(cb_base + idx * 8 + sub * 2);
                } else {
                    u32 off = twiddled ? twiddle(x, y, w, h) : y * row_stride + x;
                    texel = read16(data_base + off * 2);
                }
                switch (fmt) {
                    case 0: a = (texel & 0x8000) ? 1.f : 0.f; r = ((texel >> 10) & 0x1F) / 31.f; g = ((texel >> 5) & 0x1F) / 31.f; b = (texel & 0x1F) / 31.f; break;
                    case 1: a = 1.f; r = ((texel >> 11) & 0x1F) / 31.f; g = ((texel >> 5) & 0x3F) / 63.f; b = (texel & 0x1F) / 31.f; break;
                    default: a = ((texel >> 12) & 0xF) / 15.f; r = ((texel >> 8) & 0xF) / 15.f; g = ((texel >> 4) & 0xF) / 15.f; b = (texel & 0xF) / 15.f; break;
                }
            }
            out[y * w + x] = pack(a, r, g, b);
        }
    }
}

void texture_vram_range(u32 text_control, const TCW &tcw, const TSP_WORD &tsp, u32 &base, u32 &size) {
    const u32 fmt = tcw.normal.pixel_format;
    const bool paletted = fmt == 5 || fmt == 6;
    const u32 w = 8u << tsp.tex_u_size;
    const bool mip = tcw.normal.mipmapped;
    const u32 h = mip ? w : (8u << tsp.tex_v_size);
    const u32 bpp = fmt == 5 ? 4 : fmt == 6 ? 8 : 16;
    base = (tcw.normal.tex_addr << 3) & 0x7fffffu;
    if (tcw.normal.vq_compressed) size = (mip ? VQMipPoint[tsp.tex_u_size + 3] : VQ_CODEBOOK_SIZE) + w * h / 4;
    else {
        const u32 stride = !paletted && tcw.normal.stride_select && tcw.normal.scan_order ? (text_control & 31) * 32 : w;
        size = ((h - 1) * stride + w) * bpp / 8;
        if (mip) size += OtherMipPoint[tsp.tex_u_size + 3] * bpp / 8;
    }
}

u64 texture_source::range_version(u32 off, u32 size) const {
    u64 version = 0;
    core::for_vram_pages(off, size, [&](u32 page) {
        const u64 page_version = live_versions ? live_versions[page].load(std::memory_order_acquire) : versions[page];
        if (page_version > version) version = page_version;
    });
    return version;
}

texture_dependency texture_version(const texture_source &source, const TCW &tcw, const TSP_WORD &tsp) {
    u32 base, size;
    texture_vram_range(source.text_control, tcw, tsp, base, size);
    texture_dependency dep{source.range_version(base, size)};
    const u32 fmt = tcw.normal.pixel_format;
    if (fmt == 5 || fmt == 6) {
        const u32 count = fmt == 5 ? 16 : 256;
        const u32 bank = fmt == 5 ? tcw.palette.pal_select << 4 : (tcw.palette.pal_select & 0x30) << 4;
        dep.palette = source.pal_ctrl & 3;
        for (u32 i = 0; i < count; ++i) dep.palette = (dep.palette ^ source.palette[bank + i]) * 1099511628211ull;
    } else if (tcw.normal.stride_select && tcw.normal.scan_order)
        dep.stride = source.text_control & 0x1F;
    return dep;
}

u64 texture_source_hash(const texture_source &source, const TCW &tcw, const TSP_WORD &tsp) {
    u32 base, size;
    texture_vram_range(source.text_control, tcw, tsp, base, size);
    const auto dep = texture_version(source, tcw, tsp);
    u64 hash = 1469598103934665603ull;
    auto fold = [&](u64 value) { hash = (hash ^ value) * 1099511628211ull; };
    fold(dep.palette);
    fold(dep.stride);
    for (u32 done = 0; done < size;) {
        const u32 off = (base + done) & 0x7fffffu;
        const u32 bytes = std::min(size - done, 0x800000u - off);
        u32 i = 0;
        for (; i + 8 <= bytes; i += 8) {
            u64 word;
            memcpy(&word, source.vram + off + i, 8);
            fold(word);
        }
        for (; i < bytes; ++i) fold(source.vram[off + i]);
        done += bytes;
    }
    return hash;
}

void core::decode_texture_to_rgba(const TCW &tcw, const TSP_WORD &tsp, u32 *out, u32 mip_level) {
    HOLLY::decode_texture_to_rgba(live_texture_source(), tcw, tsp, out, mip_level);
}

void core::texture_vram_range(const TCW &tcw, const TSP_WORD &tsp, u32 &base, u32 &size) const {
    HOLLY::texture_vram_range(TEXT_CONTROL.u, tcw, tsp, base, size);
}

core::texture_dependency core::texture_version(const TCW &tcw, const TSP_WORD &tsp) const {
    return HOLLY::texture_version(live_texture_source(), tcw, tsp);
}

u64 core::texture_source_hash(const TCW &tcw, const TSP_WORD &tsp) {
    return HOLLY::texture_source_hash(live_texture_source(), tcw, tsp);
}

void core::capture_registers(render_registers &regs) const {
    memcpy(regs.fog_table, FOG_TABLE, sizeof regs.fog_table);
    regs.fog_col_ram = FOG_COL_RAM;
    regs.fog_col_vert = FOG_COL_VERT.u;
    regs.fog_density = FOG_DENSITY.u;
    regs.pt_alpha_ref = PT_ALPHA_REF;
    regs.shad_scale = FPU_SHAD_SCALE.u;
    regs.cull_val = FPU_CULL_VAL.f;
    memcpy(regs.palette, PALETTE_RAM, sizeof regs.palette);
    regs.pal_ctrl = PAL_RAM_CTRL;
    regs.text_control = TEXT_CONTROL.u;
    regs.fb_kval = FB_W_CTRL.fb_kval;
}

}
