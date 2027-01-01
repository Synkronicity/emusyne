#pragma once
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "helpers/int.h"

// Xenos shader microcode, parsed for the renderer (XENOS_GPU_PLAN.md, "The renderer"). A shader is
// its control flow (48-bit instructions, two to three dwords, from the start) and the fetch and ALU
// instructions it runs (96 bits each, addressed by three-dword slot). Field layouts: Xenia's
// ucode.h, documentation only.
//
// The parse flattens the control flow into the steps it runs. What the draw's boolean constants
// decide (forward jumps, execs on a boolean) becomes a guard on the steps it reaches; the draw's
// capture says which guards hold (guards_met), and steps under a guard that does not are left out.
// Loops stay loops: a loop_start step and a loop_end step around the steps of their body, which the
// renderer runs as many times as the draw's loop constant says. Where the program uses what is not
// parsed yet (calls, backward jumps other than a loop's, jumps out of or into a loop, a temporary's
// relative addressing, fetch instructions other than vertex and texture fetches), it refuses with
// the reason, and the machine stops at the draw that uses it.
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
    u16 at{}; // the instruction it is, of the shader's
};

struct texture_fetch {
    u32 src_reg{};
    std::array<u8, 3> src_swizzle{}; // each a component of r[src_reg]
    u32 dst_reg{};
    std::array<u8, 4> dst_swizzle{};
    u32 slot{};                      // the texture fetch constant: 0x4800 + 6 * slot
    u32 dimension{};                 // 0 1D, 1 2D, 2 3D, 3 cube
    bool denormalized{};
    // Added to the texel address right before sampling (x, y, z), in half texels, -16..15.
    std::array<i8, 3> offset{};
    // What it fetches (Xenia's FetchOpcode): 0 the texture (tfetch); 1 the LOD the texture unit
    // computes at the coordinates, in x (getCompTexLOD, 17: pixel shaders); 2 a bilinear fetch's
    // weights there, x and y (getWeights, 19); 3 the source's screen derivatives (getGradients, 18:
    // x and z its x's and y's along x, y and w along y; no texture read); 4 and 5 the source set as the
    // horizontal and vertical gradients later fetches with register_gradients use (setGradientH and
    // setGradientV, 25 and 26: nothing written, no texture read); 6 the source's x set as the register
    // LOD later fetches with register_lod use (setTexLOD, 24: nothing written).
    u8 query{};
    // Its level of detail (Xenia's notes): explicit where it does not use the computed one (bit 28
    // clear, or a vertex shader's), set_tex_lod's register LOD added where it asks (bit 29), and its
    // own bias (word 2 bits 2-8, signed, in 1/16ths) added either way; the fetch constant's bias too
    // (xenos_ops.glsl xenos_sample).
    bool explicit_lod{}, register_lod{};
    i8 lod_bias{};
    // Sampled with the gradients setGradientH and setGradientV last set (2D and 1D textures).
    bool register_gradients{};
};

