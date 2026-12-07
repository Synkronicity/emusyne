#include "nvxx_program_spirv.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <unordered_map>

namespace {
enum : u32 {
    OpName = 5, OpMemberName = 6, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpConstant = 43, OpConstantComposite = 44,
    OpConstantNull = 46, OpFunction = 54, OpFunctionParameter = 55, OpFunctionCall = 57, OpStore = 62,
    OpFunctionEnd = 56, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpFNegate = 127, OpLabel = 248, OpReturn = 253
};
constexpr std::string_view function_names[] = {
    "nvxx_attribute", "nvxx_row", "nvxx_row_by_a0",
    "nvxx_mac_mul", "nvxx_mac_add", "nvxx_mac_mad", "nvxx_mac_dp3", "nvxx_mac_dph", "nvxx_mac_dp4", "nvxx_mac_dst",
    "nvxx_mac_min", "nvxx_mac_max", "nvxx_mac_slt", "nvxx_mac_sge", "nvxx_mac_arl",
    "nvxx_ilu_rcp", "nvxx_ilu_rcc", "nvxx_ilu_rsq", "nvxx_ilu_exp", "nvxx_ilu_log", "nvxx_ilu_lit", "nvxx_point_size",
    "nvxx_generated"
};
constexpr std::string_view output_names[] = {"o_pos", "o_d0", "o_d1", "o_fog", "o_pts", "o_t0", "o_t1", "o_t2", "o_t3"};
}

nvxx_program_generator::nvxx_program_generator(std::span<const u32> code) : skeleton(code) {
    if (code.size() < 5 || code[0] != 0x07230203) return;
    u32 in_function = 0, parameter = 0;
    declarations.assign(code.begin(), code.begin() + 5);
    for (size_t at = 5; at < code.size();) {
        const u32 op = code[at] & 0xffff, count = code[at] >> 16;
        if (!count || at + count > code.size()) return;
        const u32 *w = &code[at];
        switch (op) {
            case OpName: {
                const std::string_view name(reinterpret_cast<const char *>(w + 2), strnlen(reinterpret_cast<const char *>(w + 2), (count - 2) * 4));
                const std::string_view plain = name.substr(0, name.find('('));
                if (name.size() != plain.size()) {
                    for (u32 n = 0; n < functions; ++n) if (plain == function_names[n]) ids[n] = w[1];
                } else for (u32 n = 0; n < outputs; ++n) if (plain == output_names[n] && !output_ids[n]) output_ids[n] = w[1];
            } break;
            case OpTypeInt: if (w[2] == 32 && !w[3]) type_uint = w[1]; break;
            case OpTypeFloat: if (w[2] == 32) type_float = w[1]; break;
            case OpTypeVector: if (w[2] == type_float && w[3] == 4) type_vec4 = w[1]; break;
            case OpFunction:
                if (!declarations_end) declarations_end = static_cast<u32>(at);
                in_function = w[2];
                break;
            case OpFunctionParameter: if (in_function == ids[generated] && parameter < 3) parameters[parameter++] = w[2]; break;
            case OpLabel: if (in_function == ids[generated] && !body) body = static_cast<u32>(at) + count; break;
            case OpFunctionEnd: if (in_function == ids[generated] && !body_end) body_end = static_cast<u32>(at); break;
            default: break;
        }
        // SPIR-V may not name an id that is not there, as the replaced body's are not.
        if (!declarations_end && op != OpName && op != OpMemberName) declarations.insert(declarations.end(), w, w + count);
        at += count;
    }
    good = type_uint && type_float && type_vec4 && declarations_end && body && body_end > body && parameter == 3 &&
           std::ranges::all_of(ids, [](u32 id) { return id != 0; }) && std::ranges::all_of(output_ids, [](u32 id) { return id != 0; });
}

