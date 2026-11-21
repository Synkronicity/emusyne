#pragma once
#include "../sh4.h"
#include "../interpreter/opcodes.h"

namespace SH4 {

template<bool icount>
inline void core::execute_block(sh4_block_t *block) {
    ins_t *cells = block->ins.data();
    cur_block = block;
    cur_base_pc = regs.PC;
    u32 count = block->n;
    *tmu.master_cycles += clk_charge(block->tcyc);
    if constexpr (icount) retired_instr += count;
    regs.PC = cur_base_pc + block->byte_span;
    for (u32 i = 0; i < count; i++) {
        cells[i].exec(this, &cells[i]);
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
        sigset_t fault_signals;
        sigemptyset(&fault_signals);
        sigaddset(&fault_signals, SIGSEGV);
        sigaddset(&fault_signals, SIGBUS);
        sigprocmask(SIG_UNBLOCK, &fault_signals, nullptr); // POSIX: signals stay blocked in the handler after the jump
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
        sh4_block_t *block = block_store.get(off);
#if SH4_HARDLINK_AUDIT
        if (sh4_block_t *audit_prev = hl_prev; audit_prev && audit_prev->hl_kind && audit_prev->valid) {
            u32 exit_kind = audit_prev->hl_kind;
            g_hl_audit.exits[exit_kind]++;
            bool on_static_edge = (off == audit_prev->hl_va[0]) || (exit_kind == 2 && off == audit_prev->hl_va[1]);
            if (on_static_edge) {
                g_hl_audit.static_edge[exit_kind]++;
                if (block->valid) g_hl_audit.hit[exit_kind]++;
            }
        }
        hl_prev = block;
#endif
        u8 slice = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
#if SH4_SMC_FLUSH_ONLY
        if (!block->valid || (block->sens && block->slice != slice) || !verify_gen(block, off)) {
#else
        if (!block->valid || (block->sens && block->slice != slice) || block_smc_dirty(block, off)) {
#endif
            if (block->valid && block->slice == slice) dbg_recompiles++;
            dbg_compiles++;
            build_block(block, off, slice);
            block->native = nullptr;
            block->native_fi = nullptr;
            block->jit_state = 0;
            block->jit_hot = 0;
            block->jit_va = 0;
            unlink_in_edges(block);
            block->native_gen++;
            if (block->has_bakes) {
                block->has_bakes = 0;
                bake_note_flush();
            }
        }
#if SH4_BAKE_AUDIT
        if (block->jit_hot < SH4_JIT_HOT && ++block->jit_hot == SH4_JIT_HOT) {
            g_bake_audit.hot_blocks++;
            g_bake_audit.protect_range(off, block->byte_span);
            for (u32 i = 0; i < block->n; i++) {
                const ins_t &cell = block->ins[i];
                bool lit = cell.exec == &core::ins_MOVLI_RAM<true, false, true> || cell.exec == &core::ins_MOVWI_RAM<true, false, true>
                        || cell.exec == &core::ins_MOVLI_RAM<true, false, true, true> || cell.exec == &core::ins_MOVWI_RAM<true, false, true, true>;
                if (!lit) continue;
                u32 lit_off = (static_cast<u32>(static_cast<u16>(cell.disp)) << 16) | static_cast<u32>(cell.imm);
                g_bake_audit.protect_range(lit_off, 4);
                g_bake_audit.lit_sites++;
            }
        }
#endif
#if SH4_FPX_AUDIT
        if (!block->fpx_scanned && block->valid) {
            u32 live_in = 0, written = 0;
            for (u32 i = 0; i < block->n; i++) {
                u16 opcode = *reinterpret_cast<const u16 *>(ram_at(off + i * 2));
                u32 op_reads = 0, op_writes = 0;
                sh4_fpx_scan_op(opcode, block->slice, op_reads, op_writes);
                live_in |= op_reads & ~written;
                written |= op_writes;
            }
            block->fpx_in = static_cast<u16>(live_in);
            block->fpx_out = static_cast<u16>(written);
            block->fpx_scanned = 1;
        }
        if (sh4_block_t *prev_block = fpx_prev; prev_block && block->fpx_scanned) {
            u32 carry = prev_block->fpx_out & block->fpx_in;
            g_fpx_audit.edges++;
            if (block->fpx_in) g_fpx_audit.edges_fpin++;
            if (carry) {
                g_fpx_audit.carry_edges++;
                u32 carried = static_cast<u32>(__builtin_popcount(carry));
                g_fpx_audit.carry_regs += carried;
                g_fpx_audit.carry_hist[carried]++;
                for (u32 r = carry; r;) {
                    u32 reg = static_cast<u32>(__builtin_ctz(r));
                    g_fpx_audit.carry_reg[reg]++;
                    r &= r - 1;
                }
            }
            g_fpx_audit.in_regs += __builtin_popcount(block->fpx_in);
        }
        fpx_prev = block;
#endif
        if (__builtin_expect(block->has_fpu && regs.SR.FD, 0)) {
#if DC_FD_COUNT
            dbg_fd_interp_ins++;
#endif
            fetch_and_exec<false>(false);
            continue;
        }
        if (jit_enable && (jit_mmu || !mmu_on) && try_run_native(block, slice)) {
#ifdef DC_DIAG_JIT
            dbg_native_dispatch++;
#endif
#if DC_JIT_STATS
            st_native_disp++;
#endif
            continue;
        }
#ifdef DC_DIAG_JIT
        dbg_cached_ins += block->n;
#endif
#if DC_JIT_STATS
        if (jit_enable) st_cached_disp++;
#endif
        mmio_probe = hw_fastmem;
#if SH4_TAILCALL
        ins_t *first_cell = block->ins.data();
        cur_block = block;
        cur_base_pc = regs.PC;
        *tmu.master_cycles += clk_charge(block->tcyc);
        if constexpr (icount) retired_instr += block->n;
        first_cell->exec(this, first_cell);
#else
        execute_block<icount>(block);
#endif
        mmio_probe = false;
    }
    in_instruction = false;
}

SH4_PRESERVE_NONE inline void core::ins_BLOCKEND(core *cpu, ins_t *) {
    cpu->regs.PC = cpu->cur_base_pc + cpu->cur_block->byte_span;
}

} // namespace SH4
