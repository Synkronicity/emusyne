#pragma once
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "../../x86.h"
#include "../../x86_internal.h"
#include "../native_jit.h"

namespace X86 {

#if defined(EMUSYNE_X64_PARA)
template<variants V>
bool core<V>::native_helper_return_lookup_win(u64 host_pc, const u64 *host_gprs,
        native_fault_site_info &owner, u64 &return_pc) const {
    return_pc = native_recovery::unwind_return_pc
        ? native_recovery::unwind_return_pc(host_pc, host_gprs) : 0;
    if (!return_pc) return false;
    using J = x86_native_jit<V>;
    const auto *st = static_cast<const typename J::state *>(native_state);
    const u32 epoch = st ? static_cast<u32>(st->fault_clear_epoch) : 0;
    auto &cached = native_helper_return_cache[(return_pc >> 2) & (native_helper_return_cache.size() - 1)];
    if (cached.return_pc == return_pc && cached.epoch == epoch &&
        native_fault_site_lookup(cached.site_pc, owner) && owner.kind == 2)
        return true;
    if (native_fault_site_may_contain(return_pc, 256))
        for (u32 delta = 0; delta <= 256; ++delta)
            if (native_fault_site_lookup(return_pc + delta, owner) && owner.kind == 2) {
                cached = {return_pc, return_pc + delta, epoch};
                return true;
            }
    return false;
}

template<variants V>
bool core<V>::native_fault_helper_reconstruct_win(u64 host_pc, const u64 *host_gprs) {
    native_fault_site_info owner{};
    u64 return_pc{};
    const bool found = native_helper_return_lookup_win(host_pc, host_gprs, owner, return_pc);
    native_fault_helper_last_return_pc = return_pc;
    native_fault_helper_last_kind = found ? owner.kind : UINT8_MAX;
    if (!found) { ++native_fault_helper_reconstruct_misses; return false; }
    native_fault_artifact = owner.artifact;
    native_fault_ci_owner = owner.ci_owner;
    native_fault_ci_cell = owner.cell;
    native_fault_guest_eip = start_regs.EIP;
    native_fault_guest_eip_valid = true;
    ++native_fault_helper_reconstruct_hits;
    return true;
}

template<variants V>
void core<V>::native_note_code_write(u32 physical, u32 size) {
#if defined(PC_CHURN_CENSUS)
    churn.code_write_note++;
#endif
    if (native_fault_pins_published) {
        if (native_fault_artifact && native_artifact_source_overlap(native_fault_artifact, physical, size))
            native_checked_write_self_invalidated = true;
        return;
    }
    if (d.delivering) return;
    if (device_servicing) return;
    native_fault_site_info owner{};
    u64 return_pc{};
    if (!native_helper_return_lookup_win(0, nullptr, owner, return_pc) || !owner.artifact) {
        fprintf(stderr, "[x86-native] missing Windows checked-write return owner: physical=%08x size=%u pc=%llx\n",
                physical, size, static_cast<unsigned long long>(return_pc));
        abort();
    }
    if (native_artifact_source_overlap(owner.artifact, physical, size))
        native_checked_write_self_invalidated = true;
}

#endif

#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
template<variants V>
bool core<V>::native_fault_memory_access(u64 host_pc, const u64 *host_gprs,
                                         const u64 *host_vregs,
                                         host_fault::access &out) const {
    out = {};
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!host_gprs || !st || !native_fault_site_may_contain(host_pc)) return false;
        const auto hit = J::find_fault_marker(st, static_cast<uintptr_t>(host_pc));
        if (!hit.marker) return false;
        const auto *nb = hit.block;
        if (hit.marker->access == UINT16_MAX ||
            hit.marker->access >= nb->memory_access_recipes.size()) return false;
        return J::decode_memory_access(nb->memory_access_recipes[hit.marker->access],
                                       host_gprs, host_vregs, out);
    }
    return false;
}
#endif

template<variants V>
bool core<V>::native_artifact_source_overlap(void *artifact, u32 physical, u32 size) const {
    using J = x86_native_jit<V>;
    const auto *nb = static_cast<const typename J::native_block *>(artifact);
    const u64 end = static_cast<u64>(physical) + size;
    for (u32 n = 0; n < nb->source_count; ++n) {
        const auto source = nb->source(n);
        if (static_cast<u64>(physical) < source.end && end > source.begin) return true;
    }
    return false;
}

template<variants V>
bool core<V>::native_fault_site_may_contain(u64 host_pc, u32 following_bytes) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!st) return false;
        const uintptr_t pc = static_cast<uintptr_t>(host_pc);
        const auto overlaps = [&](uintptr_t lo, uintptr_t hi) {
            return lo && pc < hi && (pc >= lo || lo - pc <= following_bytes);
        };
        for (size_t n = 0; n < J::state::CTX_MAX; n++) {
            const uintptr_t lo = st->code_lo[n].load(std::memory_order_relaxed);
            const uintptr_t hi = st->code_hi[n].load(std::memory_order_relaxed);
            if (overlaps(lo, hi)) return true;
        }
        return false;
    }
    return false;
}

template<variants V>
u64 *core<V>::native_rep_checkpoint_count(u64 host_pc, u64 *gprs) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!st || !st->fault_site_meta) return nullptr;
        const auto hit = J::find_fault_marker(st, static_cast<uintptr_t>(host_pc));
        if (!hit.marker) return nullptr;
        const typename J::native_block *nb = hit.block;
        if (hit.marker->site >= nb->fault_sites.size() ||
            nb->fault_sites[hit.marker->site].kind != J::FSK_REP_CHECKPOINT ||
            hit.marker->recipe >= nb->recipe_table().size())
            return nullptr;
        const typename J::reconstruction_location &location =
            nb->recipe_table()[hit.marker->recipe].location[0];
        if (location.reg >= 31) return nullptr;
        if (location.kind == J::RL_HREG) return &gprs[location.reg];
        if (location.kind == J::RL_STACK64)
            return reinterpret_cast<u64 *>(gprs[location.reg] + location.value);
        return nullptr;
    }
    return nullptr;
}