struct alu {
    struct source {
        bool temporary{};             // false: a float constant
        u32 index{};
        bool negate{}, absolute{};
        // A constant's index relative to the address register a0 (index + a0), or with loop_relative
        // to the loop's aL (index + aL).
        bool relative{}, loop_relative{};
        std::array<u8, 4> swizzle{}; // each a component 0-3
        u8 component{};              // a scalar operand's one component
    };
    u32 vector_op{}, scalar_op{};
    u16 at{}; // the instruction it is, of the shader's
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
    V_MAX4 = 19, V_SETP_EQ_PUSH = 20, V_SETP_GE_PUSH = 23, V_KILL_EQ = 24, V_KILL_NE = 27, V_DST = 28, V_MAXA = 29, V_COUNT = 30,
    S_MAXAS = 23, S_MAXASF = 24, S_SETP_EQ = 27, S_SETP_CLR = 33, S_SETP_RSTR = 34, S_KILLS_EQ = 35, S_KILLS_ONE = 39,
    S_RETAIN_PREV = 50, S_COUNT = 51,
};
// The pixel kills: kill_eq to kill_ne (any component of a compared with b's), kills_eq to kills_one
// (the operand against 0, or 1): the pixel is discarded where the instruction runs and it compares
// true; the result is 1 there, else 0.
constexpr bool vector_kills(u32 op) { return op >= V_KILL_EQ && op <= V_KILL_NE; }
constexpr bool scalar_kills(u32 op) { return op >= S_KILLS_EQ && op <= S_KILLS_ONE; }
// The operations that set the predicate p0: setp_eq_push to setp_ge_push, setp_eq to setp_rstr.
constexpr bool vector_sets_predicate(u32 op) { return op >= V_SETP_EQ_PUSH && op <= V_SETP_GE_PUSH; }
constexpr bool scalar_sets_predicate(u32 op) { return op >= S_SETP_EQ && op <= S_SETP_RSTR; }
// The operations that set the address register a0 (Xenia's ucode.h definitions): maxa from its
// first source's W, maxas rounded and maxasf floored from `a`; each clamped to -256..255.
constexpr bool sets_address(u32 vector_op, u32 scalar_op) {
    return vector_op == V_MAXA || scalar_op == S_MAXAS || scalar_op == S_MAXASF;
}
// How many sources each vector operation reads (0: not parsed).
u32 vector_sources(u32 op);
// A scalar operation's operands (Xenia's table): 0 none, 1 `a`, 2 `a` and `b`, 3 a constant's and a
// temporary's; -1 not parsed.
int scalar_operands(u32 op);

struct step {
    // export_end: the memory export open (eA and eM0-eM4 written since the last) is made here, at an
    // alloc or the program's end.
    // save_predicate: p0 kept in saved slot `save` (a jump on p0, for the steps it jumps over).
    // loop_start: the steps up to its loop_end run for each iteration of loop constant `loop` (none
    // where its count is 0 or its guard is not met); aL from the constant's start, or with `repeat`
    // the enclosing loop's aL, stepped by its step each iteration. loop_end: the iteration's end;
    // with loop_break the loop ends where p0 == condition.
    enum class kind : u8 { vertex_fetch, texture_fetch, alu, export_end, save_predicate, loop_start, loop_end } what{};
    // Run only where p0 == condition: the instruction's own predicate, or its cond_pred_exec's.
    bool predicated{}, condition{};
    // Run only where each saved predicate in `saved` (a bit a slot) is its bit of `saved_want`: the
    // jumps on p0 that jump over this step taken nowhere it runs. Saved, not p0 now: the steps
    // jumped over may set p0.
    u16 saved{}, saved_want{};
    u8 save{};
    // save_predicate inside other jumps' ranges (its `saved`): where their steps do not run, its slot
    // takes `neutral` instead of p0 (1 where its jump is on p0 false): the value its own range's
    // steps run at. `never`: no path reaches it (neutral always).
    u8 neutral{};
    bool never{};
    // Run only where the program's guard of this index holds (-1: always).
    i32 guard{-1};
    u8 loop{};
    bool repeat{}, loop_break{};
    vertex_fetch vfetch{};
    texture_fetch tfetch{};
    alu op{};
};

// A condition the draw's boolean constants decide (256 bits at 0x4900-0x4907, boolean b bit b % 32
// of word b / 32): met where any of its terms is, a term where every one of its literals is, a
// literal (b << 1 | value) where boolean b is that value.
struct guard {
    std::vector<std::vector<u16>> terms;
    bool operator==(const guard &) const = default;
};

