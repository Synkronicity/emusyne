#include "xenos_shader_spirv.h"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <map>
#include <unordered_map>

namespace UCODE = XBOX360::XENOS::UCODE;

namespace {
enum : u32 {
    OpName = 5, OpMemberName = 6, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpConstant = 43,
    OpConstantComposite = 44, OpConstantNull = 46, OpFunction = 54, OpFunctionParameter = 55, OpFunctionEnd = 56,
    OpFunctionCall = 57, OpLoad = 61, OpStore = 62, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81,
    OpFNegate = 127, OpLogicalAnd = 167, OpSelect = 169, OpFOrdEqual = 180, OpPhi = 245, OpLoopMerge = 246, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpReturn = 253
};
constexpr std::string_view base_names[] = {
    "xenos_constant", "xenos_abs", "xenos_saturate", "xenos_vertex_fetch", "xenos_texture_2d", "xenos_interpolator",
    "xenos_generated", "xenos_splat", "xenos_saturate_scalar", "xenos_pick", "xenos_pick_scalar", "xenos_texture_cube", "xenos_texture_3d",
    "xenos_guard", "xenos_constant_relative", "xenos_a0_round", "xenos_a0_floor", "xenos_param_gen",
    "xenos_loop_runs", "xenos_loop_address", "xenos_loop_next", "xenos_texture_lod", "xenos_texture_weights", "xenos_gradients", "xenos_texture_2d_grad",
    "xenos_export_end", "xenos_texture_3d_grad", "xenos_texture_cube_grad",
};
// The vector operations by their opcode (UCODE::V_*); empty where not translated.
constexpr std::string_view vector_names[UCODE::V_COUNT] = {
    "xenos_v_add", "xenos_v_mul", "xenos_v_max", "xenos_v_min", "xenos_v_seq", "xenos_v_sgt", "xenos_v_sge",
    "xenos_v_sne", "xenos_v_frc", "xenos_v_trunc", "xenos_v_floor", "xenos_v_mad", "xenos_v_cnd_eq", "xenos_v_cnd_ge",
    "xenos_v_cnd_gt", "xenos_v_dp4", "xenos_v_dp3", "xenos_v_dp2add", "xenos_v_cube", "xenos_v_max4", "xenos_v_setp_eq_push",
    "xenos_v_setp_ne_push", "xenos_v_setp_gt_push", "xenos_v_setp_ge_push", "xenos_v_kill_eq", "xenos_v_kill_gt",
    "xenos_v_kill_ge", "xenos_v_kill_ne", "xenos_v_dst", "xenos_v_maxa",
};
// p0 after the predicate-setting operations, by opcode.
constexpr std::string_view vector_predicate_names[UCODE::V_COUNT] = {
    "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "xenos_vp_setp_eq_push",
    "xenos_vp_setp_ne_push", "xenos_vp_setp_gt_push", "xenos_vp_setp_ge_push",
};
constexpr std::string_view scalar_predicate_names[UCODE::S_COUNT] = {
    "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "",
    "xenos_sp_setp_eq", "xenos_sp_setp_ne", "xenos_sp_setp_gt", "xenos_sp_setp_ge", "xenos_sp_setp_inv",
    "xenos_sp_setp_pop", "xenos_sp_setp_clr", "xenos_sp_setp_rstr",
};
// The scalar operations by their opcode; empty where not translated (retain_prev is the previous
// scalar itself).
constexpr std::string_view scalar_names[UCODE::S_COUNT] = {
    "xenos_s_adds", "xenos_s_adds_prev", "xenos_s_muls", "xenos_s_muls_prev", "xenos_s_muls_prev2", "xenos_s_maxs",
    "xenos_s_mins", "xenos_s_seqs", "xenos_s_sgts", "xenos_s_sges", "xenos_s_snes", "xenos_s_frcs", "xenos_s_truncs",
    "xenos_s_floors", "xenos_s_exp", "xenos_s_logc", "xenos_s_log", "xenos_s_rcpc", "xenos_s_rcpf", "xenos_s_rcp",
    "xenos_s_rsqc", "xenos_s_rsqf", "xenos_s_rsq", "xenos_s_maxas", "xenos_s_maxasf", "xenos_s_subs", "xenos_s_subs_prev", "xenos_s_setp_eq",
    "xenos_s_setp_ne", "xenos_s_setp_gt", "xenos_s_setp_ge", "xenos_s_setp_inv", "xenos_s_setp_pop", "xenos_s_setp_clr",
    "xenos_s_setp_rstr", "xenos_s_kills_eq", "xenos_s_kills_gt", "xenos_s_kills_ge", "xenos_s_kills_ne", "xenos_s_kills_one", "xenos_s_sqrt", "", "xenos_s_mulsc", "xenos_s_mulsc", "xenos_s_addsc", "xenos_s_addsc",
    "xenos_s_subsc", "xenos_s_subsc", "xenos_s_sin", "xenos_s_cos", "",
};
constexpr std::string_view vertex_outputs[] = {
    "x_pos", "x_i0", "x_i1", "x_i2", "x_i3", "x_i4", "x_i5", "x_i6", "x_i7", "x_i8", "x_i9", "x_i10", "x_i11",
    "x_i12", "x_i13", "x_i14", "x_i15", "x_psize",
};
// The colours, and the depth (export 61) where the skeleton has it.
constexpr std::string_view pixel_outputs[] = {"x_c0", "x_c1", "x_c2", "x_c3", "x_depth"};
constexpr u32 PIXEL_DEPTH_OUTPUT = 4;
} // namespace