#if defined(EMUSYNE_X64_PARA)
template<variants V>
bool core<V>::native_rep_stop_site(u64 host_pc) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!native_executing || !st || !st->fault_site_meta || !native_fault_site_may_contain(host_pc))
            return false;
        const auto hit = J::find_fault_marker(st, static_cast<uintptr_t>(host_pc));
        if (!hit.marker || hit.marker->site >= hit.block->fault_sites.size()) return false;
        const typename J::fault_site &site = hit.block->fault_sites[hit.marker->site];
        const u8 prefix = *reinterpret_cast<const u8 *>(host_pc);
        return site.x64_string_opcode && site.x64_rep_recipe_slot != UINT8_MAX &&
               (prefix == 0xf3 || prefix == 0xf2);
    }
    return false;
}
#endif

template<variants V>
u64 core<V>::native_checkpoint_exit(u64 host_pc) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!st || !st->fault_site_meta) return 0;
        return J::find_checkpoint_exit(st, static_cast<uintptr_t>(host_pc));
    }
    return 0;
}

template<variants V>
bool core<V>::native_guest_code(u64 host_pc) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        return native_executing && st && st->fault_site_meta &&
               J::find_code_range(st, static_cast<uintptr_t>(host_pc));
    }
    return false;
}

template<variants V>
u32 core<V>::native_block_eip(u64 host_pc) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!st || !st->fault_site_meta) return 0;
        if (const auto *nb = J::find_code_range(st, static_cast<uintptr_t>(host_pc))) return nb->dbg_eip;
    }
    return 0;
}

template<variants V>
bool core<V>::native_fault_site_lookup(u64 host_pc,
                                       typename core<V>::native_fault_site_info &out) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!st || !native_fault_site_may_contain(host_pc)) return false;
        const uintptr_t pc = static_cast<uintptr_t>(host_pc);
        if (st->fault_site_meta) {
            const auto hit = J::find_fault_marker(st, pc);
            if (!hit.marker) return false;
            const typename J::native_block *nb = hit.block;
            if (hit.marker->site >= nb->fault_sites.size()) return false;
            const typename J::fault_site *found = &nb->fault_sites[hit.marker->site];
            if (found->kind == J::FSK_SERVICE_THUNK) {
                if (native_service_fault_site >= nb->fault_sites.size()) return false;
                found = &nb->fault_sites[native_service_fault_site];
            }
            const typename J::fault_site &site = *found;
            out.artifact = const_cast<typename J::native_block *>(nb);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            out.ci_owner = __atomic_load_n(
                &nb->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
#else
            out.ci_owner = nullptr;
#endif
            out.code_base = reinterpret_cast<uintptr_t>(nb->machine_code);
            out.code_len = nb->machine_code_len;
            out.block_eip = nb->dbg_eip;
            out.guest_eip = nb->dbg_eip + site.guest_offset;
            out.physical_start = nb->key.physical_start;
            out.code_hash = nb->key.code_hash;
            out.cell = site.cell;
            out.fp_variant = nb->fp_variant;
            out.kind = site.kind;
            out.x87_data_seg = site.x87_data_seg;
            return true;
        }
        for (const auto &family_slot : st->cache) {
            const auto *family = family_slot.second.get();
            if (!family) continue;
            for (const auto &precision_slots : family->artifact)
                for (const auto &artifact_slot : precision_slots) {
                    const auto *nb = artifact_slot.get();
                    if (!nb || nb->state != 1 || !nb->machine_code || !nb->machine_code_len)
                        continue;
                    const uintptr_t base = reinterpret_cast<uintptr_t>(nb->machine_code);
                if (pc < base || pc >= base + nb->machine_code_len) continue;
                out.artifact = const_cast<typename J::native_block *>(nb);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                out.ci_owner = __atomic_load_n(
                    &nb->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
#else
                out.ci_owner = nullptr;
#endif
                out.code_base = base;
                    out.code_len = nb->machine_code_len;
                    out.block_eip = nb->dbg_eip;
                    out.guest_eip = start_regs.EIP;
                    out.physical_start = nb->key.physical_start;
                    out.code_hash = nb->key.code_hash;
                    out.fp_variant = nb->fp_variant;
                    u32 eip = nb->dbg_eip;
                    for (u32 n = 0; n < nb->icount; n++) {
                        if (eip == out.guest_eip) {
                            out.cell = static_cast<u16>(n);
                            break;
                        }
                        eip += nb->cells[n].length;
                    }
                    return true;
                }
        }
    }
    return false;
}

#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
template<variants V>
bool core<V>::native_entry_fault_publish(void *ci_owner, bool asize32,
                                         const u64 *host_gprs, const u64 *host_vregs) {
    if (!host_gprs) return false;
#if X86_JIT_GPR_PIN_CALLER
#if PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 8
    static constexpr u8 guest_host_reg[8] = {0, 1, 2, 3, 4, 5, 7, 17};
#elif PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 7
    static constexpr u8 guest_host_reg[8] = {0, 1, 2, 3, 4, 5, 7, 21};
#elif PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 4
    static constexpr u8 guest_host_reg[8] = {0, 1, 2, 3, 25, 26, 27, 28};
#else
#error "Unhandled fixed GPR bank for compact cross-page reconstruction"
#endif
#else
    static constexpr u8 guest_host_reg[8] = {21, 22, 23, 24, 25, 26, 27, 28};
#endif
    u32 *const guest[8] = {&regs.EAX, &regs.ECX, &regs.EDX, &regs.EBX,
                           &regs.ESP, &regs.EBP, &regs.ESI, &regs.EDI};
    for (u32 n = 0; n < 8; n++)
        *guest[n] = static_cast<u32>(host_gprs[guest_host_reg[n]]);

    if (!cached_chain_master_cycles) return false;
    *cached_chain_master_cycles =
        cached_chain_deadline + host_gprs[native_budget_hreg];
    cycles = *cached_chain_master_cycles + native_clock_bias;
    native_settle_dynamic = 0;
#if X86_JIT_PC_RESIDENT
    const u32 guest_eip = static_cast<u32>(host_gprs[20]);
#else
    const u32 guest_eip = regs.EIP;
#endif
    start_regs.EIP = guest_eip;
    d.start_IP = guest_eip;
    d.cyc = 0;
    d.asize32 = asize32;
    restart_eip_only = true;
    native_settle_prefix = 0;
#if X86_JIT_FLAG_NZCV
    if (native_fault_flag_nzcv) {
        regs.F.NZCV = static_cast<u32>(host_gprs[6]);
        regs.F.PA = static_cast<u16>(host_gprs[12]);
    }
#else
    if (native_fault_flag_pin) {
        static constexpr u8 flag_host_reg[6] = {
            6, 12, 13, 14, 16,
#if X86_JIT_GPR_PIN_CALLER
#if PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 8
            21
#else
            17
#endif
#else
            17
#endif
        };
        u8 *const flags[6] = {&regs.F.CF, &regs.F.PF, &regs.F.AF,
                              &regs.F.ZF, &regs.F.SF, &regs.F.OF};
        for (u32 n = 0; n < 6; n++)
            *flags[n] = static_cast<u8>(host_gprs[flag_host_reg[n]]);
    }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    native_fault_ci_owner = ci_owner;
    native_fault_ci_cell = 0;
#endif
    return true;
}