struct program {
    bool pixel{};
    // A vertex shader that exports to memory (an alloc of export memory): its eA (32) and eM0-eM4
    // (33-37) exports, which the CPU runs (xenos_export.h).
    bool memory_export{};
    // A pixel shader that exports the fragment's depth (export 61, in x).
    bool exports_depth{};
    // The colours it exports, a bit each: a game may bind targets for only the first of them.
    u32 colors{};
    std::vector<step> steps;
    // The steps' guards (at most 64, a draw's guards_met one bit each).
    std::vector<guard> guards;
    // The texture fetches' own filters (not the queries'), a texture slot's where its fetches agree (Xenia's notes: the
    // fetch's dword 1 bits 12-13 magnification, 14-15 minification, 16-17 mip, 18-20 anisotropy; 3, 3,
    // 3 and 7 the fetch constant's): bit 15 set where any is its own, then the four fields as the
    // fetch constant's dword 3 holds them from bit 19 (mag 0-1, min 2-3, mip 4-5, aniso 6-8), and a 3D
    // fetch's volume filters (its bits 24-27: magnifying 9-10, minifying 11-12; dword 4 bits 0 and 1),
    // a field the fetch constant's where all ones. Their fetch constants' filters replaced at each
    // draw (apply_fetch_filters). 0: none.
    std::array<u16, 32> slot_filters{};
};
// A texture fetch constant (its six dwords) with a program's own filters for its slot in place of its own.
constexpr void apply_fetch_filters(u32 *c, u16 filters) {
    if (!(filters & 0x8000u)) return;
    const u32 mag = filters & 3, min = (filters >> 2) & 3, mip = (filters >> 4) & 3, aniso = (filters >> 6) & 7;
    if (mag != 3) c[3] = (c[3] & ~(3u << 19)) | (mag << 19);
    if (min != 3) c[3] = (c[3] & ~(3u << 21)) | (min << 21);
    if (mip != 3) c[3] = (c[3] & ~(3u << 23)) | (mip << 23);
    if (aniso != 7) c[3] = (c[3] & ~(7u << 25)) | (aniso << 25);
    const u32 vol_mag = (filters >> 9) & 3, vol_min = (filters >> 11) & 3;
    if (vol_mag != 3) c[4] = (c[4] & ~1u) | (vol_mag & 1);
    if (vol_min != 3) c[4] = (c[4] & ~2u) | ((vol_min & 1) << 1);
}
// Whether a texture fetch takes a fetch constant (its six dwords) as a texture's. Type 2 is a texture's. Type 0 is taken
// too where the rest is a texture's (dword 0's other fields and the base address set): Mass Effect 3's films fetch their
// second colour plane through one (06004800 1592a002: the first plane's constant, 06004802 15972002, but for its address
// and type) and play in colour on the console. An empty slot (zeros) is not, nor a vertex buffer's (3): BioShock
// Infinite's first draws after its logos fetch from one.
constexpr bool fetched_as_texture(const u32 *c) {
    const u32 type = c[0] & 3;
    return type == 2 || (type == 0 && (c[0] >> 2) && (c[1] >> 12));
}

constexpr u32 BOOL_BASE = 0x4900, BOOL_COUNT = 8;
// The loop constants (SHADER_CONSTANT_LOOP_00-31): count in bits 0-7, aL's start in 8-15, its step
// (signed) in 16-23; aL at iteration i is start + i * step.
constexpr u32 LOOP_BASE = 0x4908, LOOP_COUNT = 32;
// A loop_start's or loop_end's `loop` for a do-while (a jump back on p0): no loop constant; up to 256
// iterations, ended by its loop_end's predicated break; aL its enclosing loop's.
constexpr u8 DO_WHILE = LOOP_COUNT;
// Whether a memory export is written or ended inside a loop (the GPU's path keeps eA and eM as values: not across iterations).
bool exports_in_loop(const program &p);
// Which of the program's guards the boolean constants meet: bit n for guards[n].
u64 guards_met(const program &p, std::span<const u32, BOOL_COUNT> bools);
// Whether a step runs at a draw whose guards_met is `met`.
constexpr bool runs(const step &s, u64 met) { return s.guard < 0 || ((met >> s.guard) & 1); }

