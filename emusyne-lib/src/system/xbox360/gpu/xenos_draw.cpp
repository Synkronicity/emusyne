// A draw as the renderer takes it: its state, vertices, textures and shaders captured from the registers and guest memory.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/gpu/coherence/source_check.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_draw.h"
#include "xenos_export.h"
#include "xenos_texture.h"
#include "xenos_tiling.h"

#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"
#include "xenos_dump.h"

namespace XBOX360::XENOS {

namespace {
// RB_MODECONTROL's EDRAM modes (Xenia's ModeControl).
constexpr u32 MODE_COLOR_DEPTH = 4, MODE_DEPTH = 5, MODE_COPY = 6;

// VGT_DRAW_INITIATOR: the primitive (bits 0-5), where indices come from (6-7: 2 generated).
constexpr u32 SOURCE_DMA = 0, SOURCE_AUTO_INDEX = 2;

// Vertex formats (Xenia's VertexFormat) the renderer fetches.
constexpr u32 VF_8_8_8_8 = 6, VF_32_FLOAT = 36, VF_32_32_FLOAT = 37, VF_32_32_32_32_FLOAT = 38, VF_32_32_32_FLOAT = 57;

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
} // namespace

#include "xenos_draw/pending.inc" // what is rendered and not yet in RAM, as a capture meets it: pages kept, reads over it

#include "xenos_draw/rects.inc" // the parts of a pending surface already written, as rectangles: whether they cover a read

#include "xenos_draw/indices.inc" // indices fetched, their range; vertex formats and fetches

namespace {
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
    note_read(address, bytes);
    // XBOX360_COPY_CENSUS=1: the bytes captured, by what, printed each 1 GB.
    static const bool census = test_env("XBOX360_COPY_CENSUS") != nullptr;
    if (census) {
        static std::map<std::string, std::pair<u64, u64>> by_what;
        // The distinct places copied (address and length) and their bytes: what a cache of them would
        // copy once in the window.
        static std::map<std::string, std::map<std::pair<u32, u32>, u32>> places;
        static u64 total = 0;
        auto &[n, b] = by_what[what];
        ++n;
        b += bytes;
        ++places[what][{address, bytes}];
        if ((total += bytes) >= (u64{1} << 30)) {
            std::fprintf(stderr, "[xenos copy] the last GB:");
            for (const auto &[w, v] : by_what) {
                u64 distinct_bytes = 0;
                for (const auto &[at, times] : places[w]) distinct_bytes += at.second;
                std::fprintf(stderr, " %s %llu (%.0f MB; %zu places, %.0f MB);", w.c_str(), static_cast<unsigned long long>(v.first),
                             v.second / 1048576.0, places[w].size(), distinct_bytes / 1048576.0);
            }
            std::fprintf(stderr, "\n");
            // The places that copied the most bytes, of each kind.
            for (const auto &[w, m] : places) {
                std::vector<std::pair<u64, std::pair<u32, u32>>> top;
                for (const auto &[at, times] : m) top.push_back({u64{times} * at.second, at});
                std::sort(top.rbegin(), top.rend());
                std::fprintf(stderr, "[xenos copy]   %s, the most:", w.c_str());
                for (size_t i = 0; i < top.size() && i < 6; ++i)
                    std::fprintf(stderr, " %08x+%x x%llu (%.0f MB);", top[i].second.first, top[i].second.second,
                                 static_cast<unsigned long long>(top[i].first / top[i].second.second), top[i].first / 1048576.0);
                std::fprintf(stderr, "\n");
            }
            by_what.clear();
            places.clear();
            total = 0;
        }
    }
    out.memory.push_back({address, std::vector<u8>(ram + address, ram + address + bytes)});
    return true;
}
} // namespace

#include "xenos_draw/region_keys.inc" // a region of memory known by its contents: hashed once, its key kept while unwritten

#include "xenos_draw/vertices.inc" // the vertex buffers a draw reads, copied or kept

#include "xenos_draw/positions.inc" // where a draw lands on the screen: positions worked out, rectangles told

#include "xenos_draw/textures.inc" // the textures a draw reads, copied, kept or taken from a resolve