#endif

template<variants V>
bool core<V>::native_fault_site_publish(u64 host_pc, const u64 *host_gprs,
                                        const u64 *host_vregs, const u64 *host_flags) {
#if defined(EMUSYNE_X64_PARA)
#if defined(PC_CHURN_CENSUS)
    churn.fault_publish++;
#endif
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->fault_site_meta) return false;
        const auto hit = J::find_fault_marker(st, static_cast<uintptr_t>(host_pc));
        if (!hit.marker) return false;
        {
            const struct { u32 site; u16 recipe; } entry{hit.marker->site, hit.marker->recipe};
            const typename J::native_block *nb = hit.block;
            if (!nb || entry.site >= nb->fault_sites.size()) return false;
            native_fault_artifact = const_cast<typename J::native_block *>(nb);
            const typename J::fault_site &site = nb->fault_sites[entry.site];
            if (site.kind == 1) st->raw_commit_faults++;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            const auto reconstruction_failure = [&](const char *reason, u64 actual = 0,
                                                      u64 expected = 0) {
                fprintf(stderr,
                        "[x86-reconstruct-fail] eip=%08x site=%u reason=%s "
                        "actual=%llu expected=%llu recipe=%u live=%02x dirty=%02x mmx=%02x "
                        "topslot=%u topadj=%d width=%u vregs=%u\n",
                        nb->dbg_eip, entry.site, reason,
                        static_cast<unsigned long long>(actual),
                        static_cast<unsigned long long>(expected), entry.recipe,
                        site.x87_live_mask, site.x87_dirty_mask, site.mmx_live_mask,
                        site.x87_top_recipe_slot, site.x87_top_adjust,
                        site.x87_value_width, host_vregs ? 1u : 0u);
                return false;
            };
#endif
            if (!host_gprs || entry.recipe == UINT16_MAX ||
                entry.recipe >= nb->recipe_table().size())
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                return reconstruction_failure("recipe", entry.recipe,
                                              nb->recipe_table().size());
#else
                return false;
#endif
            const typename J::reconstruction_recipe &recipe =
                nb->recipe_table()[entry.recipe];
            const auto reconstructed_value = [&](u32 index, u64 &value) {
                if (index >= recipe.count) return false;
                const typename J::reconstruction_location &location = recipe.location[index];
                switch (location.kind) {
                    case J::RL_HREG: {
#if defined(__x86_64__)
                        constexpr u32 gpr_count = 16, vector_base = 16, vector_count = 16;
#else
                        constexpr u32 gpr_count = 31, vector_base = 32, vector_count = 32;
#endif
                        if (location.reg < gpr_count) {
                            value = host_gprs[location.reg];
                            return true;
                        }
                        if (location.reg >= vector_base && location.reg < vector_base + vector_count && host_vregs) {
                            value = host_vregs[location.reg - vector_base];
                            return true;
                        }
                        return false;
                    }
                    case J::RL_STACK32:
                    case J::RL_STACK64: {
#if defined(__x86_64__)
                        if (location.reg != 4 && location.reg != 5) return false;
#else
                        if (location.reg >= 31) return false;
#endif
                        const uintptr_t address = static_cast<uintptr_t>(
                            host_gprs[location.reg] + static_cast<i64>(location.value));
                        if (location.kind == J::RL_STACK32) {
                            u32 low{};
                            memcpy(&low, reinterpret_cast<const void *>(address), sizeof(low));
                            value = low;
                        } else {
                            memcpy(&value, reinterpret_cast<const void *>(address), sizeof(value));
                        }
                        return true;
                    }
                    case J::RL_CONSTANT:
                        value = location.value;
                        return true;
                    default:
                        return false;
                }
            };
            if (site.x64_native_flags && !host_flags) return false;
            const u32 flag_count = site.x64_native_flags ? 0u : native_fault_flag_nzcv ? 2u :
                                   native_fault_flag_pin                                                ? 6u : 0u;
#if defined(EMUSYNE_X64_PARA)
            const u32 pc_count = 1;
#else
            const u32 pc_count = X86_JIT_PC_RESIDENT || nb->region ? 1u : 0u;
#endif
            const u32 fixed_count = 1u + 8u + flag_count + pc_count;
            const u32 dirty_count = std::popcount(site.x87_dirty_mask);
            const u32 live_count = std::popcount(site.x87_live_mask);
            const u32 side_count = std::popcount(site.x87_side_mask);
            const u32 mmx_count = std::popcount(site.mmx_live_mask);
            const u32 x87_top_count = site.x87_top_recipe_slot != UINT8_MAX ? 1u : 0u;
            const u32 note_count = site.x87_note_recipe_slot != UINT8_MAX ? 1u : 0u;
            const u32 rep_cycle_count = site.rep_cycle_recipe_slot != UINT8_MAX ? 1u : 0u;
            const u32 x64_rep_count = site.x64_rep_recipe_slot != UINT8_MAX ? 2u : 0u;
            const u32 meta_count = site.x87_meta_recipe_slot != UINT8_MAX
                ? (site.x87_exact_bank ? 3u : 2u) : 0u;
            const u32 region_count = site.region_recipe_slot != UINT8_MAX ? 1u : 0u;
            if (!site.x64_native_flags && bool(nb->region) != bool(region_count)) return false;
            const u32 expected =
                fixed_count + dirty_count + x87_top_count + live_count + side_count + mmx_count + note_count +
                rep_cycle_count + x64_rep_count + meta_count + region_count;
            if (recipe.count != expected)
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                return reconstruction_failure("count", recipe.count, expected);
#else
                return false;
#endif
            u32 location = 1;
            for (u32 n = 0; n < 8; n++) {
                u64 value{};
                if (!reconstructed_value(location++, value)) return false;
                u32 *const guest[8] = {&regs.EAX, &regs.ECX, &regs.EDX, &regs.EBX,
                                       &regs.ESP, &regs.EBP, &regs.ESI, &regs.EDI};
                *guest[n] = static_cast<u32>(value);
            }

            if (!cached_chain_master_cycles) return false;
            const u64 budget = host_gprs[native_budget_hreg];
            const u64 master = cached_chain_deadline + budget;
            if (site.x64_native_flags) {
                const u64 pending = master - *cached_chain_master_cycles;
                cycles += pending;
                native_fault_resume_cycles += pending;
                native_fault_cycle_base = native_fault_resume_cycles;
                native_fault_restore_cycles = true;
            }
            *cached_chain_master_cycles = master;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            native_fault_region_retired = 0;
#endif
            if (region_count) {
                u64 path_retired{};
                if (!nb->region || !reconstructed_value(site.region_recipe_slot, path_retired) ||
                    path_retired > UINT32_MAX) return false;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                native_fault_region_retired = static_cast<u32>(path_retired);
#endif
            }
            cycles = (site.x64_native_flags ? native_fault_cycle_base : master + native_clock_bias) +
                     site.settle_prefix;
            native_settle_dynamic = 0;
#if defined(EMUSYNE_X64_PARA)
            if (site.x64_string_opcode) {
                // Hardware REP commits complete elements before interruption.
                const u32 op = site.x64_string_opcode;
                const bool load = op == 0xac || op == 0xad;
#if defined(PC_PARA_VIEWS)
                const u64 source = reinterpret_cast<u64>(host_mmu_para_window), destination = source;
#else
                const bool compare = (op & 0xfe) == 0xa6 || (op & 0xfe) == 0xae;
                const u64 source = reinterpret_cast<u64>(host_mmu_window);
                const u64 destination = reinterpret_cast<u64>(compare ? host_mmu_window : host_mmu_write_window);
#endif
                if (load || (op & 0xfe) == 0xa4 || (op & 0xfe) == 0xa6)
                    regs.ESI = static_cast<u32>(host_gprs[6] - source);
                if (!load) regs.EDI = static_cast<u32>(host_gprs[7] - destination);
                if (site.x64_string_based & 1u) {
                    regs.ESI -= segd[site.x64_string_segs >> 4].base;
                    if (site.x64_string_based & 4u)
                        regs.ESI = static_cast<u32>(host_gprs[8]) + (regs.ESI & 0xFFFFu);
                }
                if (site.x64_string_based & 2u) {
                    regs.EDI -= segd[site.x64_string_segs & 15u].base;
                    if (site.x64_string_based & 4u)
                        regs.EDI = static_cast<u32>(host_gprs[9]) + (regs.EDI & 0xFFFFu);
                }
                if (x64_rep_count) {
                    u64 original{}, chunk{};
                    if (!reconstructed_value(site.x64_rep_recipe_slot, original) ||
                        !reconstructed_value(site.x64_rep_recipe_slot + 1, chunk) ||
                        original > UINT32_MAX || !chunk || chunk > original || host_gprs[1] > chunk)
                        return false;
                    if (nb->region || site.cell >= nb->cells.size()) return false;
                    const u32 completed = static_cast<u32>(chunk - host_gprs[1]);
                    regs.ECX = static_cast<u32>(original - completed);
                    if (site.x64_string_based & 4u) regs.ECX += native_string_count_upper;
                    native_settle_dynamic = u64(completed) * nb->cells[site.cell].modeled_cycles;
                    cycles += native_settle_dynamic;
                }
            }
#endif
            if (site.rep_cycle_recipe_slot != UINT8_MAX && site.rep_entry_count) {
                u64 entry{};
                if (!reconstructed_value(site.rep_cycle_recipe_slot, entry)) return false;
                const u64 now = site.asize32 ? regs.ECX : regs.ECX & 0xFFFFu;
                const u64 progress = (entry - now) * site.rep_element_cycles;
                if (entry < now || progress > UINT32_MAX) return false;
                native_settle_dynamic = static_cast<u32>(progress);
                cycles += native_settle_dynamic;
            } else if (site.rep_cycle_recipe_slot != UINT8_MAX) {
                u64 rep_cycle{};
                if (!reconstructed_value(site.rep_cycle_recipe_slot, rep_cycle)) return false;
                const u64 rep_base = budget + site.settle_prefix;
                if (static_cast<i64>(rep_cycle - rep_base) < 0 || rep_cycle - rep_base > UINT32_MAX)
                    return false;
                native_settle_dynamic = static_cast<u32>(rep_cycle - rep_base);
                cycles += native_settle_dynamic;
            }

            u64 pc_value = nb->dbg_eip - segd[SEG_CS].base;
            if (pc_count && !reconstructed_value(location + flag_count, pc_value)) return false;
            const u32 guest_eip = static_cast<u32>(pc_value) + site.guest_offset;
#if defined(EMUSYNE_X64_PARA)
            static const u32 trace_eip = [] {
                const char *v = getenv("PC_NATIVE_FAULT_TRACE_EIP");
                return v ? static_cast<u32>(strtoul(v, nullptr, 16)) : 0u;
            }();
            if (trace_eip && guest_eip == trace_eip) {
                fprintf(stderr, "[WIN-RECIPE] guest=%08x block=%08x host=%llx offset=%llx site=%u recipe=%u esp=%08x\n",
                    guest_eip, nb->dbg_eip, (unsigned long long)host_pc,
                    (unsigned long long)(host_pc - reinterpret_cast<uintptr_t>(nb->machine_code)),
                    entry.site, entry.recipe, regs.ESP);
                for (u32 n = 0; n < 9; ++n) {
                    u64 value{}; reconstructed_value(n, value);
                    const auto &loc = recipe.location[n];
                    fprintf(stderr, "  slot=%u kind=%u reg=%u disp=%llx value=%llx\n",
                        n, loc.kind, loc.reg, (unsigned long long)loc.value, (unsigned long long)value);
                }
                fprintf(stderr, "  bytes=");
                const auto offset = host_pc - reinterpret_cast<uintptr_t>(nb->machine_code);
                const auto before = std::min<u64>(64, offset);
                const auto count = std::min<u64>(80, before + nb->machine_code_len - offset);
                const auto *bytes = reinterpret_cast<const u8 *>(host_pc - before);
                for (u32 n = 0; n < count; ++n) fprintf(stderr, "%02x", bytes[n]);
                fprintf(stderr, "\n");
            }
#endif
            start_regs.EIP = guest_eip;
            d.start_IP = guest_eip;
            d.cyc = site.decoded_cycles;
            d.asize32 = site.asize32 != 0;
            restart_eip_only = true;
            native_settle_prefix = site.settle_prefix;
            if (site.x64_native_flags) {
                const u64 f = *host_flags;
                regs.F.CF = f & 1; regs.F.PF = ((f >> 2) & 1) ^ 1;
                regs.F.AF = (f >> 4) & 1;
                regs.F.ZF = (f >> 6) & 1; regs.F.SF = (f >> 7) & 1;
                regs.F.DF = (f >> 10) & 1; regs.F.OF = (f >> 11) & 1;
            } else if (native_fault_flag_pin && host_gprs) {
                u64 flag_value[6]{};
                for (u32 n = 0; n < flag_count; n++)
                    if (!reconstructed_value(location + n, flag_value[n])) return false;
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
                for (u32 n = 0; n < flag_count; n++)
                    if (site.flag_context_mask & (1u << n))
                        flag_value[n] = host_gprs[native_fault_flag_nzcv
                            ? native_fault_flag_pack_hreg[n] : native_fault_flag_hreg[n]];
                if (site.nzcv_in_pstate) {
                    if (!host_flags) return false;
                    const u64 result = flag_value[1], other = flag_value[0];
                    flag_value[1] = (result & 0xffu) | (((result ^ other) & 0x10u) << 4);
                    flag_value[0] = *host_flags & 0xF0000000u;
                    if (site.nzcv_carry_inverted) flag_value[0] ^= u64{1} << 29;
                }
#endif
#if X86_JIT_FLAG_NZCV
                if (native_fault_flag_nzcv) {
                    regs.F.NZCV = static_cast<u32>(flag_value[0]);
                    regs.F.PA = static_cast<u16>(flag_value[1]);
                } else
#endif
                {
                    regs.F.CF = static_cast<u8>(flag_value[0]);
                    regs.F.PF = static_cast<u8>(flag_value[1]);
                    regs.F.AF = static_cast<u8>(flag_value[2]);
                    regs.F.ZF = static_cast<u8>(flag_value[3]);
                    regs.F.SF = static_cast<u8>(flag_value[4]);
                    regs.F.OF = static_cast<u8>(flag_value[5]);
                }
            }
            if (site.x87_c1_clear) fpu.sw &= static_cast<u16>(~X87::SW_C1);
            u64 top_value = fpu.top;
            if (site.x87_top_recipe_slot != UINT8_MAX &&
                !reconstructed_value(site.x87_top_recipe_slot, top_value))
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                return reconstruction_failure("x87-top", site.x87_top_recipe_slot,
                                              recipe.count);
#else
                return false;
#endif
            const u32 entry_top = static_cast<u32>(top_value) & 7;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
            native_fault_resume_entry_top = static_cast<u8>(entry_top);
            native_fault_resume_entry_top_valid = true;
#endif
            u32 live_location = fixed_count + dirty_count + x87_top_count;
            X87::core::scoped_reconstruction_control restore_fp_control(
                fpu, !site.x87_exact_bank && site.x87_live_mask != 0);
            for (u32 physical_offset = 0; physical_offset < 8; physical_offset++) {
                if (!(site.x87_live_mask & (1u << physical_offset))) continue;
                u64 bits{};
                if (!reconstructed_value(live_location++, bits))
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                    return reconstruction_failure("x87-location", live_location - 1,
                                                  recipe.count);
#else
                    return false;
#endif
                const u32 physical = (entry_top + physical_offset) & 7;
                if (site.x87_exact_bank && site.x87_value_width == 4) {
                    const u32 payload = static_cast<u32>(bits);
                    memcpy(&fpu.st_f[physical], &payload, sizeof payload);
                } else if (site.x87_exact_bank && site.x87_value_width == 8) {
                    memcpy(&fpu.st_d[physical], &bits, sizeof bits);
                } else if (site.x87_value_width == 4) {
                    const f32 value = std::bit_cast<f32>(static_cast<u32>(bits));
                    fpu.native_bank_set(physical, static_cast<f64>(value));
                } else if (site.x87_value_width == 8) {
                    fpu.native_bank_set(physical, std::bit_cast<f64>(bits));
                } else {
                    return false;
                }
            }
            for (u32 n = 0; n < 8; ++n) {
                if (!(site.x87_side_mask & (1u << n))) continue;
                u64 bits{};
                if (!reconstructed_value(live_location++, bits)) return false;
                memcpy(&fpu.st_d[(entry_top + n) & 7], &bits, sizeof bits);
            }
            fpu.top = static_cast<u8>((entry_top + site.x87_top_adjust) & 7);
            // MMX uses fixed physical register numbers even though it aliases the x87 storage.
            u32 mmx_location = fixed_count + dirty_count + x87_top_count + live_count + side_count;
            for (u32 n = 0; n < 8; n++) {
                if (!(site.mmx_live_mask & (1u << n))) continue;
                u64 bits{};
                if (!reconstructed_value(mmx_location++, bits)) return false;
                fpu.mmx[n] = bits;
            }
            if (site.x87_meta_recipe_slot != UINT8_MAX) {
                u64 tags{}, raw{}, entry_top_value = fpu.top;
                if (!reconstructed_value(site.x87_meta_recipe_slot, tags) ||
                    !reconstructed_value(site.x87_meta_recipe_slot + 1, raw)) return false;
                if (site.x87_top_recipe_slot != UINT8_MAX &&
                    !reconstructed_value(site.x87_top_recipe_slot, entry_top_value)) return false;
                const u32 top = static_cast<u32>(entry_top_value) & 7;
                for (u32 k = 0; k < 8; k++)
                    fpu.tag[(top + k) & 7] = static_cast<u8>(tags >> (k * 8));
                fpu.mmx_raw_mask = static_cast<u8>((raw << top) | (raw >> (8 - top)));
                if (site.x87_exact_bank) {
                    u64 wide{};
                    if (!reconstructed_value(site.x87_meta_recipe_slot + 2, wide)) return false;
                    wide &= ~u64{site.x87_wide_clear};
                    fpu.native_wide_mask = static_cast<u8>((wide << top) | (wide >> (8 - top)));
                }
            }
            if (site.x87_opc) {
                const u32 block_eip = guest_eip - site.guest_offset;
                u64 packed = static_cast<u64>(site.x87_opc & 0x7FF) << 18;
                u32 data_offset = 0;
                if (site.x87_data_seg >= 0) {
                    if (site.x87_note_recipe_slot >= recipe.count) return false;
                    u64 note_value{};
                    if (!reconstructed_value(site.x87_note_recipe_slot, note_value)) return false;
                    packed |= (UINT64_C(1) << 63) |
                              (static_cast<u64>(site.x87_data_seg) << 15);
                    data_offset = static_cast<u32>(note_value);
                }
                J::x87_note(this, packed, block_eip + site.x87_eip_offset,
                            site.x87_data_seg >= 0, data_offset);
            }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            native_fault_ci_owner = __atomic_load_n(
                &nb->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
            native_fault_ci_cell = site.cell;
#endif
            native_fault_cell_end = site.x64_native_flags ? site.x64_cell_end : 0;
            native_fault_cell_next = site.guest_offset + site.x64_cell_length;
            native_fault_cell_charge = site.settle_prefix + site.x64_cell_cycles;
            native_fault_cell_ip16 = !(nb->key.mode & 1u);
            native_fault_cell_c1_clear = site.x64_cell_end_c1_clear;
            return true;
        }
    }
    return false;
