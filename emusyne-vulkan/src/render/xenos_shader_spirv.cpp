#include "helpers/test_env.h"
#include "xenos_shader_spirv.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <tuple>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string_view>
#include <map>
#include <unordered_map>

namespace UCODE = XBOX360::XENOS::UCODE;

namespace {
enum : u32 {
    OpExtInst = 12, OpVariable = 59, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpArrayLength = 68, OpDecorate = 71, OpVectorExtractDynamic = 77,
    OpCompositeInsert = 82, OpSampledImage = 86, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88, OpImageFetch = 95,
    OpImage = 100, OpImageQuerySizeLod = 103, OpImageQuerySize = 104, OpImageQueryLevels = 106, OpReturnValue = 254,
    OpName = 5, OpMemberName = 6, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpConstant = 43,
    OpConstantComposite = 44, OpConstantNull = 46, OpFunction = 54, OpFunctionParameter = 55, OpFunctionEnd = 56,
    OpFunctionCall = 57, OpLoad = 61, OpStore = 62, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81,
    OpFNegate = 127, OpLogicalAnd = 167, OpSelect = 169, OpFOrdEqual = 180, OpPhi = 245, OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpReturn = 253
};
constexpr std::string_view base_names[] = {
    "xenos_constant", "xenos_abs", "xenos_saturate", "xenos_vertex_fetch", "xenos_texture_2d", "xenos_interpolator",
    "xenos_generated", "xenos_splat", "xenos_saturate_scalar", "xenos_pick", "xenos_pick_scalar", "xenos_texture_cube", "xenos_texture_3d",
    "xenos_guard", "xenos_constant_relative", "xenos_a0_round", "xenos_a0_floor", "xenos_param_gen",
    "xenos_loop_runs", "xenos_loop_address", "xenos_loop_next", "xenos_texture_lod", "xenos_texture_weights", "xenos_gradients", "xenos_texture_2d_grad",
    "xenos_export_end", "xenos_texture_3d_grad", "xenos_texture_cube_grad",
    "xenos_zero_by", "xenos_zero_by_scalar", "xenos_p_mul", "xenos_p_mad", "xenos_p_dp4", "xenos_p_dp3", "xenos_p_dp2add", "xenos_p_muls",
    "xenos_within", "xenos_within_scalar",
    "xenos_coord_texels", "xenos_coord_offset", "xenos_sample_2d", "xenos_sample_2d_level", "xenos_sample_2d_reg", "xenos_sample_2d_level_reg",
    "xenos_result_plain", "xenos_result_gamma", "xenos_result_common", "xenos_fetch_result", "xenos_quad_any", "xenos_open_run_8", "xenos_open_run_16", "xenos_open_run_32", "xenos_open_run_64", "xenos_open_got_8",
    "xenos_open_got_16", "xenos_open_got_32", "xenos_open_got_64", "xenos_open_kept", "xenos_open_out", "xenos_inputs_kept",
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
// SPIR-V's operand layouts: the words of an instruction that are ids are those before `literal_from` and those from `then` on
// ({0, 0}: an instruction not listed here). All of these but OpStore have their type at word 1 and their result at word 2.
struct id_words {
    u32 literal_from, then;
};
constexpr id_words ids_of(u32 op, u32 count) {
    // Conversions and OpBitcast; arithmetic; OpAny to the comparisons and OpSelect; shifts and bit operations; derivatives.
    if ((op >= 109 && op <= 116) || op == 124 || (op >= 126 && op <= 152) || (op >= 154 && op <= 191) || (op >= 194 && op <= 205) ||
        (op >= 207 && op <= 215))
        return {count, count};
    switch (op) {
        case OpFunctionCall:
        case OpCompositeConstruct:
        case OpAccessChain:
        case OpInBoundsAccessChain:
        case OpVectorExtractDynamic:
        case OpSampledImage:
        case OpImage:
        case OpImageQuerySizeLod:
        case OpImageQuerySize:
        case OpImageQueryLevels: return {count, count};
        case OpStore: return {3, count};
        case OpLoad:
        case OpArrayLength:
        case OpCompositeExtract: return {4, count};
        case OpCompositeInsert:
        case OpVectorShuffle: return {5, count};
        case OpExtInst: return {4, 5};
        // The image operands' mask at word 5, their ids after it.
        case OpImageSampleImplicitLod:
        case OpImageSampleExplicitLod:
        case OpImageFetch: return {5, 6};
        default: return {0, 0};
    }
}
} // namespace

xenos_shader_generator::xenos_shader_generator(std::span<const u32> code, bool is_pixel, bool is_exporter, bool copies_in)
    : pixel(is_pixel), exporter(is_exporter && !is_pixel), copy_helpers(copies_in), skeleton(code) {
    if (code.size() < 5 || code[0] != 0x07230203) return;
    const std::span<const std::string_view> output_names = pixel      ? std::span<const std::string_view>(pixel_outputs)
                                                           : exporter ? std::span<const std::string_view>()
                                                                      : std::span<const std::string_view>(vertex_outputs);
    u32 in_function = 0, parameters = 0, blocks = 0;
    std::vector<u32> int_types;
    std::unordered_set<u32> decorated;
    straight read;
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
                    // (A format's own: its number behind the name, and nothing else there, as xenos_vertex_fetch_open is not one.)
                    if (constexpr std::string_view fetch = "xenos_vertex_fetch_"; plain.starts_with(fetch) && plain.size() > fetch.size() &&
                                                                                  plain.find_first_not_of("0123456789", fetch.size()) == plain.npos)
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
            case OpTypeVoid: type_void = w[1]; break;
            case OpTypeInt:
                if (w[2] == 32 && !w[3]) type_uint = w[1];
                if (w[2] == 32) int_types.push_back(w[1]);
                break;
            case OpConstant:
                if (count == 4 && std::ranges::find(int_types, w[1]) != int_types.end()) index_values[w[2]] = w[3];
                break;
            case OpDecorate: decorated.insert(w[1]); break;
            case OpTypeFloat: if (w[2] == 32) type_float = w[1]; break;
            case OpTypeVector:
                if (w[2] == type_float && w[3] == 4) type_vec4 = w[1];
                if (w[2] == type_float && w[3] == 2) type_vec2 = w[1];
                break;
            case OpFunction:
                if (!declarations_end) declarations_end = static_cast<u32>(at);
                in_function = w[2];
                read = {};
                blocks = 0;
                break;
            case OpFunctionParameter:
                if (in_function == ids[generated]) {
                    parameter = w[2];
                    ++parameters;
                }
                read.parameters.push_back(w[2]);
                break;
            case OpLabel:
                if (in_function == ids[generated] && !body) {
                    body = static_cast<u32>(at) + count;
                    entry_label = w[1];
                }
                if (!blocks++) read.from = static_cast<u32>(at) + count;
                break;
            case OpReturnValue:
                read.to = static_cast<u32>(at);
                read.returned = w[1];
                break;
            case OpFunctionEnd:
                if (in_function == ids[generated] && !body_end) body_end = static_cast<u32>(at);
                else if (blocks == 1 && read.returned && copies(read, decorated)) straights.emplace(in_function, std::move(read));
                break;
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
    for (u32 n = zero_by; n <= keep_within_scalar; ++n) functions_found &= ids[n] != 0;
    pieces = pixel && type_vec2;
    for (u32 n = coord_texels; n <= result_general; ++n) pieces &= ids[n] != 0;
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
// Which words of a SPIR-V instruction are ids, each given to `f` by its place; false for an operation not known here. Those listed
// are the ones with a literal among their operands; of the others allowed every operand is an id.
template <typename F>
bool each_id(const u32 *w, F &&f) {
    const u32 op = w[0] & 0xffff, count = w[0] >> 16;
    const auto ids = [&](u32 from, u32 to) {
        for (u32 n = from; n < std::min(to, count); ++n) f(n);
        return true;
    };
    switch (op) {
        case 10: case 14: case 17: case 56: case 252: case 253: case 255: return true; // extension, memory model, capability, ends
        case 11: case 16: case 19: case 20: case 21: case 22: case 26: case 71: case 72: case 247: return ids(1, 2);
        case 23: case 24: case 25: case 27: case 41: case 42: case 43: case 46: case 48: case 49: case 50: return ids(1, 3); // (types, constants)
        case 32: ids(1, 2); return ids(3, 4);                 // a pointer type's storage class
        case 12: ids(1, 4); return ids(5, count);             // an extended instruction's number
        case 54: ids(1, 3); return ids(4, 5);                 // a function's control
        case 59: ids(1, 3); return ids(4, 5);                 // a variable's storage class
        case 61: return count == 4 && ids(1, 4);              // a load; a store: no memory operands
        case 62: return count == 3 && ids(1, 3);
        case 68: case 81: return ids(1, 4);                   // a runtime array's member, a component
        case 79: case 82: return ids(1, 5);                   // a shuffle's lanes, a component put in
        case 87: case 88: case 95: case 98: ids(1, 5); return ids(6, count); // image operands' mask
        case 89: case 90: case 96: case 97: ids(1, 6); return ids(7, count);
        case 99: ids(1, 4); return ids(5, count);
        case 246: return ids(1, 3);                           // a loop's control
        case 250: return count == 4 && ids(1, 4);             // no weights
        case 251:
            ids(1, 3);
            for (u32 n = 4; n < count; n += 2) f(n);
            return true;
        case 15: {                                            // an entry point's name
            f(2);
            u32 n = 3;
            while (n < count && (w[n] >> 24)) ++n;
            return ids(n + 1, count);
        }
        default: break;
    }
    const bool all = (op >= 28 && op <= 30) || op == 33 || op == 44 || op == 55 || op == 57 || op == 65 || op == 66 || op == 77 || op == 80 || op == 83 ||
                     op == 84 || op == 86 || op == 100 || (op >= 103 && op <= 107) || (op >= 109 && op <= 215) || (op >= 224 && op <= 242) || op == 245 ||
                     op == 248 || op == 249 || op == 254;
    return all && ids(1, count);
}

// A module with only what its entry point reaches: functions, types, constants, their decorations, each where it is first used,
// the ids anew from 1 in that order. The skeleton holds every operation there is, 165 functions of which a shader uses some 30: a
// change to any one of them made every shader of every game new to the drivers' pipeline caches, and a game's thousands were all
// built again (a minute and more on a Steam Deck, for each game). So a module depends on what it uses alone, and is a third as
// long. Empty where an operation is not known (each_id).
std::vector<u32> lean(const std::vector<u32> &m) {
    const u32 bound = m[3];
    std::vector<u32> declared(bound), function(bound); // by id: where its declaration, its function begins
    std::unordered_map<u32, std::vector<u32>> decorations;
    std::vector<u32> head, order, functions; // where they begin; functions by id, as they are reached
    u32 entry = 0;
    for (size_t at = 5; at < m.size();) {
        const u32 *const w = &m[at], op = w[0] & 0xffff, count = w[0] >> 16;
        if (!count || at + count > m.size()) return {};
        if (op == 54) {
            function[w[2]] = static_cast<u32>(at);
            while (at < m.size() && (m[at] & 0xffff) != 56) at += std::max(m[at] >> 16, 1u);
            at += 1;
            continue;
        }
        if (op == 71 || op == 72) decorations[w[1]].push_back(static_cast<u32>(at));
        else if ((op >= 19 && op <= 33) || op == 11) declared[w[1]] = static_cast<u32>(at);
        else if ((op >= 41 && op <= 46) || op == 59) declared[w[2]] = static_cast<u32>(at);
        else if (op >= 3 && op <= 8) {} // names, sources, lines
        else if (op == 10 || (op >= 14 && op <= 17)) head.push_back(static_cast<u32>(at));
        else return {};
        if (op == 15) entry = w[2];
        at += count;
    }
    if (!entry || !function[entry]) return {};
    bool known = true;
    std::vector<bool> seen(bound);
    std::vector<u32> decorated;
    const auto need = [&](const auto &self, u32 id) -> void {
        if (id >= bound) { known = false; return; }
        if (seen[id]) return;
        seen[id] = true;
        if (const auto d = decorations.find(id); d != decorations.end()) decorated.insert(decorated.end(), d->second.begin(), d->second.end());
        if (function[id]) functions.push_back(id);
        else if (const u32 at = declared[id]) {
            known &= each_id(&m[at], [&](u32 n) { self(self, m[at + n]); }); // what it is made of before it
            order.push_back(at);
        }
    };
    const auto walk = [&](u32 at) { known &= each_id(&m[at], [&](u32 n) { need(need, m[at + n]); }); };
    for (const u32 at : head) walk(at);
    for (size_t n = 0; n < functions.size() && known; ++n)
        for (u32 at = function[functions[n]]; (m[at] & 0xffff) != 56; at += m[at] >> 16) walk(at);
    if (!known) return {};
    std::vector<u32> out(m.begin(), m.begin() + 5), renamed(bound);
    out.reserve(m.size() / 2);
    u32 next = 1;
    const auto put = [&](u32 at) {
        const size_t to = out.size();
        out.insert(out.end(), m.begin() + at, m.begin() + at + (m[at] >> 16));
        each_id(&m[at], [&](u32 n) {
            u32 &id = renamed[m[at + n]];
            if (!id) id = next++;
            out[to + n] = id;
        });
    };
    // As SPIR-V lays a module out: capabilities, extensions, the instruction sets imported, the memory model, the entry point and
    // its modes, decorations, declarations, functions.
    const auto put_head = [&](std::initializer_list<u32> ops) {
        for (const u32 op : ops)
            for (const u32 at : head)
                if ((m[at] & 0xffff) == op) put(at);
    };
    put_head({17, 10});
    for (const u32 at : order)
        if ((m[at] & 0xffff) == 11) put(at);
    put_head({14, 15, 16});
    for (const u32 at : decorated) put(at);
    for (const u32 at : order)
        if ((m[at] & 0xffff) != 11) put(at);
    for (const u32 id : functions)
        for (u32 at = function[id];; at += m[at] >> 16) {
            put(at);
            if ((m[at] & 0xffff) == 56) break;
        }
    out[3] = next;
    return out;
}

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

// What is known of a value, a component each (a scalar's in the first): n up to 128: finite, and below 2^n in magnitude;
// UNKNOWN: it may be infinite or NaN; and whether it is never below zero.
constexpr u8 UNKNOWN = 255;
struct range {
    std::array<u8, 4> most{UNKNOWN, UNKNOWN, UNKNOWN, UNKNOWN};
    std::array<bool, 4> positive{};
    bool operator==(const range &) const = default;
};
constexpr range each(u8 n, bool positive = false) { return {{n, n, n, n}, {positive, positive, positive, positive}}; }
constexpr u8 within(u32 n) { return n > 128 ? UNKNOWN : static_cast<u8>(n); }
constexpr u8 sum(u8 a, u8 b) { return within(std::max(a, b) + 1u); }
constexpr u8 product(u8 a, u8 b) { return within(u32{a} + b); }
constexpr bool is_finite(u8 n) { return n <= 128; }
// What an infinity is made, and a value as large (an overflow, a division by nothing): 2^64, over any reciprocal square root of
// a normal float's.
constexpr float LARGEST = 18446744073709551616.0f;
constexpr u8 LARGEST_BOUND = 65;

// A vector operation's result: its products' `p` (worked out with what is known of the pairs) and its sources.
range vector_range(u32 op, const range &p, const range &a, const range &b, const range &c) {
    range r;
    const auto all = [&](u8 most, bool positive) { r = each(most, positive); };
    for (u32 i = 0; i < 4; ++i) {
        u8 &m = r.most[i];
        bool &over = r.positive[i];
        switch (op) {
            case UCODE::V_ADD: m = sum(a.most[i], b.most[i]), over = a.positive[i] && b.positive[i]; break;
            case UCODE::V_MUL: m = p.most[i], over = p.positive[i]; break;
            case UCODE::V_MAD: m = sum(p.most[i], c.most[i]), over = p.positive[i] && c.positive[i]; break;
            case UCODE::V_MAX: case UCODE::V_MAXA: m = std::max(a.most[i], b.most[i]), over = a.positive[i] || b.positive[i]; break;
            case UCODE::V_MIN: m = std::max(a.most[i], b.most[i]), over = a.positive[i] && b.positive[i]; break;
            case UCODE::V_SEQ: case UCODE::V_SGT: case UCODE::V_SGE: case UCODE::V_SNE: m = 1, over = true; break;
            case UCODE::V_FRC: m = is_finite(a.most[i]) ? 1 : UNKNOWN, over = true; break;
            case UCODE::V_TRUNC: m = a.most[i], over = a.positive[i]; break;
            case UCODE::V_FLOOR: m = sum(a.most[i], 0), over = a.positive[i]; break;
            case UCODE::V_CND_EQ: case UCODE::V_CND_GE: case UCODE::V_CND_GT:
                m = std::max(b.most[i], c.most[i]), over = b.positive[i] && c.positive[i];
                break;
            default: break;
        }
    }
    switch (op) {
        case UCODE::V_DP4: all(within(std::max({p.most[0], p.most[1], p.most[2], p.most[3]}) + 2u), p.positive[0] && p.positive[1] && p.positive[2] && p.positive[3]); break;
        case UCODE::V_DP3: all(within(std::max({p.most[0], p.most[1], p.most[2]}) + 2u), p.positive[0] && p.positive[1] && p.positive[2]); break;
        case UCODE::V_DP2ADD: all(within(std::max({p.most[0], p.most[1], c.most[0]}) + 2u), p.positive[0] && p.positive[1] && c.positive[0]); break;
        case UCODE::V_MAX4: all(std::max({a.most[0], a.most[1], a.most[2], a.most[3]}), a.positive[0] || a.positive[1] || a.positive[2] || a.positive[3]); break;
        case UCODE::V_DST: r = {{1, p.most[1], a.most[2], b.most[3]}, {true, p.positive[1], a.positive[2], b.positive[3]}}; break;
        case 18: { // cube
            const u8 m = std::max({a.most[0], a.most[2], a.most[3]});
            r = {{m, m, within(m + 1u), 3}, {false, false, true, true}};
        } break;
        default:
            if (UCODE::vector_kills(op)) all(1, true);
            break;
    }
    return r;
}

// A scalar's.
struct scalar_range {
    u8 most{UNKNOWN};
    bool positive{};
};
// A scalar operation's result, a product's (`p`) apart; `bounded`: it may be infinite only as an overflow or a division by
// nothing, or not at all, and is to be kept within LARGEST.
scalar_range scalar_result(u32 op, scalar_range a, scalar_range b, scalar_range ps, scalar_range p, bool &bounded) {
    const bool known = is_finite(a.most);
    bounded = false;
    switch (op) {
        case 0: case 44: case 45: return {sum(a.most, b.most), a.positive && b.positive};
        case 1: return {sum(a.most, ps.most), a.positive && ps.positive};
        case 25: case 46: case 47: return {sum(a.most, b.most)};
        case 26: return {sum(a.most, ps.most)};
        case 2: case 3: case 42: case 43: return p;
        case 5: case UCODE::S_MAXAS: case UCODE::S_MAXASF: return {std::max(a.most, b.most), a.positive || b.positive};
        case 6: return {std::max(a.most, b.most), a.positive && b.positive};
        case 7: case 8: case 9: case 10: return {1, true}; // the comparisons
        case 11: return {known ? u8{1} : UNKNOWN, true}; // frcs
        case 12: return a;
        case 13: return {sum(a.most, 0), a.positive};
        case 14: // exp
            bounded = known && a.most > 6;
            return {a.most <= 6 ? static_cast<u8>(1u << a.most) : UNKNOWN, true};
        case 15: case 16: bounded = known && a.positive; return {}; // logc, log
        case 17: case 19: bounded = known; return {UNKNOWN, a.positive}; // rcpc, rcp
        case 18: return {known ? u8{128} : UNKNOWN, a.positive}; // rcpf: an infinity made 0
        case 20: case 22: bounded = known && a.positive; return {UNKNOWN, true}; // rsqc, rsq
        case 21: return {known && a.positive ? LARGEST_BOUND : UNKNOWN, true}; // rsqf
        case 27: case 28: case 29: case 30: return {1, true}; // setp_eq to setp_ge
        case 40: return {known && a.positive ? static_cast<u8>(a.most / 2 + 1) : UNKNOWN, true}; // sqrt
        case 48: case 49: return {known ? u8{1} : UNKNOWN}; // sin, cos: at most 1
        default: return UCODE::scalar_kills(op) ? scalar_range{1, true} : scalar_range{};
    }
}
} // namespace

// glslang's unoptimised code keeps each local of a helper in a variable, stored whole and loaded whole or through a chain of
// constant indices: a helper whose locals are used in no other way, of one block and of instructions ids_of() lists.
bool xenos_shader_generator::copies(const straight &s, const std::unordered_set<u32> &decorated) const {
    std::unordered_map<u32, bool> locals; // whether stored to yet
    std::unordered_map<u32, u32> chains;  // a chain into a local: which
    for (u32 at = s.from; at < s.to;) {
        const u32 op = skeleton[at] & 0xffff, count = skeleton[at] >> 16;
        const u32 *w = &skeleton[at];
        at += count;
        if (op == OpVariable) {
            if (count < 4 || decorated.contains(w[2])) return false;
            locals[w[2]] = count > 4;
            continue;
        }
        const id_words ids = ids_of(op, count);
        if (!ids.literal_from || (op != OpStore && (count < 3 || decorated.contains(w[2])))) return false;
        u32 first = 1;
        switch (op) {
            case OpStore:
                if (const auto l = locals.find(w[1]); l != locals.end()) {
                    l->second = true;
                    first = 2;
                }
                break;
            case OpLoad:
                if (const auto l = locals.find(w[3]); l != locals.end()) {
                    if (!l->second) return false;
                    continue;
                }
                if (const auto c = chains.find(w[3]); c != chains.end()) {
                    if (!locals[c->second]) return false;
                    continue;
                }
                break;
            case OpAccessChain:
            case OpInBoundsAccessChain:
                if (locals.contains(w[3])) {
                    for (u32 i = 4; i < count; ++i)
                        if (!index_values.contains(w[i])) return false;
                    chains[w[2]] = w[3];
                    continue;
                }
                break;
            default: break;
        }
        for (u32 i = first; i < count; ++i)
            if ((i < ids.literal_from || i >= ids.then) && (locals.contains(w[i]) || chains.contains(w[i]))) return false;
    }
    return !locals.contains(s.returned) && !chains.contains(s.returned);
}

// A local is the value last stored to it (a load through a chain an OpCompositeExtract of that), so that no variable, load or
// store of one is left for the driver.
u32 xenos_shader_generator::copy_in(std::vector<u32> &code, u32 &bound, const straight &s, std::span<const u32> arguments, u32 depth) const {
    std::vector<std::pair<u32, u32>> now, held;
    struct chain {
        u32 id, local, first, count;
    };
    std::vector<chain> chains;
    std::vector<u32> indices;
    const auto find = [](std::vector<std::pair<u32, u32>> &in, u32 id) -> u32 * {
        for (auto &[from, to] : in)
            if (from == id) return &to;
        return nullptr;
    };
    const auto mapped = [&](u32 id) {
        const u32 *to = find(now, id);
        return to ? *to : id;
    };
    for (size_t n = 0; n < s.parameters.size() && n < arguments.size(); ++n) now.emplace_back(s.parameters[n], arguments[n]);
    for (u32 at = s.from; at < s.to;) {
        const u32 op = skeleton[at] & 0xffff, count = skeleton[at] >> 16;
        const u32 *w = &skeleton[at];
        at += count;
        switch (op) {
            case OpVariable: held.emplace_back(w[2], count > 4 ? mapped(w[4]) : 0u); continue;
            case OpStore:
                if (u32 *value = find(held, w[1])) {
                    *value = mapped(w[2]);
                    continue;
                }
                break;
            case OpAccessChain:
            case OpInBoundsAccessChain:
                if (find(held, w[3])) {
                    chains.push_back({w[2], w[3], static_cast<u32>(indices.size()), count - 4});
                    for (u32 i = 4; i < count; ++i) indices.push_back(index_values.at(w[i]));
                    continue;
                }
                break;
            case OpLoad: {
                if (const u32 *value = find(held, w[3])) {
                    now.emplace_back(w[2], *value);
                    continue;
                }
                const auto c = std::ranges::find(chains, w[3], &chain::id);
                if (c != chains.end()) {
                    const u32 id = bound++;
                    code.push_back((4 + c->count) << 16 | OpCompositeExtract);
                    code.insert(code.end(), {w[1], id, *find(held, c->local)});
                    code.insert(code.end(), indices.begin() + c->first, indices.begin() + c->first + c->count);
                    now.emplace_back(w[2], id);
                    continue;
                }
            } break;
            case OpFunctionCall:
                if (const auto inner = straights.find(w[3]); inner != straights.end() && depth < 8 && count - 4 <= 16) {
                    std::array<u32, 16> passed{};
                    for (u32 i = 4; i < count; ++i) passed[i - 4] = mapped(w[i]);
                    const u32 value = copy_in(code, bound, inner->second, std::span<const u32>(passed.data(), count - 4), depth + 1);
                    now.emplace_back(w[2], value);
                    continue;
                }
                break;
            default: break;
        }
        const id_words ids = ids_of(op, count);
        const size_t start = code.size();
        code.insert(code.end(), w, w + count);
        for (u32 i = 1; i < count; ++i)
            if (i < ids.literal_from || i >= ids.then) code[start + i] = mapped(w[i]);
        if (op != OpStore) {
            code[start + 2] = bound;
            now.emplace_back(w[2], bound++);
        }
    }
    return mapped(s.returned);
}

std::vector<u32> xenos_shader_generator::module(const UCODE::program &program, u32 interpolators, u32 param_gen, bool kills, u64 hash,
                                                const u16 *fetch_codes, sizes constants_are, const u64 *guards, const UCODE::open_layout *layout,
                                                bool inputs_kept) const {
    if (exporter && UCODE::exports_in_loop(program)) return {};
    if (layout && (layout->group_of.size() != program.steps.size() || layout->out_of.size() != program.steps.size() || !ids[open_run_8] || !ids[open_kept] || !ids[open_out] || !type_void))
        return {};
    // With a layout, each interpolator it writes goes where the draw says (UCODE::open_layout::outs): asked at its first place.
    std::array<u8, 18> first_place;
    first_place.fill(UCODE::open_layout::NONE);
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
    // What is known of the values made so far (nothing of those not in it), and where their components come from: a shuffle's,
    // a scalar's own; a component of its own otherwise. As (value << 2 | component), with what was done to its sign: NEGATED, or
    // made ABSOLUTE.
    constexpr u64 NEGATED = u64{1} << 63, ABSOLUTE = u64{1} << 62;
    const auto place = [](u64 from) { return from & ~(NEGATED | ABSOLUTE); };
    std::unordered_map<u32, range> ranges{{zero, each(0, true)}, {zero_float, each(0, true)}, {one_float, each(1, true)}, {ones, each(1, true)},
                                          {zero_one, {{0, 1, 0, 0}, {true, true, true, true}}}};
    using places = std::array<u64, 4>;
    std::unordered_map<u32, places> origins;
    const auto range_of = [&](u32 id) {
        const auto found = ranges.find(id);
        return found == ranges.end() ? range{} : found->second;
    };
    const auto note = [&](u32 id, const range &b) {
        if (b != range{}) ranges[id] = b;
        return id;
    };
    const auto origin_of = [&](u32 id) {
        const auto found = origins.find(id);
        const u64 own = u64{id} << 2;
        return found == origins.end() ? places{own, own | 1, own | 2, own | 3} : found->second;
    };
    // The sums of squares made (dot products of a vector by itself, by where they are), of which components; and the reciprocal
    // square roots, of which value.
    std::unordered_map<u64, places> squares;
    std::unordered_map<u64, u64> roots;
    constexpr u64 NOWHERE = ~u64{};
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
    const auto copied = [&](u32 callee, std::initializer_list<u32> arguments, u32 &id) {
        const auto s = copy_helpers ? straights.find(ids[callee]) : straights.end();
        if (s == straights.end()) return false;
        id = copy_in(code, bound, s->second, std::span<const u32>(arguments.begin(), arguments.size()));
        return true;
    };
    const auto call_typed = [&](u32 type, u32 callee, std::initializer_list<u32> arguments) {
        if (u32 value; copied(callee, arguments, value)) return value;
        const u32 id = bound++;
        code.push_back(static_cast<u32>(arguments.size() + 4) << 16 | OpFunctionCall);
        code.insert(code.end(), {type, id, ids[callee]});
        code.insert(code.end(), arguments);
        return id;
    };
    const auto call = [&](u32 callee, std::initializer_list<u32> arguments) {
        if (u32 value; copied(callee, arguments, value)) return value;
        const u32 id = bound++;
        code.push_back(static_cast<u32>(arguments.size() + 4) << 16 | OpFunctionCall);
        code.insert(code.end(), {type_vec4, id, ids[callee]});
        code.insert(code.end(), arguments);
        return id;
    };
    const auto shuffle = [&](u32 first, u32 second, std::array<u32, 4> lanes) {
        const u32 id = bound++;
        put(code, OpVectorShuffle, {type_vec4, id, first, second, lanes[0], lanes[1], lanes[2], lanes[3]});
        const range a = range_of(first), b = range_of(second);
        const places from_a = origin_of(first), from_b = origin_of(second);
        range r;
        places &from = origins[id];
        for (u32 i = 0; i < 4; ++i) {
            const bool other = lanes[i] >= 4;
            const u32 lane = lanes[i] & 3;
            r.most[i] = (other ? b : a).most[lane], r.positive[i] = (other ? b : a).positive[lane], from[i] = (other ? from_b : from_a)[lane];
        }
        return note(id, r);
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

    // A pixel shader's products: Xenos's zero rule (xenos_mul_legacy) kept to the factors that may be infinite or NaN, each
    // made zero where its other factor is zero; none for a square. An infinity a finite value can give (a reciprocal, a
    // logarithm, an overflow) is made LARGEST there instead, which a zero makes zero as any other. (Not a vertex shader's: a
    // draw's positions come out to the bit as another program's that makes the same ones.) XBOX360_ZERO_RULE=1 (a test
    // switch): the rule on every product, and every read through its picks (below).
    static const bool rule_everywhere = std::getenv("XBOX360_ZERO_RULE") && std::getenv("XBOX360_ZERO_RULE")[0] == '1';
    const bool sparing = pixel && !rule_everywhere;
    std::array<u32, 16> masks{};
    const auto mask_of = [&](u32 mask) {
        u32 &held = masks[mask];
        if (!held) {
            held = bound++;
            const auto one = [&](u32 bit) { return mask & bit ? one_float : zero_float; };
            put(constants, OpConstantComposite, {type_vec4, held, one(1), one(2), one(4), one(8)});
        }
        return held;
    };

    std::array<u32, 64> r;
    r.fill(zero);
    // A depth export starts from the rasterised depth the skeleton put in x_depth.
    u32 depth_start = zero;
    if (pixel) {
        // (Kept to 2^40: finite, for the zero rule's sake.)
        for (u32 i = 0; i < std::min(interpolators, 16u); ++i) {
            r[i] = call(interpolator, {uint_constant(i)});
            if (sparing) r[i] = note(call(keep_within, {r[i], float_constant(std::ldexp(1.0f, 40))}), each(41));
        }
        if (param_gen < 64) r[param_gen] = note(call(param_gen_fn, {}), each(16)); // window coordinates, and 0 to 1 within a point
        // (All of them read, whichever the program reads: xenos_inputs_kept.)
        if (inputs_kept && ids[inputs_kept_fn] && type_void) put(code, OpFunctionCall, {type_void, bound++, ids[inputs_kept_fn]});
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
    // What a product of two components can be: a square (both factors of one sign) is never negative; a component by the reciprocal of a length it is part
    // of, up to 2 (that made LARGEST for a vector so small that its squares are nothing); a value by its own reciprocal
    // square root, its square root.
    const auto pair_range = [&](u8 a, bool a_positive, u64 a_from, u8 b, bool b_positive, u64 b_from) -> scalar_range {
        scalar_range p{product(a, b), a_from == b_from || (a_positive && b_positive)};
        if (!is_finite(a) || !is_finite(b)) return p;
        for (const auto &[x, x_most, by] : {std::tuple{place(a_from), a, place(b_from)}, std::tuple{place(b_from), b, place(a_from)}}) {
            const auto root = roots.find(by);
            if (root == roots.end()) continue;
            if (root->second == x) p.most = std::min<u8>(p.most, static_cast<u8>(x_most / 2 + 2));
            if (const auto of = squares.find(root->second); of != squares.end() && std::ranges::find(of->second, x) != of->second.end()) p.most = std::min<u8>(p.most, 2);
        }
        return p;
    };
    // A vector product's factors guarded in the components it uses, or 0 for an operation that is none; `p`: its products'.
    const auto vector_product = [&](u32 op, u32 used, u32 s1, u32 s2, u32 s3, range &p) -> u32 {
        const u32 plain = op == UCODE::V_MUL ? plain_mul : op == UCODE::V_MAD ? plain_mad : op == UCODE::V_DP4 ? plain_dp4 : op == UCODE::V_DP3 ? plain_dp3
                          : op == UCODE::V_DP2ADD ? plain_dp2add : 0u;
        const range x = range_of(s1), y = range_of(s2);
        const places from_x = origin_of(s1), from_y = origin_of(s2);
        for (u32 i = 0; i < 4; ++i) {
            const scalar_range q = pair_range(x.most[i], x.positive[i], from_x[i], y.most[i], y.positive[i], from_y[i]);
            p.most[i] = q.most, p.positive[i] = q.positive;
        }
        if (!sparing || !plain) return 0;
        used = op == UCODE::V_DP4 ? 0xfu : op == UCODE::V_DP3 ? 7u : op == UCODE::V_DP2ADD ? 3u : used;
        u32 first = 0, second = 0;
        for (u32 i = 0; i < 4; ++i) {
            if (!((used >> i) & 1) || place(from_x[i]) == place(from_y[i])) continue;
            if (!is_finite(x.most[i])) first |= 1u << i;
            if (!is_finite(y.most[i])) second |= 1u << i;
        }
        const u32 f1 = first ? call(zero_by, {s1, s2, mask_of(first)}) : s1, f2 = second ? call(zero_by, {s2, s1, mask_of(second)}) : s2;
        const u32 v = call(plain, {f1, f2, s3});
        // A dot product by itself: the squares of which components.
        const u32 terms = op == UCODE::V_DP4 ? 4u : op == UCODE::V_DP3 ? 3u : op == UCODE::V_DP2ADD && range_of(s3).positive[0] ? 2u : 0u;
        if (op != UCODE::V_MUL && op != UCODE::V_MAD) origins[v] = {u64{v} << 2, u64{v} << 2, u64{v} << 2, u64{v} << 2};
        if (terms && std::equal(from_x.begin(), from_x.begin() + terms, from_y.begin())) {
            places of{NOWHERE, NOWHERE, NOWHERE, NOWHERE};
            std::transform(from_x.begin(), from_x.begin() + terms, of.begin(), place);
            squares[u64{v} << 2] = of;
        }
        return v;
    };
    const auto scalar_product = [&](u32 a, u32 b) {
        const bool square = place(origin_of(a)[0]) == place(origin_of(b)[0]);
        const u32 f1 = square || is_finite(range_of(a).most[0]) ? a : call_typed(type_float, zero_by_scalar, {a, b}),
                  f2 = square || is_finite(range_of(b).most[0]) ? b : call_typed(type_float, zero_by_scalar, {b, a});
        return call_typed(type_float, plain_muls, {f1, f2});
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
    // The conditions one is made of (itself, where it is not several met together), in order.
    std::unordered_map<u32, std::vector<u32>> parts;
    const auto parts_of = [&](u32 met) {
        const auto found = parts.find(met);
        return found == parts.end() ? std::vector<u32>{met} : found->second;
    };
    const auto both = [&](u32 a, u32 b) {
        if (!a || !b || a == b) return a ? a : b;
        u32 &held = together[{a, b}];
        if (!held) {
            held = bound++, put(code, OpLogicalAnd, {type_bool, held, a, b});
            const std::vector<u32> x = parts_of(a), y = parts_of(b);
            std::ranges::set_union(x, y, std::back_inserter(parts[held]));
        }
        return held;
    };
    // What each pick below chose between, and under which condition: a step that runs only where that condition is met reads
    // the new value itself (`now`), not the pick. A program's jumps leave most of its writes under one, and each read had gone
    // through its pick: a third of the instructions in Rise of the Tomb Raider's largest pixel shaders, and what is known of
    // the new value lost with the old one's. `here`: the conditions of the step being written; `alike`: those of them that
    // are the same for every pixel of the draw (guards), all a texture fetch's coordinates may go by, as its level comes from
    // the pixels beside it, where the others need not be met.
    struct picked {
        u32 met, value, other;
    };
    std::unordered_map<u32, picked> picks;
    std::vector<u32> here, alike;
    const auto now_by = [&](u32 id, const std::vector<u32> &met) {
        for (auto at = picks.find(id); !met.empty() && at != picks.end() && std::ranges::includes(met, parts_of(at->second.met)); at = picks.find(id)) id = at->second.value;
        return id;
    };
    const auto now = [&](u32 id) { return now_by(id, here); };
    // `value` where the condition is met (0: always), else `other`.
    const auto pick_if = [&](u32 met, u32 type, u32 value, u32 other) {
        // (Over an earlier pick on the same condition: over what that one kept.)
        if (const auto under = picks.find(other); met && under != picks.end() && under->second.met == met) other = under->second.other;
        if (!met || value == other) return value;
        const u32 id = bound++;
        put(code, OpSelect, {type, id, met, value, other});
        picks[id] = {met, value, other};
        const range a = range_of(value), b = range_of(other);
        range r;
        for (u32 i = 0; i < 4; ++i) r.most[i] = std::max(a.most[i], b.most[i]), r.positive[i] = a.positive[i] && b.positive[i];
        return note(id, r);
    };
    std::unordered_map<u32, u32> constant_rows;
    const range constant_bound = constants_are == sizes::BOUNDED ? each(CONSTANT_BOUND) : range{};
    // sizes::KEPT: what a constant or a fetch gives, no size known of it, kept within 2^CONSTANT_BOUND.
    const bool keeps = sparing && constants_are == sizes::KEPT;
    const auto kept = [&](u32 v) { return keeps ? note(call(keep_within, {v, float_constant(std::ldexp(1.0f, CONSTANT_BOUND))}), each(CONSTANT_BOUND + 1)) : v; };
    const auto source = [&](const UCODE::alu::source &s) {
        u32 v;
        if (s.temporary) {
            v = now(r[s.index]);
        } else if (s.relative) {
            v = kept(call(constant_relative, {uint_constant(s.index + (pixel ? 256u : 0u)), s.loop_relative ? aL : a0}));
        } else {
            const u32 index = s.index + (pixel ? 256u : 0u);
            u32 &held = constant_rows[index];
            if (!held) held = kept(note(call(constant, {uint_constant(index)}), constant_bound));
            v = held;
        }
        if (s.absolute) {
            const u32 of = v;
            v = call(absolute, {of});
            range b = range_of(of);
            b.positive = {true, true, true, true};
            note(v, b);
            places from = origin_of(of);
            for (u64 &at : from) at = place(at) | ABSOLUTE;
            origins[v] = from;
        }
        if (s.swizzle != std::array<u8, 4>{0, 1, 2, 3}) v = shuffle(v, v, {s.swizzle[0], s.swizzle[1], s.swizzle[2], s.swizzle[3]});
        if (s.negate) {
            const u32 id = bound++;
            put(code, OpFNegate, {type_vec4, id, v});
            range b = range_of(v);
            b.positive = {};
            note(id, b);
            places from = origin_of(v);
            for (u64 &at : from) at ^= NEGATED;
            origins[id] = from;
            v = id;
        }
        return v;
    };

    // p0 as each jump on it found it (step::save_predicate), for the steps it jumps over.
    std::array<u32, 16> saved_p0;
    saved_p0.fill(zero_float);
    const auto never_below = [](u32 sign) { return (sign & 3) == 0 || (sign & 3) == 3; };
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
    // The parts of the program its jumps on p0 leave out, and long runs of steps under one predicate, are branched over. (Each had been
    // run by every pixel, each write a choice between its new value and the old: of the 86 steps of Rise of the Tomb Raider's
    // sun 55 are for the pixels it lights.) A step's own choices stay, so a pixel that comes along changes nothing it would not;
    // where no pixel does (none of its block of four, where a texture's level is worked out in there) those on the branch's
    // condition go. XBOX360_JUMPS=n (tests'): the least worth a branch, about a step each and five for a texture; 0: none.
    struct open_jump {
        size_t end{};
        u32 before{}, merge{};
        u16 saved{}, saved_want{}; // the jumps it stands for (step::saved), met by every pixel in it (`alone`)
        u32 p0{}, want{};          // or the predicate
        bool alone{};
        std::vector<u32> had;
        std::unordered_map<u32, u32> constant_rows;
        std::unordered_map<i32, u32> guard_values;
        std::map<std::pair<u32, u32>, u32> conditions, together;
    };
    std::vector<open_jump> jumps;
    static const u32 least = test_env("XBOX360_JUMPS") ? static_cast<u32>(std::strtoul(test_env("XBOX360_JUMPS"), nullptr, 0)) : 12u;
    const bool jumping = least && !exporter && ids[quad_any];
    const auto each_state = [&](auto &&f) {
        for (u32 &v : r) f(v, type_vec4);
        for (u32 &v : out) f(v, type_vec4);
        for (u32 *v : {&grad_h, &grad_v, &tex_lod}) f(*v, type_vec4);
        for (u32 *v : {&ps, &p0, &a0}) f(*v, type_float);
        for (u32 &v : saved_p0) f(v, type_float);
    };
    const auto close_jump = [&] {
        open_jump j = std::move(jumps.back());
        jumps.pop_back();
        const u32 from = block;
        put(code, OpBranch, {j.merge});
        put(code, OpLabel, {j.merge});
        block = j.merge;
        size_t at = 0;
        each_state([&](u32 &v, u32 type) {
            const u32 old = j.had[at++];
            if (v == old) return;
            const u32 id = bound++;
            put(code, OpPhi, {type, id, v, from, old, j.before});
            const range a = range_of(v), b = range_of(old);
            range either;
            for (u32 i = 0; i < 4; ++i) either.most[i] = std::max(a.most[i], b.most[i]), either.positive[i] = a.positive[i] && b.positive[i];
            v = note(id, either);
        });
        constant_rows = std::move(j.constant_rows);
        guard_values = std::move(j.guard_values);
        conditions = std::move(j.conditions);
        together = std::move(j.together);
    };
    // From step n up to `end`, where all of them are left out unless `met` holds.
    const auto open_the_jump = [&](size_t n, open_jump j, u32 met, bool levels) {
        for (size_t k = n; k < j.end; ++k)
            if (const auto &a = program.steps[k].op; program.steps[k].what == UCODE::step::kind::alu && a.exporting && (pixel || a.vector_dest < 32 || a.vector_dest >= 62))
                if (u32 &o = out[output_of(a.vector_dest)]; !o) o = initial_of(output_of(a.vector_dest));
        u32 left_out = bound++;
        const u32 as_float = bound++;
        put(code, OpSelect, {type_float, as_float, met, one_float, zero_float});
        const u32 any = levels ? call_typed(type_float, quad_any, {as_float}) : as_float;
        left_out = bound++;
        put(code, OpFOrdEqual, {type_bool, left_out, any, zero_float});
        j.alone = !levels;
        j.before = block;
        const u32 body = bound++;
        j.merge = bound++;
        each_state([&](u32 &v, u32) { j.had.push_back(v); });
        j.constant_rows = constant_rows, j.guard_values = guard_values, j.conditions = conditions, j.together = together;
        put(code, OpSelectionMerge, {j.merge, 0});
        put(code, OpBranchConditional, {left_out, j.merge, body});
        put(code, OpLabel, {body});
        block = body;
        jumps.push_back(std::move(j));
    };
    // What a run of steps from n is worth, up to where `in` no longer holds or a loop begun before it ends; whether a texture's
    // level is worked out in it. Its end is after its last step outside any loop of its own.
    struct stretch {
        size_t end{};
        u32 worth{};
        bool levels{};
    };
    const auto stretch_from = [&](size_t n, auto &&in) {
        stretch s{n}, now{n};
        for (size_t k = n, depth = 0; k < program.steps.size(); ++k) {
            const auto &t = program.steps[k];
            if (!in(t, k)) break;
            switch (t.what) {
                case UCODE::step::kind::loop_start: ++depth, now.worth += 8; break;
                case UCODE::step::kind::loop_end:
                    if (!depth) return s;
                    --depth;
                    break;
                case UCODE::step::kind::texture_fetch:
                    now.worth += t.tfetch.query >= 4 ? 1 : 5;
                    now.levels |= pixel && (t.tfetch.query == 1 || t.tfetch.query == 3 || (!t.tfetch.query && !t.tfetch.explicit_lod && !t.tfetch.register_gradients));
                    break;
                case UCODE::step::kind::vertex_fetch: now.worth += 3; break;
                case UCODE::step::kind::alu: ++now.worth; break;
                default: break;
            }
            now.end = k + 1;
            if (!depth) s = now;
        }
        return s;
    };
    const auto open_jumps = [&](size_t n) {
        for (;;) {
            const auto &st = program.steps[n];
            u16 open = 0;
            for (const open_jump &j : jumps) open |= j.saved;
            // The jump over the most steps from here first: those inside it after.
            stretch best{n};
            u32 bit = 16;
            for (u32 k = 0; k < 16; ++k)
                if (((st.saved & ~open) >> k) & 1) {
                    const stretch s = stretch_from(n, [&](const auto &t, size_t) { return ((t.saved >> k) & 1) && ((t.saved_want ^ st.saved_want) >> k & 1) == 0; });
                    if (s.end > best.end) best = s, bit = k;
                }
            // (None may end past one it is in.)
            if (bit < 16 && best.worth >= least && (jumps.empty() || best.end <= jumps.back().end)) {
                open_jump j;
                j.end = best.end, j.saved = static_cast<u16>(1u << bit), j.saved_want = static_cast<u16>(st.saved_want & j.saved);
                const u32 met = condition(saved_p0[bit], j.saved_want ? one_float : zero_float);
                open_the_jump(n, std::move(j), met, best.levels);
                continue;
            }
            if (!st.predicated || (st.what != UCODE::step::kind::alu && st.what != UCODE::step::kind::texture_fetch && st.what != UCODE::step::kind::vertex_fetch)) return;
            for (const open_jump &j : jumps)
                if (j.p0 == p0 && j.want == (st.condition ? one_float : zero_float)) return;
            bool changed = false;
            const stretch s = stretch_from(n, [&](const auto &t, size_t) {
                if (changed || !t.predicated || t.condition != st.condition || t.what == UCODE::step::kind::loop_start || t.what == UCODE::step::kind::loop_end) return false;
                changed = t.what == UCODE::step::kind::alu && (UCODE::vector_sets_predicate(t.op.vector_op) || UCODE::scalar_sets_predicate(t.op.scalar_op));
                return true;
            });
            if (s.worth < least || (!jumps.empty() && s.end > jumps.back().end)) return;
            open_jump j;
            j.end = s.end, j.p0 = p0, j.want = st.condition ? one_float : zero_float;
            const u32 met = condition(p0, j.want);
            open_the_jump(n, std::move(j), met, s.levels);
            return;
        }
    };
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
        while (!jumps.empty() && jumps.back().end == n) close_jump();
        if (jumping) open_jumps(n);
        const auto &st = program.steps[n];
        // A predicated step's writes: the new value where p0 is its condition, the old elsewhere;
        // a guarded one's, the new value where its guard is met.
        const u32 want = st.condition ? one_float : zero_float, p_before = p0;
        u32 met = 0;
        if (st.guard >= 0 && guards) {
            // Known: a step they turn off is not there (a loop's own two stay, its count none).
            const bool on = (*guards >> st.guard) & 1;
            if (!on && (st.what == UCODE::step::kind::alu || st.what == UCODE::step::kind::vertex_fetch || st.what == UCODE::step::kind::texture_fetch)) continue;
            met = on ? 0 : zero_float;
        } else if (st.guard >= 0) {
            u32 &held = guard_values[st.guard];
            if (!held) held = call_typed(type_float, guard, {uint_constant(static_cast<u32>(st.guard) + (pixel ? 64u : 0u))});
            met = held;
        }
        // The new value kept only where each saved predicate it asks for is that value (the jumps on
        // p0 over it not taken there), then its own predicate, then its guard.
        // (Not asked again within a branch on them that no other pixel takes.)
        u16 taken = 0;
        bool p0_taken = false;
        for (const open_jump &j : jumps)
            if (j.alone) taken |= j.saved, p0_taken |= j.p0 && j.p0 == p_before && j.want == want;
        const auto jumps_met = [&] {
            u32 all = 0;
            for (u32 k = 0; k < 16; ++k)
                if (((st.saved & ~taken) >> k) & 1) all = both(all, condition(saved_p0[k], ((st.saved_want >> k) & 1) ? one_float : zero_float));
            return all;
        };
        const auto runs_here = [&] {
            u32 all = jumps_met();
            if (st.predicated && !p0_taken) all = both(all, condition(p_before, want));
            return met ? both(all, condition(met, one_float)) : all;
        };
        here.clear(), alike.clear();
        if (sparing && (st.what == UCODE::step::kind::alu || st.what == UCODE::step::kind::vertex_fetch || st.what == UCODE::step::kind::texture_fetch)) {
            if (const u32 all = runs_here()) here = parts_of(all);
            if (taken || p0_taken) {
                for (u32 k = 0; k < 16; ++k)
                    if (((st.saved & taken) >> k) & 1) here.push_back(condition(saved_p0[k], ((st.saved_want >> k) & 1) ? one_float : zero_float));
                if (st.predicated && p0_taken) here.push_back(condition(p_before, want));
                std::ranges::sort(here);
                here.erase(std::unique(here.begin(), here.end()), here.end());
            }
            if (met) alike.push_back(condition(met, one_float));
        }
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
                if (layout) {
                    // A run of them at once, at its first: none loads what another does, and each group's indices are what the ones
                    // before it loaded, or were there before the run.
                    const size_t step = static_cast<size_t>(&st - program.steps.data()), first = layout->group_of[step];
                    if (step && layout->group_of[step - 1] == first) break;
                    const u32 size = layout->fetches <= 8 ? 0 : layout->fetches <= 16 ? 1 : layout->fetches <= 32 ? 2 : 3;
                    const std::array<u32, 64> before = r;
                    for (size_t g = first; g < layout->groups.size() && (g == first || layout->groups[g].goes_on); ++g) {
                        const auto &group = layout->groups[g];
                        std::array<u32, 4> index;
                        index.fill(zero_float);
                        for (u32 k = 0; k < group.sources; ++k) {
                            index[k] = bound++;
                            put(code, OpCompositeExtract, {type_float, index[k], now((g == first ? before : r)[group.source[k].first]), group.source[k].second});
                        }
                        const u32 indices = bound++;
                        put(code, OpCompositeConstruct, {type_vec4, indices, index[0], index[1], index[2], index[3]});
                        put(code, OpFunctionCall, {type_void, bound++, ids[open_run_8 + size], indices, uint_constant(group.first)});
                        for (size_t n = 0; n < group.steps.size(); ++n) {
                            const u32 to = program.steps[group.steps[n]].vfetch.dst_reg, rank = uint_constant(static_cast<u32>(group.first + n)), old = now(r[to]);
                            u32 got = call(open_got_8 + size, {rank});
                            if (old != zero) got = call(open_kept, {rank, got, old});
                            r[to] = keep(r[to], got);
                        }
                    }
                    break;
                }
                const u32 index = bound++;
                put(code, OpCompositeExtract, {type_float, index, now(r[f.src_reg]), f.src_component});
                const u32 flags = (f.index_rounded ? 1u : 0u) | (f.is_signed ? 2u : 0u) | (f.integer ? 4u : 0u);
                const u32 own = f.format < 64 && ids[vertex_fetch_first + f.format] ? vertex_fetch_first + f.format : 0;
                const u32 v = own ? call(own, {index, uint_constant(f.slot), uint_constant(f.offset), uint_constant(f.stride), uint_constant(flags)})
                                  : call(vertex_fetch, {index, uint_constant(f.slot), uint_constant(f.offset), uint_constant(f.stride),
                                                        uint_constant(f.format), uint_constant(flags)});
                r[f.dst_reg] = keep(r[f.dst_reg], fetched(now(r[f.dst_reg]), v, f.dst_swizzle));
            } break;
            case UCODE::step::kind::texture_fetch: {
                const auto &f = st.tfetch;
                u32 coord;
                const u32 from = now_by(r[f.src_reg], alike);
                if (f.dimension == 0 && f.query == 0) {
                    // A 1D fetch: (x, 0.5) into the 2D texture a row tall (the middle of its row,
                    // normalised or not).
                    const u32 half = bound++;
                    put(constants, OpConstantComposite, {type_vec4, half, zero_float, float_constant(0.5f), zero_float, zero_float});
                    coord = shuffle(from, half, {f.src_swizzle[0], 5u, 4u, 4u});
                } else {
                    coord = shuffle(from, from, {f.src_swizzle[0], f.src_swizzle[1], f.src_swizzle[2], f.src_swizzle[2]});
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
                const u32 named = fetch_codes && f.slot < 32 ? fetch_codes[f.slot] : 0u;
                const u32 known = uint_constant(named);
                u32 v;
                if (pieces && f.dimension <= 1 && !f.query && !f.register_gradients) {
                    const u32 slot = uint_constant(f.slot), own = float_constant(f.lod_bias / 16.0f);
                    u32 at = bound++;
                    put(code, OpVectorShuffle, {type_vec2, at, coord, coord, 0, 1});
                    if (f.denormalized) at = call_typed(type_vec2, coord_texels, {slot, at});
                    if (f.offset[0] || f.offset[1]) at = call_typed(type_vec2, coord_offset, {slot, at, offset});
                    const u32 sampled = f.register_lod ? call(f.explicit_lod ? sample_2d_level_reg : sample_2d_reg, {slot, at, own, tex_lod})
                                                       : call(f.explicit_lod ? sample_2d_level : sample_2d, {slot, at, own});
                    const u32 conversion = named & 0x1fffu;
                    v = named == FETCH_COMMON ? call(result_common, {slot, sampled})
                        : !(named & 0x8000u) ? call(result_general, {slot, sampled, known})
                        : conversion == 0 ? call(result_plain, {slot, sampled})
                        : conversion == 0x3f ? call(result_gamma, {slot, sampled}) : call(result_general, {slot, sampled, known});
                } else
                    v = f.register_gradients
                                  ? call(f.dimension == 3 ? texture_cube_grad : f.dimension == 2 ? texture_3d_grad : texture_2d_grad,
                                         {uint_constant(f.slot), coord, uint_constant(f.denormalized ? 1u : 0u), offset, grad_h, grad_v, known})
                                  : f.query ? call(f.query == 1 ? texture_lod : f.query == 2 ? texture_weights : gradients,
                                                   {uint_constant(f.slot), coord, uint_constant(f.denormalized ? 1u : 0u), offset})
                                            : call(f.dimension == 3 ? texture_cube : f.dimension == 2 ? texture_3d : texture_2d,
                                                   {uint_constant(f.slot), coord, uint_constant(f.denormalized ? 1u : 0u), offset, lod_of(f), tex_lod, known});
                // What a sample can be, where the draw's fetch constant says it (xenos_renderer::recipe_of).
                if (!(named & 0x8000u)) {
                    if (!f.query) v = kept(v);
                } else if (!f.query) {
                    const u32 code = fetch_codes[f.slot], most = code & FETCH_HALF;
                    if (most == FETCH_HALF) {
                        if (sparing) v = note(call(keep_within, {v, float_constant(131071.0f)}), each(17));
                    } else if (most == FETCH_FINITE) {
                        note(v, each(17));
                    } else if (most == FETCH_UNIT) {
                        // (Never below zero where its sign is unsigned or gamma.)
                        range b = each(1);
                        for (u32 i = 0; i < 4; ++i) b.positive[i] = never_below(code >> (2 * i));
                        note(v, b);
                    }
                }
                r[f.dst_reg] = keep(r[f.dst_reg], fetched(now(r[f.dst_reg]), v, f.dst_swizzle));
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
                    const range x = range_of(s1), y = range_of(s2), z = range_of(s3);
                    range p;
                    v = vector_product(a.vector_op, vector_mask, s1, s2, s3, p);
                    if (!v) v = call(vector_first + a.vector_op, {s1, s2, s3});
                    range is = vector_range(a.vector_op, p, x, y, z);
                    if (a.vector_clamp) {
                        v = note(call(saturate, {v}), each(1, true));
                    } else {
                        // An overflow finite factors can make: kept within LARGEST.
                        const bool wide = a.vector_op == UCODE::V_ADD || a.vector_op == UCODE::V_MUL || a.vector_op == UCODE::V_MAD;
                        const u32 op = a.vector_op, of = wide ? vector_mask : op == UCODE::V_DP4 ? 0xfu : op == UCODE::V_DP3 ? 7u : op == UCODE::V_DP2ADD ? 3u : 0u;
                        bool over = false, known = sparing && of;
                        for (u32 i = 0; i < 4; ++i)
                            if ((of >> i) & 1) {
                                over |= !is_finite(is.most[i]);
                                known &= is_finite(x.most[i]) && is_finite(y.most[i]) && (op != UCODE::V_MAD || is_finite(z.most[i]));
                            }
                        if (op == UCODE::V_DP2ADD) known &= is_finite(z.most[0]);
                        if (over && known) {
                            v = call(keep_within, {v, float_constant(LARGEST)});
                            for (u8 &m : is.most) m = std::min(m, LARGEST_BOUND);
                        }
                        note(v, is);
                    }
                    if (vector_predicate) p0 = keep_scalar(p0, call_typed(type_float, vector_predicate_first + a.vector_op, {s1, s2}));
                    if (a.vector_op == UCODE::V_MAXA) {
                        const u32 w = bound++;
                        put(code, OpCompositeExtract, {type_float, w, s1, 3u});
                        a0_next = call_typed(type_float, a0_round, {w});
                    }
                }
                u32 scalar = now(ps);
                if (a.scalar_op != UCODE::S_RETAIN_PREV) {
                    const auto operand = [&](const UCODE::alu::source &o) {
                        const u32 id = bound++, from = source(o);
                        put(code, OpCompositeExtract, {type_float, id, from, o.component});
                        const range all = range_of(from);
                        const u64 at = origin_of(from)[o.component];
                        origins[id] = {at, at, at, at};
                        return note(id, each(all.most[o.component], all.positive[o.component]));
                    };
                    const u32 sa = a.scalar_operands >= 1 ? operand(a.scalar_a) : zero_float;
                    u32 sb = a.scalar_operands >= 2 ? operand(a.scalar_b) : zero_float;
                    if (scalar_kill) {
                        const u32 id = bound++;
                        put(code, OpCompositeExtract, {type_float, id, gate(), 0u});
                        sb = id;
                    }
                    const u32 op = a.scalar_op, last = now(ps), second = op == 1 || op == 3 || op == 26 ? last : sb;
                    const bool times = op == 2 || op == 3 || op == 42 || op == 43, plus = op == 0 || op == 1 || op == 25 || op == 26 || (op >= 44 && op <= 47);
                    const auto known_of = [&](u32 id) {
                        const range all = range_of(id);
                        return scalar_range{all.most[0], all.positive[0]};
                    };
                    const scalar_range x = known_of(sa), y = known_of(second);
                    scalar = sparing && times ? scalar_product(sa, second) : call_typed(type_float, scalar_first + op, {sa, sb, last});
                    bool bounded = false;
                    scalar_range is = scalar_result(op, x, known_of(sb), known_of(last), pair_range(x.most, x.positive, origin_of(sa)[0], y.most, y.positive, origin_of(second)[0]), bounded);
                    bounded |= (times || plus) && !is_finite(is.most) && is_finite(x.most) && is_finite(y.most);
                    if (bounded && sparing) {
                        scalar = call_typed(type_float, keep_within_scalar, {scalar, float_constant(LARGEST)});
                        is.most = LARGEST_BOUND;
                        if (op == 20 || op == 22) roots[u64{scalar} << 2] = place(origin_of(sa)[0]);
                    }
                    note(scalar, each(is.most, is.positive));
                    ps = keep_scalar(ps, scalar);
                    if (UCODE::scalar_sets_predicate(a.scalar_op))
                        p0 = keep_scalar(p0, call_typed(type_float, scalar_predicate_first + a.scalar_op, {sa}));
                    if (a.scalar_op == UCODE::S_MAXAS || a.scalar_op == UCODE::S_MAXASF)
                        a0_next = call_typed(type_float, a.scalar_op == UCODE::S_MAXAS ? a0_round : a0_floor, {sa});
                }
                if (a0_next) a0 = keep_scalar(a0, a0_next);
                u32 sv = 0;
                if (scalar_mask) {
                    const range all = range_of(scalar);
                    sv = call(splat, {a.scalar_clamp ? call_typed(type_float, saturate_scalar, {scalar}) : scalar});
                    note(sv, a.scalar_clamp ? each(1, true) : each(all.most[0], all.positive[0]));
                    if (!a.scalar_clamp) {
                        const u64 at = origin_of(scalar)[0];
                        origins[sv] = {at, at, at, at};
                    }
                }
                if (a.exporting && !pixel && a.vector_dest >= 32 && a.vector_dest < 62) {
                    // eA (32) and eM0-eM4 (33-37): the memory export, which the CPU makes
                    // (xenos_export.h), or the exporter's compute shader.
                    if (exporter && a.vector_dest <= 37) {
                        u32 &slot = a.vector_dest == 32 ? ea : em[a.vector_dest - 33];
                        u32 e = now(slot);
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
                    if (layout && !pixel && a.vector_dest < 16)
                        first_place[o] = std::min(first_place[o], layout->out_of[static_cast<size_t>(&st - program.steps.data())]);
                    const u32 initial = initial_of(o);
                    u32 e = now(out[o] ? out[o] : initial);
                    if (vector_mask) e = masked(e, v, vector_mask);
                    if (scalar_mask) e = masked(e, sv, scalar_mask);
                    if (one_mask) e = masked(e, ones, one_mask);
                    if (zero_mask) e = masked(e, zero, zero_mask);
                    if (vector_mask | scalar_mask | one_mask | zero_mask) out[o] = keep(out[o] ? out[o] : initial, e);
                } else {
                    if (vector_mask) r[a.vector_dest] = keep(r[a.vector_dest], masked(now(r[a.vector_dest]), v, vector_mask));
                    if (scalar_mask) r[a.scalar_dest] = keep(r[a.scalar_dest], masked(now(r[a.scalar_dest]), sv, scalar_mask));
                }
            } break;
        }
    }
    while (!jumps.empty()) close_jump();
    for (u32 o = 0; o < outputs; ++o) {
        if (!out[o] || !output_ids[o]) continue;
        if (layout && o < first_place.size() && first_place[o] != UCODE::open_layout::NONE)
            put(code, OpFunctionCall, {type_void, bound++, ids[open_out], uint_constant(first_place[o]), out[o]});
        else put(code, OpStore, {output_ids[o], out[o]});
    }
    put(code, OpReturn, {});

    std::vector<u32> made;
    made.reserve(skeleton.size() + constants.size() + code.size());
    made.insert(made.end(), declarations.begin(), declarations.end());
    made.insert(made.end(), constants.begin(), constants.end());
    made.insert(made.end(), skeleton.begin() + declarations_end, skeleton.begin() + body);
    made.insert(made.end(), code.begin(), code.end());
    made.insert(made.end(), skeleton.begin() + body_end, skeleton.end());
    made[3] = bound;
    // XBOX360_LEAN=0 (a test's): with the whole skeleton. (The salt is a name, which goes with the others.)
    static const bool whole = (std::getenv("XBOX360_LEAN") && std::getenv("XBOX360_LEAN")[0] == '0') || (std::getenv("XBOX360_SHADER_SALT") && *std::getenv("XBOX360_SHADER_SALT"));
    if (whole) return made;
    std::vector<u32> less = lean(made);
    if (less.empty()) {
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) std::fprintf(stderr, "[xenos] a translated shader holds an operation lean() does not know: kept with the whole skeleton\n");
        return made;
    }
    return less;
}

// The driver caches' stamp. It had been this file's compile time, then the skeletons' words: each change dropped every game's caches,
// and the pack's threads built every pipeline again from nothing at the next start. A driver's pipeline cache is keyed by the
// shaders' own code (MoltenVK by each SPIR-V module's size and hash), and a module holds only what its shader uses (lean): one a
// change does not touch is found again, one it touches is built, and a stale entry is never used. Raise TRANSLATOR_CACHE_VERSION
// only to drop the caches on purpose (their size, a driver's fault). 2: the first modules by lean.
u64 xenos_shader_generator::build_stamp() {
    constexpr u64 TRANSLATOR_CACHE_VERSION = 2;
    return 0xcbf29ce484222325ull ^ (TRANSLATOR_CACHE_VERSION * 0x100000001b3ull);
}
