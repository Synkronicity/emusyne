#pragma once

#include "helpers/int.h"
#include "mir.h"
#include <array>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace X86::native_ir {

struct cold_exit_sharing_result {
    size_t groups{}, incoming_exits{}, removed_instructions{};
};

inline cold_exit_sharing_result share_indexed_ci_exit_tails(
    MIR_context_t ctx, MIR_item_t function, MIR_label_t exit,
    MIR_reg_t cpu, MIR_reg_t scratch, MIR_disp_t bail_flag) {
    constexpr size_t length = 32;
    cold_exit_sharing_result result;
    const auto last = DLIST_TAIL(MIR_insn_t, function->u.func->insns);
    if (!last || (last->code != MIR_JMP && last->code != MIR_JRET &&
                  last->code != MIR_RET && last->code != MIR_JMPI)) return result;

    const auto safe = [](MIR_insn_t insn, bool terminal) {
        if (!insn || insn->data) return false;
        if (terminal) {
            if (insn->code != MIR_JMP) return false;
        } else switch (insn->code) {
            case MIR_MOV: case MIR_FMOV: case MIR_DMOV:
            case MIR_ADD: case MIR_ADDS: case MIR_SUB: case MIR_SUBS:
            case MIR_AND: case MIR_OR: case MIR_LSH: case MIR_URSH:
            case MIR_USE: break;
            default: return false;
        }
        for (size_t n = 0; n < insn->nops; ++n) {
            const auto &op = insn->ops[n];
            if (op.data) return false;
            if (insn->code == MIR_USE && op.mode != MIR_OP_REG) return false;
            switch (op.mode) {
                case MIR_OP_REG: case MIR_OP_INT: case MIR_OP_UINT: break;
                case MIR_OP_LABEL: if (!terminal) return false; break;
                case MIR_OP_MEM:
                    if (op.u.mem.code_marker || op.u.mem.alias ||
                        op.u.mem.nonalias || op.u.mem.nloc) return false;
                    break;
                default: return false;
            }
        }
        return true;
    };
    struct group {
        std::array<MIR_insn_t, length> suffix;
        std::vector<MIR_insn_t> starts;
    };
    std::vector<group> groups;
    std::unordered_map<htab_hash_t, std::vector<size_t>> buckets;
    const auto flag = MIR_new_mem_op(ctx, MIR_T_U8, bail_flag, cpu, 0, 1);
    const auto tmp = MIR_new_reg_op(ctx, scratch);
    const auto equal = [&](const auto &a, const auto &b) {
        for (size_t n = 0; n < length; ++n) {
            if (a[n]->code != b[n]->code || a[n]->nops != b[n]->nops) return false;
            for (size_t k = 0; k < a[n]->nops; ++k)
                if (!MIR_op_eq_p(ctx, a[n]->ops[k], b[n]->ops[k])) return false;
        }
        return true;
    };
    for (auto insn = DLIST_HEAD(MIR_insn_t, function->u.func->insns); insn;
         insn = DLIST_NEXT(MIR_insn_t, insn)) {
        if (insn->code != MIR_JMP || insn->nops != 1 ||
            insn->ops[0].mode != MIR_OP_LABEL || insn->ops[0].u.label != exit) continue;
        auto store = DLIST_PREV(MIR_insn_t, insn);
        auto one = store ? DLIST_PREV(MIR_insn_t, store) : nullptr;
        if (!store || !one || store->code != MIR_MOV || one->code != MIR_MOV ||
            !MIR_op_eq_p(ctx, store->ops[0], flag) ||
            !MIR_op_eq_p(ctx, store->ops[1], tmp) ||
            !MIR_op_eq_p(ctx, one->ops[0], tmp) ||
            one->ops[1].mode != MIR_OP_INT || one->ops[1].u.i != 1) continue;
        std::array<MIR_insn_t, length> suffix{};
        auto current = insn;
        bool eligible = true;
        for (size_t n = length; n-- > 0;) {
            if (!safe(current, n == length - 1)) { eligible = false; break; }
            suffix[n] = current;
            current = DLIST_PREV(MIR_insn_t, current);
        }
        if (!eligible) continue;
        htab_hash_t hash = 2166136261u;
        for (auto item : suffix) {
            hash = (hash ^ item->code) * 16777619u;
            for (size_t n = 0; n < item->nops; ++n)
                hash = MIR_op_hash_step(ctx, hash, item->ops[n]);
        }
        auto &bucket = buckets[hash];
        size_t found = groups.size();
        for (size_t candidate : bucket)
            if (equal(groups[candidate].suffix, suffix)) { found = candidate; break; }
        if (found == groups.size()) {
            bucket.push_back(found);
            groups.push_back({suffix, {suffix[0]}});
        } else groups[found].starts.push_back(suffix[0]);
    }
    for (const auto &group : groups) {
        if (group.starts.size() < 2) continue;
        const auto shared = MIR_new_label(ctx);
        MIR_append_insn(ctx, function, shared);
        for (auto insn : group.suffix)
            MIR_append_insn(ctx, function, MIR_copy_insn(ctx, insn));
        for (auto start : group.starts) {
            MIR_insert_insn_before(ctx, function, start,
                MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, shared)));
            for (size_t n = 0; n < length; ++n) {
                const auto next = DLIST_NEXT(MIR_insn_t, start);
                MIR_remove_insn(ctx, function, start);
                start = next;
            }
        }
        ++result.groups;
        result.incoming_exits += group.starts.size();
        result.removed_instructions += (length - 1) * group.starts.size() - (length + 1);
    }
    return result;
}