#else
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->fault_site_meta) return false;
        const auto hit = J::find_fault_marker(st, static_cast<uintptr_t>(host_pc));
        if (!hit.marker) return false;
        const typename J::native_block *nb = hit.block;
        const typename J::fault_marker &entry = *hit.marker;
        if (entry.site >= nb->fault_sites.size()) return false;
        native_fault_artifact = const_cast<typename J::native_block *>(nb);
        const typename J::fault_site &site = nb->fault_sites[entry.site];
        if (site.kind == 1) st->raw_commit_faults++;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const auto reconstruction_failure = [&](const char *reason, u64 actual = 0,
                                                  u64 expected = 0) {
            fprintf(stderr,
                    "[x86-reconstruct-fail] eip=%08x site=%u reason=%s "
                    "actual=%llu expected=%llu recipe=%u live=%02x dirty=%02x mmx=%02x "
                    "topslot=%u topadj=%d width=%u vregs=%u\n",
                    nb->dbg_eip, entry.site, reason,
                    static_cast<unsigned long long>(actual),
                    static_cast<unsigned long long>(expected), entry.recipe,
                    site.x87_live_mask, site.x87_dirty_mask, site.mmx_live_mask,
                    site.x87_top_recipe_slot, site.x87_top_adjust,
                    site.x87_value_width, host_vregs ? 1u : 0u);
            return false;
        };