std::vector<u32> nvxx_program_generator::module(std::span<const u32> words) const {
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
    const u32 zero_float = bound++, one_float = bound++, zero = bound++, initial = bound++;
    put(constants, OpConstant, {type_float, zero_float, 0});
    put(constants, OpConstant, {type_float, one_float, std::bit_cast<u32>(1.0f)});
    put(constants, OpConstantNull, {type_vec4, zero});
    put(constants, OpConstantComposite, {type_vec4, initial, zero_float, zero_float, zero_float, one_float});
    const auto call = [&](function callee, std::initializer_list<u32> arguments, u32 type) {
        const u32 id = bound++;
        code.push_back(static_cast<u32>(arguments.size() + 4) << 16 | OpFunctionCall);
        code.insert(code.end(), {type, id, ids[callee]});
        code.insert(code.end(), arguments);
        return id;
    };
    const auto shuffle = [&](u32 first, u32 second, std::array<u32, 4> lanes) {
        const u32 id = bound++;
        put(code, OpVectorShuffle, {type_vec4, id, first, second, lanes[0], lanes[1], lanes[2], lanes[3]});
        return id;
    };
    // Write masks name components in reverse bit order: W 1, Z 2, Y 4, X 8.
    const auto masked = [&](u32 old, u32 value, u32 mask) {
        if (mask == 0xf) return value;
        return shuffle(old, value, {mask & 8 ? 4u : 0u, mask & 4 ? 5u : 1u, mask & 2 ? 6u : 2u, mask & 1 ? 7u : 3u});
    };
    std::array<u32, 16> temporaries;
    temporaries.fill(zero);
    std::array<u32, outputs> out;
    out.fill(initial);
    u32 a0 = zero_float;
    bool a0_set = false;
    std::array<u32, 16> attributes{};
    std::unordered_map<u32, u32> rows;
    const auto operand = [&](u32 source, u32 op, u32 target) {
        const u32 mux = source & 3, reg = (source >> 2) & 0xf, swizzle = (source >> 6) & 0xff;
        u32 value = zero;
        if (mux == 1) value = reg == 12 ? out[0] : temporaries[reg];
        else if (mux == 2) {
            u32 &held = attributes[(target >> 8) & 0xf];
            if (!held) held = call(attribute, {parameters[0], parameters[1], uint_constant((target >> 8) & 0xf)}, type_vec4);
            value = held;
        } else if (mux == 3) {
            const u32 index = target & 0xff;
            if ((op & 0x80) && a0_set) value = call(row_by_a0, {parameters[2], uint_constant(index), a0}, type_vec4);
            else {
                u32 &held = rows[std::min(index, 191u)];
                if (!held) held = call(row, {parameters[2], uint_constant(std::min(index, 191u))}, type_vec4);
                value = held;
            }
        }
        if (swizzle != 0x1b) value = shuffle(value, value, {swizzle >> 6 & 3, swizzle >> 4 & 3, swizzle >> 2 & 3, swizzle & 3});
        if (source & 0x4000) {
            const u32 id = bound++;
            put(code, OpFNegate, {type_vec4, id, value});
            value = id;
        }
        return value;
    };
    const u32 count = words.empty() ? 0 : std::min<u32>(words[0], static_cast<u32>((words.size() - 1) / 6));
    for (u32 n = 0; n < count; ++n) {
        const u32 *w = &words[1 + static_cast<size_t>(n) * 6];
        const u32 op = w[0], target_x = w[4], target_y = w[5], mac = op & 0xf, ilu = op >> 4 & 7;
        constexpr u32 reads_a = 0x3ffe, reads_b = 0x1ff4, reads_c = 0x0018;
        const bool c_read = (reads_c >> mac & 1) || ilu;
        const u32 a = reads_a >> mac & 1 ? operand(w[1], op, target_x) : zero;
        const u32 b = reads_b >> mac & 1 ? operand(w[2], op, target_x) : zero;
        const u32 c = c_read ? operand(w[3], op, target_x) : zero;
        u32 mac_result = zero, ilu_result = zero;
        switch (mac) {
            case 1: mac_result = a; break;
            case 2: mac_result = call(mac_mul, {a, b}, type_vec4); break;
            case 3: mac_result = call(mac_add, {a, c}, type_vec4); break;
            case 4: mac_result = call(mac_mad, {a, b, c}, type_vec4); break;
            case 5: mac_result = call(mac_dp3, {a, b}, type_vec4); break;
            case 6: mac_result = call(mac_dph, {a, b}, type_vec4); break;
            case 7: mac_result = call(mac_dp4, {a, b}, type_vec4); break;
            case 8: mac_result = call(mac_dst, {a, b}, type_vec4); break;
            case 9: mac_result = call(mac_min, {a, b}, type_vec4); break;
            case 10: mac_result = call(mac_max, {a, b}, type_vec4); break;
            case 11: mac_result = call(mac_slt, {a, b}, type_vec4); break;
            case 12: mac_result = call(mac_sge, {a, b}, type_vec4); break;
            case 13:
                a0 = call(mac_arl, {a}, type_float);
                a0_set = true;
                mac_result = bound++;
                put(code, OpCompositeConstruct, {type_vec4, mac_result, a0, a0, a0, a0});
                break;
            default: break;
        }
        switch (ilu) {
            case 1: ilu_result = c; break;
            case 2: ilu_result = call(ilu_rcp, {c}, type_vec4); break;
            case 3: ilu_result = call(ilu_rcc, {c}, type_vec4); break;
            case 4: ilu_result = call(ilu_rsq, {c}, type_vec4); break;
            case 5: ilu_result = call(ilu_exp, {c}, type_vec4); break;
            case 6: ilu_result = call(ilu_log, {c}, type_vec4); break;
            case 7: ilu_result = call(ilu_lit, {c}, type_vec4); break;
            default: break;
        }
        if (const u32 out_o = target_y >> 16 & 0xf; (op & 0x200) && out_o) {
            static constexpr i32 output_of[16] = {0, -1, -1, 1, 2, 3, 4, -1, -1, 5, 6, 7, 8, -1, -1, -1};
            if (const i32 o = output_of[target_y >> 20 & 0xf]; o >= 0)
                out[o] = masked(out[o], op & 0x100 ? ilu_result : mac_result, out_o);
        }
        if (const u32 out_mac = target_y & 0xf; mac && out_mac) {
            u32 &r = temporaries[target_y >> 4 & 0xf];
            r = masked(r, mac_result, out_mac);
        }
        if (const u32 out_ilu = target_y >> 8 & 0xf; ilu && out_ilu) {
            u32 &r = temporaries[target_y >> 12 & 0xf];
            r = masked(r, ilu_result, out_ilu);
        }
    }
    // oPts (output 4) at most a point's largest size, as the shader's nvxx_point_size.
    if (out[4] != initial) out[4] = call(point_size, {out[4]}, type_vec4);
    for (u32 o = 0; o < outputs; ++o)
        if (out[o] != initial) put(code, OpStore, {output_ids[o], out[o]});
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
