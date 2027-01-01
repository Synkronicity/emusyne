#pragma once
#include <array>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "helpers/int.h"
#include "system/xbox360/gpu/xenos_ucode.h"

// Xenos microcode to SPIR-V, as NV2X's programs are made (nvxx_program_spirv.cpp): a precompiled
// skeleton (shaders/xenos.vert, xenos.frag) whose xenos_generated() body is replaced by calls to its
// own operations, one per instruction, with the registers as SSA values. The parse (emusyne-lib's
// xenos_ucode) has flattened the control flow but for loops, and refused what this does not
// translate; each loop is a structured loop, the registers its body writes phis at its header.
class xenos_shader_generator {
public:
    // `exporter`: a vertex shader's memory exports, as a compute shader (shaders/xenos_export.comp):
    // eA and eM0-eM4 kept as values, each export's end a call to xenos_export_end; no outputs. Its
    // module() refuses a program with loops or texture fetches (the CPU's path does too).
    // `copies`: helpers of one block copied in place of their calls. Fetches are written in pieces where the skeleton has them.
    xenos_shader_generator(std::span<const u32> skeleton, bool pixel, bool exporter = false, bool copies = false);
    [[nodiscard]] bool usable() const { return good; }
    [[nodiscard]] bool depth_output() const { return exports_depth; }
    // interpolators: the pixel shader's registers loaded from them (r0 up); param_gen: the register
    // given the generated parameters (xenos.frag's xenos_param_gen), NO_PARAM_GEN for none.
    static constexpr u32 NO_PARAM_GEN = 0xff;
    // kills: a pixel shader's kill instructions discard (else they set their results alone: a
    // depth-only draw's, whose pixel shader the chip does not run for colour or kills).
    // hash: the shader's (XENOS::shader::hash), for XBOX360_PS_PROBE (0: none named).
    // constants_are: what is known of the float constants it reads (shader::constant_words) at the draws it is for. BOUNDED: all
    // below 2^CONSTANT_BOUND (finite, so: a pixel shader's products by them need no zero rule). ANY: nothing. KEPT: nothing, and it
    // stands in for others (a general variant): each constant and each sample is kept within that bound as it is read, once, and
    // their products need no zero rule either.
    enum class sizes : u8 { ANY, BOUNDED, KEPT };
    // guards: the draw's guards_met, for a module of draws that meet just these (what its boolean constants turn off is left
    // out, as the chip jumps over it); null: any draw's, the guards asked where it runs.
    // layout: a vertex program's (open_layout_of), for a module that takes its vertex fetches' fields from the draw; null: its own.
    // fetch_codes: the conversion each of the 32 texture slots needs (xenos_ops.glsl xenos_fetch_result's `known`; the
    // draw's, xenos_renderer::slot_codes): the others compiled out of its fetches. Null: none known. FETCH_UNIT,
    // FETCH_FINITE: what a sample can be at most. FETCH_COMMON alone: one of the common conversions, the draw's.
    [[nodiscard]] std::vector<u32> module(const XBOX360::XENOS::UCODE::program &program, u32 interpolators, u32 param_gen = NO_PARAM_GEN,
                                          bool kills = true, u64 hash = 0, const u16 *fetch_codes = nullptr, sizes constants_are = sizes::ANY, const u64 *guards = nullptr, const XBOX360::XENOS::UCODE::open_layout *layout = nullptr,
                                          bool inputs_kept = false) const; // (a pixel shader's: every interpolator read, xenos_inputs_kept)
    static constexpr u32 CONSTANT_BOUND = 40;
    static constexpr u16 FETCH_UNIT = 1u << 13, FETCH_FINITE = 1u << 14, // below 2; below 2^17
                         FETCH_HALF = FETCH_UNIT | FETCH_FINITE, // a half float's, which the chip has no infinity or NaN of: kept below 2^17
                         FETCH_COMMON = 1u << 13;                // (without bit 15; xenos_ops.glsl xenos_result_common)
    // When the translator was built: a driver's pipeline cache made before is dropped (its pipelines
    // hold another build's code, and MoltenVK would compile them all at every start).
    static u64 build_stamp();

private:
    enum function : u32 {
        constant, absolute, saturate, vertex_fetch, texture_2d, interpolator, generated, splat, saturate_scalar, pick,
        pick_scalar, texture_cube, texture_3d, guard, constant_relative, a0_round, a0_floor, param_gen_fn,
        loop_runs, loop_address, loop_next, texture_lod, texture_weights, gradients, texture_2d_grad, export_end_fn, texture_3d_grad, texture_cube_grad,
        zero_by, zero_by_scalar, plain_mul, plain_mad, plain_dp4, plain_dp3, plain_dp2add, plain_muls, keep_within, keep_within_scalar,
        coord_texels, coord_offset, sample_2d, sample_2d_level, sample_2d_reg, sample_2d_level_reg, result_plain, result_gamma, result_common, result_general, quad_any, open_run_8, open_run_16, open_run_32, open_run_64, open_got_8, open_got_16, open_got_32, open_got_64, open_kept, open_out, inputs_kept_fn,
        vertex_fetch_first, // by format (0-63), 0 where it has none of its own
        vector_first = vertex_fetch_first + 64,
        scalar_first = vector_first + XBOX360::XENOS::UCODE::V_COUNT,
        // p0 after each predicate-setting operation, by its opcode.
        vector_predicate_first = scalar_first + XBOX360::XENOS::UCODE::S_COUNT,
        scalar_predicate_first = vector_predicate_first + XBOX360::XENOS::UCODE::V_COUNT,
        functions = scalar_predicate_first + XBOX360::XENOS::UCODE::S_COUNT
    };
    bool pixel{}, exporter{}, copy_helpers{}, pieces{};
    std::span<const u32> skeleton;
    std::vector<u32> declarations;
    size_t names_at{}; // where the skeleton's names were (dropped), in `declarations`
    std::array<u32, functions> ids{};
    // The exports: the vertex shader's position and interpolators, the pixel shader's colours.
    static constexpr u32 outputs = 18;
    std::array<u32, outputs> output_ids{};
    // A pixel skeleton with the depth export (x_depth, gl_FragDepth).
    bool exports_depth{};
    u32 parameter{}, type_float{}, type_vec4{}, type_vec2{}, type_uint{}, type_bool{}, type_void{}, declarations_end{}, body{}, body_end{};
    // The label of xenos_generated()'s first block, where the translated code starts.
    u32 entry_label{};
    // A helper of one block: its instructions in the skeleton, from after its label to its return, its parameters and the
    // value it returns.
    struct straight {
        u32 from{}, to{}, returned{};
        std::vector<u32> parameters;
    };
    std::unordered_map<u32, straight> straights; // by the helper's id
    std::unordered_map<u32, u32> index_values;   // the skeleton's 32-bit integer constants, by id: a chain's indices
    [[nodiscard]] bool copies(const straight &s, const std::unordered_set<u32> &decorated) const;
    u32 copy_in(std::vector<u32> &code, u32 &bound, const straight &s, std::span<const u32> arguments, u32 depth = 0) const;
    bool good{};
};
