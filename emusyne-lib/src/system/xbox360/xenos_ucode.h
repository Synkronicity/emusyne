#pragma once
#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "helpers/int.h"

// Xenos shader microcode, parsed for the renderer (XENOS_GPU_PLAN.md, "The renderer"). A shader is
// its control flow (48-bit instructions, two to three dwords, from the start) and the fetch and ALU
// instructions it runs (96 bits each, addressed by three-dword slot). Field layouts: Xenia's
// ucode.h, documentation only.
//
// The parse flattens the control flow into the steps it runs. Where the program uses what is not
// parsed yet (loops, calls, jumps, conditional and predicated execution, relative addressing, fetch
// instructions other than vertex and texture fetches, scalar operations other than retain_prev),
// it refuses with the reason, and the machine stops at the draw that uses it.
namespace XBOX360::XENOS::UCODE {

// A destination swizzle's selector (fetches): 0-3 a fetched component, ZERO and ONE constants, KEEP
// the register's own.
enum : u8 { ZERO = 4, ONE = 5, KEEP = 7 };

struct vertex_fetch {
    u32 src_reg{}, src_component{}; // the index: r[src_reg], one component
    u32 dst_reg{};
    std::array<u8, 4> dst_swizzle{};
    u32 slot{};                     // the vertex fetch constant: 0x4800 + 2 * slot
    u32 offset{}, stride{};         // dwords
    u32 format{};                   // Xenia's VertexFormat numbering
    bool is_signed{}, integer{}, index_rounded{};
    i32 exp_adjust{};
};

struct texture_fetch {
    u32 src_reg{};
    std::array<u8, 3> src_swizzle{}; // each a component of r[src_reg]
    u32 dst_reg{};
    std::array<u8, 4> dst_swizzle{};
    u32 slot{};                      // the texture fetch constant: 0x4800 + 6 * slot
    u32 dimension{};                 // 0 1D, 1 2D, 2 3D, 3 cube
    bool denormalized{};
};

struct alu {
    struct source {
        bool temporary{};             // false: a float constant
        u32 index{};
        bool negate{}, absolute{};
        std::array<u8, 4> swizzle{}; // each a component 0-3
        u8 component{};              // a scalar operand's one component
    };
    u32 vector_op{}, scalar_op{};
    u32 vector_dest{}, scalar_dest{};
    u32 vector_mask{}, scalar_mask{}; // bit 0 x .. bit 3 w
    bool exporting{}, vector_clamp{}, scalar_clamp{};
    std::array<source, 3> src{};      // src1, src2, src3
    // The scalar operation's operands, `a` and `b`, each one component: none, a (src3's W), a and
    // b (src3's W and X), or for the constant operations a constant's W and a temporary's X.
    u32 scalar_operands{};
    source scalar_a{}, scalar_b{};
    // An export's components neither operation writes: 0 (scalar_dest_rel set on an export).
    bool export_zero{};
};

// Vector operations (Xenia's AluVectorOpcode numbering) and the scalar one parsed.
enum : u32 {
    V_ADD = 0, V_MUL = 1, V_MAX = 2, V_MIN = 3, V_SEQ = 4, V_SGT = 5, V_SGE = 6, V_SNE = 7, V_FRC = 8, V_TRUNC = 9,
    V_FLOOR = 10, V_MAD = 11, V_CND_EQ = 12, V_CND_GE = 13, V_CND_GT = 14, V_DP4 = 15, V_DP3 = 16, V_DP2ADD = 17,
    V_MAX4 = 19, V_SETP_EQ_PUSH = 20, V_SETP_GE_PUSH = 23, V_KILL_EQ = 24, V_KILL_NE = 27, V_COUNT = 30,
    S_SETP_EQ = 27, S_SETP_CLR = 33, S_SETP_RSTR = 34, S_KILLS_EQ = 35, S_KILLS_ONE = 39, S_RETAIN_PREV = 50, S_COUNT = 51,
};
// The pixel kills: kill_eq to kill_ne (any component of a compared with b's), kills_eq to kills_one
// (the operand against 0, or 1): the pixel is discarded where the instruction runs and it compares
// true; the result is 1 there, else 0.
constexpr bool vector_kills(u32 op) { return op >= V_KILL_EQ && op <= V_KILL_NE; }
constexpr bool scalar_kills(u32 op) { return op >= S_KILLS_EQ && op <= S_KILLS_ONE; }
// The operations that set the predicate p0: setp_eq_push to setp_ge_push, setp_eq to setp_rstr.
constexpr bool vector_sets_predicate(u32 op) { return op >= V_SETP_EQ_PUSH && op <= V_SETP_GE_PUSH; }
constexpr bool scalar_sets_predicate(u32 op) { return op >= S_SETP_EQ && op <= S_SETP_RSTR; }
// How many sources each vector operation reads (0: not parsed).
u32 vector_sources(u32 op);
// A scalar operation's operands (Xenia's table): 0 none, 1 `a`, 2 `a` and `b`, 3 a constant's and a
// temporary's; -1 not parsed (the address register).
int scalar_operands(u32 op);

struct step {
    enum class kind : u8 { vertex_fetch, texture_fetch, alu } what{};
    // Run only where p0 == condition: the instruction's own predicate, or its cond_pred_exec's.
    bool predicated{}, condition{};
    vertex_fetch vfetch{};
    texture_fetch tfetch{};
    alu op{};
};

struct program {
    bool pixel{};
    std::vector<step> steps;
};

// Parses a shader's words: false with `why` where it uses what is not parsed.
bool parse(std::span<const u32> words, bool pixel, program &out, char *why, size_t why_size);

} // namespace XBOX360::XENOS::UCODE
