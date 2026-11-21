#pragma once
#include "../sh4.h"

namespace SH4 {

// Identity when MMUCR.at is clear or the address is in a non-translated region. UTLB walk over
// 64 entries: VPN compare at the entry's page size, ASID/share match, then protection vs SR.MD +
// write/dirty.
template<bool is_write, bool is_instr>
u32 core::translate_slow(u32 va, u32 faulting_pc) {
#if DC_LOCKSTEP_DIAG
    if constexpr (is_instr) mmu_xlat_i_count++;
    else mmu_xlat_d_count++;
#endif
    if (!regs.MMUCR.at) return va;
    if constexpr (is_instr) {
        // Instruction Address Error: instruction fetch from an odd PC, or from P4; general
        // exception vector VBR+0x100.
        if ((va & 1u) || ((va >> 29) == 7u)) {
            regs.PTEH.vpn = va >> 10;
            regs.TEA = va;
            regs.PC = faulting_pc;
            mmu_iaderr_count++;
            raise_exception(0x0E0u, 0x100u);
            return 0;
        }
    }
    const bool translated = (va < 0x8000'0000u) || ((va & 0xE000'0000u) == 0xC000'0000u); // P0/U0 or P3 only
    if (!translated) return va;

    static const u32 offmask[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
    const u32 asid = regs.PTEH.asid;
    auto matches = [&](const utlb_entry &entry) -> bool {
        if (!entry.v) return false;
        const u32 offset_mask = offmask[entry.sz & 3];
        if ((va & ~offset_mask) != ((entry.vpn << 10) & ~offset_mask)) return false;
        return entry.sh || entry.asid == asid || (regs.MMUCR.sv && regs.SR.MD);
    };

    if constexpr (is_instr) {
        {
            dxlate_t &cache_slot = ixlate[(va >> 10) & (IXLATE_N - 1)];
            if (cache_slot.epoch == tlb_epoch && cache_slot.tag == (va >> 10) && (cache_slot.sh || cache_slot.asid == asid)) {
                if (!regs.SR.MD && !(cache_slot.pr & 2)) {
                    regs.PTEH.vpn = va >> 10;
                    regs.TEA = va;
                    regs.PC = faulting_pc;
                    mmu_prot_count++;
                    raise_exception(0x0A0u, 0x100u);
                    return 0;
                }
#if DC_LOCKSTEP_DIAG
                mmu_xlat_count++;
#endif
                return static_cast<u32>(va + cache_slot.delta);
            }
        }
        static const u32 ITLB_LRU_OR[4] = {0x00, 0x20, 0x14, 0x0B};
        static const u32 ITLB_LRU_AND[4] = {0x07, 0x39, 0x3E, 0x3F};
        static const auto ITLB_LRU_USE = [] {
            std::array<u8, 64> victim_for_lrui{};
            for (auto &x : victim_for_lrui) x = 0xFF;
            for (u32 e = 0; e < 4; e++) {
                u32 key = (~ITLB_LRU_AND[e]) & 0x3F, mask = key | ITLB_LRU_OR[e];
                for (u32 i = 0; i < 64; i++) if ((i & mask) == key) victim_for_lrui[i] = static_cast<u8>(e);
            }
            return victim_for_lrui;
        }();
        for (u32 i = 0; i < 4; i++) {
            const utlb_entry &entry = itlb[i];
            if (!matches(entry)) continue;
#if DC_LOCKSTEP_DIAG
            if (tlb_diag) {
                const dxlate_t &cache_slot = ixlate[(va >> 10) & (IXLATE_N - 1)];
                fprintf(tlb_diag, "H va=%08x i=%u lrui=%02x fpc=%08x cyc=%llu [ic tag=%05x/%05x ep=%u/%u asid=%02x/%02x sh=%u]\n",
                        va, i, regs.MMUCR.lrui, faulting_pc, (unsigned long long)*tmu.master_cycles,
                        cache_slot.tag, va >> 10, cache_slot.epoch, tlb_epoch, cache_slot.asid, asid, cache_slot.sh);
            }
#endif
            regs.MMUCR.lrui = (regs.MMUCR.lrui & ITLB_LRU_AND[i]) | ITLB_LRU_OR[i];
            if (!regs.SR.MD && !(entry.pr & 2)) {
                regs.PTEH.vpn = va >> 10;
                regs.TEA = va;
                regs.PC = faulting_pc;
                mmu_prot_count++;
                raise_exception(0x0A0u, 0x100u); // instruction TLB protection violation
                return 0;
            }
            const u32 offset_mask = offmask[entry.sz & 3];
#if DC_LOCKSTEP_DIAG
            mmu_xlat_count++;
#endif
            u32 pa = ((entry.ppn << 10) & ~offset_mask) | (va & offset_mask);
            if (pa) {
                dxlate_t &cache_slot = ixlate[(va >> 10) & (IXLATE_N - 1)];
                cache_slot.tag = va >> 10;
                cache_slot.asid = entry.asid;
                cache_slot.delta = static_cast<i32>(pa - va);
                cache_slot.epoch = tlb_epoch;
                cache_slot.pr = entry.pr;
                cache_slot.sh = entry.sh;
            }
            return pa ? pa : 1u;
        }
        regs.MMUCR.urc++;
        if (regs.MMUCR.urb == regs.MMUCR.urc) regs.MMUCR.urc = 0;
#if DC_LOCKSTEP_DIAG
        if (tlb_diag) fprintf(tlb_diag, "W va=%08x lrui=%02x urc=%02x fpc=%08x cyc=%llu\n", va, regs.MMUCR.lrui, regs.MMUCR.urc & 0x3F, faulting_pc, (unsigned long long)*tmu.master_cycles);
#endif
        for (u32 i = 0; i < 64; i++) {
            const utlb_entry &entry = utlb[i];
            if (!matches(entry)) continue;
            u32 itlb_slot = ITLB_LRU_USE[regs.MMUCR.lrui];
            itlb[itlb_slot] = entry;
            regs.MMUCR.lrui = (regs.MMUCR.lrui & ITLB_LRU_AND[itlb_slot]) | ITLB_LRU_OR[itlb_slot];
            if (!regs.SR.MD && !(entry.pr & 2)) {
                regs.PTEH.vpn = va >> 10;
                regs.TEA = va;
                regs.PC = faulting_pc;
                mmu_prot_count++;
                raise_exception(0x0A0u, 0x100u);
                return 0;
            }
            const u32 offset_mask = offmask[entry.sz & 3];
#if DC_LOCKSTEP_DIAG
            mmu_xlat_count++;
#endif
            u32 pa = ((entry.ppn << 10) & ~offset_mask) | (va & offset_mask);
            if (pa) {
                dxlate_t &cache_slot = ixlate[(va >> 10) & (IXLATE_N - 1)];
                cache_slot.tag = va >> 10;
                cache_slot.asid = entry.asid;
                cache_slot.delta = static_cast<i32>(pa - va);
                cache_slot.epoch = tlb_epoch;
                cache_slot.pr = entry.pr;
                cache_slot.sh = entry.sh;
            }
            return pa ? pa : 1u;
        }
        if (const utlb_entry *filled = wince_try_fill_utlb(va, wince_tlb_instr)) {
            const utlb_entry &entry = *filled;
            u32 itlb_slot = ITLB_LRU_USE[regs.MMUCR.lrui];
            itlb[itlb_slot] = entry;
            regs.MMUCR.lrui = (regs.MMUCR.lrui & ITLB_LRU_AND[itlb_slot]) | ITLB_LRU_OR[itlb_slot];
            if (!regs.SR.MD && !(entry.pr & 2)) {
                regs.PTEH.vpn = va >> 10;
                regs.TEA = va;
                regs.PC = faulting_pc;
                mmu_prot_count++;
                raise_exception(0x0A0u, 0x100u);
                return 0;
            }
            const u32 offset_mask = offmask[entry.sz & 3];
#if DC_LOCKSTEP_DIAG
            mmu_xlat_count++;
#endif
            u32 pa = ((entry.ppn << 10) & ~offset_mask) | (va & offset_mask);
            if (pa) {
                dxlate_t &cache_slot = ixlate[(va >> 10) & (IXLATE_N - 1)];
                cache_slot.tag = va >> 10;
                cache_slot.asid = entry.asid;
                cache_slot.delta = static_cast<i32>(pa - va);
                cache_slot.epoch = tlb_epoch;
                cache_slot.pr = entry.pr;
                cache_slot.sh = entry.sh;
            }
            return pa ? pa : 1u;
        }
        regs.PTEH.vpn = va >> 10;
        regs.TEA = va;
        regs.PC = faulting_pc;
        mmu_miss_count++;
        raise_exception(0x040u, 0x400u); // instruction TLB miss -> VBR+0x400
        return 0;
    } else {
        regs.MMUCR.urc++;
        if (regs.MMUCR.urb == regs.MMUCR.urc) regs.MMUCR.urc = 0;
        for (u32 i = 0; i < 64; i++) {
            const utlb_entry &entry = utlb[i];
            if (!matches(entry)) continue;
            const u32 offset_mask = offmask[entry.sz & 3];
            if (!regs.SR.MD && !(entry.pr & 2)) { // user access to a privileged-only page
                regs.PTEH.vpn = va >> 10;
                regs.TEA = va;
                regs.PC = faulting_pc;
                mmu_prot_count++;
                raise_exception(is_write ? 0x0C0u : 0x0A0u, 0x100u);
                return 0;
            }
            if constexpr (is_write) {
                const bool write_ok = regs.SR.MD ? (entry.pr & 1) : (entry.pr == 3);
                if (!write_ok) {
                    regs.PTEH.vpn = va >> 10;
                    regs.TEA = va;
                    regs.PC = faulting_pc;
                    mmu_prot_count++;
                    raise_exception(0x0C0u, 0x100u);
                    return 0;
                }
                if (!entry.d) {
                    regs.PTEH.vpn = va >> 10;
                    regs.TEA = va;
                    regs.PC = faulting_pc;
                    mmu_ipw_count++;
                    raise_exception(0x080u, 0x100u);
                    return 0;
                }
            }
#if DC_LOCKSTEP_DIAG
            mmu_xlat_count++;
#endif
#if DC_FLATCHK
            {
                g_flat_sz[entry.sz & 3]++;
                if ((entry.sz & 3) == 0 && cur_block) cur_block->flat_unsafe = 1;
            }
#endif
            u32 pa = ((entry.ppn << 10) & ~offset_mask) | (va & offset_mask);
            return pa ? pa : 1u;
        }
        if (const utlb_entry *filled = wince_try_fill_utlb(va, wince_tlb_data)) {
            const utlb_entry &entry = *filled;
            const u32 offset_mask = offmask[entry.sz & 3];
            if (!regs.SR.MD && !(entry.pr & 2)) {
                regs.PTEH.vpn = va >> 10;
                regs.TEA = va;
                regs.PC = faulting_pc;
                mmu_prot_count++;
                raise_exception(is_write ? 0x0C0u : 0x0A0u, 0x100u);
                return 0;
            }
            if constexpr (is_write) {
                const bool write_ok = regs.SR.MD ? (entry.pr & 1) : (entry.pr == 3);
                if (!write_ok) {
                    regs.PTEH.vpn = va >> 10;
                    regs.TEA = va;
                    regs.PC = faulting_pc;
                    mmu_prot_count++;
                    raise_exception(0x0C0u, 0x100u);
                    return 0;
                }
                if (!entry.d) {
                    regs.PTEH.vpn = va >> 10;
                    regs.TEA = va;
                    regs.PC = faulting_pc;
                    mmu_ipw_count++;
                    raise_exception(0x080u, 0x100u);
                    return 0;
                }
            }
#if DC_LOCKSTEP_DIAG
            mmu_xlat_count++;
#endif
#if DC_FLATCHK
            {
                g_flat_sz[entry.sz & 3]++;
                if ((entry.sz & 3) == 0 && cur_block) cur_block->flat_unsafe = 1;
            }
#endif
            u32 pa = ((entry.ppn << 10) & ~offset_mask) | (va & offset_mask);
            return pa ? pa : 1u;
        }
        regs.PTEH.vpn = va >> 10;
        regs.TEA = va;
        regs.PC = faulting_pc;
        mmu_miss_count++;
        raise_exception(is_write ? 0x060u : 0x040u, 0x400u);
        return 0;
    }
}

// When MMUCR.AT=1 the SQ area (0xE0000000-0xE3FFFFFF) is translated by the UTLB just like normal
// data: a store with no matching/writable UTLB entry raises a data TLB-miss 0x060->VBR+0x400 /
// protection 0x0C0 / initial-page-write 0x080 exception. The SQ store itself still fills the
// 32-byte SQ buffer at the SQ offset; the writeback PA, not the store, is translated.
inline bool core::sq_fault_check(u32 va, u32 faulting_pc) {
    if (!regs.MMUCR.at) return true;
    if (regs.MMUCR.sqmd && !regs.SR.MD) {
        regs.PTEH.vpn = va >> 10;
        regs.TEA = va;
        regs.PC = faulting_pc;
        mmu_prot_count++;
        raise_exception(0x0C0u, 0x100u);
        return false;
    }
    static const u32 offmask[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
    const u32 asid = regs.PTEH.asid;
    regs.MMUCR.urc++;
    if (regs.MMUCR.urb == regs.MMUCR.urc) regs.MMUCR.urc = 0;
    for (u32 i = 0; i < 64; i++) {
        const utlb_entry &entry = utlb[i];
        if (!entry.v) continue;
        const u32 offset_mask = offmask[entry.sz & 3];
        if ((va & ~offset_mask) != ((entry.vpn << 10) & ~offset_mask)) continue;
        if (!(entry.sh || entry.asid == asid || (regs.MMUCR.sv && regs.SR.MD))) continue;
        if (!regs.SR.MD && !(entry.pr & 2)) {
            regs.PTEH.vpn = va >> 10;
            regs.TEA = va;
            regs.PC = faulting_pc;
            mmu_prot_count++;
            raise_exception(0x0C0u, 0x100u);
            return false;
        }
        const bool write_ok = regs.SR.MD ? (entry.pr & 1) : (entry.pr == 3);
        if (!write_ok) {
            regs.PTEH.vpn = va >> 10;
            regs.TEA = va;
            regs.PC = faulting_pc;
            mmu_prot_count++;
            raise_exception(0x0C0u, 0x100u);
            return false;
        }
        if (!entry.d) { // initial page write
            regs.PTEH.vpn = va >> 10;
            regs.TEA = va;
            regs.PC = faulting_pc;
            mmu_ipw_count++;
            raise_exception(0x080u, 0x100u);
            return false;
        }
        return true;
    }
    regs.PTEH.vpn = va >> 10;
    regs.TEA = va;
    regs.PC = faulting_pc;
    mmu_miss_count++;
    raise_exception(0x060u, 0x400u); // data TLB miss -> VBR+0x400
    return false;
}


} // namespace SH4
