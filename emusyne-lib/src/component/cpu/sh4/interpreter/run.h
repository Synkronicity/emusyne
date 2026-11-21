#pragma once
#include "../sh4.h"

namespace SH4 {

    template<bool do_debug>
    inline void core::run_cycles(i32) {
        in_instruction = true;
        while (static_cast<i64>(*tmu.master_cycles) < scheduler->next_event_tc) {
            if constexpr (do_debug) {
                if (::dbg.do_break) {
                    break;
                }
                if (breakpoints && breakpoints->hit(regs.PC)) {
                    ::dbg.do_break = 1;
                    break;
                }
            }
            fetch_and_exec<do_debug>(false);
            if constexpr (do_debug) if (breakpoints && breakpoints->step_fire()) {
                    ::dbg.do_break = 1;
                    break;
                }
        }
        in_instruction = false;
    }

    template<bool do_debug>
    inline void core::fetch_and_exec(bool is_delay_slot)
    {
#if DC_WINCE_DBGMSG
        if (regs.PC == 0x8c023510u) {
            auto peek_translate = [&](u32 va) -> u32 {
                if (!regs.MMUCR.at) return va;
                if (!((va < 0x80000000u) || ((va & 0xE0000000u) == 0xC0000000u))) return va;
                static const u32 offset_masks[4] = {0x3FF, 0xFFF, 0xFFFF, 0xFFFFF};
                u32 asid = regs.PTEH.asid;
                for (i32 i = 0; i < 64; i++) {
                    const auto &entry = utlb[i];
                    if (!entry.v) continue;
                    u32 offset_mask = offset_masks[entry.sz & 3];
                    if ((va & ~offset_mask) != ((entry.vpn << 10) & ~offset_mask)) continue;
                    if (!(entry.sh || entry.asid == asid || (regs.MMUCR.sv && regs.SR.MD))) continue;
                    return ((entry.ppn << 10) & ~offset_mask) | (va & offset_mask);
                }
                return 0;
            };
            char buf[256];
            i32 length = 0;
            u32 string_va = regs.R[4];
            for (i32 k = 0; k < 255; k++) {
                u32 ram_off = peek_translate(string_va + k * 2) & 0xFFFFFF;
                u32 code_unit = (ram_base && ram_off < 0x1000000) ? *reinterpret_cast<u16 *>(ram_at(ram_off)) : 0;
                if (!code_unit) break;
                buf[length++] = (code_unit >= 0x20 && code_unit < 0x7f) ? static_cast<char>(code_unit) : '.';
            }
            buf[length] = 0;
            printf("[WinCE] %s\n", buf);
        }
#endif
        u32 fetch_addr = regs.PC;
        // Instruction Address Error is a pre-translation check on real SH4: an odd PC,
        // or a P4 fetch, traps to VBR+0x100 regardless of MMU state.
        if ((fetch_addr & 1u) || ((fetch_addr >> 29) == 7u)) {
            regs.PTEH.vpn = fetch_addr >> 10;
            regs.TEA = fetch_addr;
            regs.PC = fetch_addr;
            mmu_iaderr_count++;
            raise_exception(0x0E0u, 0x100u);
            if (is_delay_slot) block_abort = true;
            return;
        }
        if (mmu_needed_at_fetch(fetch_addr) && !is_delay_slot) {
            enable_mmu_runtime();
            return;
        }
        if (mmu_on) {
#if DC_LOCKSTEP_DIAG
            if (tlb_diag && tlb_diag_disp) fprintf(tlb_diag, "D f %08x\n", fetch_addr);
#endif
            fetch_addr = translate_slow<false, true>(fetch_addr, fetch_addr);
            if (!fetch_addr) {
                if (is_delay_slot) block_abort = true;
                return;
            }
        }
        u32 pa = fetch_addr & 0x1FFF'FFFF;
        u32 opcode = (ram_base && (pa - 0x0C00'0000) < 0x0200'0000)
                     ? *reinterpret_cast<u16 *>(ram_at(pa))
                     : fetch_ins(mptr, fetch_addr);

        if (timing_model) {
            if (is_delay_slot && cached_mode) {
                *tmu.master_cycles += clk_charge(1);
            } else {
                u8 szpr = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
                if (regs.PC != interp_tst_pc) interp_tst.reset(); // pairing resets at branch targets
                interp_tst_pc = regs.PC + 2;
                *tmu.master_cycles += clk_charge(interp_tst.step(sh4_timing_attr[szpr][opcode], mmu_on));
            }
        } else
            *tmu.master_cycles += clk_charge(1);

        if (regs.SR.FD) [[unlikely]] {
            if (mmu_on) {
                if (is_fpu_opcode(opcode)) {
#if DC_FD_COUNT
                    dbg_fd_traps++;
#endif
                    raise_exception(is_delay_slot ? 0x820 : 0x800, 0x100);
                    if (is_delay_slot) block_abort = true;
                    return;
                }
            } else if (is_fpu_opcode(opcode)) {
                static bool warned = false;
                if (!warned) {
                    warned = true;
                    printf("\nSH4 WARNING: FPU insn %04x at %08x with SR.FD=1 on the non-MMU path -- FPU-disable trap NOT modeled here\n", opcode, regs.PC);
                }
            }
        }
        ins_t *ins = &decoded_slice[cached_mode][do_debug][opcode];

        if constexpr (do_debug) trace_format(ins);
        ins->exec(this, ins);
    }


} // namespace SH4