#endif
        if (!host_gprs || entry.recipe == UINT16_MAX ||
            entry.recipe >= nb->recipe_table().size())
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            return reconstruction_failure("recipe", entry.recipe,
                                          nb->recipe_table().size());
#else
            return false;
#endif
        const typename J::reconstruction_recipe &recipe =
            nb->recipe_table()[entry.recipe];
        const auto reconstructed_value = [&](u32 index, u64 &value) {
            if (index >= recipe.count) return false;
            const typename J::reconstruction_location &location = recipe.location[index];
            switch (location.kind) {
                case J::RL_HREG:
                    if (location.reg < 31) {
                        value = host_gprs[location.reg];
                        return true;
                    }
                    if (location.reg >= 32 && location.reg < 64 && host_vregs) {
                        value = host_vregs[location.reg - 32];
                        return true;
                    }
                    return false;
                case J::RL_STACK32:
                case J::RL_STACK64: {
                    if (location.reg >= 31) return false;
                    const uintptr_t address = static_cast<uintptr_t>(
                        host_gprs[location.reg] + static_cast<i64>(location.value));
                    if (location.kind == J::RL_STACK32) {
                        u32 low{};
                        memcpy(&low, reinterpret_cast<const void *>(address), sizeof(low));
                        value = low;
                    } else {
                        memcpy(&value, reinterpret_cast<const void *>(address), sizeof(value));
                    }
                    return true;
                }
                case J::RL_CONSTANT:
                    value = location.value;
                    return true;
                default:
                    return false;
            }
        };
        const auto reconstructed_v128 = [&](u32 index, u64(&value)[2]) {
            if (index >= recipe.count) return false;
            const typename J::reconstruction_location &location = recipe.location[index];
            if (location.kind == J::RL_HREG) {
                if (location.reg < 32 || location.reg >= 64 || !host_vregs) return false;
                value[0] = host_vregs[location.reg - 32];
                value[1] = host_vregs[location.reg];
                return true;
            }
            if (location.kind != J::RL_STACK128 || location.reg >= 31) return false;
            const uintptr_t address = static_cast<uintptr_t>(
                host_gprs[location.reg] + static_cast<i64>(location.value));
            memcpy(value, reinterpret_cast<const void *>(address), sizeof(value));
            return true;
        };
        const u32 flag_count = native_fault_flag_nzcv ? 2u :
                               native_fault_flag_pin ? 6u : 0u;
        const u32 pc_count = X86_JIT_PC_RESIDENT || nb->region ? 1u : 0u;
        const u32 fixed_count = 1u + 8u + flag_count + pc_count;
        const u32 dirty_count = std::popcount(site.x87_dirty_mask);
        const u32 live_count = std::popcount(site.x87_live_mask);
        const u32 side_count = std::popcount(site.x87_side_mask);
        const u32 mmx_count = std::popcount(site.mmx_live_mask);
        const u32 xmm_count = std::popcount(site.xmm_live_mask);
        const u32 x87_top_count = site.x87_top_recipe_slot != UINT8_MAX ? 1u : 0u;
        const u32 note_count = site.x87_note_recipe_slot != UINT8_MAX ? 1u : 0u;
        const u32 rep_cycle_count = site.rep_cycle_recipe_slot != UINT8_MAX ? 1u : 0u;
        const u32 meta_count = site.x87_meta_recipe_slot != UINT8_MAX
            ? (site.x87_exact_bank ? 3u : 2u) : 0u;
        const u32 region_count = site.region_recipe_slot != UINT8_MAX ? 1u : 0u;
        if (bool(nb->region) != static_cast<bool>(region_count)) return false;
        const u32 expected =
            fixed_count + dirty_count + x87_top_count + live_count + side_count + mmx_count +
            xmm_count + note_count + rep_cycle_count + meta_count + region_count;
        if (recipe.count != expected)
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            return reconstruction_failure("count", recipe.count, expected);
#else
            return false;
