#include "spirv_trim.h"
#include <algorithm>
#include <array>
#include <optional>

namespace {
enum : u32 {
    OpSourceContinued = 2, OpSource = 3, OpSourceExtension = 4, OpName = 5, OpMemberName = 6, OpString = 7, OpLine = 8,
    OpEntryPoint = 15, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeForwardPointer = 39, OpConstantTrue = 41,
    OpConstantFalse = 42, OpConstant = 43, OpConstantComposite = 44, OpConstantNull = 46, OpSpecConstantTrue = 48,
    OpSpecConstantFalse = 49, OpSpecConstant = 50, OpSpecConstantComposite = 51, OpSpecConstantOp = 52, OpFunction = 54,
    OpFunctionEnd = 56, OpFunctionCall = 57, OpDecorate = 71, OpMemberDecorate = 72, OpCopyObject = 83, OpIAdd = 128,
    OpISub = 130, OpIMul = 132, OpUDiv = 134, OpUMod = 137, OpLogicalEqual = 164, OpLogicalNotEqual = 165,
    OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169, OpIEqual = 170, OpINotEqual = 171,
    OpUGreaterThan = 172, OpUGreaterThanEqual = 174, OpULessThan = 176, OpULessThanEqual = 178,
    OpShiftRightLogical = 194, OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199,
    OpNot = 200, OpPhi = 245, OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249,
    OpBranchConditional = 250, OpSwitch = 251, OpKill = 252, OpReturn = 253, OpReturnValue = 254, OpUnreachable = 255,
    OpNoLine = 317, OpModuleProcessed = 330, OpTerminateInvocation = 4416, DecorationSpecId = 1, DecorationNonWritable = 24
};
bool terminates(u32 op) {
    return (op >= OpBranch && op <= OpUnreachable) || op == OpTerminateInvocation;
}

struct block {
    u32 label, begin, end; // end: its terminator
    bool reached{}, kept{};
    u32 header{}; // of the loop it continues
};

struct trimmer {
    std::span<const u32> code;
    std::vector<std::optional<u32>> values; // by id: an integer, or a boolean's 0 or 1
    std::vector<u32> function_at;           // by id
    std::vector<bool> is_bool, is_word;     // types: a boolean, a 32-bit integer
    bool known_type(u32 type) const { return type < is_bool.size() && (is_bool[type] || is_word[type]); }

    std::optional<u32> value(u32 id) const { return id < values.size() ? values[id] : std::nullopt; }

    std::optional<u32> evaluate(u32 op, const u32 *operands, u32 count) const {
        std::array<u32, 3> v{};
        if (count > v.size()) return {};
        for (u32 n = 0; n < count; ++n) {
            const auto known = value(operands[n]);
            if (!known) return {};
            v[n] = *known;
        }
        if (count == 1) switch (op) {
            case OpLogicalNot: return !v[0];
            case OpNot: return ~v[0];
            default: return {};
        }
        if (count == 3) return op == OpSelect ? std::optional(v[0] ? v[1] : v[2]) : std::nullopt;
        switch (op) {
            case OpIAdd: return v[0] + v[1];
            case OpISub: return v[0] - v[1];
            case OpIMul: return v[0] * v[1];
            case OpUDiv: return v[1] ? std::optional(v[0] / v[1]) : std::nullopt;
            case OpUMod: return v[1] ? std::optional(v[0] % v[1]) : std::nullopt;
            case OpLogicalEqual: return v[0] == v[1];
            case OpLogicalNotEqual: return v[0] != v[1];
            case OpLogicalOr: return v[0] | v[1];
            case OpLogicalAnd: return v[0] & v[1];
            case OpIEqual: return v[0] == v[1];
            case OpINotEqual: return v[0] != v[1];
            case OpUGreaterThan: return v[0] > v[1];
            case OpUGreaterThanEqual: return v[0] >= v[1];
            case OpULessThan: return v[0] < v[1];
            case OpULessThanEqual: return v[0] <= v[1];
            case OpShiftRightLogical: return v[1] < 32 ? v[0] >> v[1] : 0;
            case OpShiftLeftLogical: return v[1] < 32 ? v[0] << v[1] : 0;
            case OpBitwiseOr: return v[0] | v[1];
            case OpBitwiseXor: return v[0] ^ v[1];
            case OpBitwiseAnd: return v[0] & v[1];
            default: return {};
        }
    }

    static void put(std::vector<u32> &to, u32 op, std::initializer_list<u32> operands) {
        to.push_back(static_cast<u32>(operands.size() + 1) << 16 | op);
        to.insert(to.end(), operands);
    }

