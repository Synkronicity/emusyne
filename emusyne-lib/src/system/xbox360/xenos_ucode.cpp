#include <array>
#include <bit>
#include <cstdlib>
#include <algorithm>
#include <cstdio>
#include <map>
#include <utility>

#include "xenos_ucode.h"

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"

namespace XBOX360::XENOS::UCODE {

namespace {

// Control-flow opcodes (Xenia's ControlFlowOpcode numbering).
enum : u32 {
    CF_NOP = 0, CF_EXEC = 1, CF_EXEC_END = 2, CF_COND_EXEC = 3, CF_COND_EXEC_END = 4, CF_COND_PRED_EXEC = 5, CF_LOOP_START = 7,
    CF_LOOP_END = 8, CF_COND_JMP = 11,
    CF_ALLOC = 12, CF_COND_EXEC_PRED_CLEAN = 13, CF_COND_EXEC_PRED_CLEAN_END = 14, CF_MARK_VS_FETCH_DONE = 15,
};
const char *const CF_NAMES[16] = {
    "nop", "exec", "exec_end", "cond_exec", "cond_exec_end", "cond_pred_exec", "cond_pred_exec_end", "loop_start",
    "loop_end", "cond_call", "return", "cond_jmp", "alloc", "cond_exec_pred_clean", "cond_exec_pred_clean_end",
    "mark_vs_fetch_done",
};
// Alloc types: 1 position (vertex) or colours (pixel)... 2 the interpolators, 3 memory export.
constexpr u32 ALLOC_MEMORY = 3;
constexpr u32 FETCH_VERTEX = 0, FETCH_TEXTURE = 1, FETCH_SET_TEXTURE_LOD = 24;
// Export registers.
constexpr u32 EXPORT_POSITION = 62, EXPORT_INTERPOLATORS = 16, EXPORT_COLORS = 4, EXPORT_DEPTH = 61, EXPORT_ADDRESS = 32,
              EXPORT_DATA_END = 38;

i32 sign_extend(u32 v, u32 bits) { return static_cast<i32>(v << (32 - bits)) >> (32 - bits); }

// A fetch destination swizzle: three bits per component.
std::array<u8, 4> fetch_swizzle(u32 bits) {
    return {static_cast<u8>(bits & 7), static_cast<u8>((bits >> 3) & 7), static_cast<u8>((bits >> 6) & 7),
            static_cast<u8>((bits >> 9) & 7)};
}

// An ALU source swizzle: two bits per component, each relative to its own position.
std::array<u8, 4> alu_swizzle(u32 bits) {
    std::array<u8, 4> s{};
    for (u32 i = 0; i < 4; ++i) s[i] = static_cast<u8>(((bits >> (2 * i)) + i) & 3);
    return s;
}

// Where a control flow instruction is reached, as the boolean constants decide: a guard's terms
// (no terms: never; an empty term: always), kept small. Literals are b << 1 | value.
using term = std::vector<u16>;
using reach = std::vector<term>;
const reach ALWAYS{term{}}, NEVER{};

// Terms that cannot hold (b and not b) dropped, a term another's literals all include dropped, two
// terms that differ only in one literal's value made one without it.
void simplify(reach &r) {
    for (bool changed = true; changed;) {
        changed = false;
        for (auto &t : r) {
            std::sort(t.begin(), t.end());
            t.erase(std::unique(t.begin(), t.end()), t.end());
        }
        std::erase_if(r, [](const term &t) {
            for (size_t i = 1; i < t.size(); ++i)
                if ((t[i] >> 1) == (t[i - 1] >> 1)) return true;
            return false;
        });
        std::sort(r.begin(), r.end());
        r.erase(std::unique(r.begin(), r.end()), r.end());
        for (size_t i = 0; i < r.size() && !changed; ++i)
            for (size_t j = 0; j < r.size() && !changed; ++j) {
                if (i == j) continue;
                if (std::includes(r[j].begin(), r[j].end(), r[i].begin(), r[i].end())) {
                    r.erase(r.begin() + static_cast<std::ptrdiff_t>(j));
                    changed = true;
                } else if (r[i].size() == r[j].size()) {
                    size_t differ = 0, at = 0;
                    for (size_t k = 0; k < r[i].size(); ++k)
                        if (r[i][k] != r[j][k]) ++differ, at = k;
                    if (differ == 1 && (r[i][at] >> 1) == (r[j][at] >> 1)) {
                        r[i].erase(r[i].begin() + static_cast<std::ptrdiff_t>(at));
                        r.erase(r.begin() + static_cast<std::ptrdiff_t>(j));
                        changed = true;
                    }
                }
            }
    }
}
reach both(reach r, u16 literal) {
    for (auto &t : r) t.push_back(literal);
    simplify(r);
    return r;
}
reach either(reach a, const reach &b) {
    a.insert(a.end(), b.begin(), b.end());
    simplify(a);
    return a;
}

struct parser {
    std::span<const u32> w;
    bool pixel{};
    program &out;
    char *why;
    size_t why_size;
    // The exec being parsed: its predicate (cond_pred_exec) and condition.
    bool block_predicated{}, block_condition{};
    // An instruction's predicate combined with its exec's: the compiler predicates the
    // instructions of a cond_pred_exec as well (Xenia's notes); where they disagree, refused.
    bool predicate(step &s, bool own, bool own_condition, u32 at, u32 word) {
        if (own && block_predicated && own_condition != block_condition)
            return refuse("an instruction predicated against its exec's condition", at, word);
        s.predicated = own || block_predicated;
        s.condition = own ? own_condition : block_condition;
        s.guard = block_guard;
        return true;
    }
    // The last full vertex fetch's constant and stride: a mini fetch uses them.
    u32 last_slot{}, last_stride{};
    bool have_full{};
    // The exec being parsed: its guard's index in the program's (-1: always).
    i32 block_guard{-1};
    // The program's guard for where an exec runs: none when it always does.
    bool guard_of(const reach &r, u32 at, u32 word) {
        block_guard = -1;
        if (r == ALWAYS) return true;
        const guard g{r};
        const auto found = std::find(out.guards.begin(), out.guards.end(), g);
        if (found != out.guards.end()) {
            block_guard = static_cast<i32>(found - out.guards.begin());
            return true;
        }
        if (out.guards.size() == 64) return refuse("a 65th condition on the boolean constants", at, word);
        out.guards.push_back(g);
        block_guard = static_cast<i32>(out.guards.size() - 1);
        return true;
    }

    bool refuse(const char *what, u32 at, u32 value) {
        std::snprintf(why, why_size, "Xenos shader (%s): %s (slot %u, %08x): not parsed yet", pixel ? "pixel" : "vertex", what, at, value);
        return false;
    }

