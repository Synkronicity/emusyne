#pragma once
#include "../sh4.h"

namespace SH4 {

    template<u8 sz> [[gnu::always_inline]] inline u64 core::win_read(u32 va) {
#if SH4_CI_WIN_OK
        u8 *p = static_cast<u8 *>(mmu_win_base) + va;
        u64 v;
#if defined(__aarch64__)
        if constexpr (sz == 1) asm volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
        else if constexpr (sz == 2) asm volatile("ldrh %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
        else if constexpr (sz == 4) {
            u32 t;
            asm volatile("ldr %w0, [%1]" : "=r"(t) : "r"(p) : "memory");
            v = t;
        }
        else asm volatile("ldr %0, [%1]" : "=r"(v) : "r"(p) : "memory");
#else
        if constexpr (sz == 1) asm volatile("movzbl (%1), %k0" : "=r"(v) : "r"(p) : "memory");
        else if constexpr (sz == 2) asm volatile("movzwl (%1), %k0" : "=r"(v) : "r"(p) : "memory");
        else if constexpr (sz == 4) {
            u32 t;
            asm volatile("movl (%1), %0" : "=r"(t) : "r"(p) : "memory");
            v = t;
        }
        else asm volatile("movq (%1), %0" : "=r"(v) : "r"(p) : "memory");
#endif
        return v;
#else
        return 0;
#endif
    }

    template<u8 sz> [[gnu::always_inline]] inline void core::win_write(u32 va, u64 val) {
#if SH4_CI_WIN_OK
        u8 *p = static_cast<u8 *>(mmu_win_base) + va;
#if defined(__aarch64__)
        if constexpr (sz == 1) asm volatile("strb %w0, [%1]" ::"r"(static_cast<u32>(val)), "r"(p) : "memory");
        else if constexpr (sz == 2) asm volatile("strh %w0, [%1]" ::"r"(static_cast<u32>(val)), "r"(p) : "memory");
        else if constexpr (sz == 4) asm volatile("str %w0, [%1]" ::"r"(static_cast<u32>(val)), "r"(p) : "memory");
        else asm volatile("str %0, [%1]" ::"r"(val), "r"(p) : "memory");
#else
        if constexpr (sz == 1) asm volatile("movb %b0, (%1)" ::"q"(static_cast<u32>(val)), "r"(p) : "memory");
        else if constexpr (sz == 2) asm volatile("movw %w0, (%1)" ::"r"(static_cast<u32>(val)), "r"(p) : "memory");
        else if constexpr (sz == 4) asm volatile("movl %k0, (%1)" ::"r"(static_cast<u32>(val)), "r"(p) : "memory");
        else asm volatile("movq %0, (%1)" ::"r"(val), "r"(p) : "memory");
#endif
#endif
    }

    inline i32 core::jit_mmu_fault(u32 va, u8 sz, bool is_write, u64 &val) {
        // Enforces protection + initial-page-write exactly: WinCE's IPW-based dirty tracking.
#if DC_HOSTMMU_DIAG
        u64 im0 = mmu_ipw_count, pm0 = mmu_prot_count;
#endif
        u32 pa = is_write ? translate_slow<true, false>(va, mmu_fault_pc)
                          : translate_slow<false, false>(va, mmu_fault_pc);
        if (!pa) {
#if DC_HOSTMMU_DIAG
            u8 kind = (mmu_ipw_count != im0) ? 2 : (mmu_prot_count != pm0) ? 1 : 0;
            dbg_bail_note(mmu_fault_pc, va, kind, is_write ? 1 : 0, in_native ? 1 : 0);
#endif
            return 2;
        }
        u32 phys = pa & 0x1FFF'FFFFu;
        if (static_cast<u32>(phys - 0x0C00'0000u) < 0x0200'0000u) {
            if (is_write && codeprot_write_cb) codeprot_write_cb(phys & 0x00FF'FFFFu);
            static constexpr u32 om4[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
            const utlb_entry *fe = nullptr;
            for (const auto &e : utlb)
                if (e.v && ((va & ~om4[e.sz & 3]) == ((e.vpn << 10) & ~om4[e.sz & 3])) && (e.sh || e.asid == regs.PTEH.asid)) {
                    fe = &e;
                    break;
                }
            if (!fe) {
                if (mmu_map) mmu_map(va & ~0xFFFu, (phys & 0x00FF'FFFFu) & ~0xFFFu, 2, 0x1000);
                return 0;
            }
            u32 m = om4[fe->sz & 3], pg = m + 1;
            if ((fe->sz & 3) == 0) {
#if DC_FLATCHK
                extern u64 g_flat1k_soft;
                g_flat1k_soft++;
#endif
                note_fastmem_fault();
                regs.PC = mmu_fault_pc;
                return 2;
            }
            if (pg > mmu_max_pgbytes) mmu_max_pgbytes = pg;
            bool rw = is_write || (fe->d && (fe->pr & 1));
            u32 vbase = va & ~m, pbase = (phys & 0x00FF'FFFFu) & ~m;
            u32 base = vbase, len = pg;
            if (pg > 0x10000) {
                base = va & ~0xFFFFu;
                u32 end = vbase + pg;
                len = (end - base > 0x10000) ? 0x10000 : end - base;
            }
            if (mmu_map) mmu_map(base, pbase + (base - vbase), rw ? 2 : 0, len);
            return 0;
        }
        if (is_write) jit_bus_write(pa, sz, val);
        else val = jit_bus_read(pa, sz);
        return 1;
    }

    inline void core::win_premap_entry(const utlb_entry &e) {
        if (!mmu_premap || !mmu_map || !e.v) return;
        if ((e.sz & 3) == 0) return;
        if (!e.sh && e.asid != regs.PTEH.asid) return;
        static constexpr u32 om4[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
        u32 m = om4[e.sz & 3];
        u32 phys = ((e.ppn << 10) & ~m) & 0x1FFF'FFFFu;
        if (static_cast<u32>(phys - 0x0C00'0000u) >= 0x0200'0000u) return;
        u32 pva = (e.vpn << 10) & ~m, ppn = phys & 0x00FF'FFFFu, pgb = m + 1;
        u8 rw = (e.d && (e.pr & 1)) ? 1 : 0;
        u32 h = (pva >> 10) & (PREMAP_HASH - 1);
        while (premap_tbl[h].used && premap_tbl[h].pva != pva) h = (h + 1) & (PREMAP_HASH - 1);
        premap_ent &slot = premap_tbl[h];
        if (slot.used) {
            if (slot.ppn == ppn && slot.pgb == pgb && slot.rw == rw) return;
            if (slot.pgb > pgb) win_unmap(pva + pgb, slot.pgb - pgb);
        }
        if (pgb > mmu_max_pgbytes) mmu_max_pgbytes = pgb;
        mmu_map(pva, ppn, rw ? 2 : 0, pgb > 0x10000 ? 0x10000 : pgb);
        slot = {pva, ppn, pgb, rw, 1};
    }

    template<u8 sz, bool do_debug>
    [[gnu::noinline]] inline u64 core::mem_read_slow(u32 addr) {
        if (mmio_probe && cur_block && !cur_block->no_fastmem) fastmem_mark_block();
        if (!do_debug || !test_bus)
        if (((addr & 0x1FFF'FFFF) >= 0x1C00'0000) || (addr >= 0xE0000000)) {
            bool s = true;
            if ((addr & 0xF000'0000) == 0x1000'0000 || (addr & 0xF000'0000) == 0xF000'0000) {
                if ((addr >= 0xFC00'0000) && (!regs.SR.MD)) {
                    // TODO: exception
                    printf("\nWARNING USER ACCESS %08x", addr);
                }
                u64 v = ma_read(addr, sz, &s);
                if constexpr (do_debug) {
                    if (dbg.dvptr && dbg.dvptr->ids_enabled[trace.regread_id]) {
                        sh4dbgloglog(trace.regread_id, DBGLS_TRACE, "RD REG %08x(%d): %lld", addr, s, v);
                    }
                }
                if (!s) {
                    printf("\nSH4 missed register read %08x(%d)", addr, sz);
                }
                return v;
            }
            if ((addr >= 0x7C000000) && (addr <= 0x7FFFFFFF)) {
                if (regs.CCR.OIX == 0)
                    addr = ((addr & 0x2000) >> 1) | (addr & 0xFFF);
                else
                    addr = ((addr & 0x02000000) >> 13) | (addr & 0xFFF);
                if constexpr (sz == 1) return static_cast<u8 *>(OC)[addr];
                if constexpr (sz == 2) return reinterpret_cast<u16 *>(OC)[addr >> 1];
                if constexpr (sz == 4) return reinterpret_cast<u32 *>(OC)[addr >> 2];
                if constexpr (sz == 8) return reinterpret_cast<u64 *>(OC)[addr >> 3];
                NOGOHERE;
            }
            if ((addr >= 0xF4000000) && (addr < 0xF5000000)) {
                return 0;
            }
        }
        u64 v;
        if constexpr (do_debug) {
            if constexpr (sz == 1) v = read8_debug(mptr, addr);
            else if constexpr (sz == 2) v = read16_debug(mptr, addr);
            else if constexpr (sz == 4) v = read32_debug(mptr, addr);
            else v = read64_debug(mptr, addr);
        }
        else {
            if constexpr (sz == 1) v = read8(mptr, addr);
            else if constexpr (sz == 2) v = read16(mptr, addr);
            else if constexpr (sz == 4) v = read32(mptr, addr);
            else v = read64(mptr, addr);
        }
        if constexpr (sz < 8) v &= (1ull << (sz * 8)) - 1;
        return v;
    }

    template<u8 sz, bool do_debug>
    [[gnu::always_inline]] inline u64 core::mem_read(u32 addr) {
        u32 pa = addr & 0x1FFF'FFFF;
        if (ram_base && (pa - 0x0C00'0000) < 0x0200'0000) {
            u8 *r = ram_at(pa);
            u64 v;
            if constexpr (sz == 1) v = *r;
            else if constexpr (sz == 2) v = *reinterpret_cast<u16 *>(r);
            else if constexpr (sz == 4) v = *reinterpret_cast<u32 *>(r);
            else v = *reinterpret_cast<u64 *>(r);
#if DC_LOCKSTEP_DIAG
            if (__builtin_expect(jit_rcap != nullptr, 0)) jit_rcap->push_back({addr, v, sz, regs.PC, *tmu.master_cycles, regs.MMUCR.u});
#endif
            return v;
        }
        u64 v = mem_read_slow<sz, do_debug>(addr);
#if DC_LOCKSTEP_DIAG
        if (__builtin_expect(jit_rcap != nullptr, 0)) jit_rcap->push_back({addr, v, sz, regs.PC, *tmu.master_cycles, regs.MMUCR.u});
#endif
        return v;
    }

    template<u8 sz, bool do_debug>
    [[gnu::noinline]] inline void core::mem_write_slow(u32 addr, u64 val) {
        if (mmio_probe && cur_block && !cur_block->no_fastmem) fastmem_mark_block();
        if (!do_debug || !test_bus)
        if (((addr & 0x1FFF'FFFF) >= 0x1C00'0000) || (addr >= 0xE0000000)) {
            if ((addr & 0xF000'0000) == 0x1000'0000 || (addr & 0xF000'0000) == 0xF000'0000) {
                if ((addr >= 0xFC000000) && (!regs.SR.MD)) {
                    // TODO: exception
                    printf("\nWARNING USER ACCESS %08x", addr);
                }
                bool s = true;
                ma_write(addr, sz, val, &s);
                if constexpr (do_debug) {
                    if (dbg.dvptr && dbg.dvptr->ids_enabled[trace.regwrite_id]) {
                        sh4dbgloglog(trace.regwrite_id, DBGLS_TRACE, "WR REG %08x(%d): %lld", addr, s, val);
                    }
                }
                if (!s) {
                    printf("\nSH4 missed register write %08x(%d)", addr, sz);
                }
                return;
            }
            if ((addr >= 0x7C000000) && (addr <= 0x7FFFFFFF)) {
                if (regs.CCR.OIX == 0)
                    addr = ((addr & 0x2000) >> 1) | (addr & 0xFFF);
                else
                    addr = ((addr & 0x02000000) >> 13) | (addr & 0xFFF);
                if constexpr (sz == 1) static_cast<u8 *>(OC)[addr] = val;
                if constexpr (sz == 2) reinterpret_cast<u16 *>(OC)[addr >> 1] = val;
                if constexpr (sz == 4) reinterpret_cast<u32 *>(OC)[addr >> 2] = val;
                if constexpr (sz == 8) reinterpret_cast<u64 *>(OC)[addr >> 3] = val;
                return;
            }
            if ((addr >= 0xF4000000) && (addr < 0xF5000000)) {
                return;
            }
            if ((addr >= 0xE0000000) && (addr <= 0xE3FFFFFF)) {
                u32 sqnum = (addr >> 5) & 1;
                addr &= 0x1F;
                assert(sz >= 4);
                if constexpr (sz == 4) reinterpret_cast<u32 *>(SQ[sqnum])[addr >> 2] = val;
                else if constexpr (sz == 8) reinterpret_cast<u64 *>(SQ[sqnum])[addr >> 3] = val;
                else NOGOHERE;
                return;
            }

        }
        if constexpr (sz < 8) val &= (1ull << (sz * 8)) - 1;
        if constexpr (do_debug) {
            if constexpr (sz == 1) return write8_debug(mptr, addr, val);
            if constexpr (sz == 2) return write16_debug(mptr, addr, val);
            if constexpr (sz == 4) return write32_debug(mptr, addr, val);
            if constexpr (sz == 8) return write64_debug(mptr, addr, val);
        }
        else {
            if constexpr (sz == 1) return write8(mptr, addr, val);
            if constexpr (sz == 2) return write16(mptr, addr, val);
            if constexpr (sz == 4) return write32(mptr, addr, val);
            if constexpr (sz == 8) return write64(mptr, addr, val);
        }
        NOGOHERE;
    }

    template<u8 sz, bool do_debug, bool cached>
    [[gnu::always_inline]] inline void core::mem_write(u32 addr, u64 val) {
#if DC_LOCKSTEP_DIAG
        if (__builtin_expect(jit_wcap != nullptr, 0)) {
            if constexpr (sz == 8) {
                jit_wcap->push_back({addr, static_cast<u32>(val), 4, regs.PC, *tmu.master_cycles, regs.MMUCR.u});
                jit_wcap->push_back({addr + 4, static_cast<u32>(val >> 32), 4, regs.PC, *tmu.master_cycles, regs.MMUCR.u});
            } else
                jit_wcap->push_back({addr, val, sz, regs.PC, *tmu.master_cycles, regs.MMUCR.u});
        }
#endif
        u32 pa = addr & 0x1FFF'FFFF;
        if (ram_base && (pa - 0x0C00'0000) < 0x0200'0000) {
            u32 off = pa & 0x00FF'FFFF;
            u8 *r = ram_at(off);
            if constexpr (sz == 1) *r = static_cast<u8>(val);
            else if constexpr (sz == 2) *reinterpret_cast<u16 *>(r) = static_cast<u16>(val);
            else if constexpr (sz == 4) *reinterpret_cast<u32 *>(r) = static_cast<u32>(val);
            else *reinterpret_cast<u64 *>(r) = val;
#if SH4_BAKE_AUDIT
            g_bake_audit.on_store(off);
#endif
            if constexpr (cached) block_store.mark_dirty(off);
            return;
        }
        if constexpr (sz >= 4) {
            if ((addr & 0xFC00'0000) == 0xE000'0000 && (!do_debug || !test_bus)) {
                if (mmio_probe && cur_block && !cur_block->no_fastmem) fastmem_mark_block();
                u32 sqnum = (addr >> 5) & 1;
                u32 sqo = addr & 0x1F;
#if DC_DIAG
#if DC_DIAG
                dbg_sq_writes++;
#endif
#endif
                if constexpr (sz == 4) reinterpret_cast<u32 *>(SQ[sqnum])[sqo >> 2] = static_cast<u32>(val);
                else reinterpret_cast<u64 *>(SQ[sqnum])[sqo >> 3] = val;
                return;
            }
        }
        mem_write_slow<sz, do_debug>(addr, val);
    }


} // namespace SH4
