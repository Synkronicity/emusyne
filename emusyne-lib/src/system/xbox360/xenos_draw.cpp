#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "helpers/report_unmodelled.h"
#include "xenos_draw.h"
#include "xenos_tiling.h"

namespace XBOX360::XENOS {

namespace {

// RB_MODECONTROL's EDRAM modes (Xenia's ModeControl).
constexpr u32 MODE_COLOR_DEPTH = 4, MODE_COPY = 6;
// VGT_DRAW_INITIATOR: the primitive (bits 0-5), where indices come from (6-7: 2 generated).
constexpr u32 SOURCE_AUTO_INDEX = 2;
// Vertex formats (Xenia's VertexFormat) the renderer fetches.
constexpr u32 VF_8_8_8_8 = 6, VF_32_FLOAT = 36, VF_32_32_FLOAT = 37, VF_32_32_32_32_FLOAT = 38, VF_32_32_32_FLOAT = 57;
// Texture formats (Xenia's TextureFormat).
constexpr u32 TF_8_8_8_8 = 6;

bool fail(char *why, size_t why_size, const char *what, u32 value) {
    std::snprintf(why, why_size, "Xenos draw: %s (%08x): not modelled yet", what, value);
    return false;
}

u32 swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

bool copy_memory(const u8 *ram, u64 ram_size, u32 address, u32 bytes, render_command &out, i32 &index, const char *what,
                 char *why, size_t why_size) {
    if (u64{address} + bytes > ram_size) {
        std::snprintf(why, why_size, "Xenos draw: %s at %08x (%u bytes) is outside RAM", what, address, bytes);
        return false;
    }
    for (size_t i = 0; i < out.memory.size(); ++i)
        if (out.memory[i].address == address && out.memory[i].bytes.size() == bytes) {
            index = static_cast<i32>(i);
            return true;
        }
    index = static_cast<i32>(out.memory.size());
    out.memory.push_back({address, std::vector<u8>(ram + address, ram + address + bytes)});
    return true;
}

bool vertex_format_known(u32 f) {
    return f == VF_8_8_8_8 || f == VF_32_FLOAT || f == VF_32_32_FLOAT || f == VF_32_32_32_32_FLOAT || f == VF_32_32_32_FLOAT;
}

// The vertex buffers a shader's fetches read.
bool copy_vertices(const shader &s, const u8 *ram, u64 ram_size, render_command &out, char *why, size_t why_size) {
    for (const auto &st : s.program.steps) {
        if (st.what != UCODE::step::kind::vertex_fetch) continue;
        const auto &f = st.vfetch;
        if (!vertex_format_known(f.format)) return fail(why, why_size, "a vertex fetch's format", f.format);
        if (f.exp_adjust) return fail(why, why_size, "a vertex fetch's exponent adjust", static_cast<u32>(f.exp_adjust));
        if (out.vertices[f.slot] >= 0) continue;
        const u32 d0 = out.fetch[2 * f.slot], d1 = out.fetch[2 * f.slot + 1];
        if ((d0 & 3) != 3) return fail(why, why_size, "a vertex fetch constant not of the vertex type", d0);
        const u32 address = d0 & ~3u, bytes = ((d1 >> 2) & 0xffffff) * 4;
        if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[f.slot], "a vertex buffer", why, why_size))
            return false;
    }
    return true;
}

// The textures a shader's fetches read: 2D, 8:8:8:8, unsigned and normalised so far.
bool copy_textures(const shader &s, const u8 *ram, u64 ram_size, render_command &out, char *why, size_t why_size) {
    for (const auto &st : s.program.steps) {
        if (st.what != UCODE::step::kind::texture_fetch) continue;
        const u32 slot = st.tfetch.slot;
        if (out.textures[slot] >= 0) continue;
        const u32 *c = &out.fetch[6 * slot];
        if ((c[0] & 3) != 2) return fail(why, why_size, "a texture fetch constant not of the texture type", c[0]);
        if ((c[0] >> 2) & 0xff) return fail(why, why_size, "a texture's signed components", c[0]);
        if ((c[1] & 0x3f) != TF_8_8_8_8) return fail(why, why_size, "a texture's format", c[1] & 0x3f);
        if (c[3] & 1) return fail(why, why_size, "a texture's integer number format", c[3]);
        if ((c[3] >> 13) & 0x3f) return fail(why, why_size, "a texture's exponent adjust", c[3]);
        if (((c[5] >> 9) & 3) != 1) return fail(why, why_size, "a texture of a dimension other than 2D", c[5]);
        if ((c[1] >> 10) & 1) return fail(why, why_size, "a stacked texture", c[1]);
        if (((c[0] >> 10) & 7) > 2 || ((c[0] >> 13) & 7) > 2)
            return fail(why, why_size, "a texture's clamp modes other than repeat, mirrored repeat and clamp to edge", c[0]);
        if (((c[3] >> 19) & 3) > 1 || ((c[3] >> 21) & 3) > 1) return fail(why, why_size, "a texture's filters other than point and linear", c[3]);
        const u32 address = c[1] & ~0xfffu, pitch = ((c[0] >> 22) & 0x1ff) * 32;
        const u32 width = (c[2] & 0x1fff) + 1, height = ((c[2] >> 13) & 0x1fff) + 1;
        if (!pitch || width > pitch) return fail(why, why_size, "a texture wider than its pitch", c[0]);
        const bool tiled = c[0] >> 31;
        const u32 bytes = tiled ? tiled_bytes_2d(pitch, height, 2) : pitch * height * 4;
        if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "a texture", why, why_size)) return false;
    }
    return true;
}