xenos_shader_generator::xenos_shader_generator(std::span<const u32> code, bool is_pixel, bool is_exporter)
    : pixel(is_pixel), exporter(is_exporter && !is_pixel), skeleton(code) {
    if (code.size() < 5 || code[0] != 0x07230203) return;
    const std::span<const std::string_view> output_names = pixel      ? std::span<const std::string_view>(pixel_outputs)
                                                           : exporter ? std::span<const std::string_view>()
                                                                      : std::span<const std::string_view>(vertex_outputs);
    u32 in_function = 0, parameters = 0;
    declarations.assign(code.begin(), code.begin() + 5);
    for (size_t at = 5; at < code.size();) {
        const u32 op = code[at] & 0xffff, count = code[at] >> 16;
        if (!count || at + count > code.size()) return;
        const u32 *w = &code[at];
        switch (op) {
            case OpName: {
                if (!names_at) names_at = declarations.size();
                const std::string_view name(reinterpret_cast<const char *>(w + 2), strnlen(reinterpret_cast<const char *>(w + 2), (count - 2) * 4));
                const std::string_view plain = name.substr(0, name.find('('));
                if (name.size() != plain.size()) {
                    for (u32 n = 0; n < std::size(base_names); ++n)
                        if (plain == base_names[n]) ids[n] = w[1];
                    if (constexpr std::string_view fetch = "xenos_vertex_fetch_"; plain.starts_with(fetch))
                        if (const u32 format = static_cast<u32>(std::atoi(std::string(plain.substr(fetch.size())).c_str())); format < 64) ids[vertex_fetch_first + format] = w[1];
                    for (u32 n = 0; n < UCODE::V_COUNT; ++n)
                        if (!vector_names[n].empty() && plain == vector_names[n]) ids[vector_first + n] = w[1];
                    for (u32 n = 0; n < UCODE::S_COUNT; ++n)
                        if (!scalar_names[n].empty() && plain == scalar_names[n]) ids[scalar_first + n] = w[1];
                    for (u32 n = 0; n < UCODE::V_COUNT; ++n)
                        if (!vector_predicate_names[n].empty() && plain == vector_predicate_names[n]) ids[vector_predicate_first + n] = w[1];
                    for (u32 n = 0; n < UCODE::S_COUNT; ++n)
                        if (!scalar_predicate_names[n].empty() && plain == scalar_predicate_names[n]) ids[scalar_predicate_first + n] = w[1];
                } else {
                    for (u32 n = 0; n < output_names.size(); ++n)
                        if (plain == output_names[n] && !output_ids[n]) output_ids[n] = w[1];
                }
            } break;
            case OpTypeBool: type_bool = w[1]; break;
            case OpTypeInt: if (w[2] == 32 && !w[3]) type_uint = w[1]; break;
            case OpTypeFloat: if (w[2] == 32) type_float = w[1]; break;
            case OpTypeVector: if (w[2] == type_float && w[3] == 4) type_vec4 = w[1]; break;
            case OpFunction:
                if (!declarations_end) declarations_end = static_cast<u32>(at);
                in_function = w[2];
                break;
            case OpFunctionParameter:
                if (in_function == ids[generated]) {
                    parameter = w[2];
                    ++parameters;
                }
                break;
            case OpLabel:
                if (in_function == ids[generated] && !body) {
                    body = static_cast<u32>(at) + count;
                    entry_label = w[1];
                }
                break;
            case OpFunctionEnd: if (in_function == ids[generated] && !body_end) body_end = static_cast<u32>(at); break;
            default: break;
        }
        // SPIR-V may not name an id that is not there, as the replaced body's are not.
        if (!declarations_end && op != OpName && op != OpMemberName) declarations.insert(declarations.end(), w, w + count);
        at += count;
    }
    // XBOX360_SHADER_SALT (a test's): the generated function named after it, so the driver and Metal see
    // every shader as new (a first run's pipeline builds, measured with their caches warm).
    static const char *const salt = std::getenv("XBOX360_SHADER_SALT");
    if (salt && *salt && names_at && ids[generated]) {
        const std::string name = std::string("xenos_generated_") + salt;
        std::vector<u32> op(2 + (name.size() + 4) / 4, 0);
        op[0] = static_cast<u32>(op.size()) << 16 | OpName;
        op[1] = ids[generated];
        std::memcpy(op.data() + 2, name.data(), name.size());
        declarations.insert(declarations.begin() + static_cast<std::ptrdiff_t>(names_at), op.begin(), op.end());
    }
    bool functions_found = ids[constant] && ids[absolute] && ids[saturate] && ids[texture_2d] && ids[texture_cube] && ids[texture_3d] && ids[generated] &&
                           ids[splat] && ids[saturate_scalar] && ids[pick] && ids[pick_scalar] && ids[guard] && ids[constant_relative] && ids[a0_round] && ids[a0_floor] && ids[loop_runs] && ids[loop_address] && ids[loop_next] && ids[texture_lod] && ids[texture_weights] && ids[gradients] && ids[texture_2d_grad] && ids[texture_3d_grad] && ids[texture_cube_grad] && (pixel ? ids[interpolator] != 0 && ids[param_gen_fn] != 0 : true) && ids[vertex_fetch] != 0 &&
                           (!exporter || ids[export_end_fn] != 0);
    for (u32 n = 0; n < UCODE::V_COUNT; ++n)
        if (!vector_names[n].empty() && !ids[vector_first + n]) functions_found = false;
    for (u32 n = 0; n < UCODE::S_COUNT; ++n)
        if (!scalar_names[n].empty() && !ids[scalar_first + n]) functions_found = false;
    for (u32 n = 0; n < UCODE::V_COUNT; ++n)
        if (!vector_predicate_names[n].empty() && !ids[vector_predicate_first + n]) functions_found = false;
    for (u32 n = 0; n < UCODE::S_COUNT; ++n)
        if (!scalar_predicate_names[n].empty() && !ids[scalar_predicate_first + n]) functions_found = false;
    bool outputs_found = true;
    for (u32 n = 0; n < output_names.size(); ++n) outputs_found &= output_ids[n] != 0 || (pixel && n == PIXEL_DEPTH_OUTPUT);
    exports_depth = pixel && output_ids[PIXEL_DEPTH_OUTPUT] != 0;
    good = type_uint && type_float && type_vec4 && type_bool && entry_label && declarations_end && body && body_end > body && functions_found &&
           outputs_found && parameters == (pixel ? 0u : 1u);
}