#endif
        u32 location = 1;
        for (u32 n = 0; n < 8; n++) {
            u64 value{};
            if (!reconstructed_value(location++, value)) return false;
            u32 *const guest[8] = {&regs.EAX, &regs.ECX, &regs.EDX, &regs.EBX,
                                   &regs.ESP, &regs.EBP, &regs.ESI, &regs.EDI};
            *guest[n] = static_cast<u32>(value);
        }

        if (!cached_chain_master_cycles) return false;
        const u64 budget = host_gprs[native_budget_hreg];
        *cached_chain_master_cycles = cached_chain_deadline + budget;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        native_fault_region_retired = 0;
#endif
        if (region_count) {
            u64 path_retired{};
            if (!nb->region || !reconstructed_value(site.region_recipe_slot, path_retired) ||
                path_retired > UINT32_MAX) return false;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            native_fault_region_retired = static_cast<u32>(path_retired);
#endif
        }
        cycles = *cached_chain_master_cycles + native_clock_bias + site.settle_prefix;
        native_settle_dynamic = 0;
        if (site.rep_cycle_recipe_slot != UINT8_MAX && site.rep_entry_count) {
            u64 entry{};
            if (!reconstructed_value(site.rep_cycle_recipe_slot, entry)) return false;
            const u64 now = site.asize32 ? regs.ECX : regs.ECX & 0xFFFFu;
            const u64 progress = (entry - now) * site.rep_element_cycles;
            if (entry < now || progress > UINT32_MAX) return false;
            native_settle_dynamic = static_cast<u32>(progress);
            cycles += native_settle_dynamic;
        } else if (site.rep_cycle_recipe_slot != UINT8_MAX) {
            u64 rep_cycle{};
            if (!reconstructed_value(site.rep_cycle_recipe_slot, rep_cycle)) return false;
            const auto settles = [&](u64 base) {
                return static_cast<i64>(rep_cycle - base) >= 0 && rep_cycle - base <= UINT32_MAX;
            };
            u64 rep_base = budget + site.settle_prefix;
            if (!settles(rep_base) && dynamic_timing && dynamic_forced_budget < 0 &&
                settles(static_cast<u64>(dynamic_forced_budget) + site.settle_prefix))
                rep_base = static_cast<u64>(dynamic_forced_budget) + site.settle_prefix;
            if (!settles(rep_base)) return false;
            native_settle_dynamic = static_cast<u32>(rep_cycle - rep_base);
            cycles += native_settle_dynamic;
        }

        u64 pc_value = nb->dbg_eip - segd[SEG_CS].base;
        if (pc_count && !reconstructed_value(location + flag_count, pc_value)) return false;
        const u32 guest_eip = static_cast<u32>(pc_value) + site.guest_offset;
        start_regs.EIP = guest_eip;
        d.start_IP = guest_eip;
        d.cyc = site.decoded_cycles;
        d.asize32 = site.asize32 != 0;
        restart_eip_only = true;
        native_settle_prefix = site.settle_prefix;
        if (native_fault_flag_pin && host_gprs) {
            u64 flag_value[6]{};
            for (u32 n = 0; n < flag_count; n++)
                if (!reconstructed_value(location + n, flag_value[n])) return false;
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
            for (u32 n = 0; n < flag_count; n++)
                if (site.flag_context_mask & (1u << n))
                    flag_value[n] = host_gprs[native_fault_flag_nzcv
                        ? native_fault_flag_pack_hreg[n] : native_fault_flag_hreg[n]];
            if (site.nzcv_in_pstate) {
                if (!host_flags) return false;
                const u64 result = flag_value[1], other = flag_value[0];
                flag_value[1] = (result & 0xffu) | (((result ^ other) & 0x10u) << 4);
                flag_value[0] = *host_flags & 0xF0000000u;
                if (site.nzcv_carry_inverted) flag_value[0] ^= u64{1} << 29;
            }
#endif
#if X86_JIT_FLAG_NZCV
            if (native_fault_flag_nzcv) {
                regs.F.NZCV = static_cast<u32>(flag_value[0]);
                regs.F.PA = static_cast<u16>(flag_value[1]);
            } else
#endif
            {
                regs.F.CF = static_cast<u8>(flag_value[0]);
                regs.F.PF = static_cast<u8>(flag_value[1]);
                regs.F.AF = static_cast<u8>(flag_value[2]);
                regs.F.ZF = static_cast<u8>(flag_value[3]);
                regs.F.SF = static_cast<u8>(flag_value[4]);
                regs.F.OF = static_cast<u8>(flag_value[5]);
            }
        }
        if (site.x87_c1_clear) fpu.sw &= static_cast<u16>(~X87::SW_C1);
        u64 top_value = fpu.top;
        if (site.x87_top_recipe_slot != UINT8_MAX &&
            !reconstructed_value(site.x87_top_recipe_slot, top_value))
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            return reconstruction_failure("x87-top", site.x87_top_recipe_slot,
                                          recipe.count);