bool shader_usable(const std::shared_ptr<const shader> &s, const char *which, char *why, size_t why_size) {
    if (!s) {
        std::snprintf(why, why_size, "Xenos draw: no %s shader loaded", which);
        return false;
    }
    if (!s->parsed) {
        std::snprintf(why, why_size, "%s", s->refused);
        return false;
    }
    return true;
}

// The render target's own state both draws and resolves need modelled.
bool target_known(const render_command &c, char *why, size_t why_size) {
    if (((c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3) == 3) return fail(why, why_size, "an MSAA mode of 3", c.reg(CTX::RB_SURFACE_INFO));
    if ((c.reg(CTX::RB_COLOR_INFO) >> 16) & 0xf) return fail(why, why_size, "a render target format other than 8:8:8:8", c.reg(CTX::RB_COLOR_INFO));
    if ((c.reg(CTX::RB_COLOR_INFO) >> 20) & 0x3f) return fail(why, why_size, "a render target's exponent bias", c.reg(CTX::RB_COLOR_INFO));
    if (!(c.reg(CTX::RB_SURFACE_INFO) & 0x3fff)) return fail(why, why_size, "a render target of no pitch", c.reg(CTX::RB_SURFACE_INFO));
    return true;
}

bool capture_draw(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 color_mask = out.reg(CTX::RB_COLOR_MASK), depth = out.reg(CTX::RB_DEPTHCONTROL);
    // Nothing written: no colour, no depth or stencil. Memory export, which would write, is refused
    // where a shader uses it.
    if (!(color_mask & 0xffff) && !(depth & 3)) {
        recorded = false;
        return true;
    }
    if (color_mask & 0xfff0) return fail(why, why_size, "drawing to render targets 1-3", color_mask);
    // Depth and stencil (RB_DEPTHCONTROL): the back faces' own stencil is not modelled yet.
    if ((depth & 1) && (depth & 0x80)) return fail(why, why_size, "the back faces' own stencil", depth);
    if (out.reg(CTX::RB_COLORCONTROL) & 0x18) return fail(why, why_size, "the alpha test or alpha to mask", out.reg(CTX::RB_COLORCONTROL));
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 3) & 3) return fail(why, why_size, "polygon modes", out.reg(CTX::PA_SU_SC_MODE_CNTL));
    if (out.reg(CTX::SQ_PROGRAM_CNTL) & (3u << 18)) return fail(why, why_size, "the pixel shader's generated parameters", out.reg(CTX::SQ_PROGRAM_CNTL));
    const u32 blend = out.reg(CTX::RB_BLENDCONTROL0);
    for (u32 factor : {blend & 0x1f, (blend >> 8) & 0x1f, (blend >> 16) & 0x1f, (blend >> 24) & 0x1f})
        if ((factor >= 12 && factor <= 15) || factor == 2 || factor == 3 || factor > 16)
            return fail(why, why_size, "a blend factor (constant colours or unknown)", blend);
    if (((blend >> 5) & 7) > 4 || ((blend >> 21) & 7) > 4) return fail(why, why_size, "a blend function", blend);
    const u32 prim = out.initiator & 0x3f;
    if ((prim < 1 || prim > 6) && prim != 8) return fail(why, why_size, "a primitive type other than lists, strips, fans and rectangles", out.initiator);
    if (prim == 8 && (out.initiator >> 16) % 3) return fail(why, why_size, "a rectangle list of a partial rectangle", out.initiator);
    if (!target_known(out, why, why_size)) return false;
    if (!copy_vertices(*out.vs, ram, ram_size, out, why, why_size)) return false;
    if (!copy_textures(*out.ps, ram, ram_size, out, why, why_size)) return false;
    if (!copy_textures(*out.vs, ram, ram_size, out, why, why_size)) return false;
    out.what = render_command::kind::draw;
    recorded = true;
    return true;
}