    bool fetch(u32 at, const u32 *d) {
        const u32 opcode = d[0] & 0x1f;
        if ((d[0] >> 11) & 1 || (d[0] >> 18) & 1) return refuse("a fetch's relative register", at, d[0]);
        step s;
        if (!predicate(s, d[1] >> 31, d[2] >> 31, at, d[1])) return false;
        if (opcode == FETCH_VERTEX) {
            // In a pixel shader too (Rise of the Tomb Raider's): a buffer read by an index the shader
            // computes, from the draw's vertex memory as a vertex shader's (xenos.frag includes the fetch).
            auto &v = s.vfetch;
            s.what = step::kind::vertex_fetch;
            v.at = static_cast<u16>(at);
            v.src_reg = (d[0] >> 5) & 0x3f;
            v.src_component = (d[0] >> 30) & 3;
            v.dst_reg = (d[0] >> 12) & 0x3f;
            v.dst_swizzle = fetch_swizzle(d[1] & 0xfff);
            v.is_signed = (d[1] >> 12) & 1;
            v.integer = (d[1] >> 13) & 1;
            v.index_rounded = (d[1] >> 15) & 1;
            v.format = (d[1] >> 16) & 0x3f;
            v.exp_adjust = sign_extend((d[1] >> 24) & 0x3f, 6);
            v.offset = static_cast<u32>(sign_extend((d[2] >> 8) & 0x7fffff, 23));
            if ((d[1] >> 30) & 1) {
                // A mini fetch: the last full fetch's constant and stride, its own offset.
                if (!have_full) return refuse("a mini vertex fetch with no full fetch before it", at, d[1]);
                v.slot = last_slot;
                v.stride = last_stride;
            } else {
                v.slot = ((d[0] >> 20) & 0x1f) * 3 + ((d[0] >> 25) & 3);
                v.stride = d[2] & 0xff;
                last_slot = v.slot;
                last_stride = v.stride;
                have_full = true;
            }
            if ((d[1] >> 14) & 1) return refuse("a vertex fetch's signed_rf_mode", at, d[1]);
            if (static_cast<i32>(v.offset) < 0) return refuse("a vertex fetch's negative offset", at, d[2]);
            for (u8 c : v.dst_swizzle)
                if (c == 6) return refuse("a vertex fetch's destination selector 6", at, d[1]);
        } else if (opcode == FETCH_TEXTURE || opcode == 17 || opcode == 18 || opcode == 19 || opcode == 25 || opcode == 26 ||
                   opcode == FETCH_SET_TEXTURE_LOD) {
            auto &t = s.tfetch;
            // getCompTexLOD (17), getGradients (18) and getWeights (19): a texture fetch's own fields,
            // the result its query's (texture_fetch::query); 2D textures alone here.
            t.query = opcode == 17 ? 1 : opcode == 19 ? 2 : opcode == 18 ? 3 : opcode == 25 ? 4 : opcode == 26 ? 5 : opcode == FETCH_SET_TEXTURE_LOD ? 6 : 0;
            if ((t.query == 1 || t.query == 3) && !pixel) return refuse("a vertex shader's getCompTexLOD or getGradients", at, d[0]);
            s.what = step::kind::texture_fetch;
            t.src_reg = (d[0] >> 5) & 0x3f;
            t.dst_reg = (d[0] >> 12) & 0x3f;
            t.slot = (d[0] >> 20) & 0x1f;
            t.denormalized = (d[0] >> 25) & 1;
            const u32 src = d[0] >> 26;
            t.src_swizzle = {static_cast<u8>(src & 3), static_cast<u8>((src >> 2) & 3), static_cast<u8>((src >> 4) & 3)};
            t.dst_swizzle = fetch_swizzle(d[1] & 0xfff);
            t.dimension = (d[2] >> 14) & 3;
            // setGradientH, setGradientV and setTexLOD write no register (Dead Space 2's).
            if (t.query >= 4 && t.query <= 6) {
                t.dst_swizzle = {KEEP, KEEP, KEEP, KEEP};
                out.steps.push_back(s);
                return true;
            }
            // getGradients reads no texture: none of a fetch's texture fields apply.
            if (t.query == 3) {
                for (u8 c : t.dst_swizzle)
                    if (c == 6) return refuse("a texture fetch's destination selector 6", at, d[1]);
                report_unmodelled("xenos shader", "getGradients: the host's derivatives (fine or coarse, its choice)");
                out.steps.push_back(s);
                return true;
            }
            // Its own filters (3 each, 7 anisotropy: the fetch constant's): the slot's for the program
            // where its fetches agree (program::slot_filters), else the constant's. A minification
            // or magnification of 2 (no source for what it is): refused. The basemap mip filter (2)
            // as point between levels (reported).
            // A 3D fetch's own volume filters (bits 24-27) the same way (dword 4's).
            // Not a query's: getWeights asks for linear so that it gives lerp factors at all, beside fetches of the same slot
            // that sample points by the constant (a shadow map's texels, each compared, then blended by those factors: Far Cry
            // 3's nine, Just Cause 2's). Taken for the slot's, the depths were blended before the comparison: lines along the
            // map's texel edges, a shadow as through a window screen.
            const u32 vol = t.dimension == 2 ? (d[1] >> 24) & 0xf : 0xf;
            if (!t.query && (((d[1] >> 12) & 0x3f) != 0x3f || ((d[1] >> 18) & 7) != 7 || vol != 0xf)) {
                const u32 mag = (d[1] >> 12) & 3, min = (d[1] >> 14) & 3, mip = (d[1] >> 16) & 3, aniso = (d[1] >> 18) & 7;
                if (mag == 2 || min == 2) return refuse("a texture fetch's own filter of 2", at, d[1]);
                if (aniso == 6) return refuse("a texture fetch's own anisotropy of 6", at, d[1]);
                if (mip == 2) report_unmodelled("xenos shader", "a texture fetch's basemap mip filter: taken as point between levels, not the base level alone");
                if ((vol & 3) == 2 || (vol >> 2) == 2) return refuse("a 3D texture fetch's own volume filter of 2", at, d[1]);
                const u16 mine = static_cast<u16>(0x8000u | mag | min << 2 | (mip == 2 ? 0u : mip) << 4 | aniso << 6 | vol << 9);
                u16 &slot = out.slot_filters[t.slot];
                if (!slot) slot = mine;
                else if (slot != mine && slot != 0xffffu) {
                    report_unmodelled("xenos shader", "a texture slot fetched with different filters in one shader: the fetch constant's for all");
                    slot = 0xffffu;
                }
            }
            // Its gradients from setGradientH and setGradientV (bit 0; Dead Space 2's 2D, Just Cause's 3D): 1D, 2D, 3D and
            // cube fetches (a 3D or cube one's level from them, then sampled at it: xenos_ops.glsl).
            t.register_gradients = d[2] & 1;
            if (t.register_gradients && t.query) return refuse("a texture query's register gradients", at, d[2]);
            // The LOD (Xenia's notes): computed where bit 28 asks and the shader can (a pixel shader's, or
            // with register gradients), else explicit; set_tex_lod's register LOD added where bit 29
            // asks; its own bias (bits 2-8 of word 2, signed 1/16ths) either way. With register
            // gradients the bias and register LOD are not applied (reported).
            t.explicit_lod = !(((d[1] >> 28) & 1) && (pixel || t.register_gradients));
            t.register_lod = (d[1] >> 29) & 1;
            t.lod_bias = static_cast<i8>(sign_extend((d[2] >> 2) & 0x7f, 7));
            if (t.register_gradients && (t.lod_bias || t.register_lod))
                report_unmodelled("xenos shader", "a texture fetch with register gradients and an LOD bias or register LOD: the gradients alone");
            // Its offsets (bits 16-30, three signed 5-bit halves of a texel; Xenia's notes). A cube map's move its
            // coordinates on the face (xenos_ops.glsl xenos_texture_cube); its third would be the face's: not seen.
            for (u32 i = 0; i < 3; ++i) t.offset[i] = static_cast<i8>(sign_extend((d[2] >> (16 + 5 * i)) & 0x1f, 5));
            if (t.dimension == 3 && t.offset[2]) return refuse("a cube map fetch's offset of its face", at, d[2]);
            // A 1D fetch: x alone, sampled at the middle of a 2D texture's one row (the capture makes
            // a 1D texture's constant that; xenos_shader_spirv's coordinate (x, 0.5)).
            if (t.dimension == 0) t.offset[1] = t.offset[2] = 0;
            for (u8 c : t.dst_swizzle)
                if (c == 6) return refuse("a texture fetch's destination selector 6", at, d[1]);
            if ((t.query == 1 || t.query == 2) && t.dimension != 1) return refuse("getCompTexLOD or getWeights on a texture other than 2D", at, d[0]);
            if (t.query == 1) report_unmodelled("xenos shader", "getCompTexLOD: the host's computed LOD (textureQueryLod), unclamped");
            if (t.query == 2) report_unmodelled("xenos shader", "getWeights: the bilinear lerp factors at the base level (x, y); z and the mip factor 0");
        } else {
            return refuse("a fetch other than vertex and texture fetches and set_tex_lod", at, d[0]);
        }
        out.steps.push_back(s);
        return true;
    }

