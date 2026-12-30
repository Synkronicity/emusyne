#include "xenos_shader_interp.h"

#include <algorithm>
#include <array>

namespace UCODE = XBOX360::XENOS::UCODE;

namespace xenos_interpreter {
namespace {

// An ALU source (xenos_interp.glsl xi_source): temporary | index << 1 | negate << 10 | absolute << 11 |
// relative << 12 | relative to aL << 13 | swizzle << 14 | component << 22.
bool source(const UCODE::alu::source &s, bool pixel, u32 &out, std::string &why) {
    u32 index = s.index;
    if (s.temporary) {
        if (index >= 64) {
            why = "a temporary past r63";
            return false;
        }
    } else {
        index += pixel ? 256u : 0u;
        if (index >= 512) {
            why = "a float constant past the stage's 256";
            return false;
        }
    }
    out = (s.temporary ? 1u : 0u) | index << 1 | (s.negate ? 1u : 0u) << 10 | (s.absolute ? 1u : 0u) << 11 |
          (!s.temporary && s.relative ? 1u : 0u) << 12 | (!s.temporary && s.loop_relative ? 1u : 0u) << 13 |
          (s.swizzle[0] & 3u) << 14 | (s.swizzle[1] & 3u) << 16 | (s.swizzle[2] & 3u) << 18 | (s.swizzle[3] & 3u) << 20 |
          (s.component & 3u) << 22;
    return true;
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

bool encode(const UCODE::program &program, std::vector<u32> &out, std::string &why) {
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
                    why = "loops nested deeper than the interpreter's eight";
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
                w[2] = f.src_reg | (f.src_component & 3u) << 6 | f.dst_reg << 8 | selectors(f.dst_swizzle) << 14 | flags << 26;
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
                w[2] = f.src_reg | (f.src_swizzle[0] & 3u) << 6 | (f.src_swizzle[1] & 3u) << 8 | (f.src_swizzle[2] & 3u) << 10 | f.dst_reg << 12 |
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
                // An export's output (the translator's output_of); a vertex shader's eA and eM0-eM4 a
                // memory export the interpreter leaves (the CPU's, as the translated shader does).
                u32 output = 31, memory = 0;
                if (a.exporting) {
                    const u32 d = a.vector_dest;
                    if (pixel) output = d == 61 ? 4u : d < 4 ? d : 31u;
                    else if (d >= 32 && d < 62) memory = 1;
                    else output = d == 62 ? 0u : d == 63 ? 17u : d < 16 ? 1u + d : 31u;
                }
                w[2] = a.vector_op | a.scalar_op << 5 | (a.vector_dest & 63u) << 11 | (a.scalar_dest & 63u) << 17 | vm << 23 | sm << 27 |
                       (a.exporting ? 1u : 0u) << 31;
                w[3] = one | zero << 4 | (a.vector_clamp ? 1u : 0u) << 8 | (a.scalar_clamp ? 1u : 0u) << 9 |
                       (retain ? 0u : static_cast<u32>(operands) & 3u) << 10 | (sources & 3u) << 12 | (vector_runs ? 1u : 0u) << 14 |
                       (vpred ? 1u : 0u) << 15 | (vkill ? 1u : 0u) << 16 | (skill ? 1u : 0u) << 17 | (spred ? 1u : 0u) << 18 | a0 << 19 |
                       (retain ? 1u : 0u) << 21 | memory << 22 | output << 23;
                for (u32 k = 0; k < 3; ++k)
                    if (k < sources && !(k == 2 && vkill) && !source(a.src[k], pixel, w[4 + k], why)) return false;
                if (!retain && operands >= 1 && !source(a.scalar_a, pixel, w[7], why)) return false;
                if (!retain && operands >= 2 && !skill && !source(a.scalar_b, pixel, w[8], why)) return false;
            } break;
            default: break;
        }
        out.insert(out.end(), w.begin(), w.end());
    }
    return true;
}

} // namespace xenos_interpreter