// A resolve: the rectangle is the corners its draw gives (a rectangle list of three vertices),
// read from its vertex buffer as Xenia reads them: the first fetch's two floats.
bool capture_resolve(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 control = out.reg(CTX::RB_COPY_CONTROL), info = out.reg(CTX::RB_COPY_DEST_INFO);
    recorded = false;
    if (control & 0x300) return fail(why, why_size, "a resolve's clears", control);
    // Copy command 3 (Xenia's kNull, which it does not define): no copy. The 1888 kernel's EDRAM
    // training issues one after filling 1600x1632 pixels, with its destination at physical 0, the
    // hypervisor's own memory, which a copy would overwrite (inferred).
    if (((control >> 20) & 3) == 3) {
        report_unmodelled("xenos draw", "a resolve's copy command 3 (null): no copy (inferred: its destination was RAM's start)");
        return true;
    }
    if (control & 7) return fail(why, why_size, "resolving a source other than render target 0", control);
    // A multisampled target resolves its samples averaged (copy_sample_select 6, Xenia's k0123);
    // one sample or a pair is not modelled yet.
    if (((out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3) && ((control >> 4) & 7) != 6)
        return fail(why, why_size, "resolving one or two samples of a multisampled target", control);
    if (((control >> 20) & 3) != 1) return fail(why, why_size, "a resolve's copy command other than convert", control);
    if (info & 0x78) return fail(why, why_size, "a resolve into an array or slice", info);
    if (((info >> 7) & 0x3f) != 6) return fail(why, why_size, "a resolve's format other than 8:8:8:8", info);
    if ((info >> 13) & 0x1ff) return fail(why, why_size, "a resolve's number type or exponent bias", info);
    if (((info >> 24) & 3) > 1) return fail(why, why_size, "a resolve's swap", info);
    if ((info & 7) > 3) return fail(why, why_size, "a resolve's 64- or 128-bit endian swap", info);
    if ((out.initiator & 0x3f) != 8 || (out.initiator >> 16) != 3)
        return fail(why, why_size, "a resolve drawn other than as one rectangle", out.initiator);
    if (out.reg(CTX::PA_SC_WINDOW_OFFSET)) return fail(why, why_size, "a resolve with a window offset", out.reg(CTX::PA_SC_WINDOW_OFFSET));
    if (!target_known(out, why, why_size)) return false;
    const auto &steps = out.vs->program.steps;
    if (steps.empty() || steps[0].what != UCODE::step::kind::vertex_fetch || steps[0].vfetch.format != VF_32_32_FLOAT)
        return fail(why, why_size, "a resolve whose vertex shader does not fetch two floats first", out.vs->words.empty() ? 0 : out.vs->words[0]);
    const auto &f = steps[0].vfetch;
    const u32 d0 = out.fetch[2 * f.slot], d1 = out.fetch[2 * f.slot + 1];
    float lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY};
    for (u32 v = 0; v < 3; ++v) {
        const u32 at = (d0 & ~3u) + 4 * ((v + out.reg(CTX::VGT_INDX_OFFSET)) * f.stride + f.offset);
        if (u64{at} + 8 > ram_size) return fail(why, why_size, "a resolve's vertices outside RAM", at);
        for (u32 i = 0; i < 2; ++i) {
            u32 le = 0;
            std::memcpy(&le, ram + at + 4 * i, 4);
            const float p = std::bit_cast<float>(swap(le, d1 & 3));
            lo[i] = std::min(lo[i], p);
            hi[i] = std::max(hi[i], p);
        }
    }
    // Pixel centres at whole coordinates (PA_SU_VTX_CNTL.pix_center 0, Direct3D's): the corners sit
    // half a pixel out.
    const float centre = (out.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0.0f : 0.5f;
    const float x0 = lo[0] + centre, y0 = lo[1] + centre, x1 = hi[0] + centre, y1 = hi[1] + centre;
    if (x0 < 0 || y0 < 0 || x0 != std::floor(x0) || y0 != std::floor(y0) || x1 != std::floor(x1) || y1 != std::floor(y1) || x1 <= x0 ||
        y1 <= y0)
        return fail(why, why_size, "a resolve rectangle not on whole pixels", std::bit_cast<u32>(lo[0]));
    out.rect_x = static_cast<u32>(x0);
    out.rect_y = static_cast<u32>(y0);
    out.rect_w = static_cast<u32>(x1 - x0);
    out.rect_h = static_cast<u32>(y1 - y0);
    if (out.rect_x || out.rect_y) return fail(why, why_size, "a resolve rectangle away from the origin (where it lands has no source here)", out.rect_x << 16 | out.rect_y);
    const u32 pitch = out.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff, height = (out.reg(CTX::RB_COPY_DEST_PITCH) >> 16) & 0x3fff;
    if (out.rect_w > pitch || out.rect_h > height) return fail(why, why_size, "a resolve larger than its destination", out.reg(CTX::RB_COPY_DEST_PITCH));
    // The destination as it is: the rectangle is written into it, the rest kept.
    i32 index = 0;
    out.memory.clear();
    if (!copy_memory(ram, ram_size, out.reg(CTX::RB_COPY_DEST_BASE) & ~0xfffu, tiled_bytes_2d(pitch, height, 2), out, index,
                     "a resolve's destination", why, why_size))
        return false;
    if (out.reg(CTX::RB_COPY_DEST_BASE) & 0xfff) return fail(why, why_size, "a resolve destination not on a 4 KB boundary", out.reg(CTX::RB_COPY_DEST_BASE));
    out.what = render_command::kind::resolve;
    recorded = true;
    return true;
}

} // namespace