namespace {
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
    // Colour formats (Xenia's ColorRenderTargetFormat): 0 k_8_8_8_8, 5 k_16_16_16_16 (fixed point,
    // -32 to 32), 7 k_16_16_16_16_FLOAT, 0xE k_32_FLOAT; each target the command uses. 5 and 7 take 64
    // bits a pixel in EDRAM.
    for (u32 i = 0; i < 4; ++i) {
        if (!((c.color_targets() >> i) & 1)) continue;
        const u32 info = c.reg(CTX::color_info(i));
        const u32 f = (info >> 16) & 0xf;
        // 0xC (k_2_10_10_10_FLOAT_AS_16_16_16_16): 2:10:10:10 float as its base format, 32 bits a
        // pixel in EDRAM (Xenia's notes: not among the 64-bit formats).
        // 0xF (k_32_32_FLOAT): two 32-bit floats, 64 bits a pixel in EDRAM (Red Dead Redemption's).
        if (f != 0 && f != 1 && f != 2 && f != 3 && f != 4 && f != 5 && f != 6 && f != 7 && f != 0xc && f != 0xe && f != 0xf)
            return fail(why, why_size, "a render target format other than 8:8:8:8 (or gamma), 2:10:10:10 (unorm or float), 16:16 and 16:16:16:16 (fixed or float), 32-bit float and 32:32 float", info);
        // 4 (k_16_16, fixed point -32 to 32) and 6 (k_16_16_FLOAT): 32 bits a pixel in EDRAM, held as
        // the 16:16:16:16 targets are (half floats, four of them), blue and alpha unused.
        if (f == 4 || f == 6)
            report_unmodelled("xenos draw", "a 16:16 target: held as four floats (fixed point as 32-bit floats where the device can, float as halves; its EDRAM bits not the guest's where another "
                                            "format reads them)", info);
        // 1 (k_8_8_8_8_GAMMA): 8:8:8:8 in EDRAM, the pixel shader's red, green and blue gamma-encoded
        // as they are written (Xenos's piecewise-linear curve, xenos.frag's xenos_linear_to_gamma).
        if (f == 1)
            report_unmodelled("xenos draw", "an 8:8:8:8 gamma target: its colour gamma-encoded on the way in and blended so, "
                                            "where the chip may blend in linear (no source)", info);
        // 2 (k_2_10_10_10): unsigned normalised, 10 bits red, green and blue and 2 alpha, 32 bits a
        // pixel in EDRAM.
        if (f == 2)
            report_unmodelled("xenos draw", "a 2:10:10:10 target: the host's 10:10:10:2, rounded and clamped by the host's own unsigned "
                                            "normalised rules", info);
        // Each clamped to its range as the pixel shader writes it (xenos.frag's xenos_held), its values
        // finer than the chip's steps (not rounded to them; nor blending's results).
        if (f == 3 || f == 0xc)
            report_unmodelled("xenos draw", "a 2:10:10:10 float target (7e3 colour in [0, 32), 2-bit alpha): kept as half floats, "
                                            "clamped to its range as written, not rounded to its steps", info);
        if (f == 4 || f == 5)
            report_unmodelled("xenos draw", "a 16:16 or 16:16:16:16 fixed-point target (-32 to 32): kept as 32-bit floats (half floats "
                                            "where the device cannot), clamped to its range as written, not rounded to its steps", info);
        // The exponent bias (bits 20-25, signed): the pixel shader's colour into the target times
        // 2^bias, all four components, after the alpha test and before blending (Xenia's notes give the
        // scale; the components and the order are inferred).
        if ((info >> 20) & 0x3f)
            report_unmodelled("xenos draw", "a render target's exponent bias: the pixel shader's colour times 2^bias, all four "
                                            "components, after the alpha test and before blending (inferred)", info);
    }
    if (!(c.reg(CTX::RB_SURFACE_INFO) & 0x3fff)) return fail(why, why_size, "a render target of no pitch", c.reg(CTX::RB_SURFACE_INFO));
    return true;
}
} // namespace

#include "xenos_draw/resolve.inc" // a resolve: its source, destination and clears
#include "xenos_draw/shapes.inc" // shapes the host has not, as those it has