    bool alu(u32 at, const u32 *d) {
        step s;
        s.what = step::kind::alu;
        auto &a = s.op;
        a.at = static_cast<u16>(at);
        a.vector_dest = d[0] & 0x3f;
        a.scalar_dest = (d[0] >> 8) & 0x3f;
        a.exporting = (d[0] >> 15) & 1;
        a.vector_mask = (d[0] >> 16) & 0xf;
        a.scalar_mask = (d[0] >> 20) & 0xf;
        a.vector_clamp = (d[0] >> 24) & 1;
        a.scalar_clamp = (d[0] >> 25) & 1;
        a.scalar_op = d[0] >> 26;
        a.vector_op = (d[2] >> 24) & 0x1f;
        if (!predicate(s, (d[1] >> 28) & 1, (d[1] >> 27) & 1, at, d[1])) return false;
        if ((d[0] >> 6) & 1) return refuse("an ALU destination's relative addressing", at, d[0]);
        // scalar_dest_rel: on an export, the components neither operation writes are 0.
        if ((d[0] >> 14) & 1) {
            if (!a.exporting) return refuse("an ALU destination's relative addressing", at, d[0]);
            a.export_zero = true;
        }
        const u32 sources = vector_sources(a.vector_op);
        if (!sources) return refuse("a vector operation", at, d[2]);
        const int scalar = scalar_operands(a.scalar_op);
        if (scalar < 0) return refuse("a scalar operation", at, d[0]);
        if (!pixel && (vector_kills(a.vector_op) || scalar_kills(a.scalar_op))) return refuse("a kill in a vertex shader", at, d[2]);
        if (a.exporting) {
            const u32 d0 = a.vector_dest;
            // A pixel shader's colours and depth; a vertex shader's position, interpolators, and its
            // eA and eM0-eM4 once it has allocated export memory.
            // A vertex shader's 63: its point size (x), edge flag (y) and kill (z) (Xenia's notes;
            // Halo 3's), the renderer's x_psize.
            const bool known = pixel ? d0 < EXPORT_COLORS || d0 == EXPORT_DEPTH
                                     : (d0 == EXPORT_POSITION || d0 == 63 || d0 < EXPORT_INTERPOLATORS ||
                                        (out.memory_export && d0 >= EXPORT_ADDRESS && d0 < EXPORT_DATA_END));
            if (!known) return refuse("an export register", at, d[0]);
            if (pixel && d0 == EXPORT_DEPTH) out.exports_depth = true;
            else if (pixel) out.colors |= 1u << d0;
        }
        const auto temporary = [](u32 i, const u32 *w) { return ((w[2] >> (31 - i)) & 1) != 0; };
        // Whether a constant source is addressed (Xenia's rule): const 0's flag for the first
        // constant, const 1's after, by which of src1 and src2 are temporaries.
        const auto addressed = [&](u32 i) {
            const bool c0 = (d[1] >> 31) & 1, c1 = (d[1] >> 30) & 1;
            if (i == 0) return c0;
            if (i == 1) return temporary(0, d) ? c0 : c1;
            return temporary(0, d) && temporary(1, d) ? c0 : c1;
        };
        const auto read = [&](u32 i, alu::source &src) {
            const u32 reg = (d[2] >> (16 - 8 * i)) & 0xff;
            src.temporary = temporary(i, d);
            src.negate = (d[1] >> (26 - i)) & 1;
            src.swizzle = alu_swizzle((d[1] >> (16 - 8 * i)) & 0xff);
            if (src.temporary) {
                if (reg & 0x40) return refuse("a temporary's relative addressing", at, d[2]);
                src.index = reg & 0x3f;
                src.absolute = reg & 0x80;
            } else {
                // Addressed: by a0 (bit 29), else by the loop's aL.
                if (addressed(i)) {
                    src.relative = true;
                    src.loop_relative = !((d[1] >> 29) & 1);
                }
                src.index = reg;
                src.absolute = (d[0] >> 7) & 1;
            }
            return true;
        };
        for (u32 i = 0; i < sources; ++i)
            if (!read(i, a.src[i])) return false;
        if (scalar == 1 || scalar == 2) {
            alu::source src3;
            if (!read(2, src3)) return false;
            a.scalar_operands = static_cast<u32>(scalar);
            a.scalar_a = a.scalar_b = src3;
            a.scalar_a.swizzle = a.scalar_b.swizzle = {0, 1, 2, 3};
            a.scalar_a.component = src3.swizzle[3];
            a.scalar_b.component = src3.swizzle[0];
        } else if (scalar == 3) {
            // The constant operations: src3's register is the constant (`a`, its W); the temporary
            // (`b`, its X) is the opcode's bit 0, src3's select bit and swizzle bits 2-5. Both
            // take src3's negate and the constants' absolute value.
            const u32 swizzle = d[1] & 0xff;
            const auto lanes = alu_swizzle(swizzle);
            a.scalar_operands = 2;
            a.scalar_a.temporary = false;
            a.scalar_a.relative = addressed(2);
            a.scalar_a.loop_relative = addressed(2) && !((d[1] >> 29) & 1);
            a.scalar_a.index = d[2] & 0xff;
            a.scalar_b.temporary = true;
            a.scalar_b.index = (a.scalar_op & 1) | (((d[2] >> 29) & 1) << 1) | (swizzle & 0x3c);
            for (auto *o : {&a.scalar_a, &a.scalar_b}) {
                o->negate = (d[1] >> 24) & 1;
                o->absolute = (d[0] >> 7) & 1;
                o->swizzle = {0, 1, 2, 3};
            }
            a.scalar_a.component = lanes[3];
            a.scalar_b.component = lanes[0];
        }
        out.steps.push_back(s);
        return true;
    }

    bool exec(u32 lo, bool predicated, bool condition) {
        block_predicated = predicated;
        block_condition = condition;
        const u32 address = lo & 0xfff, count = (lo >> 12) & 7, sequence = (lo >> 16) & 0xfff;
        for (u32 n = 0; n < count; ++n) {
            const u32 at = address + n;
            if (u64{at} * 3 + 3 > w.size()) return refuse("an instruction past the shader's end", at, lo);
            const u32 *d = &w[at * 3];
            if ((sequence >> (2 * n)) & 1 ? !fetch(at, d) : !alu(at, d)) return false;
        }
        return true;
    }

    bool run() {
        out.steps.clear();
        out.guards.clear();
        out.pixel = pixel;
        out.memory_export = false;
        if (!flow()) return false;
        // The program's end ends the memory export open.
        if (out.memory_export) {
            step s;
            s.what = step::kind::export_end;
            out.steps.push_back(s);
        }
        return true;
    }

    // Jumps on the predicate ahead: the steps of the instructions in (from, to) run only where p0 is
    // not the jump's condition. Exact while nothing in the range sets p0, ends the program, or jumps
    // into or out of it (each refused).
    struct skip {
        u32 from, to;
        bool condition;
        u8 slot; // the saved predicate its jump kept
        // An else's (made by an unconditional jump out of a range): where the threads it skips went,
        // that jump's target; ~0 for a jump on p0's own range (they go to its end).
        u32 target = ~0u;
    };
    u32 saved_slots{};
    std::vector<skip> skips;
    // The loops open at the instruction being parsed, innermost last: its loop_start, the instruction
    // after its loop_end (where the loop goes where its count is 0), its loop constant.
    struct open_loop {
        u32 start, skip;
        u8 id;
        i32 guard;
    };
    std::vector<open_loop> loops;
    // Whether a skip covers instruction `at` (one starts after its `from`).
    [[nodiscard]] bool skipping(u32 at) const {
        return std::any_of(skips.begin(), skips.end(), [&](const skip &k) { return k.from < at; });
    }

    // The program's end at `at` inside one jump on p0's range (Halo 3's vertex shaders): where that
    // range runs, the program ends; where its jump was taken, it goes on from the range's end. So the
    // steps from there to the program's end run only where the jump was taken (an else to the end).
    // Inside more than one range the steps after them would need any of the jumps taken: refused.
    bool end_inside_skip(u32 at, u32 word, u32 limit) {
        const skip *open = nullptr;
        for (const skip &k : skips)
            if (k.from < at) {
                if (open) return refuse("a program end inside two jumps on the predicate", at, word);
                open = &k;
            }
        if (open) skips.push_back({open->to - 1, limit, !open->condition, open->slot, limit});
        return true;
    }

    // The steps from `first` on, made by instruction `at` inside the skips: run only where each
    // skip's saved predicate is not its jump's condition, or dropped where they ask one both ways.
    bool skipped(size_t first, u32 at, u32 word) {
        if (!skipping(at)) return true;
        std::vector<step> kept;
        for (size_t n = first; n < out.steps.size(); ++n) {
            step st = out.steps[n];
            if (st.what == step::kind::export_end) return refuse("a jump on the predicate over a memory export's end", at, word);
            bool never = false;
            for (const skip &k : skips) {
                if (k.from >= at) continue;
                const u16 bit = static_cast<u16>(1u << k.slot), want = k.condition ? 0 : bit;
                if ((st.saved & bit) && (st.saved_want & bit) != want) never = true;
                st.saved |= bit;
                st.saved_want = static_cast<u16>((st.saved_want & ~bit) | want);
            }
            if (!never) kept.push_back(st);
        }
        out.steps.resize(first);
        out.steps.insert(out.steps.end(), kept.begin(), kept.end());
        return true;
    }