    bool function(u32 at, std::vector<u32> &to, std::vector<u32> &calls) {
        std::vector<block> blocks;
        std::vector<u32> block_at(values.size(), ~0u);
        u32 first = 0, end = 0;
        for (u32 n = at; n < code.size(); n += code[n] >> 16) {
            const u32 op = code[n] & 0xffff;
            if (!(code[n] >> 16)) return false;
            if (op == OpLabel) {
                if (!first) first = n;
                block_at[code[n + 1]] = static_cast<u32>(blocks.size());
                blocks.push_back({code[n + 1], n, 0});
            }
            if (terminates(op)) blocks.back().end = n;
            if (op == OpFunctionEnd) { end = n; break; }
        }
        if (!first || !end) return false;
        // A block's ways in from blocks after it are loops' back edges only, and a loop's header has no phi.
        std::vector<bool> has_phi(blocks.size(), false), header(blocks.size(), false), later(blocks.size(), false);
        for (u32 b = 0; b < blocks.size(); ++b) {
            for (u32 n = blocks[b].begin; n < blocks[b].end; n += code[n] >> 16) {
                if ((code[n] & 0xffff) == OpPhi) has_phi[b] = true;
                if ((code[n] & 0xffff) == OpLoopMerge) header[b] = true;
            }
            const u32 *w = &code[blocks[b].end], op = w[0] & 0xffff, count = w[0] >> 16;
            std::vector<u32> targets;
            if (op == OpBranch) targets = {w[1]};
            else if (op == OpBranchConditional) targets = {w[2], w[3]};
            else if (op == OpSwitch) {
                targets.push_back(w[2]);
                for (u32 p = 3; p + 1 < count; p += 2) targets.push_back(w[p + 1]);
            }
            for (const u32 label : targets) {
                if (label >= block_at.size() || block_at[label] == ~0u) return false;
                if (block_at[label] <= b) later[block_at[label]] = true;
            }
        }
        for (u32 b = 0; b < blocks.size(); ++b)
            if ((header[b] && has_phi[b]) || (later[b] && !header[b])) return false;
        const size_t function_begin = to.size();
        to.insert(to.end(), code.begin() + at, code.begin() + first);
        std::vector<std::vector<u32>> from(blocks.size());
        const auto enter = [&](u32 source, u32 label) {
            block &target = blocks[block_at[label]];
            target.reached = true;
            from[block_at[label]].push_back(blocks[source].label);
        };
        const auto keep = [&](u32 label, u32 header) {
            blocks[block_at[label]].kept = true;
            blocks[block_at[label]].header = header;
        };
        blocks[0].reached = true;
        for (u32 b = 0; b < blocks.size(); ++b) {
            block &here = blocks[b];
            if (!here.reached) {
                if (!here.kept) continue;
                put(to, OpLabel, {here.label});
                if (here.header) put(to, OpBranch, {here.header});
                else put(to, OpUnreachable, {});
                continue;
            }
            std::vector<u32> copies;
            bool loop_header = false, after_phis = false;
            u32 merge_at = 0;
            for (u32 n = here.begin; n < here.end; n += code[n] >> 16)
                if ((code[n] & 0xffff) == OpLoopMerge) loop_header = true;
            put(to, OpLabel, {here.label});
            for (u32 n = here.begin + 2; n < here.end; n += code[n] >> 16) {
                const u32 *w = &code[n], op = w[0] & 0xffff, count = w[0] >> 16;
                if (op == OpLine || op == OpNoLine) continue;
                if (op == OpPhi) {
                    std::vector<u32> pairs;
                    for (u32 p = 3; p + 1 < count; p += 2)
                        if (std::ranges::find(from[b], w[p + 1]) != from[b].end()) pairs.insert(pairs.end(), {w[p], w[p + 1]});
                    if (pairs.empty()) return false;
                    if (pairs.size() == 2) {
                        put(copies, OpCopyObject, {w[1], w[2], pairs[0]});
                        values[w[2]] = value(pairs[0]);
                        continue;
                    }
                    to.push_back(static_cast<u32>(pairs.size() + 3) << 16 | OpPhi);
                    to.insert(to.end(), {w[1], w[2]});
                    to.insert(to.end(), pairs.begin(), pairs.end());
                    bool same = true;
                    for (u32 p = 2; p < pairs.size(); p += 2) same &= value(pairs[p]) && value(pairs[p]) == value(pairs[0]);
                    if (same) values[w[2]] = value(pairs[0]);
                    continue;
                }
                if (!after_phis) {
                    after_phis = true;
                    to.insert(to.end(), copies.begin(), copies.end());
                }
                if (op == OpSelectionMerge) {
                    merge_at = n;
                    continue;
                }
                if (op == OpLoopMerge) {
                    keep(w[1], 0);
                    keep(w[2], here.label);
                }
                if (op == OpFunctionCall) calls.push_back(w[3]);
                if (op == OpSelect && value(w[3])) {
                    const u32 chosen = *value(w[3]) ? w[4] : w[5];
                    put(to, OpCopyObject, {w[1], w[2], chosen});
                    values[w[2]] = value(chosen);
                    continue;
                }
                if (op == OpCopyObject) values[w[2]] = value(w[3]);
                else if (op >= OpIAdd && op <= OpNot && count >= 4 && count <= 6 && known_type(w[1]))
                    if (const auto known = evaluate(op, w + 3, count - 3)) values[w[2]] = known;
                to.insert(to.end(), w, w + count);
            }
            if (!after_phis) to.insert(to.end(), copies.begin(), copies.end());
            const u32 *w = &code[here.end], op = w[0] & 0xffff, count = w[0] >> 16;
            std::optional<u32> taken;
            if (!loop_header) {
                if (op == OpBranchConditional && value(w[1])) taken = *value(w[1]) ? w[2] : w[3];
                if (op == OpSwitch && value(w[1])) {
                    taken = w[2];
                    for (u32 p = 3; p + 1 < count; p += 2) if (w[p] == *value(w[1])) taken = w[p + 1];
                }
            }
            if (taken) {
                put(to, OpBranch, {*taken});
                enter(b, *taken);
                continue;
            }
            if (merge_at) {
                const u32 *m = &code[merge_at];
                to.insert(to.end(), m, m + (m[0] >> 16));
                keep(m[1], 0);
            }
            to.insert(to.end(), w, w + count);
            switch (op) {
                case OpBranch: enter(b, w[1]); break;
                case OpBranchConditional: enter(b, w[2]); enter(b, w[3]); break;
                case OpSwitch:
                    enter(b, w[2]);
                    for (u32 p = 3; p + 1 < count; p += 2) enter(b, w[p + 1]);
                    break;
                default: break;
            }
        }
        to.push_back(code[end]);
        // Every block a branch or a merge names is there.
        std::vector<bool> placed(blocks.size(), false);
        for (size_t n = function_begin; n < to.size(); n += to[n] >> 16)
            if ((to[n] & 0xffff) == OpLabel) placed[block_at[to[n + 1]]] = true;
        const auto there = [&](u32 label) { return label < block_at.size() && block_at[label] != ~0u && placed[block_at[label]]; };
        for (size_t n = function_begin; n < to.size(); n += to[n] >> 16) {
            const u32 *w = &to[n], op = w[0] & 0xffff, count = w[0] >> 16;
            bool fine = true;
            if (op == OpBranch || op == OpSelectionMerge) fine = there(w[1]);
            else if (op == OpLoopMerge || op == OpBranchConditional) fine = op == OpLoopMerge ? there(w[1]) && there(w[2]) : there(w[2]) && there(w[3]);
            else if (op == OpSwitch) {
                fine = there(w[2]);
                for (u32 p = 3; p + 1 < count; p += 2) fine &= there(w[p + 1]);
            } else if (op == OpPhi)
                for (u32 p = 4; p < count; p += 2) fine &= there(w[p]);
            if (!fine) return false;
        }
        return true;
    }

