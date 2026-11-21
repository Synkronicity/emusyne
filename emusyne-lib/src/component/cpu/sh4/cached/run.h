#pragma once
#include "../sh4.h"
#include "../interpreter/opcodes.h"

namespace SH4 {

template<bool icount>
inline void core::execute_block(sh4_block_t *bl) {
    ins_t *p = bl->ins.data();
    cur_block = bl;
    cur_base_pc = regs.PC;
    u32 n = bl->n;
    *tmu.master_cycles += clk_charge(bl->tcyc);
    if constexpr (icount) retired_instr += n;
    regs.PC = cur_base_pc + bl->byte_span;
    for (u32 i = 0; i < n; i++) {
        p[i].exec(this, &p[i]);
        if (block_abort) {
            block_abort = false;
            break;
        }
    }
}

inline void core::run_cycles_cached(i32 howmany) {
    if (jit_icount) run_cycles_cached_as<true>(howmany);
    else run_cycles_cached_as<false>(howmany);
}

template<bool icount>
inline void core::run_cycles_cached_as(i32) {
    in_instruction = true;
#if DC_JIT_PROFILE
    sh4_jitprof::start();
#endif
#if SH4_CI_WIN_OK
    if (ci_win && SH4_CI_SETJMP(ci_jmp)) {
#if !defined(_WIN32)
        sigset_t _ss;
        sigemptyset(&_ss);
        sigaddset(&_ss, SIGSEGV);
        sigaddset(&_ss, SIGBUS);
        sigprocmask(SIG_UNBLOCK, &_ss, nullptr); // POSIX: signals stay blocked in the handler after the jump
#endif
        mmu_ds_branch_pc = 0;
        block_abort = false;
        cur_block = nullptr;
    }
#endif
#if SH4_HARDLINK_AUDIT
    hl_prev = nullptr;
#endif
    while (static_cast<i64>(*tmu.master_cycles) < scheduler->next_event_tc) {
        if (mmu_reset_pending) {
            mmu_reset_pending = false;
            drop_block_cache();
            if (mmu_relayout) mmu_relayout(mmu_relayout_ctx);
            continue;
        }
        if (jit_flush_pending.load(std::memory_order_relaxed)) jit_full_flush();
        if (__builtin_expect(bake_flush_fn != nullptr, 1) && __builtin_expect(bake_flush_fn(), 0)) drop_block_cache();
        u32 va = regs.PC;
        if (mmu_needed_at_fetch(va)) {
            enable_mmu_runtime();
            continue;
        }
        if (mmu_on) {
#if DC_LOCKSTEP_DIAG
            mmu_xlat_rcc++;
            if (tlb_diag && tlb_diag_disp) fprintf(tlb_diag, "D r %08x\n", va);
#endif
            va = translate_slow<false, true>(va, va);
            if (!va) continue;
        }
        u32 pa = va & 0x1FFF'FFFF;
        if (static_cast<u32>(pa - 0x0C00'0000) >= 0x0200'0000) {
            fetch_and_exec<false>(false);
            continue;
        }
        u32 off = pa & 0x00FF'FFFF;
        sh4_block_t *bl = block_store.get(off);
#if SH4_HARDLINK_AUDIT
        if (sh4_block_t *hlp = hl_prev; hlp && hlp->hl_kind && hlp->valid) {
            u32 k = hlp->hl_kind;
            g_hl_audit.exits[k]++;
            bool st = (off == hlp->hl_va[0]) || (k == 2 && off == hlp->hl_va[1]);
            if (st) {
                g_hl_audit.static_edge[k]++;
                if (bl->valid) g_hl_audit.hit[k]++;
            }
        }
        hl_prev = bl;
#endif
        u8 slice = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
#if SH4_SMC_FLUSH_ONLY
        if (!bl->valid || (bl->sens && bl->slice != slice) || !verify_gen(bl, off)) {
#else
        if (!bl->valid || (bl->sens && bl->slice != slice) || block_smc_dirty(bl, off)) {
#endif
            if (bl->valid && bl->slice == slice) dbg_recompiles++;
            dbg_compiles++;
            build_block(bl, off, slice);
            bl->native = nullptr;
            bl->native_fi = nullptr;
            bl->jit_state = 0;
            bl->jit_hot = 0;
            bl->jit_va = 0;
            unlink_in_edges(bl);
            bl->native_gen++;
            if (bl->has_bakes) {
                bl->has_bakes = 0;
                bake_note_flush();
            }
        }
#if SH4_BAKE_AUDIT
        if (bl->jit_hot < SH4_JIT_HOT && ++bl->jit_hot == SH4_JIT_HOT) {
            g_bake_audit.hot_blocks++;
            g_bake_audit.protect_range(off, bl->byte_span);
            for (u32 i = 0; i < bl->n; i++) {
                const ins_t &c = bl->ins[i];
                bool lit = c.exec == &core::ins_MOVLI_RAM<true, false, true> || c.exec == &core::ins_MOVWI_RAM<true, false, true>
                        || c.exec == &core::ins_MOVLI_RAM<true, false, true, true> || c.exec == &core::ins_MOVWI_RAM<true, false, true, true>;
                if (!lit) continue;
                u32 lo = (static_cast<u32>(static_cast<u16>(c.disp)) << 16) | static_cast<u32>(c.imm);
                g_bake_audit.protect_range(lo, 4);
                g_bake_audit.lit_sites++;
            }
        }
#endif
#if SH4_FPX_AUDIT
        if (!bl->fpx_scanned && bl->valid) {
            u32 rd = 0, wr = 0;
            for (u32 i = 0; i < bl->n; i++) {
                u16 op = *reinterpret_cast<const u16 *>(ram_at(off + i * 2));
                u32 ord = 0, owr = 0;
                sh4_fpx_scan_op(op, bl->slice, ord, owr);
                rd |= ord & ~wr;
                wr |= owr;
            }
            bl->fpx_in = static_cast<u16>(rd);
            bl->fpx_out = static_cast<u16>(wr);
            bl->fpx_scanned = 1;
        }
        if (sh4_block_t *fp = fpx_prev; fp && bl->fpx_scanned) {
            u32 carry = fp->fpx_out & bl->fpx_in;
            g_fpx_audit.edges++;
            if (bl->fpx_in) g_fpx_audit.edges_fpin++;
            if (carry) {
                g_fpx_audit.carry_edges++;
                u32 c = static_cast<u32>(__builtin_popcount(carry));
                g_fpx_audit.carry_regs += c;
                g_fpx_audit.carry_hist[c]++;
                for (u32 r = carry; r;) {
                    u32 b = static_cast<u32>(__builtin_ctz(r));
                    g_fpx_audit.carry_reg[b]++;
                    r &= r - 1;
                }
            }
            g_fpx_audit.in_regs += __builtin_popcount(bl->fpx_in);
        }
        fpx_prev = bl;
#endif
        if (__builtin_expect(bl->has_fpu && regs.SR.FD, 0)) {
#if DC_FD_COUNT
            dbg_fd_interp_ins++;
#endif
            fetch_and_exec<false>(false);
            continue;
        }
        if (jit_enable && (jit_mmu || !mmu_on) && try_run_native(bl, slice)) {
#ifdef DC_DIAG_JIT
            dbg_native_dispatch++;
#endif
#if DC_JIT_STATS
            st_native_disp++;
#endif
            continue;
        }
#ifdef DC_DIAG_JIT
        dbg_cached_ins += bl->n;
#endif
#if DC_JIT_STATS
        if (jit_enable) st_cached_disp++;
#endif
        mmio_probe = hw_fastmem;
#if SH4_TAILCALL
        ins_t *i0 = bl->ins.data();
        cur_block = bl;
        cur_base_pc = regs.PC;
        *tmu.master_cycles += clk_charge(bl->tcyc);
        if constexpr (icount) retired_instr += bl->n;
        i0->exec(this, i0);
#else
        execute_block<icount>(bl);
#endif
        mmio_probe = false;
    }
    in_instruction = false;
}

SH4_PRESERVE_NONE inline void core::ins_BLOCKEND(core *cpu, ins_t *) {
    cpu->regs.PC = cpu->cur_base_pc + cpu->cur_block->byte_span;
}

} // namespace SH4