inline void move_cold_arms_to_tail(MIR_context_t ctx, MIR_item_t function) {
    constexpr size_t arm_limit = 512;
    auto &insns = function->u.func->insns;
    const auto last = DLIST_TAIL(MIR_insn_t, insns);
    const auto terminal = [](MIR_insn_code_t code) {
        return code == MIR_JMP || code == MIR_JMPI || code == MIR_JRET || code == MIR_RET || code == MIR_JCALL;
    };
    if (!last || !terminal(last->code)) return;
    const auto inverse = [](MIR_insn_code_t code) -> MIR_insn_code_t {
        switch (code) {
            case MIR_BT: return MIR_BF;
            case MIR_BF: return MIR_BT;
            case MIR_BTS: return MIR_BFS;
            case MIR_BFS: return MIR_BTS;
            case MIR_BEQ: return MIR_BNE;
            case MIR_BNE: return MIR_BEQ;
            case MIR_BEQS: return MIR_BNES;
            case MIR_BNES: return MIR_BEQS;
            case MIR_BLT: return MIR_BGE;
            case MIR_BGE: return MIR_BLT;
            case MIR_BLTS: return MIR_BGES;
            case MIR_BGES: return MIR_BLTS;
            case MIR_UBLT: return MIR_UBGE;
            case MIR_UBGE: return MIR_UBLT;
            case MIR_UBLTS: return MIR_UBGES;
            case MIR_UBGES: return MIR_UBLTS;
            case MIR_BLE: return MIR_BGT;
            case MIR_BGT: return MIR_BLE;
            case MIR_BLES: return MIR_BGTS;
            case MIR_BGTS: return MIR_BLES;
            case MIR_UBLE: return MIR_UBGT;
            case MIR_UBGT: return MIR_UBLE;
            case MIR_UBLES: return MIR_UBGTS;
            case MIR_UBGTS: return MIR_UBLES;
            default: return MIR_INSN_BOUND;
        }
    };
    std::unordered_map<MIR_label_t, u32> references;
    std::unordered_map<MIR_label_t, size_t> places;
    size_t place = 0;
    for (auto insn = DLIST_HEAD(MIR_insn_t, insns); insn; insn = DLIST_NEXT(MIR_insn_t, insn), ++place) {
        if (insn->code == MIR_LABEL) places[insn] = place;
        for (size_t n = 0; n < insn->nops; ++n)
            if (insn->ops[n].mode == MIR_OP_LABEL) ++references[insn->ops[n].u.label];
    }

    struct arm {
        bool movable{}, calls{}, rejoins{true};
    };
    std::unordered_map<MIR_label_t, u32> inside;
    std::vector<MIR_label_t> labels;
    const auto survey = [&](MIR_insn_t first, MIR_label_t end, bool entered) {
        arm found;
        inside.clear();
        labels.clear();
        MIR_insn_t previous = nullptr;
        auto insn = first;
        size_t length = 0;
        for (; insn && insn != end && length < arm_limit; previous = insn, insn = DLIST_NEXT(MIR_insn_t, insn)) {
            if (insn->code == MIR_FAULT_STORE) return found;
            if (insn->code == MIR_LABEL && !(entered && insn == first)) labels.push_back(insn);
            if (insn->code == MIR_CALL || insn->code == MIR_INLINE) found.calls = true;
            for (size_t n = 0; n < insn->nops; ++n)
                if (insn->ops[n].mode == MIR_OP_LABEL) ++inside[insn->ops[n].u.label];
            ++length;
        }
        if (insn != end || !previous) return found;
        for (const auto label : labels)
            if (inside[label] != references[label]) return found;
        found.rejoins = !terminal(previous->code);
        found.movable = true;
        return found;
    };
    const auto move = [&](MIR_insn_t first, MIR_label_t end, bool rejoins) {
        for (auto insn = first; insn != end;) {
            const auto next = DLIST_NEXT(MIR_insn_t, insn);
            DLIST_REMOVE(MIR_insn_t, insns, insn);
            DLIST_APPEND(MIR_insn_t, insns, insn);
            insn = next;
            ++place;
        }
        if (rejoins) MIR_append_insn(ctx, function, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, end)));
    };
    place = 0;
    for (auto insn = DLIST_HEAD(MIR_insn_t, insns); insn && insn != last;
         insn = DLIST_NEXT(MIR_insn_t, insn), ++place) {
        const auto next = DLIST_NEXT(MIR_insn_t, insn);
        if (!next || next == last || !insn->nops || insn->ops[0].mode != MIR_OP_LABEL) continue;
        const auto end = insn->ops[0].u.label;
        const auto target = places[end];
        if (target <= place || target - place > arm_limit + 1) continue;
        if (insn->code == MIR_JMP) {
            if (next->code != MIR_LABEL) continue;
            const arm found = survey(next, end, true);
            if (found.movable && found.calls) move(next, end, found.rejoins);
            continue;
        }
        const auto opposite = inverse(insn->code);
        if (opposite == MIR_INSN_BOUND) continue;
        const arm found = survey(next, end, false);
        if (!found.movable || (!found.calls && found.rejoins)) continue;
        const auto entry = MIR_new_label(ctx);
        insn->code = opposite;
        insn->ops[0] = MIR_new_label_op(ctx, entry);
        MIR_append_insn(ctx, function, entry);
        move(next, end, found.rejoins);
    }
}

} // namespace X86::native_ir