// Parses a shader's words: false with `why` where it uses what is not parsed.
bool parse(std::span<const u32> words, bool pixel, program &out, char *why, size_t why_size);

// Direct3D writes a vertex layout into a vertex program as the game binds the two: the fields of its vertex fetches (format, stride,
// offset, signs, destination swizzle) and which of those side by side comes first. All else stands in RAM long before a draw, in the
// program as the game loaded it: of 239 vertex programs Rise of the Tomb Raider drew with 231 were found there but for those fields.
// So a program with them left open can be compiled ahead of its draws, each fetch taking its fields from a table by its rank: among
// those side by side by how many others lead to its index, then by its destination register, which both have.
struct open_layout {
    // (64: six of the vertex programs of Rise of the Tomb Raider's opening film have more than 32, its faces'.)
    static constexpr u32 FETCHES = 64, INDICES = 4;
    static constexpr u8 NONE = 0xff;
    u64 hash{}; // the program without those fields, the same for the loaded one and each bound one; 0: it has no such form
    // The fetches side by side that as many others lead to, in the order of their ranks: `count` places of the table from `first` on,
    // their indices from up to four registers' components.
    struct group {
        u8 first{}, count{}, sources{};
        std::array<std::pair<u8, u8>, INDICES> source{}; // register, component
        std::vector<u16> steps;                          // by rank
        bool goes_on{};                                  // of the same run as the one before it
    };
    std::vector<group> groups;
    std::vector<u8> group_of; // by step: the first group of its run (NONE: no vertex fetch)
    u32 fetches{};
    // The table of a bound program, eight words a fetch (xenos_vertex_fetch.glsl xenos_vertex_fetch_open).
    std::vector<std::array<u32, 8>> table;
    bool bound{};          // the table is whole: every format known (a program as the game loaded it names none)
    const char *why_not{}; // where it has no such form, or no table
    // Its interpolators' numbers, open as well. Unreal Engine 3's Direct3D (Batman: Arkham City, Dishonored) binds a vertex program
    // for the pixel program it is drawn with: an interpolator that one does not read has its steps made steps of nothing
    // (C8000000 00000000 02000000), and those left are numbered anew, so a bound program is the stored one in its fetches' fields
    // alone only where every interpolator is read. A module made with a layout therefore writes each interpolator where the draw
    // says: `outs`, by place (the program's steps that write an interpolator or are a step of nothing, in the instructions'
    // order), the number the bound program writes there, NONE for a step of nothing; the module asks at the first place that
    // writes each of its own. `coarse`: the form without those steps, by which a bound program finds the stored ones it may be
    // of (open_layout_fits says whether it is); 0: no such step.
    static constexpr u32 OUTS = 128;
    u64 coarse{};
    std::array<u8, OUTS> outs{};
    std::vector<u16> out_at; // by place: its instruction
    std::vector<u8> out_of;  // by step: its place (NONE: no such step)
};
// Whether a bound program (its words and layout) is the program `source` as Direct3D binds it: the same at every place it kept
// but for the interpolator's number, each interpolator of the source's kept whole under one number, or dropped whole.
bool open_layout_fits(std::span<const u32> words, const open_layout &bound, std::span<const u32> source);
open_layout open_layout_of(std::span<const u32> words, const program &p);

// A parsed program as text, a step a line (a disassembly, for reading a game's shaders): fetches,
// each ALU instruction's vector and scalar halves with their operands (r temporaries, c constants,
// a0/aL addressing, -negate, |absolute|, swizzles), exports by name (oC0-oC3, oDepth, oPos, oPts,
// o0-o15, eA, eM0-eM4), predicates, guards and loops. `met`: the draw's guards_met, steps it leaves
// out marked. The constants it reads, `constants` (their indexes, ascending).
std::string listing(const program &p, u64 met, std::vector<u32> *constants = nullptr);

} // namespace XBOX360::XENOS::UCODE