std::shared_ptr<shader> load_shader(bool pixel, std::vector<u32> words) {
    auto s = std::make_shared<shader>();
    s->pixel = pixel;
    s->words = std::move(words);
    u64 h = 0xcbf29ce484222325ull ^ pixel;
    for (u32 w : s->words) h = (h ^ w) * 0x100000001b3ull;
    s->hash = h;
    s->parsed = UCODE::parse(s->words, pixel, s->program, s->refused, sizeof s->refused);
    return s;
}

bool capture(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs,
             const std::shared_ptr<const shader> &ps, u32 initiator, render_command &out, bool &recorded, char *why,
             size_t why_size) {
    recorded = false;
    out = {};
    out.initiator = initiator;
    out.context.assign(file + render_command::CONTEXT_BASE, file + render_command::CONTEXT_BASE + render_command::CONTEXT_COUNT);
    std::copy_n(file + render_command::FETCH_BASE, render_command::FETCH_COUNT, out.fetch.begin());
    out.vertices.fill(-1);
    out.textures.fill(-1);
    const u32 mode = out.reg(CTX::RB_MODECONTROL) & 7;
    if (((initiator >> 6) & 3) != SOURCE_AUTO_INDEX) return fail(why, why_size, "a draw's indices from memory or the packet", initiator);
    if (mode == MODE_COLOR_DEPTH) {
        if (!(out.reg(CTX::RB_COLOR_MASK) & 0xffff) && !(out.reg(CTX::RB_DEPTHCONTROL) & 3)) return true; // nothing written
        if (!shader_usable(vs, "vertex", why, why_size) || !shader_usable(ps, "pixel", why, why_size)) return false;
        out.vs = vs;
        out.ps = ps;
        // A render target counts only where the pixel shader writes its colour (Xenia's
        // GetNormalizedColorMask): Direct3D leaves RB_COLOR_MASK at 0xFFFF with one target bound.
        // The command keeps the normalised mask in RB_COLOR_MASK's place.
        u32 written = 0;
        for (const auto &st : ps->program.steps)
            if (st.what == UCODE::step::kind::alu && st.op.exporting && (st.op.vector_mask | st.op.scalar_mask))
                written |= 0xfu << (4 * st.op.vector_dest);
        out.context[CTX::RB_COLOR_MASK - render_command::CONTEXT_BASE] &= written;
        out.alu.assign(file + render_command::ALU_BASE, file + render_command::ALU_BASE + render_command::ALU_COUNT);
        return capture_draw(ram, ram_size, out, recorded, why, why_size);
    }
    if (mode == MODE_COPY) {
        if (!shader_usable(vs, "vertex", why, why_size)) return false;
        out.vs = vs;
        return capture_resolve(ram, ram_size, out, recorded, why, why_size);
    }
    return fail(why, why_size, "a draw in an EDRAM mode other than colour-and-depth and copy", out.reg(CTX::RB_MODECONTROL));
}

} // namespace XBOX360::XENOS
