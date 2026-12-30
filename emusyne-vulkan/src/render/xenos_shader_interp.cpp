#include "xenos_shader_interp.h"

#include <algorithm>
#include <array>
#include <bit>

namespace UCODE = XBOX360::XENOS::UCODE;

namespace xenos_interpreter {
namespace {

// The operations as the interpreter numbers them: the most used first, few tests from the top of a tree (a count over 406 programs
// of Far Cry 3: multiply, multiply-add, add, dot products and max are 92 of 100 vector operations). maxa is max with a0 set.
constexpr std::array<u8, UCODE::V_COUNT> VECTOR_NUMBER{
    2, 0, 3, 9, 13, 8, 7, 14, 15, 16, 17, 1, 10, 11, 12, 5, 4, 6, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 3};
// Those that differ in where their second operand comes from are one: a constant's, or the previous result (PREVIOUS).
constexpr std::array<u8, UCODE::S_COUNT> SCALAR_NUMBER{
    2, 2, 1, 1, 12, 0, 11, 13, 9, 8, 14, 15, 16, 17, 7, 18, 10, 19, 20, 6, 21, 22, 4, 0, 0, 3, 3, 25, 26, 27, 28, 29, 30, 31, 32,
    33, 34, 35, 36, 37, 5, 63, 1, 1, 2, 2, 3, 3, 23, 24, 63};
constexpr bool previous_operand(u32 op) { return op == 1 || op == 3 || op == 26; } // adds_prev, muls_prev, subs_prev

// The registers a program uses of its own, and what it writes. The interpreter's rare half: 3D and cube textures, explicit
// gradients, a pixel shader's vertex fetches.
struct uses {
    u32 registers{}, written{};
    bool rare{};
    void touch(u32 r) { registers = std::max(registers, r + 1); }
};

// An ALU source without its swizzle: temporary | index << 1 | negate << 10 | absolute << 11 | relative << 12 | relative to aL << 13.
bool source(const UCODE::alu::source &s, bool pixel, u32 first, u32 &out, std::string &why) {
    u32 index = s.index;
    if (s.temporary) {
        if (index >= 64) {
            why = "a temporary past r63";
            return false;
        }
        index += first;
    } else {
        index += pixel ? 256u : 0u;
        if (index >= 512) {
            why = "a float constant past the stage's 256";
            return false;
        }
    }
    out = (s.temporary ? 1u : 0u) | index << 1 | (s.negate ? 1u : 0u) << 10 | (s.absolute ? 1u : 0u) << 11 |
          (!s.temporary && s.relative ? 1u : 0u) << 12 | (!s.temporary && s.loop_relative ? 1u : 0u) << 13;
    return true;
}

// A vector source's swizzle (xi_source: bits 14-21, 22-23 its kind) of which the operation needs the components in `needed`: kept
// in place, one for all, or any other order.
u32 swizzle(const UCODE::alu::source &s, u32 needed) {
    bool in_place = true, one = true;
    int only = -1;
    for (u32 c = 0; c < 4; ++c) {
        if (!(needed >> c & 1)) continue;
        const int from = s.swizzle[c] & 3;
        in_place &= from == static_cast<int>(c);
        one &= only < 0 || only == from;
        if (only < 0) only = from;
    }
    if (in_place) return 0u << 14 | 1u << 16 | 2u << 18 | 3u << 20;
    if (one) return static_cast<u32>(only) * 0x55u << 14 | 1u << 22;
    return (s.swizzle[0] & 3u) << 14 | (s.swizzle[1] & 3u) << 16 | (s.swizzle[2] & 3u) << 18 | (s.swizzle[3] & 3u) << 20 | 2u << 22;
}
u32 components_needed(u32 op, u32 source, u32 mask) {
    switch (op) {
        case UCODE::V_DP3: return 7;
        case UCODE::V_DP2ADD: return source < 2 ? 3 : 1;
        case UCODE::V_DP4: case UCODE::V_MAX4: case UCODE::V_DST: case UCODE::V_MAXA: case 18: return 15; // (18: cube)
        default: return !mask || UCODE::vector_kills(op) || UCODE::vector_sets_predicate(op) ? 15 : mask;
    }
}

// An export's output (the translator's output_of): a pixel shader's colours 0-3, its depth 4; a vertex shader's position 0, its
// interpolators from 1, export 63 17. -1: none.
int output_of(u32 dest, bool pixel) {
    if (pixel) return dest == 61 ? 4 : dest < 4 ? static_cast<int>(dest) : -1;
    return dest == 62 ? 0 : dest == 63 ? 17 : dest < 16 ? static_cast<int>(1 + dest) : -1;
}

u32 selectors(const std::array<u8, 4> &select) {
    return (select[0] & 7u) | (select[1] & 7u) << 3 | (select[2] & 7u) << 6 | (select[3] & 7u) << 9;
}

} // namespace

u32 weight(const UCODE::program &program, const u32 *loops) {
    u64 total = 0, times = 1;
    std::vector<u64> outer;
    for (const auto &st : program.steps) {
        total += times;
        if (st.what == UCODE::step::kind::loop_start) {
            outer.push_back(times);
            if (st.loop == UCODE::DO_WHILE) times = std::min<u64>(times * DO_WHILE_TURNS, 256);
            else if (loops) times = std::min<u64>(times * (loops[st.loop % UCODE::LOOP_COUNT] & 0xff), 65536);
        } else if (st.what == UCODE::step::kind::loop_end && !outer.empty()) times = outer.back(), outer.pop_back();
    }
    return static_cast<u32>(std::min<u64>(total, ~0u));
}

bool encode(const UCODE::program &program, std::vector<u32> &out, shape &made, std::string &why) {
    const bool pixel = program.pixel;
    const size_t first = out.size();
    // Each loop_start's loop_end, and the nesting no deeper than the interpreter's stack.
    std::vector<u32> loop_end(program.steps.size(), 0);
    {
        std::vector<u32> open;
        for (u32 n = 0; n < program.steps.size(); ++n) {
            const auto &st = program.steps[n];
            if (st.what == UCODE::step::kind::loop_start) {
                open.push_back(n);
                if (open.size() > MAX_LOOPS) {
                    why = "loops nested deeper than the interpreter's four";
                    return false;
                }
            } else if (st.what == UCODE::step::kind::loop_end) {
                if (open.empty()) {
                    why = "a loop's end with no start";
                    return false;
                }
                loop_end[open.back()] = n;
                open.pop_back();
            }
        }
        if (!open.empty()) {
            why = "a loop with no end";
            return false;
        }
    }
    // What it uses, then where its exports go (shape).
    uses used;
    for (const auto &st : program.steps) {
        if (st.what == UCODE::step::kind::vertex_fetch) used.touch(st.vfetch.src_reg), used.touch(st.vfetch.dst_reg), used.rare |= pixel;
        else if (st.what == UCODE::step::kind::texture_fetch) {
            const auto &f = st.tfetch;
            used.touch(f.src_reg);
            if (f.query < 4) used.touch(f.dst_reg);
            used.rare |= f.query == 1 || f.query == 3 || f.query == 4 || f.query == 5 || f.register_gradients || f.dimension > 1;
        } else if (st.what == UCODE::step::kind::alu) {
            const auto &a = st.op;
            const auto read = [&](const UCODE::alu::source &from) { if (from.temporary) used.touch(from.index); };
            for (u32 k = 0; k < UCODE::vector_sources(a.vector_op) && k < 3; ++k) read(a.src[k]);
            if (a.scalar_op != UCODE::S_RETAIN_PREV) {
                if (UCODE::scalar_operands(a.scalar_op) >= 1) read(a.scalar_a);
                if (UCODE::scalar_operands(a.scalar_op) >= 2) read(a.scalar_b);
            }
            if (a.exporting) {
                if (const int o = output_of(a.vector_dest, pixel); o >= 0) used.written |= 1u << o;
            } else {
                if (a.vector_mask) used.touch(a.vector_dest);
                if (a.scalar_mask) used.touch(a.scalar_dest);
            }
        }
    }
    std::array<u32, 32> export_at{};
    made = {};
    made.registers = used.registers;
    if (pixel) {
        for (u32 o = 0; o < 5; ++o) export_at[o] = o;
        made.first = used.written <= 1 ? 1 : used.written >> 4 & 1 ? 5 : 4;
    } else {
        const u32 interpolators = std::bit_width(used.written >> 1 & 0xffffu);
        for (u32 o = 0; o <= interpolators; ++o) export_at[o] = o;
        const u32 last = 1 + interpolators, size_at = used.written >> 17 & 1 ? last : 0;
        export_at[17] = size_at;
        made.first = last + (size_at ? 1 : 0);
        made.exports = made.first | interpolators << 6 | size_at << 12;
    }
    const u32 total = made.first + std::max(used.registers, 1u);
    if (total > REGISTERS[ANY]) {
        why = "more registers, its exports with them, than the interpreter's 64";
        return false;
    }
    made.fits = used.rare ? ANY : total <= REGISTERS[SMALL] ? SMALL : total <= REGISTERS[MIDDLE] ? MIDDLE : ANY;
    out.reserve(first + program.steps.size() * STEP_WORDS);
    for (u32 n = 0; n < program.steps.size(); ++n) {
        const auto &st = program.steps[n];
        std::array<u32, STEP_WORDS> w{};
        const u32 guard = st.guard < 0 ? 0u : static_cast<u32>(st.guard) + (pixel ? 64u : 0u) + 1u;
        if (st.guard >= 64) {
            why = "a guard past the 64 a stage has";
            return false;
        }
        w[0] = static_cast<u32>(st.what) | (st.predicated ? 1u : 0u) << 3 | (st.condition ? 1u : 0u) << 4 | (st.never ? 1u : 0u) << 5 |
               (st.neutral ? 1u : 0u) << 6 | (st.repeat ? 1u : 0u) << 7 | (st.loop_break ? 1u : 0u) << 8 | (st.save & 15u) << 9 |
               (st.loop & 31u) << 13 | guard << 18;
        if (st.what == UCODE::step::kind::loop_start && st.loop == UCODE::DO_WHILE) w[0] |= 1u << 26;
        w[1] = st.saved | static_cast<u32>(st.saved_want) << 16;
        switch (st.what) {
            case UCODE::step::kind::loop_start: w[2] = loop_end[n]; break;
            case UCODE::step::kind::vertex_fetch: {
                const auto &f = st.vfetch;
                if (f.src_reg >= 64 || f.dst_reg >= 64 || f.slot >= 96 || f.format >= 64) {
                    why = "a vertex fetch's register, slot or format out of range";
                    return false;
                }
                const u32 flags = (f.index_rounded ? 1u : 0u) | (f.is_signed ? 2u : 0u) | (f.integer ? 4u : 0u);
                w[2] = (f.src_reg + made.first) | (f.src_component & 3u) << 6 | (f.dst_reg + made.first) << 8 | selectors(f.dst_swizzle) << 14 | flags << 26;
                w[3] = f.slot | f.format << 8;
                w[4] = f.offset;
                w[5] = f.stride;
            } break;
            case UCODE::step::kind::texture_fetch: {
                const auto &f = st.tfetch;
                if (f.src_reg >= 64 || f.dst_reg >= 64 || f.slot >= 32 || f.query > 6) {
                    why = "a texture fetch's register, slot or kind out of range";
                    return false;
                }
                w[2] = (f.src_reg + made.first) | (f.src_swizzle[0] & 3u) << 6 | (f.src_swizzle[1] & 3u) << 8 | (f.src_swizzle[2] & 3u) << 10 |
                       (f.query < 4 ? f.dst_reg + made.first : 0u) << 12 |
                       selectors(f.dst_swizzle) << 18 | (f.dimension & 3u) << 30;
                w[3] = f.slot | (f.denormalized ? 1u : 0u) << 5 | static_cast<u32>(f.query) << 6 | (f.explicit_lod ? 1u : 0u) << 9 |
                       (f.register_lod ? 1u : 0u) << 10 | (f.register_gradients ? 1u : 0u) << 11 | (static_cast<u32>(static_cast<u8>(f.lod_bias)) << 12);
                w[4] = static_cast<u8>(f.offset[0]) | static_cast<u32>(static_cast<u8>(f.offset[1])) << 8 |
                       static_cast<u32>(static_cast<u8>(f.offset[2])) << 16;
            } break;
            case UCODE::step::kind::alu: {
                const auto &a = st.op;
                if (a.vector_op >= UCODE::V_COUNT || a.scalar_op >= UCODE::S_COUNT) {
                    why = "an ALU operation past the parsed ones";
                    return false;
                }
                // On an export both results go to one register (the translator's masks).
                const u32 vm = a.exporting ? a.vector_mask & ~a.scalar_mask : a.vector_mask;
                const u32 sm = a.exporting ? a.scalar_mask & ~a.vector_mask : a.scalar_mask;
                const u32 one = a.exporting ? a.vector_mask & a.scalar_mask : 0u;
                const u32 zero = a.exporting && a.export_zero ? 0xfu & ~(a.vector_mask | a.scalar_mask) : 0u;
                const bool vpred = UCODE::vector_sets_predicate(a.vector_op), vkill = UCODE::vector_kills(a.vector_op);
                const bool skill = UCODE::scalar_kills(a.scalar_op), spred = UCODE::scalar_sets_predicate(a.scalar_op);
                const bool retain = a.scalar_op == UCODE::S_RETAIN_PREV;
                const bool vector_runs = vm || vpred || vkill || a.vector_op == UCODE::V_MAXA;
                // a0: the scalar's maxas or maxasf over the vector's maxa (the translator's order).
                u32 a0 = 0;
                if (vector_runs && a.vector_op == UCODE::V_MAXA) a0 = 1;
                if (!retain && a.scalar_op == UCODE::S_MAXAS) a0 = 2;
                if (!retain && a.scalar_op == UCODE::S_MAXASF) a0 = 3;
                const u32 sources = UCODE::vector_sources(a.vector_op);
                const int operands = UCODE::scalar_operands(a.scalar_op);
                if (!retain && operands < 0) {
                    why = "a scalar operation not parsed";
                    return false;
                }
                if (!a.exporting && ((vm && a.vector_dest >= 64) || (sm && a.scalar_dest >= 64))) {
                    why = "a destination past r63";
                    return false;
                }
                // An export's register; a vertex shader's eA and eM0-eM4 a memory export the interpreter leaves (the CPU's, as the
                // translated shader does).
                const int output = a.exporting ? output_of(a.vector_dest, pixel) : -1;
                const u32 vector_to = a.exporting ? (output < 0 ? 0u : export_at[static_cast<u32>(output)]) : (a.vector_dest & 63u) + made.first;
                const u32 scalar_to = a.exporting ? 0u : (a.scalar_dest & 63u) + made.first;
                const bool second = !retain && operands >= 2 && !skill, prev = !retain && previous_operand(a.scalar_op);
                w[2] = VECTOR_NUMBER[a.vector_op] | (retain ? 0u : SCALAR_NUMBER[a.scalar_op]) << 5 | (vector_to & 63u) << 11 | (scalar_to & 63u) << 17 |
                       vm << 23 | sm << 27 | (a.exporting ? 1u : 0u) << 31;
                w[3] = one | zero << 4 | (a.vector_clamp ? 1u : 0u) << 8 | (a.scalar_clamp ? 1u : 0u) << 9 | (second ? 1u : 0u) << 10 |
                       (prev ? 1u : 0u) << 11 | (sources & 3u) << 12 | (vector_runs ? 1u : 0u) << 14 | (vpred ? 1u : 0u) << 15 |
                       (vkill ? 1u : 0u) << 16 | (!retain && skill ? 1u : 0u) << 17 | (!retain && spred ? 1u : 0u) << 18 | a0 << 19 | (retain ? 1u : 0u) << 21 |
                       (a.exporting && output < 0 ? 1u : 0u) << 22;
                bool plain = !st.predicated && !st.saved && !guard && !vpred && !vkill && !a0 && (retain || (!skill && !spred));
                for (u32 k = 0; k < 3; ++k) {
                    if (k >= sources || (k == 2 && vkill)) continue;
                    if (!source(a.src[k], pixel, made.first, w[4 + k], why)) return false;
                    w[4 + k] |= swizzle(a.src[k], components_needed(a.vector_op, k, vm));
                    plain &= !(vector_runs && w[4 + k] & 1u << 12);
                }
                u32 operand[2]{};
                if (!retain && operands >= 1 && !source(a.scalar_a, pixel, made.first, operand[0], why)) return false;
                if (second && !source(a.scalar_b, pixel, made.first, operand[1], why)) return false;
                operand[0] |= (a.scalar_a.swizzle[a.scalar_a.component & 3u] & 3u) << 14, operand[1] |= (a.scalar_b.swizzle[a.scalar_b.component & 3u] & 3u) << 14;
                plain &= !((operand[0] | operand[1]) & 1u << 12);
                w[7] = operand[0] | operand[1] << 16;
                w[6] |= plain ? 1u << 31 : 0u;
            } break;
            default: break;
        }
        out.insert(out.end(), w.begin(), w.end());
    }
    return true;
}

} // namespace xenos_interpreter