#else
            return false;
#endif
        const u32 entry_top = static_cast<u32>(top_value) & 7;
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
        native_fault_resume_entry_top = static_cast<u8>(entry_top);
        native_fault_resume_entry_top_valid = true;
#endif
        u32 live_location = fixed_count + dirty_count + x87_top_count;
        X87::core::scoped_reconstruction_control restore_fp_control(
            fpu, !site.x87_exact_bank && site.x87_live_mask != 0);
        for (u32 physical_offset = 0; physical_offset < 8; physical_offset++) {
            if (!(site.x87_live_mask & (1u << physical_offset))) continue;
            u64 bits{};
            if (!reconstructed_value(live_location++, bits))
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                return reconstruction_failure("x87-location", live_location - 1,
                                              recipe.count);
#else
                return false;
#endif
            const u32 physical = (entry_top + physical_offset) & 7;
            if (site.x87_exact_bank && site.x87_value_width == 4) {
                const u32 payload = static_cast<u32>(bits);
                memcpy(&fpu.st_f[physical], &payload, sizeof payload);
            } else if (site.x87_exact_bank && site.x87_value_width == 8) {
                memcpy(&fpu.st_d[physical], &bits, sizeof bits);
            } else if (site.x87_value_width == 4) {
                const f32 value = std::bit_cast<f32>(static_cast<u32>(bits));
                fpu.native_bank_set(physical, static_cast<f64>(value));
            } else if (site.x87_value_width == 8) {
                fpu.native_bank_set(physical, std::bit_cast<f64>(bits));
            } else {
                return false;
            }
        }
        for (u32 n = 0; n < 8; ++n) {
            if (!(site.x87_side_mask & (1u << n))) continue;
            u64 bits{};
            if (!reconstructed_value(live_location++, bits)) return false;
            memcpy(&fpu.st_d[(entry_top + n) & 7], &bits, sizeof bits);
        }
        fpu.top = static_cast<u8>((entry_top + site.x87_top_adjust) & 7);
        // MMX uses fixed physical register numbers even though it aliases the x87 storage.
        u32 mmx_location = fixed_count + dirty_count + x87_top_count + live_count + side_count;
        for (u32 n = 0; n < 8; n++) {
            if (!(site.mmx_live_mask & (1u << n))) continue;
            u64 bits{};
            if (!reconstructed_value(mmx_location++, bits)) return false;
            fpu.mmx[n] = bits;
        }
        for (u32 n = 0, slot = site.xmm_recipe_slot; n < 8; n++) {
            if (!(site.xmm_live_mask & (1u << n))) continue;
            u64 halves[2]{};
            if (!reconstructed_v128(slot++, halves)) return false;
            memcpy(&xmm[n], halves, sizeof(halves));
        }
        if (site.x87_meta_recipe_slot != UINT8_MAX) {
            u64 tags{}, raw{}, entry_top_value = fpu.top;
            if (!reconstructed_value(site.x87_meta_recipe_slot, tags) ||
                !reconstructed_value(site.x87_meta_recipe_slot + 1, raw)) return false;
            if (site.x87_top_recipe_slot != UINT8_MAX &&
                !reconstructed_value(site.x87_top_recipe_slot, entry_top_value)) return false;
            const u32 top = static_cast<u32>(entry_top_value) & 7;
            for (u32 k = 0; k < 8; k++)
                fpu.tag[(top + k) & 7] = static_cast<u8>(tags >> (k * 8));
            fpu.mmx_raw_mask = static_cast<u8>((raw << top) | (raw >> (8 - top)));
            if (site.x87_exact_bank) {
                u64 wide{};
                if (!reconstructed_value(site.x87_meta_recipe_slot + 2, wide)) return false;
                wide &= ~u64{site.x87_wide_clear};
                fpu.native_wide_mask = static_cast<u8>((wide << top) | (wide >> (8 - top)));
            }
        }
        if (site.x87_opc) {
            const u32 block_eip = guest_eip - site.guest_offset;
            u64 packed = static_cast<u64>(site.x87_opc & 0x7FF) << 18;
            u32 data_offset = 0;
            if (site.x87_data_seg >= 0) {
                if (site.x87_note_recipe_slot >= recipe.count) return false;
                u64 note_value{};
                if (!reconstructed_value(site.x87_note_recipe_slot, note_value)) return false;
                packed |= (UINT64_C(1) << 63) |
                          (static_cast<u64>(site.x87_data_seg) << 15);
                data_offset = static_cast<u32>(note_value);
            }
            J::x87_note(this, packed, block_eip + site.x87_eip_offset,
                        site.x87_data_seg >= 0, data_offset);
        }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        native_fault_ci_owner = __atomic_load_n(
            &nb->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
        native_fault_ci_cell = site.cell;
#endif
        return true;
    }
    return false;
#endif
}
#endif

} // namespace X86