namespace {
// XBOX360_PS_PROBE=hash:step:register[:scale[:bias]] (a debugging aid): the pixel shader of that hash (the
// extent log's ps) ends after that step (UCODE::listing's number, outside any loop), its colour 0 that temporary
// times scale plus bias (1 and 0 by default) and its other exports as the program left them: a target dump of
// the draw shows the register at every pixel. One replay a step bisects where a value goes wrong.
struct ps_probe {
    u64 hash{};
    u32 step{}, reg{};
    float scale{1}, bias{};
};
const ps_probe &probe_named() {
    static const ps_probe p = [] {
        ps_probe q;
        const char *e = std::getenv("XBOX360_PS_PROBE");
        if (!e) return q;
        char *end{};
        q.hash = std::strtoull(e, &end, 16);
        if (*end == ':') q.step = static_cast<u32>(std::strtoul(end + 1, &end, 0));
        if (*end == ':') q.reg = static_cast<u32>(std::strtoul(end + 1, &end, 0));
        if (*end == ':') q.scale = std::strtof(end + 1, &end);
        if (*end == ':') q.bias = std::strtof(end + 1, &end);
        return q;
    }();
    return p;
}
} // namespace

std::vector<u32> xenos_shader_generator::module(const UCODE::program &program, u32 interpolators, u32 param_gen, bool kills, u64 hash,
                                                const u16 *fetch_codes) const {
    if (exporter && UCODE::exports_in_loop(program)) return {};
    u32 bound = skeleton[3];
    std::vector<u32> constants, code;
    const auto put = [](std::vector<u32> &to, u32 op, std::initializer_list<u32> operands) {
        to.push_back(static_cast<u32>(operands.size() + 1) << 16 | op);
        to.insert(to.end(), operands);
    };
    std::unordered_map<u32, u32> uints;
    const auto uint_constant = [&](u32 value) {
        auto [found, added] = uints.try_emplace(value, bound);
        if (added) put(constants, OpConstant, {type_uint, bound++, value});
        return found->second;
    };
    const u32 zero_float = bound++, one_float = bound++, zero = bound++, zero_one = bound++, position_initial = bound++,
              ones = bound++;
    std::unordered_map<u32, u32> floats{{0u, zero_float}, {std::bit_cast<u32>(1.0f), one_float}};
    const auto float_constant = [&](float value) {
        auto [found, added] = floats.try_emplace(std::bit_cast<u32>(value), bound);
        if (added) put(constants, OpConstant, {type_float, bound++, std::bit_cast<u32>(value)});
        return found->second;
    };
    put(constants, OpConstant, {type_float, zero_float, 0});
    put(constants, OpConstant, {type_float, one_float, std::bit_cast<u32>(1.0f)});
    put(constants, OpConstantNull, {type_vec4, zero});
    // (0, 1, 0, 0): a fetch's ZERO and ONE selectors pick lanes 4 and 5 of a shuffle with it.
    put(constants, OpConstantComposite, {type_vec4, zero_one, zero_float, one_float, zero_float, zero_float});
    put(constants, OpConstantComposite, {type_vec4, position_initial, zero_float, zero_float, zero_float, one_float});
    put(constants, OpConstantComposite, {type_vec4, ones, one_float, one_float, one_float, one_float});
    const auto call_typed = [&](u32 type, u32 callee, std::initializer_list<u32> arguments) {
        const u32 id = bound++;
        code.push_back(static_cast<u32>(arguments.size() + 4) << 16 | OpFunctionCall);
        code.insert(code.end(), {type, id, ids[callee]});
        code.insert(code.end(), arguments);
        return id;
    };
    const auto call = [&](u32 callee, std::initializer_list<u32> arguments) {
        const u32 id = bound++;
        code.push_back(static_cast<u32>(arguments.size() + 4) << 16 | OpFunctionCall);
        code.insert(code.end(), {type_vec4, id, ids[callee]});
        code.insert(code.end(), arguments);
        return id;
    };
    const auto shuffle = [&](u32 first, u32 second, std::array<u32, 4> lanes) {
        const u32 id = bound++;
        put(code, OpVectorShuffle, {type_vec4, id, first, second, lanes[0], lanes[1], lanes[2], lanes[3]});
        return id;
    };
    // Write masks: bit 0 x .. bit 3 w.
    const auto masked = [&](u32 old, u32 value, u32 mask) {
        if (mask == 0xf) return value;
        return shuffle(old, value, {mask & 1 ? 4u : 0u, mask & 2 ? 5u : 1u, mask & 4 ? 6u : 2u, mask & 8 ? 7u : 3u});
    };
    // A fetch's destination selectors: 0-3 the fetched components, ZERO, ONE, KEEP the register's own.
    const auto fetched = [&](u32 old, u32 value, const std::array<u8, 4> &select) {
        if (select == std::array<u8, 4>{0, 1, 2, 3}) return value;
        std::array<u32, 4> lanes{};
        u32 keep = 0;
        for (u32 i = 0; i < 4; ++i) {
            const u8 s = select[i];
            lanes[i] = s < 4 ? s : s == UCODE::ZERO ? 4u : s == UCODE::ONE ? 5u : i;
            if (s == UCODE::KEEP) keep |= 1u << i;
        }
        const u32 v = shuffle(value, zero_one, lanes);
        return keep ? shuffle(v, old, {keep & 1 ? 4u : 0u, keep & 2 ? 5u : 1u, keep & 4 ? 6u : 2u, keep & 8 ? 7u : 3u}) : v;
    };

    std::array<u32, 64> r;
    r.fill(zero);
    // A depth export starts from the rasterised depth the skeleton put in x_depth.
    u32 depth_start = zero;
    if (pixel) {
        for (u32 i = 0; i < std::min(interpolators, 16u); ++i) r[i] = call(interpolator, {uint_constant(i)});
        if (param_gen < 64) r[param_gen] = call(param_gen_fn, {});
        if (program.exports_depth && output_ids[PIXEL_DEPTH_OUTPUT]) {
            depth_start = bound++;
            put(code, OpLoad, {type_vec4, depth_start, output_ids[PIXEL_DEPTH_OUTPUT]});
        }
    } else {
        // The vertex shader starts with the vertex's index in r0.x.
        r[0] = bound++;
        put(code, OpCompositeConstruct, {type_vec4, r[0], parameter, zero_float, zero_float, zero_float});
    }
    // The previous scalar result (ps), the predicate p0 (0 or 1), the address register a0, and the
    // loop's aL (0 outside any).
    u32 ps = zero_float, p0 = zero_float, a0 = zero_float, aL = zero_float;
    // The gradients setGradientH and setGradientV last set, and the LOD setTexLOD last set (in all four
    // components); 0 before.
    u32 grad_h = zero, grad_v = zero, tex_lod = zero;
    // A fetch's LOD constants for xenos_sample: its bias, whether explicit, whether it adds the register LOD.
    const auto lod_of = [&](const UCODE::texture_fetch &f) {
        const u32 id = bound++;
        const u32 bias = float_constant(f.lod_bias / 16.0f);
        put(constants, OpConstantComposite, {type_vec4, id, bias, f.explicit_lod ? one_float : zero_float,
                                             f.register_lod ? one_float : zero_float, zero_float});
        return id;
    };
    std::array<u32, outputs> out{};
    // The memory export's registers (exporter): eA and eM0-eM4, and what the program wrote of them since
    // the last export's end (eA's: 1; each element's: its components, 1 a component).
    u32 ea = zero, ea_written = zero_float;
    std::array<u32, 5> em, em_written;
    em.fill(zero);
    em_written.fill(zero);
    // An export's output, and its value before the program writes it.
    // A vertex shader's 62 the position, 0-15 the interpolators, 63 x_psize (point size, edge flag, kill).
    const auto output_of = [&](u32 dest) { return pixel ? (dest == 61 ? PIXEL_DEPTH_OUTPUT : dest) : dest == 62 ? 0u : dest == 63 ? 17u : 1u + dest; };
    const auto initial_of = [&](u32 o) { return !pixel && o == 0 ? position_initial : pixel && o == PIXEL_DEPTH_OUTPUT ? depth_start : zero; };
    std::unordered_map<u32, u32> constant_rows;
    const auto source = [&](const UCODE::alu::source &s) {
        u32 v;
        if (s.temporary) {
            v = r[s.index];
        } else if (s.relative) {
            v = call(constant_relative, {uint_constant(s.index + (pixel ? 256u : 0u)), s.loop_relative ? aL : a0});
        } else {
            const u32 index = s.index + (pixel ? 256u : 0u);
            u32 &held = constant_rows[index];
            if (!held) held = call(constant, {uint_constant(index)});
            v = held;
        }
        if (s.absolute) v = call(absolute, {v});
        if (s.swizzle != std::array<u8, 4>{0, 1, 2, 3}) v = shuffle(v, v, {s.swizzle[0], s.swizzle[1], s.swizzle[2], s.swizzle[3]});
        if (s.negate) {
            const u32 id = bound++;
            put(code, OpFNegate, {type_vec4, id, v});
            v = id;
        }
        return v;
    };

    // Each guard's value at the draw (xenos_guard: 1 met, 0 not), read once.
    std::unordered_map<i32, u32> guard_values;
    // A condition (a value of 0 or 1 and which it is to be) as a boolean, and conditions met together, each made once and
    // used by every write under it. Each write had picked its new value or the old once a condition, one after another, each
    // comparing again: nested jumps made three selects a write, 394 in one of Rise of the Tomb Raider's vertex shaders, and
    // AMD's compiler took 45 s over it.
    std::map<std::pair<u32, u32>, u32> conditions, together;
    const auto condition = [&](u32 value, u32 wanted) {
        u32 &held = conditions[{value, wanted}];
        if (!held) held = bound++, put(code, OpFOrdEqual, {type_bool, held, value, wanted});
        return held;
    };
    const auto both = [&](u32 a, u32 b) {
        if (!a || !b || a == b) return a ? a : b;
        u32 &held = together[{a, b}];
        if (!held) held = bound++, put(code, OpLogicalAnd, {type_bool, held, a, b});
        return held;
    };
    // `value` where the condition is met (0: always), else `other`.
    const auto pick_if = [&](u32 met, u32 type, u32 value, u32 other) {
        if (!met || value == other) return value;
        const u32 id = bound++;
        put(code, OpSelect, {type, id, met, value, other});
        return id;
    };
    // p0 as each jump on it found it (step::save_predicate), for the steps it jumps over.
    std::array<u32, 16> saved_p0;
    saved_p0.fill(zero_float);
    // The block being written (its label), and the loops open, innermost last: each one's header,
    // continue and merge blocks, the phis at its header for what its body writes (each with where
    // its value from the continue block goes, filled in at the loop's end), its counter (a float, 0
    // up), the aL round it, and the values read once before it (those its body reads do not reach
    // what follows the loop).
    u32 block = entry_label;
    struct phi {
        u32 *slot, id;
        size_t back;
    };
    struct open_loop {
        u32 header{}, cont{}, merge{}, counter{}, outer_al{};
        size_t counter_back{};
        std::vector<phi> phis;
        std::unordered_map<u32, u32> constant_rows;
        std::unordered_map<i32, u32> guard_values;
        std::map<std::pair<u32, u32>, u32> conditions, together;
    };
    std::vector<open_loop> loops;
    const ps_probe &probe = probe_named();
    const bool probing = pixel && probe.hash && hash == probe.hash && probe.reg < 64;
    for (size_t n = 0; n < program.steps.size(); ++n) {
        if (probing && n == size_t{probe.step} + 1 && loops.empty()) {
            const u32 scale = bound++, bias = bound++;
            const u32 sf = float_constant(probe.scale), bf = float_constant(probe.bias);
            put(constants, OpConstantComposite, {type_vec4, scale, sf, sf, sf, sf});
            put(constants, OpConstantComposite, {type_vec4, bias, bf, bf, bf, bf});
            out[0] = call(vector_first + UCODE::V_MAD, {r[probe.reg], scale, bias});
            break;
        }
        const auto &st = program.steps[n];
        // A predicated step's writes: the new value where p0 is its condition, the old elsewhere;
        // a guarded one's, the new value where its guard is met.
        const u32 want = st.condition ? one_float : zero_float, p_before = p0;
        u32 met = 0;
        if (st.guard >= 0) {
            u32 &held = guard_values[st.guard];
            if (!held) held = call_typed(type_float, guard, {uint_constant(static_cast<u32>(st.guard) + (pixel ? 64u : 0u))});
            met = held;
        }
        // The new value kept only where each saved predicate it asks for is that value (the jumps on
        // p0 over it not taken there), then its own predicate, then its guard.
        const auto jumps_met = [&] {
            u32 all = 0;
            for (u32 k = 0; k < 16; ++k)
                if ((st.saved >> k) & 1) all = both(all, condition(saved_p0[k], ((st.saved_want >> k) & 1) ? one_float : zero_float));
            return all;
        };
        const auto runs_here = [&] {
            u32 all = jumps_met();
            if (st.predicated) all = both(all, condition(p_before, want));
            return met ? both(all, condition(met, one_float)) : all;
        };
        const auto keep = [&](u32 old, u32 value) { return pick_if(runs_here(), type_vec4, value, old); };
        const auto keep_scalar = [&](u32 old, u32 value) { return pick_if(runs_here(), type_float, value, old); };
        switch (st.what) {
            case UCODE::step::kind::export_end:
                // The export's end, where this step runs (xenos_export.comp); what was written cleared
                // there.
                if (exporter) {
                    const u32 runs = keep_scalar(zero_float, one_float);
                    call_typed(type_float, export_end_fn,
                               {runs, ea, ea_written, em[0], em[1], em[2], em[3], em[4], em_written[0], em_written[1], em_written[2], em_written[3],
                                em_written[4]});
                    for (u32 &w : em_written) w = keep(w, zero);
                    ea_written = keep_scalar(ea_written, zero_float);
                }
                break;
            case UCODE::step::kind::save_predicate: {
                // Inside other jumps' ranges: p0 where their steps run, else its range's neutral value.
                const u32 neutral = st.neutral ? one_float : zero_float;
                saved_p0[st.save & 15] = st.never ? neutral : pick_if(jumps_met(), type_float, p0, neutral);
            } break;
            case UCODE::step::kind::loop_start: {
                // What the body writes, up to its loop_end (nested loops' bodies too).
                u64 regs = 0;
                u32 outs = 0;
                u16 saves = 0;
                bool writes_ps = false, writes_p0 = false, writes_a0 = false, writes_grads = false;
                for (size_t k = n + 1, depth = 0; k < program.steps.size(); ++k) {
                    const auto &b = program.steps[k];
                    if (b.what == UCODE::step::kind::loop_start) ++depth;
                    if (b.what == UCODE::step::kind::loop_end) {
                        if (!depth) break;
                        --depth;
                    }
                    if (b.what == UCODE::step::kind::vertex_fetch) regs |= u64{1} << b.vfetch.dst_reg;
                    if (b.what == UCODE::step::kind::texture_fetch) {
                        if (b.tfetch.query >= 4 && b.tfetch.query <= 6) writes_grads = true;
                        else regs |= u64{1} << b.tfetch.dst_reg;
                    }
                    if (b.what == UCODE::step::kind::save_predicate) saves |= static_cast<u16>(1u << (b.save & 15));
                    if (b.what != UCODE::step::kind::alu) continue;
                    const auto &a = b.op;
                    if (a.exporting) {
                        if (pixel || a.vector_dest < 32 || a.vector_dest >= 62) outs |= 1u << output_of(a.vector_dest);
                    } else {
                        if (a.vector_mask) regs |= u64{1} << a.vector_dest;
                        if (a.scalar_mask) regs |= u64{1} << a.scalar_dest;
                    }
                    writes_ps |= a.scalar_op != UCODE::S_RETAIN_PREV;
                    writes_p0 |= UCODE::vector_sets_predicate(a.vector_op) || UCODE::scalar_sets_predicate(a.scalar_op);
                    writes_a0 |= UCODE::sets_address(a.vector_op, a.scalar_op);
                }
                open_loop l;
                l.header = bound++;
                const u32 body_label = bound++;
                l.cont = bound++;
                l.merge = bound++;
                put(code, OpBranch, {l.header});
                put(code, OpLabel, {l.header});
                const auto add_phi = [&](u32 &slot, u32 type) {
                    const u32 id = bound++;
                    l.phis.push_back({&slot, id, code.size() + 5});
                    put(code, OpPhi, {type, id, slot, block, 0, l.cont});
                    slot = id;
                };
                for (u32 i = 0; i < 64; ++i)
                    if ((regs >> i) & 1) add_phi(r[i], type_vec4);
                for (u32 o = 0; o < outputs; ++o)
                    if ((outs >> o) & 1) {
                        if (!out[o]) out[o] = initial_of(o);
                        add_phi(out[o], type_vec4);
                    }
                if (writes_ps) add_phi(ps, type_float);
                if (writes_p0) add_phi(p0, type_float);
                if (writes_a0) add_phi(a0, type_float);
                if (writes_grads) {
                    add_phi(grad_h, type_vec4);
                    add_phi(grad_v, type_vec4);
                    add_phi(tex_lod, type_vec4);
                }
                for (u32 k = 0; k < 16; ++k)
                    if ((saves >> k) & 1) add_phi(saved_p0[k], type_float);
                l.counter = bound++;
                l.counter_back = code.size() + 5;
                put(code, OpPhi, {type_float, l.counter, zero_float, block, 0, l.cont});
                // aL for this iteration, and whether it runs: below the count, where the loop's guard is met.
                l.outer_al = aL;
                aL = call_typed(type_float, loop_address, {uint_constant(st.loop), l.counter, l.outer_al, st.repeat ? one_float : zero_float});
                // Inside jumps on p0's ranges: none of its iterations where their saved predicates skip it.
                const u32 runs = pick_if(jumps_met(), type_float, met ? met : one_float, zero_float);
                const u32 go = call_typed(type_bool, loop_runs, {uint_constant(st.loop), l.counter, runs});
                put(code, OpLoopMerge, {l.merge, l.cont, 0});
                put(code, OpBranchConditional, {go, body_label, l.merge});
                put(code, OpLabel, {body_label});
                block = body_label;
                l.constant_rows = constant_rows;
                l.guard_values = guard_values;
                l.conditions = conditions;
                l.together = together;
                loops.push_back(std::move(l));
            } break;
            case UCODE::step::kind::loop_end: {
                // The continue block: the next iteration (or past the count, at a predicated break),
                // back to the header; the phis given what the body left. After the loop, its
                // header's values.
                open_loop l = std::move(loops.back());
                loops.pop_back();
                put(code, OpBranch, {l.cont});
                put(code, OpLabel, {l.cont});
                const u32 next = call_typed(type_float, loop_next, {l.counter, p0, uint_constant(st.loop_break ? (st.condition ? 2u : 1u) : 0u)});
                code[l.counter_back] = next;
                put(code, OpBranch, {l.header});
                for (const phi &f : l.phis) {
                    code[f.back] = *f.slot;
                    *f.slot = f.id;
                }
                put(code, OpLabel, {l.merge});
                block = l.merge;
                aL = l.outer_al;
                constant_rows = std::move(l.constant_rows);
                guard_values = std::move(l.guard_values);
                conditions = std::move(l.conditions);
                together = std::move(l.together);
            } break;
            case UCODE::step::kind::vertex_fetch: {
                const auto &f = st.vfetch;
                const u32 index = bound++;
                put(code, OpCompositeExtract, {type_float, index, r[f.src_reg], f.src_component});
                const u32 flags = (f.index_rounded ? 1u : 0u) | (f.is_signed ? 2u : 0u) | (f.integer ? 4u : 0u);
                const u32 own = f.format < 64 && ids[vertex_fetch_first + f.format] ? vertex_fetch_first + f.format : 0;
                const u32 v = own ? call(own, {index, uint_constant(f.slot), uint_constant(f.offset), uint_constant(f.stride), uint_constant(flags)})
                                  : call(vertex_fetch, {index, uint_constant(f.slot), uint_constant(f.offset), uint_constant(f.stride),
                                                        uint_constant(f.format), uint_constant(flags)});
                r[f.dst_reg] = keep(r[f.dst_reg], fetched(r[f.dst_reg], v, f.dst_swizzle));
            } break;
            case UCODE::step::kind::texture_fetch: {
                const auto &f = st.tfetch;
                u32 coord;
                if (f.dimension == 0 && f.query == 0) {
                    // A 1D fetch: (x, 0.5) into the 2D texture a row tall (the middle of its row,
                    // normalised or not).
                    const u32 half = bound++;
                    put(constants, OpConstantComposite, {type_vec4, half, zero_float, float_constant(0.5f), zero_float, zero_float});
                    coord = shuffle(r[f.src_reg], half, {f.src_swizzle[0], 5u, 4u, 4u});
                } else {
                    coord = shuffle(r[f.src_reg], r[f.src_reg], {f.src_swizzle[0], f.src_swizzle[1], f.src_swizzle[2], f.src_swizzle[2]});
                }
                if (f.query == 4 || f.query == 5) {
                    // setGradientH or setGradientV: the source (x y z) kept for later fetches.
                    u32 &g = f.query == 4 ? grad_h : grad_v;
                    g = keep(g, shuffle(r[f.src_reg], r[f.src_reg], {f.src_swizzle[0], f.src_swizzle[1], f.src_swizzle[2], f.src_swizzle[2]}));
                    break;
                }
                if (f.query == 6) {
                    // setTexLOD: the source's x kept (in all four) for later fetches with register LOD.
                    const u32 x = f.src_swizzle[0];
                    tex_lod = keep(tex_lod, shuffle(r[f.src_reg], r[f.src_reg], {x, x, x, x}));
                    break;
                }
                // Its offsets, in texels (each in half texels).
                u32 offset = zero;
                if (f.offset != std::array<i8, 3>{}) {
                    offset = bound++;
                    put(constants, OpConstantComposite, {type_vec4, offset, float_constant(f.offset[0] * 0.5f), float_constant(f.offset[1] * 0.5f),
                                                         float_constant(f.offset[2] * 0.5f), zero_float});
                }
                const u32 known = uint_constant(fetch_codes && f.slot < 32 ? fetch_codes[f.slot] : 0u);
                const u32 v = f.register_gradients
                                  ? call(f.dimension == 3 ? texture_cube_grad : f.dimension == 2 ? texture_3d_grad : texture_2d_grad,
                                         {uint_constant(f.slot), coord, uint_constant(f.denormalized ? 1u : 0u), offset, grad_h, grad_v, known})
                                  : f.query ? call(f.query == 1 ? texture_lod : f.query == 2 ? texture_weights : gradients,
                                                   {uint_constant(f.slot), coord, uint_constant(f.denormalized ? 1u : 0u), offset})
                                            : call(f.dimension == 3 ? texture_cube : f.dimension == 2 ? texture_3d : texture_2d,
                                                   {uint_constant(f.slot), coord, uint_constant(f.denormalized ? 1u : 0u), offset, lod_of(f), tex_lod, known});
                r[f.dst_reg] = keep(r[f.dst_reg], fetched(r[f.dst_reg], v, f.dst_swizzle));
            } break;
            case UCODE::step::kind::alu: {
                const auto &a = st.op;
                // On an export both results go to the one register: where both masks have a
                // component it is 1, where neither has one 0 if export_zero (Xenia's masks).
                const u32 vector_mask = a.exporting ? a.vector_mask & ~a.scalar_mask : a.vector_mask;
                const u32 scalar_mask = a.exporting ? a.scalar_mask & ~a.vector_mask : a.scalar_mask;
                const u32 one_mask = a.exporting ? a.vector_mask & a.scalar_mask : 0u;
                const u32 zero_mask = a.exporting && a.export_zero ? 0xfu & ~(a.vector_mask | a.scalar_mask) : 0u;
                // Every source is read before either result is written.
                u32 v = 0;
                const bool vector_predicate = UCODE::vector_sets_predicate(a.vector_op);
                const bool vector_kill = UCODE::vector_kills(a.vector_op), scalar_kill = UCODE::scalar_kills(a.scalar_op);
                // A kill's gate: 1 where the instruction runs (its predicate's condition met), else 0;
                // the helper discards only through it (a predicated call still runs, its result kept or not).
                const auto gate = [&] {
                    if (!kills) return zero; // never discards: the instruction's result kept alone
                    return pick_if(runs_here(), type_vec4, ones, zero);
                };
                // a0 as this instruction sets it: written once its sources are all read.
                u32 a0_next = 0;
                if (vector_mask || vector_predicate || vector_kill || a.vector_op == UCODE::V_MAXA) {
                    const u32 n = UCODE::vector_sources(a.vector_op);
                    const u32 s1 = n >= 1 ? source(a.src[0]) : zero, s2 = n >= 2 ? source(a.src[1]) : zero,
                              s3 = vector_kill ? gate() : n >= 3 ? source(a.src[2]) : zero;
                    v = call(vector_first + a.vector_op, {s1, s2, s3});
                    if (a.vector_clamp) v = call(saturate, {v});
                    if (vector_predicate) p0 = keep_scalar(p0, call_typed(type_float, vector_predicate_first + a.vector_op, {s1, s2}));
                    if (a.vector_op == UCODE::V_MAXA) {
                        const u32 w = bound++;
                        put(code, OpCompositeExtract, {type_float, w, s1, 3u});
                        a0_next = call_typed(type_float, a0_round, {w});
                    }
                }
                u32 scalar = ps;
                if (a.scalar_op != UCODE::S_RETAIN_PREV) {
                    const auto operand = [&](const UCODE::alu::source &o) {
                        const u32 id = bound++;
                        put(code, OpCompositeExtract, {type_float, id, source(o), o.component});
                        return id;
                    };
                    const u32 sa = a.scalar_operands >= 1 ? operand(a.scalar_a) : zero_float;
                    u32 sb = a.scalar_operands >= 2 ? operand(a.scalar_b) : zero_float;
                    if (scalar_kill) {
                        const u32 id = bound++;
                        put(code, OpCompositeExtract, {type_float, id, gate(), 0u});
                        sb = id;
                    }
                    scalar = call_typed(type_float, scalar_first + a.scalar_op, {sa, sb, ps});
                    ps = keep_scalar(ps, scalar);
                    if (UCODE::scalar_sets_predicate(a.scalar_op))
                        p0 = keep_scalar(p0, call_typed(type_float, scalar_predicate_first + a.scalar_op, {sa}));
                    if (a.scalar_op == UCODE::S_MAXAS || a.scalar_op == UCODE::S_MAXASF)
                        a0_next = call_typed(type_float, a.scalar_op == UCODE::S_MAXAS ? a0_round : a0_floor, {sa});
                }
                if (a0_next) a0 = keep_scalar(a0, a0_next);
                u32 sv = 0;
                if (scalar_mask) sv = call(splat, {a.scalar_clamp ? call_typed(type_float, saturate_scalar, {scalar}) : scalar});
                if (a.exporting && !pixel && a.vector_dest >= 32 && a.vector_dest < 62) {
                    // eA (32) and eM0-eM4 (33-37): the memory export, which the CPU makes
                    // (xenos_export.h), or the exporter's compute shader.
                    if (exporter && a.vector_dest <= 37) {
                        u32 &slot = a.vector_dest == 32 ? ea : em[a.vector_dest - 33];
                        u32 e = slot;
                        if (vector_mask) e = masked(e, v, vector_mask);
                        if (scalar_mask) e = masked(e, sv, scalar_mask);
                        if (one_mask) e = masked(e, ones, one_mask);
                        if (zero_mask) e = masked(e, zero, zero_mask);
                        if (const u32 all = vector_mask | scalar_mask | one_mask | zero_mask) {
                            slot = keep(slot, e);
                            if (a.vector_dest == 32) ea_written = keep_scalar(ea_written, one_float);
                            else {
                                u32 &w = em_written[a.vector_dest - 33];
                                w = keep(w, masked(w, ones, all));
                            }
                        }
                    }
                } else if (a.exporting) {
                    const u32 o = output_of(a.vector_dest);
                    const u32 initial = initial_of(o);
                    u32 e = out[o] ? out[o] : initial;
                    if (vector_mask) e = masked(e, v, vector_mask);
                    if (scalar_mask) e = masked(e, sv, scalar_mask);
                    if (one_mask) e = masked(e, ones, one_mask);
                    if (zero_mask) e = masked(e, zero, zero_mask);
                    if (vector_mask | scalar_mask | one_mask | zero_mask) out[o] = keep(out[o] ? out[o] : initial, e);
                } else {
                    if (vector_mask) r[a.vector_dest] = keep(r[a.vector_dest], masked(r[a.vector_dest], v, vector_mask));
                    if (scalar_mask) r[a.scalar_dest] = keep(r[a.scalar_dest], masked(r[a.scalar_dest], sv, scalar_mask));
                }
            } break;
        }
    }
    for (u32 o = 0; o < outputs; ++o)
        if (out[o] && output_ids[o]) put(code, OpStore, {output_ids[o], out[o]});
    put(code, OpReturn, {});

    std::vector<u32> made;
    made.reserve(skeleton.size() + constants.size() + code.size());
    made.insert(made.end(), declarations.begin(), declarations.end());
    made.insert(made.end(), constants.begin(), constants.end());
    made.insert(made.end(), skeleton.begin() + declarations_end, skeleton.begin() + body);
    made.insert(made.end(), code.begin(), code.end());
    made.insert(made.end(), skeleton.begin() + body_end, skeleton.end());
    made[3] = bound;
    return made;
}

// The driver caches' stamp (xenos_renderer: the skeletons' words are mixed in after). It had been this
// file's compile time, so every build that rebuilt it (any change to xenos_draw.h) dropped every
// game's driver caches and the pack's threads built every pipeline again from nothing at the next
// start (Deus Ex: 0.8-1.3 s each on the efficiency cores, draws waiting on them for seconds). A
// driver's pipeline cache is keyed by the shaders' own code (MoltenVK by each SPIR-V module's size and
// hash): a translator that writes other code misses it and builds, so a stale entry is never used.
// Raise TRANSLATOR_CACHE_VERSION only to drop the caches on purpose (their size, a driver's fault).
u64 xenos_shader_generator::build_stamp() {
    constexpr u64 TRANSLATOR_CACHE_VERSION = 1;
    return 0xcbf29ce484222325ull ^ (TRANSLATOR_CACHE_VERSION * 0x100000001b3ull);
}