namespace {
long extent_draw = 0;

// XBOX360_TARGET_DUMP's draws counted from here (dump_draws_from: a dump's first draw, as its replay counts them).
long target_dump_base = 0;

bool capture_draw(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 color_mask = out.reg(CTX::RB_COLOR_MASK), depth = out.reg(CTX::RB_DEPTHCONTROL);
    // Nothing written: no colour, no depth or stencil (a memory export is made before, xenos_cp).
    if (!(color_mask & 0xffff) && !(depth & 3)) {
        recorded = false;
        return true;
    }
    // A tessellated draw (VGT_OUTPUT_PATH_CNTL 0x2284's path_select 1, line, triangle or quad patches
    // 0x10-0x12; Halo 3's water, by Xenia's notes): tessellation is not modelled. Not drawn, loudly,
    // the game going on without it.
    if ((out.reg(CTX::VGT_OUTPUT_PATH_CNTL) & 3) == 1 && (out.initiator & 0x3f) >= 0x10 && (out.initiator & 0x3f) <= 0x12) {
        report_unmodelled("xenos draw", "a tessellated draw (patches): not drawn (tessellation is not modelled)", out.initiator & 0x3f);
        recorded = false;
        return true;
    }
    out.what = render_command::kind::draw; // color_targets reads it
    if (color_mask & 0xfff0) report_unmodelled("xenos draw", "drawing to render targets 1-3: each its own image, by its RB_COLORn_INFO, blend and mask");
    // Alpha to mask (RB_COLORCONTROL bit 4): the host's alpha to coverage on colour 0's alpha; its
    // dither offsets (bits 24-31) not modelled, a single-sampled target's coverage by the host's rule.
    if (out.reg(CTX::RB_COLORCONTROL) & 0x10)
        report_unmodelled("xenos draw", "alpha to mask: the host's alpha to coverage (its dither offsets, bits 24-31, not modelled)",
                          out.reg(CTX::RB_COLORCONTROL) >> 24);
    // Polygon modes (as_edges): Far Cry Instincts Predator's first level has triangles drawn as lines (0001012e).
    if (const u32 su = out.reg(CTX::PA_SU_SC_MODE_CNTL), mode = su >> 3 & 3, front = su >> 5 & 7, back = su >> 8 & 7; mode) {
        if (mode != 1) return fail(why, why_size, "a polygon mode other than one for each face", su);
        if (out.as_edges() && (su >> (su & 1 ? 8 : 5) & 7) == 0) report_unmodelled("xenos draw", "polygons drawn as the points at their corners: as their edges", su);
        else if (!(su & 3) && front != back) report_unmodelled("xenos draw", "front and back faces drawn in different polygon modes: the front's for both", su);
    }
    // The pixel shader's generated parameters (param_gen, bit 18): its register SQ_CONTEXT_MISC
    // bits 8-15 gets the pixel's position, facing and point coordinates (xenos.frag's
    // xenos_param_gen). Its generated index (gen_index_pix, bit 19) is not modelled yet.
    if (out.reg(CTX::SQ_PROGRAM_CNTL) & (1u << 19)) return fail(why, why_size, "the pixel shader's generated index", out.reg(CTX::SQ_PROGRAM_CNTL));
    if ((out.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) {
        if (((out.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff) >= 64)
            return fail(why, why_size, "the pixel shader's generated parameters past its registers", out.reg(CTX::SQ_CONTEXT_MISC));
        report_unmodelled("xenos draw", "the pixel shader's generated parameters: |xy| the pixel in its target, x negative on a back face, y on a point, z on a line; zw a point's coordinates, else 0 (Xenia's notes)");
    }
    for (u32 i = 0; i < 4; ++i) {
        if (!((out.color_targets() >> i) & 1)) continue;
        const u32 blend = out.reg(CTX::blend_control(i));
        for (u32 factor : {blend & 0x1f, (blend >> 8) & 0x1f, (blend >> 16) & 0x1f, (blend >> 24) & 0x1f})
            if (factor == 2 || factor == 3 || factor > 16) return fail(why, why_size, "a blend factor (unknown)", blend);
        if (((blend >> 5) & 7) > 4 || ((blend >> 21) & 7) > 4) return fail(why, why_size, "a blend function", blend);
    }
    const u32 prim = out.initiator & 0x3f;
    if ((prim < 1 || prim > 6) && prim != 8 && prim != 13)
        return fail(why, why_size, "a primitive type other than points, lines, triangles, rectangles, quads and polygons", out.initiator);
    if (!(out.initiator >> 16)) { // (plain_shape: not one whole quad or rectangle)
        recorded = false;
        return true;
    }
    if (!target_known(out, why, why_size)) return false;
    {
        const part_timer timed{out.capture_parts[0]};
        if (!copy_vertices(*out.vs, out.vs_met, out.ps.get(), out.ps_met, ram, ram_size, out, why, why_size)) return false;
    }
    if (!out.needs_settle) {
        static const bool off = test_env("XBOX360_NO_SCREEN_EXTENT") != nullptr;
        u32 x1 = 0, y1 = 0;
        // (Read only for the draws that use them: an unbounded scissor's, single rectangles, and those that may be one in columns.)
        const bool unbounded = ((out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff) >= 8192;
        const bool single = prim == 8 && ((out.initiator >> 16) == 3 || (!(out.reg(CTX::PA_CL_VTE_CNTL) & 0x100) && rectangle_columns(out)));
        std::vector<float> xs, ys;
        bool clip_space = false;
        // XBOX360_CLIP_COVER=0 (a test switch): no cover for rectangles in clip space.
        static const bool clip_cover_off = test_env("XBOX360_CLIP_COVER") && test_env("XBOX360_CLIP_COVER")[0] == '0';
        out.cover_transformed = false;
        out.cover_exact = false;
        if (!off && (unbounded || single) && screen_positions(*out.vs, out.vs_met, out, ram, ram_size, xs, ys, clip_space) && !(clip_space && clip_cover_off)) {
            if (unbounded && !clip_space && screen_extent(out, xs, ys, x1, y1)) out.extent_x1 = x1, out.extent_y1 = y1;
            bool exact = false;
            rectangle_cover(xs, ys, out, exact);
            out.cover_exact = exact;
            out.cover_transformed = clip_space;
            out.flat = 0;
            if (exact && out.ps && !clip_space) flat_rectangle(out, ram, ram_size);
        } else {
            out.flat = 0;
        }
        // XBOX360_EXTENT_LOG=n: the first n draws' extents (0 where none), by their order.
        static long extent_log = test_env("XBOX360_EXTENT_LOG") ? std::atol(test_env("XBOX360_EXTENT_LOG")) : 0;
        // XBOX360_EXTENT_ONLY=a,b (a bisecting aid): extents for draws a to b-1 only.
        static long only_a = -1, only_b = -1;
        static const bool only = [] {
            const char *e = test_env("XBOX360_EXTENT_ONLY");
            if (!e) return false;
            only_a = std::atol(e);
            const char *c = std::strchr(e, ',');
            only_b = c ? std::atol(c + 1) : only_a + 1;
            return true;
        }();
        if (only && (extent_draw < only_a || extent_draw >= only_b)) out.extent_x1 = out.extent_y1 = 0;
        // XBOX360_TARGET_DUMP=folder,n,a-b,...: the depth, stencil and first colour target the nth
        // draws (by the same order; a to b each) see, read back before they draw (the renderer's
        // files; XBOX360_TARGET_DUMP_RECT=x0,y0,x1,y1 crops them).
        static const std::vector<std::pair<long, long>> dumps = [] {
            std::vector<std::pair<long, long>> v;
            const char *e = test_env("XBOX360_TARGET_DUMP");
            for (const char *c = e ? std::strchr(e, ',') : nullptr; c; c = std::strchr(c + 1, ',')) {
                char *end{};
                const long a = std::strtol(c + 1, &end, 10);
                v.push_back({a, *end == '-' ? std::strtol(end + 1, nullptr, 10) : a});
            }
            return v;
        }();
        // (XBOX360_TARGET_DUMP_AT_DUMP=1: none before the dump begins, numbered from its first draw.)
        static const bool at_dump = test_env("XBOX360_TARGET_DUMP_AT_DUMP") != nullptr;
        if (!at_dump || target_dump_base)
            for (const auto &[a, b] : dumps)
                if (extent_draw - target_dump_base >= a && extent_draw - target_dump_base <= b) out.dump = static_cast<u32>(extent_draw - target_dump_base) + 1;
        // XBOX360_DEBUG_ZFUNC_DRAWS=a-b:f (a bisecting aid): draws a to b (by the same order) that test
        // depth given z function f (0-7) instead of their own.
        static long zf_a = -1, zf_b = -1, zf_f = -1;
        static const bool zf = [] {
            const char *e = test_env("XBOX360_DEBUG_ZFUNC_DRAWS");
            return e && std::sscanf(e, "%ld-%ld:%ld", &zf_a, &zf_b, &zf_f) == 3;
        }();
        if (zf && extent_draw >= zf_a && extent_draw <= zf_b && (out.reg(CTX::RB_DEPTHCONTROL) & 2)) {
            u32 &dc = out.reg_of(CTX::RB_DEPTHCONTROL);
            dc = (dc & ~0x70u) | (static_cast<u32>(zf_f & 7) << 4);
        }
        if (extent_log > 0) {
            --extent_log;
            std::fprintf(stderr, "[xenos extent] draw %ld: %u,%u prim %u count %u vte %08x br %08x mode %08x woff %08x color %08x depth %08x surface %08x zc %08x cm %08x st %08x bf %08x clip %08x blend %08x colorctl %08x edram %08x vs %016llx ps %016llx\n",
                         extent_draw, out.extent_x1, out.extent_y1, out.initiator & 0x3f, out.initiator >> 16, out.reg(CTX::PA_CL_VTE_CNTL),
                         out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR), out.reg(CTX::PA_SU_SC_MODE_CNTL), out.reg(CTX::PA_SC_WINDOW_OFFSET),
                         out.reg(CTX::RB_COLOR_INFO), out.reg(CTX::RB_DEPTH_INFO), out.reg(CTX::RB_SURFACE_INFO), out.reg(CTX::RB_DEPTHCONTROL), out.reg(CTX::RB_COLOR_MASK), out.reg(CTX::RB_STENCILREFMASK),
                         out.reg(CTX::RB_STENCILREFMASK_BF), out.reg(CTX::PA_CL_CLIP_CNTL), out.reg(CTX::RB_BLENDCONTROL0), out.reg(CTX::RB_COLORCONTROL),
                         out.reg(CTX::RB_MODECONTROL),
                         static_cast<unsigned long long>(out.vs->hash), static_cast<unsigned long long>(out.ps ? out.ps->hash : 0));
        }
        ++extent_draw;
    }
    {
        const part_timer timed{out.capture_parts[1]};
        if (!out.needs_settle && !copy_textures(*out.ps, out.ps_met, ram, ram_size, out, why, why_size)) return false;
        if (!out.needs_settle && !copy_textures(*out.vs, out.vs_met, ram, ram_size, out, why, why_size)) return false;
    }
    if (out.needs_settle) return true;
    out.what = render_command::kind::draw;
    recorded = true;
    return true;
}
} // namespace

bool capture_export(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs, u32 initiator, u32 begin,
                    u32 bytes, std::vector<u32> indices, render_command &out, char *why, size_t why_size,
                    const pending_list *pending, bool keep) {
    out.reset();
    unsettled_list = pending;
    unsettled = pending ? pending->all() : std::span<const pending_surface>{};
    note_unkept(); // (it had read the last draw capture's: stale where a resolve was recorded since)
    note_unkept();
    held_textures = nullptr;
    out.what = render_command::kind::memory_export;
    out.initiator = initiator;
    out.take_context(file);
    out.take_constants(file, vs.get(), nullptr);
    out.fetch_taken = render_command::ALL_FETCH_PARTS;
    out.take_fetch(file, out.fetch_taken);
    std::copy_n(file + UCODE::LOOP_BASE, UCODE::LOOP_COUNT, out.loops.begin());
    if (!shader_usable(vs, "vertex", why, why_size)) return false;
    out.vs = vs;
    out.vs_met = vs->met(file + UCODE::BOOL_BASE);
    if (!copy_vertices(*vs, out.vs_met, nullptr, 0, ram, ram_size, out, why, why_size)) return false;
    if (!out.needs_settle && !copy_textures(*vs, out.vs_met, ram, ram_size, out, why, why_size)) return false;
    if (out.needs_settle) return true;
    // Kept: carried on from the kept resolves it overlaps or touches, as a resolve is; its old bytes theirs where they hold
    // them all, else RAM's with theirs over them. (Its place in their copy is a storage buffer's offset: up to 256 bytes' multiple.)
    if (keep && gpu_memory_on() && resolves_kept && std::ranges::all_of(slims(), [&](const pending_list::slim &p) {
            if (p.gpu && (p.begin & 0xff)) return false;
            return begin >= p.end || u64{begin} + bytes <= p.begin || (p.kept && p.gpu && p.region);
        })) {
        i32 index = static_cast<i32>(out.memory.size());
        if (in_one_copy(begin, bytes)) {
            note_read(begin, bytes);
            out.memory.push_back({begin, {}});
            out.dest_left = true;
        } else if (!copy_memory(ram, ram_size, begin, bytes, out, index, "a memory export's destination", why, why_size)) return false;
        out.gpu_memory = out.chain = true;
        out.dest_extent = bytes;
        out.export_memory = index;
        out.export_begin = begin;
        out.export_bytes = bytes;
        out.rare_to_set().export_indices = std::move(indices);
        return true;
    }
    if (overlaps_pending(begin, bytes) && !note_export_reads(begin, bytes, -1, out)) {
        out.needs_settle = true;
        out.needs_settle_why = "a memory export's destination in a pending resolve";
        out.needs_settle_begin = begin, out.needs_settle_end = begin + bytes;
        return true;
    }
    i32 index = 0;
    if (!copy_memory(ram, ram_size, begin, bytes, out, index, "a memory export's destination", why, why_size)) return false;
    out.export_memory = index;
    out.export_begin = begin;
    out.export_bytes = bytes;
    out.rare_to_set().export_indices = std::move(indices);
    return true;
}

bool capture(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs,
             const std::shared_ptr<const shader> &ps, u32 initiator, u32 dma_base, u32 dma_size, render_command &out,
             bool &recorded, char *why, size_t why_size, const pending_list *pending, texture_index *textures) {
    recorded = false;
    const u64 setup_from = part_ticks();
    out.reset();
    unsettled_list = pending;
    capture_file = file, capture_dma_base = dma_base, capture_dma_size = dma_size;
    unsettled = pending ? pending->all() : std::span<const pending_surface>{};
    note_unkept();
    held_textures = textures;
    if (textures) textures->added.clear(), textures->buffers_added.clear();
    if (const u32 mode = file[CTX::RB_MODECONTROL] & 7; mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH)
        if (const u32 plain = plain_shape(initiator); plain != initiator) [[unlikely]] {
            report_unmodelled("xenos draw", "a quad strip or polygon drawn as a triangle strip or fan, or a list's last quad or rectangle without all "
                                            "its corners not drawn (inferred), by initiator", initiator);
            initiator = plain;
        }
    out.initiator = initiator;
    out.take_context(file);
    // An index buffer's key's seed: its bytes, and how they are read.
    const auto index_seed = [&](u32 bytes) {
        const bool restart = (out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1;
        const u32 how[4] = {bytes, (initiator >> 11) & 1, (dma_size >> 30) & 3, restart ? out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff : 0xffffffffu};
        return XXH3_64bits(how, sizeof how) ^ 0x494E444558425546ull; // "INDEXBUF"
    };
    if (textures && ((initiator >> 6) & 3) == SOURCE_DMA) {
        const bool wide = (initiator >> 11) & 1;
        const u32 bytes = (initiator >> 16) * (wide ? 4u : 2u);
        region_ahead(*textures, dma_base & ~(wide ? 3u : 1u), bytes, index_seed(bytes));
    }
    // A colour target in format 0xA (Xenia's k_2_10_10_10_AS_10_10_10_10: 2:10:10:10 unsigned
    // normalised, the same bits, filtered at 10 bits; Halo 3's): kept as format 2 in the command, so
    // the renderer and resolves take it as that target. A shared EDRAM's bits are the same.
    for (u32 i = 0; i < 4; ++i) {
        u32 &info = out.reg_of(CTX::color_info(i));
        if (((info >> 16) & 0xf) == 0xa) {
            report_unmodelled("xenos draw", "a 2:10:10:10 \"as 10:10:10:10\" target (0xA): taken as 2:10:10:10 (2)", info);
            info = (info & ~(0xfu << 16)) | (2u << 16);
        }
    }
    {
        // A draw's shaders' own; anything else reads a resolve's or a clear's rectangle by whichever slots it likes.
        const u32 mode = file[CTX::RB_MODECONTROL] & 7;
        out.fetch_taken = vs && ps && (mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH) ? vs->fetch_parts | ps->fetch_parts : render_command::ALL_FETCH_PARTS;
        out.take_fetch(file, out.fetch_taken);
    }
    type_texture_constants(out.fetch.data(), vs, file);
    type_texture_constants(out.fetch.data(), ps, file);
    out.capture_parts[4] += static_cast<u32>(part_ticks() - setup_from);
    // XBOX360_DEBUG_ONE_TEXTURE=address[,address...] (a debugging aid): a texture whose base is one
    // of these (dword 1 bits 12-31) reads 1 in every component (its swizzle's selectors all 5).
    static const std::vector<u32> one_textures = [] {
        std::vector<u32> v;
        if (const char *e = test_env("XBOX360_DEBUG_ONE_TEXTURE"))
            for (const char *p = e; *p;) {
                char *end{};
                v.push_back(static_cast<u32>(std::strtoul(p, &end, 16)) & ~0xfffu);
                if (end == p) break;
                p = *end == ',' ? end + 1 : end;
            }
        return v;
    }();
    // XBOX360_DEBUG_SWIZZLE=address:swizzle (a debugging aid): that texture's swizzle (dword 3 bits
    // 1-12, three bits a component: 0-3 x-w, 4 zero, 5 one) replaced, hex.
    static const std::pair<u32, u32> swizzle_override = [] {
        std::pair<u32, u32> r{0, 0};
        if (const char *e = test_env("XBOX360_DEBUG_SWIZZLE")) {
            char *colon{};
            r.first = static_cast<u32>(std::strtoul(e, &colon, 16)) & ~0xfffu;
            if (colon && *colon == ':') r.second = static_cast<u32>(std::strtoul(colon + 1, nullptr, 16)) & 0xfff;
        }
        return r;
    }();
    if (swizzle_override.first)
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && (c[1] & 0x3fu) == 6 && (c[1] & ~0xfffu) == swizzle_override.first) c[3] = (c[3] & ~(0xfffu << 1)) | (swizzle_override.second << 1);
        }
    // XBOX360_DEBUG_SIGNS=address:signs (a debugging aid): that texture's component signs (dword 0
    // bits 2-9, two bits a component from x: 0 unsigned, 1 signed, 2 unsigned biased, 3 gamma)
    // replaced, hex: 55 all signed.
    static const std::pair<u32, u32> signs_override = [] {
        std::pair<u32, u32> r{0, 0};
        if (const char *e = test_env("XBOX360_DEBUG_SIGNS")) {
            char *colon{};
            r.first = static_cast<u32>(std::strtoul(e, &colon, 16)) & ~0xfffu;
            if (colon && *colon == ':') r.second = static_cast<u32>(std::strtoul(colon + 1, nullptr, 16)) & 0xff;
        }
        return r;
    }();
    if (signs_override.first)
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && (c[1] & ~0xfffu) == signs_override.first) c[0] = (c[0] & ~(0xffu << 2)) | (signs_override.second << 2);
        }
    // XBOX360_DEBUG_ZERO=f3c,d3,... (a debugging aid): textures of a format (fNN, hex) or dimension
    // (dN) read as zeros (unsigned, the swizzle all zero): a normal map flat, a reflection gone.
    static const std::vector<u32> zero_kinds = [] {
        std::vector<u32> v;
        if (const char *e = test_env("XBOX360_DEBUG_ZERO"))
            for (const char *p = e; *p;) {
                char *end{};
                const char kind = *p++;
                const u32 n = static_cast<u32>(std::strtoul(p, &end, 16));
                if (end == p || (kind != 'f' && kind != 'd')) break;
                v.push_back((kind == 'd' ? 0x100u : 0u) | n);
                p = *end == ',' ? end + 1 : end;
            }
        return v;
    }();
    if (!zero_kinds.empty())
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) != 2) continue;
            const u32 f = c[1] & 0x3f, d = 0x100u | ((c[5] >> 9) & 3);
            if (std::find(zero_kinds.begin(), zero_kinds.end(), f) == zero_kinds.end() &&
                std::find(zero_kinds.begin(), zero_kinds.end(), d) == zero_kinds.end())
                continue;
            c[0] &= ~(0xffu << 2);
            c[3] = (c[3] & ~(0xfffu << 1)) | (0x924u << 1);
        }
    if (!one_textures.empty())
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && std::find(one_textures.begin(), one_textures.end(), c[1] & ~0xfffu) != one_textures.end())
                c[3] = (c[3] & ~(0xfffu << 1)) | (0xb6du << 1);
        }
    // The "as 16:16:16:16" formats (0x32-0x35) stay as they are: the renderer decodes them to 16-bit
    // texels and filters those (texture_as16). Unsigned, biased and gamma components keep that
    // precision (xenos_texel_signs converts the filtered value itself); signed ones and the integer
    // number format are taken from the filtered value rounded to a byte, as the 8-bit formats' are.
    for (u32 left = (vs ? vs->fetch_slots : 0) | (ps ? ps->fetch_slots : 0); left; left &= left - 1) {
        const u32 *c = &out.fetch[6 * static_cast<u32>(std::countr_zero(left))];
        if ((c[0] & 3) != 2 || !texture_as16(c[1] & 0x3f)) continue;
        bool rounded = c[3] & 1;
        for (u32 k = 0; k < 4; ++k) rounded |= ((c[0] >> (2 + 2 * k)) & 3) == 1;
        if (rounded)
            report_unmodelled("xenos draw", "an \"as 16:16:16:16\" texture's signed components or integer number format: from the "
                                            "filtered value rounded to a byte (its other components filtered at 16 bits)", (c[0] >> 2) & 0xff);
    }
    std::copy_n(file + UCODE::LOOP_BASE, UCODE::LOOP_COUNT, out.loops.begin());
    const u32 mode = out.reg(CTX::RB_MODECONTROL) & 7;
    const u32 source = (initiator >> 6) & 3;
    if (source != SOURCE_AUTO_INDEX && source != SOURCE_DMA) return fail(why, why_size, "a draw's indices from the packet", initiator);
    if (mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH) {
        // Depth only (a Z pass): no colour target written whatever RB_COLOR_MASK says (Xenia's
        // GetNormalizedColorMask gives none outside colour-and-depth); the pixel shader runs only
        // for a depth it exports, its kills not discarding (the renderer's recipe_of: Mass Effect's
        // occlusion query boxes end in Direct3D's alpha test, which would kill them all).
        // Nor is its colour alpha-tested (RB_COLORCONTROL's bit 3 cleared in the command): Ridge
        // Racer 6 clears its scene's depth with a depth-only rectangle whose alpha test (greater)
        // its colour, -0.0 words, would fail everywhere (inferred: its scene draws test against
        // that clear; Xenia keeps no pixel shader in this mode unless it writes depth).
        if (mode == MODE_DEPTH) {
            out.reg_of(CTX::RB_COLOR_MASK) = 0;
            out.reg_of(CTX::RB_COLORCONTROL) &= ~0x8u;
        }
        if (!(out.reg(CTX::RB_COLOR_MASK) & 0xffff) && !(out.reg(CTX::RB_DEPTHCONTROL) & 3)) return true; // nothing written
        if (!shader_usable(vs, "vertex", why, why_size) || !shader_usable(ps, "pixel", why, why_size)) return false;
        out.vs = vs;
        out.ps = ps;
        out.vs_met = vs->met(file + UCODE::BOOL_BASE);
        out.ps_met = ps->met(file + UCODE::BOOL_BASE);
        // The shaders' own texture filters (UCODE::program::slot_filters) in place of their fetch
        // constants' (the pixel shader's where both fetch a slot).
        for (u32 left = ps->filter_slots | vs->filter_slots; left; left &= left - 1) {
            const u32 slot = static_cast<u32>(std::countr_zero(left));
            const u16 f = ps->program.slot_filters[slot] ? ps->program.slot_filters[slot] : vs->program.slot_filters[slot];
            u32 *c = &out.fetch[6 * slot];
            if (f && (c[0] & 3) == 2) UCODE::apply_fetch_filters(c, f);
        }
        if (textures && !textures->known.empty()) // (copy_textures's records)
            for (const shader *s : {ps.get(), vs.get()})
                for (const auto &t : s->texture_reads) __builtin_prefetch(&textures->known_at(&out.fetch[6 * t.slot], t.dimension));
        // A render target counts only where the pixel shader writes its colour (Xenia's
        // GetNormalizedColorMask): Direct3D leaves RB_COLOR_MASK at 0xFFFF with one target bound.
        // The command keeps the normalised mask in RB_COLOR_MASK's place.
        u32 written = 0;
        for (const auto &w : ps->colour_writes)
            if (shader::runs(w.guard, out.ps_met)) written |= 0xfu << (4 * w.target);
        out.reg_of(CTX::RB_COLOR_MASK) &= written;
        {
            const part_timer timed{out.capture_parts[5]};
            out.take_constants(file, vs.get(), ps.get());
        }
        if (source == SOURCE_DMA) {
            // Indices from memory (Xenia's reading of VGT_DMA_BASE and VGT_DMA_SIZE): the count
            // the initiator gives, at 16 or 32 bits (bit 11), swapped by VGT_DMA_SIZE's bits 30-31.
            out.index_32 = (initiator >> 11) & 1;
            out.index_endian = dma_size >> 30;
            const u32 bytes = (initiator >> 16) * (out.index_32 ? 4u : 2u);
            if ((dma_size & 0xffffff) < (initiator >> 16)) return fail(why, why_size, "an index buffer shorter than its draw", dma_size);
            if (overlaps_pending(dma_base & ~(out.index_32 ? 3u : 1u), bytes)) {
                out.needs_settle = true;
                out.needs_settle_why = "an index buffer in a pending resolve";
                out.needs_settle_begin = dma_base & ~(out.index_32 ? 3u : 1u), out.needs_settle_end = out.needs_settle_begin + bytes;
                return true;
            }
            const part_timer timed{out.capture_parts[2]};
            const u32 at = dma_base & ~(out.index_32 ? 3u : 1u);
            // An indexed rectangle list whose indices count up by one: the same corners without them (xenos.vert finds a rectangle's
            // by its number, and so has no way to take any three).
            if ((initiator & 0x3f) == 8) [[unlikely]] {
                if (u64{at} + bytes > ram_size) return fail(why, why_size, "a rectangle list's indices outside RAM", at);
                const std::span<const u8> in(ram + at, bytes);
                const u32 first = index_at(in, 0, out.index_32, out.index_endian);
                for (u32 i = 1; i < initiator >> 16; ++i)
                    if (index_at(in, i, out.index_32, out.index_endian) != first + i) return fail(why, why_size, "an indexed rectangle list, its indices not in order", initiator);
                report_unmodelled("xenos draw", "an indexed rectangle list, its indices in order: drawn without them");
                note_read(at, bytes);
                out.reg_of(CTX::VGT_INDX_OFFSET) += first;
                out.initiator = (initiator & ~0xc0u) | SOURCE_AUTO_INDEX << 6;
                return capture_draw(ram, ram_size, out, recorded, why, why_size);
            }
            // Kept by the renderer as vertex buffers are (texture_index's held_buffers): copied only where it lacks
            // them, from their second sight. Not a quad list's (the renderer makes its triangles' indices of them).
            // XBOX360_KEEP_INDICES=0: copied for every draw, as before 2026-12-19.
            static const bool keep_indices = !(test_env("XBOX360_KEEP_INDICES") && test_env("XBOX360_KEEP_INDICES")[0] == '0');
            if (texture_index *idx = held_textures; keep_indices && idx && bytes && (initiator & 0x3f) != 13 && (initiator & 0x3f) != 12 && u64{at} + bytes <= ram_size) {
                texture_index::recent_key *region = nullptr;
                const u64 key = kept_region_key(*idx, idx->buffer_run, ram, ram_size, at, bytes, index_seed(bytes), "an index buffer",
                                                idx->buffers_kept, idx->buffers_hashed, &region);
                if (auto *const have = idx->held_of(idx->held_buffers, key, region)) {
                    out.index_key = key;
                    out.index_least = have->least, out.index_most = have->most;
                    idx->touch_buffer(*have);
                } else {
                    if (!copy_memory(ram, ram_size, at, bytes, out, out.indices, "an index buffer", why, why_size)) return false;
                    if (seen_before(*idx, key)) {
                        index_extent(out, out.index_least, out.index_most);
                        out.index_key = key;
                        auto &entry = hold_buffer(*idx, key, bytes);
                        entry.least = out.index_least, entry.most = out.index_most;
                    }
                }
            } else if (!copy_memory(ram, ram_size, at, bytes, out, out.indices, "an index buffer", why, why_size))
                return false;
        }
        if ((initiator & 0x3f) == 12) [[unlikely]] {
            report_unmodelled("xenos draw", "a line loop: a line strip that ends where it began");
            if (!close_line_loop(out, why, why_size)) return false;
        }
        const part_timer timed{out.capture_parts[6]};
        return capture_draw(ram, ram_size, out, recorded, why, why_size);
    }
    if (mode == MODE_COPY) {
        if (!shader_usable(vs, "vertex", why, why_size)) return false;
        out.vs = vs;
        out.vs_met = vs->met(file + UCODE::BOOL_BASE);
        return capture_resolve(ram, ram_size, out, recorded, why, why_size);
    }
    return fail(why, why_size, "a draw in an EDRAM mode other than colour-and-depth, depth and copy", out.reg(CTX::RB_MODECONTROL));
}

long captured_draws() { return extent_draw; }

void dump_draws_from(long draw) { target_dump_base = draw; }
} // namespace XBOX360::XENOS