    std::vector<u32> run(std::span<const u32> constants) {
        if (code.size() < 5 || code[0] != 0x07230203) return {};
        const u32 bound = code[3];
        values.assign(bound, {});
        function_at.assign(bound, 0);
        is_bool.assign(bound, false);
        is_word.assign(bound, false);
        std::vector<u32> spec_id(bound, ~0u), made(code.begin(), code.begin() + 5);
        std::vector<bool> module_level(bound, false);
        u32 entry = 0, declarations_end = 0;
        for (u32 n = 5; n < code.size(); n += code[n] >> 16) {
            const u32 *w = &code[n], op = w[0] & 0xffff, count = w[0] >> 16;
            if (!count || n + count > code.size()) return {};
            if (op == OpFunction) {
                if (!declarations_end) declarations_end = n;
                function_at[w[2]] = n;
            }
            if (op == OpEntryPoint) entry = w[2];
            if (op == OpDecorate && count == 4 && w[2] == DecorationSpecId) spec_id[w[1]] = w[3];
            if (declarations_end) continue;
            // Types name their result first, all else its type.
            if (op >= OpTypeVoid && op < OpTypeForwardPointer) {
                module_level[w[1]] = true;
                if (op == OpTypeBool) is_bool[w[1]] = true;
                if (op == OpTypeInt && count == 4 && w[2] == 32) is_word[w[1]] = true;
            } else if (op >= OpConstantTrue && op <= 59 && count >= 3) module_level[w[2]] = true;
            else if (op == 1 && count == 3) module_level[w[2]] = true;
            else if (op == 11) module_level[w[1]] = true;
        }
        if (!entry || !declarations_end || !function_at[entry]) return {};
        for (u32 n = 5; n < declarations_end; n += code[n] >> 16) {
            const u32 *w = &code[n], op = w[0] & 0xffff, count = w[0] >> 16;
            switch (op) {
                case OpSourceContinued: case OpSource: case OpSourceExtension: case OpName: case OpMemberName: case OpString:
                case OpLine: case OpNoLine: case OpModuleProcessed: continue;
                case OpDecorate:
                    if (w[2] == DecorationSpecId) continue;
                    // NonWritable on a function's variable (glslang gives it to a constant array indexed at run time)
                    // only says what the code already does: dropped, so the variable may go with its code.
                    if (w[2] == DecorationNonWritable && !module_level[w[1]]) continue;
                    // Any other decoration of something in a function says it must not be changed.
                    if (!module_level[w[1]]) return {};
                    break;
                case OpConstantTrue: values[w[2]] = 1; break;
                case OpConstantFalse: values[w[2]] = 0; break;
                case OpConstant: if (count == 4 && is_word[w[1]]) values[w[2]] = w[3]; break;
                case OpConstantNull: if (is_bool[w[1]]) values[w[2]] = 0; break;
                case OpSpecConstantTrue: case OpSpecConstantFalse: {
                    const u32 set = spec_id[w[2]] < constants.size() ? constants[spec_id[w[2]]] != 0 : op == OpSpecConstantTrue;
                    values[w[2]] = set;
                    put(made, set ? OpConstantTrue : OpConstantFalse, {w[1], w[2]});
                    continue;
                }
                case OpSpecConstant: {
                    if (count != 4 || !is_word[w[1]]) return {};
                    const u32 set = spec_id[w[2]] < constants.size() ? constants[spec_id[w[2]]] : w[3];
                    values[w[2]] = set;
                    put(made, OpConstant, {w[1], w[2], set});
                    continue;
                }
                case OpSpecConstantComposite:
                    made.push_back(static_cast<u32>(count) << 16 | OpConstantComposite);
                    made.insert(made.end(), w + 1, w + count);
                    continue;
                case OpSpecConstantOp: {
                    // One left would leave a composite with it a specialization constant still.
                    const auto known = known_type(w[1]) ? evaluate(w[3], w + 4, count - 4) : std::nullopt;
                    if (!known) return {};
                    values[w[2]] = known;
                    if (is_bool[w[1]]) put(made, *known ? OpConstantTrue : OpConstantFalse, {w[1], w[2]});
                    else put(made, OpConstant, {w[1], w[2], *known});
                    continue;
                }
                default: break;
            }
            made.insert(made.end(), w, w + count);
        }
        const size_t functions_at = made.size();
        std::vector<u32> calls{entry};
        std::vector<bool> done(bound, false);
        for (size_t next = 0; next < calls.size(); ++next) {
            const u32 id = calls[next];
            if (done[id]) continue;
            done[id] = true;
            if (!function_at[id] || !function(function_at[id], made, calls)) return {};
        }
        // Scalar constants no word could name.
        std::vector<bool> named(bound, false);
        const auto scalar = [](u32 op) { return op == OpConstant || op == OpConstantTrue || op == OpConstantFalse; };
        for (size_t n = 5; n < made.size(); n += made[n] >> 16) {
            if (n < functions_at && scalar(made[n] & 0xffff)) continue;
            for (size_t at = n + 1; at < n + (made[n] >> 16); ++at) if (made[at] < bound) named[made[at]] = true;
        }
        std::vector<u32> kept(made.begin(), made.begin() + 5);
        kept.reserve(made.size());
        for (size_t n = 5; n < functions_at; n += made[n] >> 16)
            if (!scalar(made[n] & 0xffff) || named[made[n + 2]]) kept.insert(kept.end(), made.begin() + n, made.begin() + n + (made[n] >> 16));
        kept.insert(kept.end(), made.begin() + functions_at, made.end());
        return kept;
    }
};
}

std::vector<u32> spirv_trim(std::span<const u32> code, std::span<const u32> constants) { return trimmer{code, {}, {}, {}}.run(constants); }