    bool flow() {
        const u32 limit = static_cast<u32>(w.size() / 3) * 2;
        // Where the next instruction is reached from the one before it, and the jumps ahead.
        reach next = ALWAYS;
        std::map<u32, reach> jumps;
        skips.clear();
        saved_slots = 0;
        loops.clear();
        const auto word_of = [&](u32 i, u32 &lo, u32 &hi) {
            const u32 p = (i / 2) * 3;
            if (i & 1) {
                lo = (w[p + 1] >> 16) | (w[p + 2] << 16);
                hi = w[p + 2] >> 16;
            } else {
                lo = w[p];
                hi = w[p + 1] & 0xffff;
            }
        };
        // Jumps back on p0 (Rise of the Tomb Raider's pixel shaders): do-while loops, their body from
        // the jump's target to the jump. By target: the jump's index (one a target; nested ones refused).
        std::map<u32, u32> back_jumps;
        // (Up to the first exec_end: the words past it are no program; any other jump back is refused
        // where the parse reaches it.)
        for (u32 i = 0; i < limit; ++i) {
            u32 lo, hi;
            word_of(i, lo, hi);
            if (((hi >> 12) & 0xf) == CF_EXEC_END) break;
            if (((hi >> 12) & 0xf) != CF_COND_JMP || (lo & 0x1fff) > i || (lo >> 13) & 1 || !((lo >> 14) & 1)) continue;
            if (!back_jumps.emplace(lo & 0x1fff, i).second) return refuse("two jumps back to one instruction", i, lo);
        }
        for (u32 i = 0; i < limit; ++i) {
            std::erase_if(skips, [&](const skip &k) { return k.to <= i; });
            if (!loops.empty() && i >= loops.back().skip) return refuse("a loop whose loop_end is not reached", loops.back().start, 0);
            reach here = std::move(next);
            next = NEVER;
            if (const auto j = jumps.find(i); j != jumps.end()) {
                here = either(std::move(here), j->second);
                jumps.erase(j);
            }
            if (here == NEVER) {
                // Past the end, or skipped by every way here: done unless a jump lands further on.
                if (jumps.empty()) return true;
                continue;
            }
            if (const auto b = back_jumps.find(i); b != back_jumps.end()) {
                // A do-while's start: loop DO_WHILE (no constant: up to 256 iterations, aL its enclosing
                // loop's), its body this instruction to the jump back, which ends it where p0 is not
                // the jump's condition (CF_COND_JMP below).
                if (loops.size() == 4) return refuse("a fifth nested loop", i, 0);
                if (!loops.empty() && b->second >= loops.back().skip) return refuse("a do-while running past its enclosing loop's end", i, 0);
                for (const struct skip &k : skips)
                    if (k.from < i && k.to <= b->second) return refuse("a jump on the predicate into a do-while's middle", i, 0);
                for (const auto &[at, r] : jumps)
                    if (at > i && at <= b->second) return refuse("a jump into a do-while", i, 0);
                if (!guard_of(here, i, 0)) return false;
                step s;
                for (const struct skip &k : skips) {
                    if (k.from >= i) continue;
                    const u16 bit = static_cast<u16>(1u << k.slot), want = k.condition ? 0 : bit;
                    s.saved |= bit;
                    s.saved_want = static_cast<u16>((s.saved_want & ~bit) | want);
                }
                s.what = step::kind::loop_start;
                s.guard = block_guard;
                s.loop = DO_WHILE;
                s.repeat = true;
                out.steps.push_back(s);
                loops.push_back({i - 1, b->second + 1, DO_WHILE, s.guard});
                report_unmodelled("xenos shader", "a jump back on the predicate: a do-while of at most 256 iterations, its end per pixel");
            }
            u32 lo, hi;
            word_of(i, lo, hi);
            const u32 op = (hi >> 12) & 0xf;
            // A boolean's literal: its index (bits 2-9) and the value wanted (bit 10).
            const u16 literal = static_cast<u16>((((hi >> 2) & 0xff) << 1) | ((hi >> 10) & 1));
            switch (op) {
                case CF_NOP:
                case CF_MARK_VS_FETCH_DONE: next = std::move(here); break;
                case CF_ALLOC:
                    if (((hi >> 9) & 3) == ALLOC_MEMORY) {
                        if (pixel) return refuse("a pixel shader's memory export", i, lo);
                        out.memory_export = true;
                    }
                    // Any alloc ends the memory export open (Xenia's notes, from Microsoft's validator).
                    if (out.memory_export) {
                        if (skipping(i)) return refuse("a jump on the predicate over a memory export's end", i, lo);
                        if (!guard_of(here, i, lo)) return false;
                        step s;
                        s.what = step::kind::export_end;
                        s.guard = block_guard;
                        out.steps.push_back(s);
                    }
                    next = std::move(here);
                    break;
                case CF_EXEC:
                case CF_EXEC_END:
                case CF_COND_PRED_EXEC: {
                    if ((hi >> 11) & 1) return refuse("an exec's absolute addressing mode", i, hi);
                    if (op == CF_EXEC_END && !loops.empty()) return refuse("a loop's body ending the program", i, lo);
                    const bool end_skipped = op == CF_EXEC_END && skipping(i);
                    if (!guard_of(here, i, lo)) return false;
                    // cond_pred_exec: its instructions run where p0 is its condition (bit 10).
                    const size_t first = out.steps.size();
                    if (!exec(lo, op == CF_COND_PRED_EXEC, (hi >> 10) & 1) || !skipped(first, i, lo)) return false;
                    if (end_skipped && !end_inside_skip(i, lo, limit)) return false;
                    if (op != CF_EXEC_END) next = std::move(here);
                } break;
                case CF_COND_EXEC:
                case CF_COND_EXEC_END:
                case CF_COND_EXEC_PRED_CLEAN:
                case CF_COND_EXEC_PRED_CLEAN_END: {
                    // On a boolean: its instructions run where the boolean is the value wanted; an
                    // _end ends the program only there (Xenia's notes, from the sequencer's
                    // specification), else the next instruction runs.
                    if ((hi >> 11) & 1) return refuse("an exec's absolute addressing mode", i, hi);
                    if ((op == CF_COND_EXEC_END || op == CF_COND_EXEC_PRED_CLEAN_END) && !loops.empty())
                        return refuse("a loop's body ending the program", i, lo);
                    // (Where the boolean ends it only for some draws, an else to the end would need the
                    // guard too: refused.)
                    if ((op == CF_COND_EXEC_END || op == CF_COND_EXEC_PRED_CLEAN_END) && skipping(i))
                        return refuse("a jump on the predicate over a conditional program end", i, lo);
                    const size_t first = out.steps.size();
                    if (!guard_of(both(here, literal), i, lo) || !exec(lo, false, false) || !skipped(first, i, lo)) return false;
                    next = op == CF_COND_EXEC_END || op == CF_COND_EXEC_PRED_CLEAN_END ? both(std::move(here), static_cast<u16>(literal ^ 1u)) : std::move(here);
                } break;
                case CF_COND_JMP: {
                    // To the instruction at bits 0-12: always (bit 13), on p0 (bit 14; where it is
                    // the condition, bit 10), else where the boolean is the value wanted.
                    const u32 to = lo & 0x1fff;
                    const bool always = (lo >> 13) & 1;
                    if (to <= i) {
                        // A do-while's end (its start pushed it): out where p0 is not the jump's condition.
                        if (loops.empty() || loops.back().id != DO_WHILE || loops.back().start + 1 != to || loops.back().skip != i + 1)
                            return refuse("a jump backwards to other than its do-while's start", i, lo);
                        const open_loop l = loops.back();
                        for (const skip &k : skips)
                            if (k.from < i && k.from > l.start) return refuse("a jump on the predicate over a do-while's end", i, lo);
                        step s;
                        s.what = step::kind::loop_end;
                        s.loop = DO_WHILE;
                        s.guard = l.guard;
                        s.loop_break = true;
                        s.condition = !((hi >> 10) & 1);
                        out.steps.push_back(s);
                        loops.pop_back();
                        next = std::move(here);
                        break;
                    }
                    if (to >= limit) return refuse("a jump past the shader's end", i, lo);
                    // Within a loop: to its loop_end at most (a continue), not out of it.
                    if (!loops.empty() && to >= loops.back().skip) return refuse("a jump out of a loop", i, lo);
                    // Out of a jump on p0's range: an else. Only where p0 is not that jump's condition
                    // is this one reached, so jumping always it skips the range's end to here for
                    // them: the steps there run where p0 is the condition (if, else, end on p0).
                    std::vector<skip> elses;
                    const bool on_p0 = !always && ((lo >> 14) & 1);
                    // The ranges it leaves. A jump on p0 out of another's range (Tomb Raider's pixel
                    // shaders): a range of its own past that one's end, its saved p0 neutral where
                    // that range's steps do not run (below), so that what follows its end runs there.
                    // An else whose skipped threads went to this jump's own target: nothing of it
                    // follows its end for them, so it asks nothing here.
                    std::vector<const skip *> left;
                    for (const skip &k : skips)
                        if (k.from < i && to > k.to && !on_p0 && k.target != to) left.push_back(&k);
                    if (!left.empty() && (!always || ((lo >> 14) & 1)))
                        return refuse("a jump out of a jump on the predicate's range", i, lo);
                    std::sort(left.begin(), left.end(), [](const skip *a, const skip *b) { return a->to < b->to; });
                    if (!left.empty()) {
                        // The innermost range's else: from its end to the next range's (several left
                        // at once: Far Cry 3's, a jump threaded through an inner else's end to the
                        // outer if's), or to the target. Past the next range's end, the steps run where
                        // either range was skipped, which one saved predicate cannot say: only where
                        // that range's own last instruction jumps to the same target (its else made
                        // there) is nothing of the inner one's left to run.
                        const skip &k = *left.front();
                        u32 end = to;
                        if (left.size() > 1) {
                            end = left[1]->to;
                            const u32 at = end - 1, q = (at / 2) * 3;
                            const u32 at_lo = (at & 1) ? (w[q + 1] >> 16) | (w[q + 2] << 16) : w[q];
                            const u32 at_hi = (at & 1) ? w[q + 2] >> 16 : w[q + 1] & 0xffff;
                            if (end <= k.to || ((at_hi >> 12) & 0xf) != CF_COND_JMP || !((at_lo >> 13) & 1) || (at_lo & 0x1fff) != to)
                                return refuse("a jump out of nested jumps on the predicate's ranges, the outer not ending in the same jump", i, lo);
                        }
                        for (const auto &[at, r] : jumps)
                            if (at > k.to && at < end) return refuse("a jump into a jump on the predicate's range", i, lo);
                        elses.push_back({k.to - 1, end, !k.condition, k.slot, to});
                    }
                    skips.insert(skips.end(), elses.begin(), elses.end());
                    if (!always && ((lo >> 14) & 1)) {
                        // Both ways may be taken: the reach goes on to both; the steps between run
                        // only where p0 is not the condition. A jump landing between: refused, but
                        // for the end of a jump on p0 whose range holds this one (its path skips
                        // this one's save, which keeps the neutral value there).
                        for (const auto &[at, r] : jumps)
                            if (at > i && at < to &&
                                std::none_of(skips.begin(), skips.end(), [&, at = at](const skip &k) { return k.from < i && k.to == at; }))
                                return refuse("a jump into a jump on the predicate's range", i, lo);
                        // p0 kept here: the steps jumped over may set it.
                        // A slot no open range uses (an else shares its jump's while open): a range
                        // passed is done with its slot (all its steps made).
                        u32 slot = 0;
                        // Sixteen at once (Red Dead Redemption's pixel shaders open nine; eight to 2026-12-10).
                        while (slot < 16 && std::any_of(skips.begin(), skips.end(), [&](const skip &k) { return k.slot == slot; })) ++slot;
                        if (slot == 16) return refuse("a seventeenth jump on the predicate open at once", i, lo);
                        saved_slots = std::max(saved_slots, slot + 1);
                        step save;
                        save.what = step::kind::save_predicate;
                        save.save = static_cast<u8>(slot);
                        // Inside other jumps' ranges: p0 kept only where their steps run, else the
                        // value at which this one's range runs.
                        save.neutral = ((hi >> 10) & 1) ? 0 : 1;
                        for (const skip &k : skips) {
                            if (k.from >= i) continue;
                            const u16 bit = static_cast<u16>(1u << k.slot), want = k.condition ? 0 : bit;
                            if ((save.saved & bit) && (save.saved_want & bit) != want) save.never = true;
                            save.saved |= bit;
                            save.saved_want = static_cast<u16>((save.saved_want & ~bit) | want);
                        }
                        // Kept everywhere, inside another's range too: the steps that read it carry
                        // that range's conditions as well.
                        out.steps.push_back(save);
                        skips.push_back({i, to, ((hi >> 10) & 1) != 0, static_cast<u8>(slot)});
                        reach &landing = jumps[to];
                        landing = either(std::move(landing), here);
                        next = std::move(here);
                        break;
                    }
                    reach &landing = jumps[to];
                    landing = either(std::move(landing), always ? here : both(here, literal));
                    if (!always) next = both(std::move(here), static_cast<u16>(literal ^ 1u));
                } break;
                case CF_LOOP_START: {
                    // The body: the instructions up to the loop_end just before `skip`, where the loop
                    // goes on to where its count is 0. Its steps run each iteration; the boolean
                    // constants reach them as they reach the loop_start.
                    const u32 skip = lo & 0x1fff;
                    if ((hi >> 11) & 1) return refuse("a loop's absolute addressing mode", i, hi);
                    if (loops.size() == 4) return refuse("a fifth nested loop", i, lo);
                    if (skip <= i + 1 || skip >= limit) return refuse("a loop's skip address", i, lo);
                    if (!loops.empty() && skip >= loops.back().skip) return refuse("a loop running past its enclosing loop's end", i, lo);
                    // Inside jumps on p0's ranges (Halo 3's vertex shaders): each must hold the whole loop;
                    // the loop runs where their saved predicates let its steps run (else none of its
                    // iterations), its body's steps carrying the same conditions.
                    for (const struct skip &k : skips)
                        if (k.from < i && k.to < skip) return refuse("a jump on the predicate into a loop's middle", i, lo);
                    for (const auto &[at, r] : jumps)
                        if (at > i && at < skip) return refuse("a jump into a loop", i, lo);
                    if (!guard_of(here, i, lo)) return false;
                    step s;
                    for (const struct skip &k : skips) {
                        if (k.from >= i) continue;
                        const u16 bit = static_cast<u16>(1u << k.slot), want = k.condition ? 0 : bit;
                        if ((s.saved & bit) && (s.saved_want & bit) != want) return refuse("a loop no path reaches", i, lo);
                        s.saved |= bit;
                        s.saved_want = static_cast<u16>((s.saved_want & ~bit) | want);
                    }
                    s.what = step::kind::loop_start;
                    s.guard = block_guard;
                    s.loop = static_cast<u8>((lo >> 16) & 0x1f);
                    s.repeat = (lo >> 13) & 1;
                    out.steps.push_back(s);
                    loops.push_back({i, skip, s.loop, s.guard});
                    reach &landing = jumps[skip];
                    landing = either(std::move(landing), here);
                    next = std::move(here);
                } break;
                case CF_LOOP_END: {
                    // Back to the body's first instruction while the count lasts; with a predicated
                    // break (bit 21), out where p0 is the condition (bit 10).
                    if (loops.empty()) return refuse("a loop_end outside a loop", i, lo);
                    const open_loop l = loops.back();
                    if ((hi >> 11) & 1) return refuse("a loop's absolute addressing mode", i, hi);
                    if ((lo & 0x1fff) != l.start + 1) return refuse("a loop_end back to other than its loop's first instruction", i, lo);
                    if (((lo >> 16) & 0x1f) != l.id) return refuse("a loop_end on another loop constant than its loop_start's", i, lo);
                    if (i + 1 != l.skip) return refuse("a loop whose skip address is not just after its loop_end", i, lo);
                    // A jump on p0 begun inside the loop may not run past its end (one begun before
                    // it holds the whole loop: loop_start).
                    for (const skip &k : skips)
                        if (k.from < i && k.from > l.start) return refuse("a jump on the predicate over a loop's end", i, lo);
                    step s;
                    s.what = step::kind::loop_end;
                    s.loop = l.id;
                    s.guard = l.guard; // its loop_start's: runs() keeps both or neither
                    s.loop_break = (lo >> 21) & 1;
                    s.condition = (hi >> 10) & 1;
                    if (s.loop_break)
                        report_unmodelled("xenos shader", "a loop's predicated break: per pixel (the chip breaks only once all 64 of a vector's pixels hold it)");
                    out.steps.push_back(s);
                    loops.pop_back();
                    next = std::move(here);
                } break;
                default: {
                    char what[64];
                    std::snprintf(what, sizeof what, "control flow %s", CF_NAMES[op]);
                    return refuse(what, i, lo);
                }
            }
        }
        if (!loops.empty()) return refuse("a loop with no loop_end", loops.back().start, 0);
        if (next == NEVER && jumps.empty()) return true;
        std::snprintf(why, why_size, "Xenos shader (%s): no exec_end in its %zu words", pixel ? "pixel" : "vertex", w.size());
        return false;
    }
};

} // namespace

u32 vector_sources(u32 op) {
    switch (op) {
        case V_FRC: case V_TRUNC: case V_FLOOR: case V_MAX4: return 1;
        case V_ADD: case V_MUL: case V_MAX: case V_MIN: case V_SEQ: case V_SGT: case V_SGE: case V_SNE: case V_DP4:
        case V_DP3: case 18: case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 27: case V_DST: case V_MAXA: return 2;
        case V_MAD: case V_CND_EQ: case V_CND_GE: case V_CND_GT: case V_DP2ADD: return 3;
        default: return 0;
    }
}

int scalar_operands(u32 op) {
    // Xenia's kAluScalarOpcodeInfos: one operand (W), two components (W, X), the constant
    // operations.
    static constexpr i8 operands[S_COUNT] = {
        2, 1, 2, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 1,     // 0-26
        1, 1, 1, 1, 1, 1, 0, 1,                                                             // 27-34 predicates
        1, 1, 1, 1, 1,                                                                      // 35-39 kills
        1, -1, 3, 3, 3, 3, 3, 3, 1, 1, 0,                                                   // 40-50
    };
    return op < S_COUNT ? operands[op] : -1;
}

bool exports_in_loop(const program &p) {
    u32 depth = 0;
    for (const auto &st : p.steps) {
        if (st.what == step::kind::loop_start) ++depth;
        else if (st.what == step::kind::loop_end) depth -= depth != 0;
        else if (depth && (st.what == step::kind::export_end || (st.what == step::kind::alu && st.op.exporting && st.op.vector_dest >= 32 && st.op.vector_dest < 62)))
            return true;
    }
    return false;
}

u64 guards_met(const program &p, std::span<const u32, BOOL_COUNT> bools) {
    u64 met = 0;
    for (size_t n = 0; n < p.guards.size(); ++n)
        for (const auto &t : p.guards[n].terms) {
            bool all = true;
            for (const u16 l : t) all = all && ((bools[(l >> 1) / 32] >> ((l >> 1) % 32)) & 1) == (l & 1u);
            if (all) {
                met |= u64{1} << n;
                break;
            }
        }
    return met;
}

namespace {
// A vertex fetch's table entry: false for a format it has none for. Words 0: its offset; 1: stride (bits 0-7), slot (8-14), the index
// rounded (15), signed (16), half floats (17), floats (18), a word a component (19), half a word (20), not normalised (21); 2 and 3:
// how far each component's bits are shifted left and then right, five bits each, and in 2 from bit 20 on where each of the register's
// comes from (0-3 a component, 4 zero, 5 one, 7 kept); 4-7: what each is divided by.
bool table_entry(const vertex_fetch &f, std::array<u32, 8> &out) {
    struct layout {
        u32 format, count;
        std::array<u8, 4> bits, low;
        u32 how;
    };
    constexpr u32 HALVES = 1u << 17, FLOATS = 1u << 18, WORDS = 1u << 19, HALF_WORDS = 1u << 20;
    static constexpr layout layouts[] = {
        {36, 1, {32, 32, 32, 32}, {}, FLOATS | WORDS}, {37, 2, {32, 32, 32, 32}, {}, FLOATS | WORDS}, {57, 3, {32, 32, 32, 32}, {}, FLOATS | WORDS},
        {38, 4, {32, 32, 32, 32}, {}, FLOATS | WORDS}, {33, 1, {32, 32, 32, 32}, {}, WORDS},          {34, 2, {32, 32, 32, 32}, {}, WORDS},
        {35, 4, {32, 32, 32, 32}, {}, WORDS},          {6, 4, {8, 8, 8, 8}, {0, 8, 16, 24}, 0},       {7, 4, {10, 10, 10, 2}, {0, 10, 20, 30}, 0},
        {16, 3, {11, 11, 10, 1}, {0, 11, 22, 0}, 0},   {17, 3, {10, 11, 11, 1}, {0, 10, 21, 0}, 0},   {25, 2, {16, 16, 16, 16}, {0, 16, 0, 16}, HALF_WORDS},
        {26, 4, {16, 16, 16, 16}, {0, 16, 0, 16}, HALF_WORDS}, {31, 2, {16, 16, 16, 16}, {0, 16, 0, 16}, HALVES | HALF_WORDS},
        {32, 4, {16, 16, 16, 16}, {0, 16, 0, 16}, HALVES | HALF_WORDS},
    };
    const auto l = std::find_if(std::begin(layouts), std::end(layouts), [&](const layout &x) { return x.format == f.format; });
    if (l == std::end(layouts) || f.exp_adjust || f.stride > 0xff || f.slot > 0x7f) return false;
    out = {f.offset, f.stride | f.slot << 8 | u32{f.index_rounded} << 15 | u32{f.is_signed} << 16 | l->how | u32{f.integer} << 21, 0, 0, 0, 0, 0, 0};
    for (u32 c = 0; c < 4; ++c) {
        const u32 bits = l->bits[c], from = f.dst_swizzle[c];
        out[2] |= (32 - bits - l->low[c]) << (5 * c) | (from >= 4 || from < l->count ? from : from == 3 ? u32{ONE} : u32{ZERO}) << (20 + 3 * c);
        out[3] |= (32 - bits) << (5 * c);
        const u64 most = (u64{1} << (f.is_signed ? bits - 1 : bits)) - 1;
        out[4 + c] = std::bit_cast<u32>(f.integer || !most ? 1.0f : static_cast<float>(most));
    }
    return true;
}
} // namespace

// The step behind the furthest block run of a program's control flow (two instructions of 48 bits in three words, up to the
// first run's address): where its code ends. 0: no run.
static size_t runs_end(std::span<const u32> words) {
    size_t flow = words.size() / 3, end = 0;
    for (size_t t = 0; t < flow; ++t) {
        const u32 a = words[3 * t], b = words[3 * t + 1], c = words[3 * t + 2];
        for (const u64 cf : {a | u64{b & 0xffff} << 32, (b >> 16) | u64{c} << 16}) {
            const u32 op = (cf >> 44) & 15;
            if ((op >= 1 && op <= 6) || op == 13 || op == 14) flow = std::min<size_t>(flow, cf & 0xfff), end = std::max<size_t>(end, (cf & 0xfff) + ((cf >> 12) & 7));
        }
    }
    return end;
}

// What Direct3D leaves of a step it takes out of a bound program.
static bool step_of_nothing(const u32 *d) { return d[0] == 0xc8000000u && !d[1] && d[2] == 0x02000000u; }

bool open_layout_fits(std::span<const u32> words, const open_layout &bound, std::span<const u32> source) {
    if (words.size() != source.size() || !bound.coarse) return false;
    std::array<u8, 16> number;
    number.fill(0xfe); // (not met yet)
    for (size_t place = 0; place < bound.out_at.size(); ++place) {
        const size_t at = 3 * size_t{bound.out_at[place]};
        if (at + 3 > words.size()) return false;
        const u8 kept = bound.outs[place];
        // A step of nothing in the source is one in the bound program too.
        if (step_of_nothing(&source[at])) {
            if (kept != open_layout::NONE) return false;
            continue;
        }
        const u32 of = source[at] & 0x3f;
        if (!((source[at] >> 15) & 1) || of >= 16) return false;
        if (kept != open_layout::NONE && ((source[at] ^ words[at]) & ~0x3fu || source[at + 1] != words[at + 1] || source[at + 2] != words[at + 2])) return false;
        if (number[of] == 0xfe) number[of] = kept;
        else if (number[of] != kept) return false;
    }
    // (Two of the source's under one number: not Direct3D's doing.)
    for (u32 a = 0; a < 16; ++a)
        for (u32 b = a + 1; b < 16; ++b)
            if (number[a] < 16 && number[a] == number[b]) return false;
    return true;
}

open_layout open_layout_of(std::span<const u32> words, const program &p) {
    open_layout out;
    if (p.pixel || p.memory_export) return out.why_not = "a pixel program, or one that writes memory", out;
    // The fetches by where they stand, each of one step.
    std::map<u16, u16> fetches;
    for (size_t n = 0; n < p.steps.size(); ++n)
        if (p.steps[n].what == step::kind::vertex_fetch && !fetches.try_emplace(p.steps[n].vfetch.at, static_cast<u16>(n)).second) return out.why_not = "a fetch in two steps", out;
    if (fetches.size() > open_layout::FETCHES) return out.why_not = "more fetches than the table holds", out;
    out.fetches = static_cast<u32>(fetches.size());
    out.group_of.assign(p.steps.size(), open_layout::NONE);
    std::vector<u32> rest(words.begin(), words.end());
    std::vector<std::array<u32, 8>> table(fetches.size());
    bool bound = true;
    u8 rank = 0;
    for (auto first = fetches.begin(); first != fetches.end();) {
        struct one {
            u16 at, step;
            u8 depth;
        };
        std::vector<one> run;
        for (auto it = first; it != fetches.end() && it->first == first->first + run.size() && it->second == first->second + run.size(); ++it) run.push_back({it->first, it->second, 0});
        std::advance(first, run.size());
        const step &s = p.steps[run.front().step];
        // How many fetches of the run lead to one's index: 0 where no other loads it before (one may after: a program loads the
        // register its indices are in last).
        std::array<std::array<u8, 4>, 64> depth{};
        for (one &f : run) {
            const step &t = p.steps[f.step];
            if (t.guard != s.guard || t.predicated != s.predicated || t.condition != s.condition || t.saved != s.saved || t.saved_want != s.saved_want)
                return out.why_not = "fetches side by side under different conditions", out;
            f.depth = depth[t.vfetch.src_reg & 63][t.vfetch.src_component & 3];
            for (u32 c = 0; c < 4; ++c)
                if (t.vfetch.dst_swizzle[c] != KEEP && std::exchange(depth[t.vfetch.dst_reg & 63][c], static_cast<u8>(f.depth + 1)))
                    return out.why_not = "two fetches side by side into one component", out;
        }
        std::vector<one> ranked = run;
        std::stable_sort(ranked.begin(), ranked.end(), [&](const one &a, const one &b) {
            return std::pair(a.depth, p.steps[a.step].vfetch.dst_reg) < std::pair(b.depth, p.steps[b.step].vfetch.dst_reg);
        });
        const u8 run_first = static_cast<u8>(out.groups.size());
        for (size_t n = 0; n < ranked.size(); ++n, ++rank) {
            const vertex_fetch &f = p.steps[ranked[n].step].vfetch;
            if (!n || ranked[n].depth != ranked[n - 1].depth) out.groups.push_back({.first = rank, .goes_on = n != 0});
            open_layout::group &g = out.groups.back();
            const std::pair<u8, u8> source{static_cast<u8>(f.src_reg), static_cast<u8>(f.src_component)};
            const u32 k = static_cast<u32>(std::find(g.source.begin(), g.source.begin() + g.sources, source) - g.source.begin());
            if (k == open_layout::INDICES) return out.why_not = "indices of more registers than four", out;
            if (k == g.sources) g.source[g.sources++] = source;
            g.steps.push_back(ranked[n].step), ++g.count;
            out.group_of[ranked[n].step] = run_first;
            if (bound && !table_entry(f, table[rank])) bound = false, out.why_not = "a format with no table entry";
            table[rank][1] |= k << 22;
            if (g.count > 63) return out.why_not = "more fetches side by side than a table entry counts", out;
            table[g.first][1] = (table[g.first][1] & ~(63u << 24)) | u32{g.count} << 24;
            // In the place of the run's n-th instruction: what a fetch keeps as it is bound.
            const size_t at = 3 * size_t{run[n].at};
            if (at + 3 > rest.size()) return out.why_not = "past the program's end", out;
            const size_t from = 3 * size_t{ranked[n].at};
            rest[at] = 0x80000000u | f.dst_reg | f.src_reg << 8 | f.src_component << 16 | u32{ranked[n].depth} << 24;
            rest[at + 1] = (words[from + 1] >> 31) | (words[from + 2] >> 31) << 1, rest[at + 2] = 0;
        }
    }
    // A step behind the last block run that begins 4E4A0000 holds two words that say which program this is (Red Dead
    // Redemption's): Direct3D writes others as it binds one. No run reaches it, so it is no part of what the program does.
    if (const size_t last = words.size() / 3; last && words[3 * (last - 1)] == 0x4e4a0000u && runs_end(words) == last - 1)
        rest[3 * (last - 1) + 1] = rest[3 * (last - 1) + 2] = 0;
    // The steps that write an interpolator, and the steps of nothing: their places, in the instructions' order.
    out.outs.fill(open_layout::NONE);
    out.out_of.assign(p.steps.size(), open_layout::NONE);
    std::map<u16, u8> opens; // by instruction: the interpolator, or NONE
    for (const step &s : p.steps) {
        if (s.what != step::kind::alu || 3 * size_t{s.op.at} + 3 > words.size()) continue;
        const bool nothing = step_of_nothing(&words[3 * size_t{s.op.at}]);
        if (nothing || (s.op.exporting && s.op.vector_dest < 16)) opens[s.op.at] = nothing ? open_layout::NONE : static_cast<u8>(s.op.vector_dest);
    }
    if (opens.size() > open_layout::OUTS) return out.why_not = "more steps that write interpolators than the table holds", out;
    for (const auto &[at, to] : opens) out.outs[out.out_at.size()] = to, out.out_at.push_back(at);
    for (size_t n = 0; n < p.steps.size(); ++n)
        if (const step &s = p.steps[n]; s.what == step::kind::alu)
            if (const auto open = opens.find(s.op.at); open != opens.end()) out.out_of[n] = static_cast<u8>(std::distance(opens.begin(), open));
    u64 h = 0xcbf29ce484222325ull ^ 0x6f70656eu;
    for (const u32 w : rest) h = (h ^ w) * 0x100000001b3ull;
    out.hash = h ? h : 1;
    if (!opens.empty()) {
        for (const u16 at : out.out_at) rest[3 * size_t{at}] = 0x80000002u, rest[3 * size_t{at} + 1] = rest[3 * size_t{at} + 2] = 0;
        u64 c = 0xcbf29ce484222325ull ^ 0x6f757473u;
        for (const u32 w : rest) c = (c ^ w) * 0x100000001b3ull;
        out.coarse = c ? c : 1;
    }
    out.bound = bound;
    if (bound) out.table = std::move(table);
    return out;
}

bool parse(std::span<const u32> words, bool pixel, program &out, char *why, size_t why_size) {
    parser p{words, pixel, out, why, why_size};
    return p.run();
}

namespace {
// Operation names (Xenia's AluVectorOpcode and AluScalarOpcode numbering).
constexpr const char *VECTOR_NAMES[32] = {"add", "mul", "max", "min", "seq", "sgt", "sge", "sne", "frc", "trunc", "floor",
                                          "mad", "cndeq", "cndge", "cndgt", "dp4", "dp3", "dp2add", "cube", "max4",
                                          "setp_eq_push", "setp_ne_push", "setp_gt_push", "setp_ge_push", "kill_eq", "kill_gt",
                                          "kill_ge", "kill_ne", "dst", "maxa", "v30", "v31"};
constexpr const char *SCALAR_NAMES[64] = {
    "adds", "adds_prev", "muls", "muls_prev", "muls_prev2", "maxs", "mins", "seqs", "sgts", "sges", "snes", "frcs", "truncs",
    "floors", "exp", "logc", "log", "rcpc", "rcpf", "rcp", "rsqc", "rsqf", "rsq", "maxas", "maxasf", "subs", "subs_prev",
    "setp_eq", "setp_ne", "setp_gt", "setp_ge", "setp_inv", "setp_pop", "setp_clr", "setp_rstr", "kills_eq", "kills_gt",
    "kills_ge", "kills_ne", "kills_one", "sqrt", "s41", "mulsc0", "mulsc1", "addsc0", "addsc1", "subsc0", "subsc1", "sin", "cos",
    "retain_prev", "s51", "s52", "s53", "s54", "s55", "s56", "s57", "s58", "s59", "s60", "s61", "s62", "s63"};
constexpr char LANE[] = "xyzw01?_";

std::string mask_text(u32 mask) {
    std::string s;
    for (u32 i = 0; i < 4; ++i)
        if ((mask >> i) & 1) s += LANE[i];
    return s.empty() ? "_" : s;
}
std::string dest_text(u32 reg, bool exporting, bool pixel) {
    char t[16];
    if (!exporting) std::snprintf(t, sizeof t, "r%u", reg);
    else if (pixel) {
        if (reg < 4) std::snprintf(t, sizeof t, "oC%u", reg);
        else if (reg == 61) std::snprintf(t, sizeof t, "oDepth");
        else std::snprintf(t, sizeof t, "export%u", reg);
    } else if (reg == 62) std::snprintf(t, sizeof t, "oPos");
    else if (reg == 63) std::snprintf(t, sizeof t, "oPts");
    else if (reg < 16) std::snprintf(t, sizeof t, "o%u", reg);
    else if (reg == 32) std::snprintf(t, sizeof t, "eA");
    else if (reg >= 33 && reg < 38) std::snprintf(t, sizeof t, "eM%u", reg - 33);
    else std::snprintf(t, sizeof t, "export%u", reg);
    return t;
}
std::string source_text(const alu::source &s, int lanes, std::vector<u32> *constants) {
    std::string t;
    if (s.negate) t += '-';
    if (s.absolute) t += '|';
    char r[32];
    if (s.temporary) std::snprintf(r, sizeof r, "r%u", s.index);
    else {
        if (constants) constants->push_back(s.index);
        if (s.relative) std::snprintf(r, sizeof r, "c[%u+%s]", s.index, s.loop_relative ? "aL" : "a0");
        else std::snprintf(r, sizeof r, "c%u", s.index);
    }
    t += r;
    if (lanes == 1) {
        t += '.';
        t += LANE[s.component & 3];
    } else if (s.swizzle != std::array<u8, 4>{0, 1, 2, 3}) {
        t += '.';
        for (u32 i = 0; i < 4; ++i) t += LANE[s.swizzle[i] & 3];
    }
    if (s.absolute) t += '|';
    return t;
}
std::string fetch_swizzle(const std::array<u8, 4> &d) {
    std::string s;
    for (u8 v : d) s += v < 4 ? LANE[v] : v == ZERO ? '0' : v == ONE ? '1' : v == KEEP ? '_' : '?';
    return s;
}
} // namespace

std::string listing(const program &p, u64 met, std::vector<u32> *constants) {
    std::string out;
    char line[512];
    int depth = 0;
    for (size_t n = 0; n < p.steps.size(); ++n) {
        const step &s = p.steps[n];
        std::string pre;
        if (s.guard >= 0) {
            std::snprintf(line, sizeof line, "[g%d%s] ", s.guard, runs(s, met) ? "" : " not met");
            pre += line;
        }
        if (s.predicated) pre += s.condition ? "(p0) " : "(!p0) ";
        if (s.saved) {
            std::snprintf(line, sizeof line, "(saved %x=%x) ", s.saved, s.saved_want);
            pre += line;
        }
        const std::string indent(static_cast<size_t>(2 * depth), ' ');
        switch (s.what) {
            case step::kind::vertex_fetch: {
                const auto &f = s.vfetch;
                std::snprintf(line, sizeof line, "%3zu  %s%svfetch r%u.%s, r%u.%c, vf%u (format %u, +%u dwords, stride %u%s%s%s, exp %d)\n", n,
                              indent.c_str(), pre.c_str(), f.dst_reg, fetch_swizzle(f.dst_swizzle).c_str(), f.src_reg, LANE[f.src_component & 3],
                              f.slot, f.format, f.offset, f.stride, f.is_signed ? ", signed" : "", f.integer ? ", integer" : "",
                              f.index_rounded ? ", rounded" : "", f.exp_adjust);
                break;
            }
            case step::kind::texture_fetch: {
                const auto &f = s.tfetch;
                static constexpr const char *DIM[] = {"1D", "2D", "3D", "Cube"};
                static constexpr const char *QUERY[] = {"tfetch", "getCompTexLOD", "getWeights", "getGradients", "setGradientH", "setGradientV", "setTexLOD"};
                std::string src;
                for (u32 i = 0; i < 3; ++i) src += LANE[f.src_swizzle[i] & 3];
                std::snprintf(line, sizeof line, "%3zu  %s%s%s%s r%u.%s, r%u.%s, tf%u%s%s%s%s offset (%d,%d,%d)\n", n, indent.c_str(), pre.c_str(),
                              f.query < 7 ? QUERY[f.query] : "fetch?", DIM[f.dimension & 3], f.dst_reg, fetch_swizzle(f.dst_swizzle).c_str(),
                              f.src_reg, src.c_str(), f.slot, f.denormalized ? " unnormalized" : "", f.explicit_lod ? " explicit LOD" : "",
                              f.register_lod ? " register LOD" : "", f.register_gradients ? " register gradients" : "", f.offset[0], f.offset[1],
                              f.offset[2]);
                if (f.lod_bias) {
                    out += line;
                    out.pop_back();
                    std::snprintf(line, sizeof line, ", LOD bias %d/16\n", f.lod_bias);
                }
                break;
            }
            case step::kind::alu: {
                const alu &a = s.op;
                const u32 vsrc = vector_sources(a.vector_op);
                std::string v, sc;
                // The vector half: written where its mask is (or a kill or a predicate set), else nothing.
                if (a.vector_mask || vector_kills(a.vector_op) || vector_sets_predicate(a.vector_op) || a.vector_op == V_MAXA) {
                    v = std::string(VECTOR_NAMES[a.vector_op & 31]) + (a.vector_clamp ? "_sat " : " ") +
                        dest_text(a.vector_dest, a.exporting, p.pixel) + "." + mask_text(a.vector_mask);
                    for (u32 i = 0; i < vsrc; ++i) v += ", " + source_text(a.src[i], 4, constants);
                }
                if (a.scalar_op != S_RETAIN_PREV || a.scalar_mask) {
                    // Exporting, both halves go to the vector's destination (the scalar's own field unused).
                    sc = std::string(SCALAR_NAMES[a.scalar_op & 63]) + (a.scalar_clamp ? "_sat " : " ") +
                         dest_text(a.exporting ? a.vector_dest : a.scalar_dest, a.exporting, p.pixel) + "." + mask_text(a.scalar_mask);
                    if (a.scalar_operands >= 1) sc += ", " + source_text(a.scalar_a, 1, constants);
                    if (a.scalar_operands >= 2) sc += ", " + source_text(a.scalar_b, 1, constants);
                }
                if (v.empty() && sc.empty()) v = "nop";
                char fields[48] = "";
                if (a.exporting && test_env("XBOX360_LISTING_EXPORT_FIELDS"))
                    std::snprintf(fields, sizeof fields, "  {vector dest %u mask %x, scalar dest %u mask %x}", a.vector_dest, a.vector_mask, a.scalar_dest, a.scalar_mask);
                std::snprintf(line, sizeof line, "%3zu  %s%s%s%s%s%s%s\n", n, indent.c_str(), pre.c_str(), v.c_str(), (!v.empty() && !sc.empty()) ? "  +  " : "",
                              sc.c_str(), a.export_zero ? "  (export: other lanes 0)" : "", fields);
                break;
            }
            case step::kind::export_end: std::snprintf(line, sizeof line, "%3zu  %s%smemory export\n", n, indent.c_str(), pre.c_str()); break;
            case step::kind::save_predicate:
                std::snprintf(line, sizeof line, "%3zu  %s%ssave p0 -> slot %u%s\n", n, indent.c_str(), pre.c_str(), s.save, s.never ? " (never reached)" : "");
                break;
            case step::kind::loop_start:
                std::snprintf(line, sizeof line, "%3zu  %s%sloop i%u%s {\n", n, indent.c_str(), pre.c_str(), s.loop, s.repeat ? " (repeat)" : "");
                ++depth;
                break;
            case step::kind::loop_end:
                depth = std::max(0, depth - 1);
                std::snprintf(line, sizeof line, "%3zu  %s%s} %s\n", n, std::string(static_cast<size_t>(2 * depth), ' ').c_str(), pre.c_str(),
                              s.loop_break ? (s.condition ? "break if p0" : "break if !p0") : "");
                break;
        }
        out += line;
    }
    if (constants) {
        std::sort(constants->begin(), constants->end());
        constants->erase(std::unique(constants->begin(), constants->end()), constants->end());
    }
    return out;
}

} // namespace XBOX360::XENOS::UCODE
