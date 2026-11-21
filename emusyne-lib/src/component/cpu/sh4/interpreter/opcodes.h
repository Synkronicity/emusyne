#pragma once
#include "../sh4.h"

namespace SH4 {

// SH4 FP ops round each operation separately.
#pragma clang fp contract(off)

// Hardware sqrt: the instruction honors the current rounding mode but does not change it.
static inline f32 sh4_sqrtf(f32 x) {
#if defined(__aarch64__)
    asm("fsqrt %s0, %s0" : "+w"(x));
    return x;
#elif defined(__x86_64__) || defined(__i386__)
    asm("sqrtss %0, %0" : "+x"(x));
    return x;
#else
    return sqrtf(x);
#endif
}

static inline f64 sh4_sqrt(f64 x) {
#if defined(__aarch64__)
    asm("fsqrt %d0, %d0" : "+w"(x));
    return x;
#elif defined(__x86_64__) || defined(__i386__)
    asm("sqrtsd %0, %0" : "+x"(x));
    return x;
#else
    return sqrt(x);
#endif
}

#define rPC cpu->regs.PC
#define CUR_PC (chain ? (cpu->cur_base_pc + ins->imm) : cpu->regs.PC)
#define PCinc do { if constexpr (!chain) rPC += 2; } while (0)

#define R(x) cpu->regs.R[x]
#define RM R(ins->Rm)
#define RN R(ins->Rn)

#define fFR cpu->regs.FPSCR.FR
#define IMM ins->imm
#define DISP ins->disp

#define rMACL cpu->regs.MACL
#define rMACH cpu->regs.MACH

#define fpFR(x) cpu->regs.fb[0].FP32[(x) ^ 1]
#define fpFRn fpFR(ins->Rn)
#define fpFRm fpFR(ins->Rm)
#define fpFRU(x) cpu->regs.fb[0].U32[(x) ^ 1]
#define fpFRUn cpu->regs.fb[0].U32[ins->Rn ^ 1]
#define fpFRUm cpu->regs.fb[0].U32[ins->Rm ^ 1]
#define fpDR(x) cpu->regs.fb[0].FP64[(x)]
#define fpDRU(x) cpu->regs.fb[0].U64[(x)]
#define fpXF(x) cpu->regs.fb[1].FP32[(x) ^ 1]
#define fpXFU(x) cpu->regs.fb[1].U32[(x) ^ 1]
#define fpXD(x) cpu->regs.fb[1].FP64[(x)]
#define fpXDU(x) cpu->regs.fb[1].U64[(x)]
#define fpFV(x) cpu->regs.fb[0].FV[(x)]
#define fpXMTX(x) cpu->regs.fb[1].MTX

#define BADOPCODE { printf("\nUNIMPLEMENTED INSTRUCTION %s PR=%d SZ=%d", __func__, cpu->regs.FPSCR.PR, cpu->regs.FPSCR.SZ); fflush(stdout); dbg_printf("\nUNIMPLEMENTED INSTRUCTION %s PR=%d SZ=%d", __func__, cpu->regs.FPSCR.PR, cpu->regs.FPSCR.SZ); }

// MMU: the faulting instruction's VA for SPC; every SH4 opcode is 2 bytes.
#define MMU_FAULT_PC (chain ? (cpu->cur_base_pc + static_cast<u32>((ins) - cpu->cur_block->ins.data()) * 2) : cpu->regs.PC)

#define XLATE_RD(addr) ({ u32 _xa = (addr); if constexpr (mmu) { if (cpu->xlate_data_needed(_xa)) { _xa = cpu->translate_slow<false,false>(_xa, MMU_FAULT_PC); if (!_xa) { if constexpr (!chain) { cpu->block_abort = true; } return; } } } _xa; })
// SQ store: the store targets the 32-byte SQ buffer, not a translated PA.
#define XLATE_WR(addr) ({ u32 _xa = (addr); if constexpr (mmu) { \
    if (__builtin_expect((_xa & 0xFC00'0000u) == 0xE000'0000u, 0)) { \
        if (!cpu->sq_fault_check(_xa, MMU_FAULT_PC)) { if constexpr (!chain) { cpu->block_abort = true; } return; } \
    } else if (cpu->xlate_data_needed(_xa)) { \
        _xa = cpu->translate_slow<true,false>(_xa, MMU_FAULT_PC); if (!_xa) { if constexpr (!chain) { cpu->block_abort = true; } return; } \
    } } _xa; })

#define CI_WIN_USE(_a) (cpu->ci_win && cpu->cur_block && !cpu->cur_block->no_fastmem && cpu->xlate_data_needed(_a))
#define CI_STAGE_FPC (cpu->mmu_fault_pc = cpu->mmu_ds_branch_pc ? cpu->mmu_ds_branch_pc : MMU_FAULT_PC)

#define READ_N(addr, _sz) ({ u32 _ca = (addr); u64 _cv; \
    if constexpr (mmu && !do_debug) { \
        if (CI_WIN_USE(_ca)) { CI_STAGE_FPC; _cv = cpu->win_read<_sz>(_ca); } \
        else _cv = cpu->mem_read<_sz, do_debug>(XLATE_RD(_ca)); \
    } else _cv = cpu->mem_read<_sz, do_debug>(XLATE_RD(_ca)); \
    _cv; })
#define READ8(addr) READ_N(addr, 1)
#define READ16(addr) READ_N(addr, 2)
#define READ32(addr) READ_N(addr, 4)
#define READ64(addr) READ_N(addr, 8)
#define WRITE_N(addr, val, _sz, _mask) do { u32 _wa0 = (addr); u64 _wv = (val) _mask; \
    if constexpr (mmu && !do_debug) { \
        if (CI_WIN_USE(_wa0)) { CI_STAGE_FPC; cpu->win_write<_sz>(_wa0, _wv); } \
        else { u32 _wa = XLATE_WR(_wa0); cpu->mem_write<_sz, do_debug, cached>(_wa, _wv); } \
    } else { u32 _wa = XLATE_WR(_wa0); cpu->mem_write<_sz, do_debug, cached>(_wa, _wv); } } while (0)
#define WRITE8(addr, val) WRITE_N(addr, val, 1, & 0xFF)
#define WRITE16(addr, val) WRITE_N(addr, val, 2, & 0xFFFF)
#define WRITE32(addr, val) WRITE_N(addr, val, 4, & 0xFFFFFFFF)
#define WRITE64(addr, val) WRITE_N(addr, val, 8, )


#define FP64SAVE(addr, from) u64 v = (from); WRITE64(addr, (v << 32) | (v >> 32))
#define FP64LOAD(addr, to) u64 v = READ64(addr); (to) = (v << 32) | (v >> 32)

// Pre-decrement stores: a TLB-miss/first-write fault + RTE re-execution doesn't
// double-decrement Rn.
#define PUSH32(reg, val) do { u32 _pd = (reg) - 4; WRITE32(_pd, (val)); (reg) = _pd; } while (0)
#define PUSH64(reg, from) do { u32 _pd = (reg) - 8; FP64SAVE(_pd, (from)); (reg) = _pd; } while (0)

#define SH4ins(x) template<bool cached, bool do_debug, bool chain, bool mmu> SH4_PRESERVE_NONE void core::ins_##x(core *cpu, ins_t *ins)

// Delayed-branch slot: if the delay-slot instruction faults, point SPC at the BRANCH instruction
// so RTE re-runs the branch + its delay slot.
#define DELAY_SLOT { u32 _branch_pc = CUR_PC; cpu->regs.PC = _branch_pc + 2; \
    if constexpr (mmu) { cpu->block_abort = false; cpu->mmu_ds_branch_pc = _branch_pc; } \
    cpu->fetch_and_exec<do_debug>(true); \
    if constexpr (mmu) { cpu->mmu_ds_branch_pc = 0; \
        if (__builtin_expect(cpu->block_abort, 0)) { cpu->block_abort = false; cpu->regs.SPC = _branch_pc; return; } } }

#if SH4_TAILCALL
  #define SH4_TAIL_DISPATCH { ins_t *_n = ins + 1; [[clang::musttail]] return _n->exec(cpu, _n); }
#else
  #define SH4_TAIL_DISPATCH return
#endif
#define DISPATCH_NEXT if constexpr (chain) SH4_TAIL_DISPATCH

#if DC_LOCKSTEP_DIAG
  #define SH4_TLB_DIAG_CHAIN(lva) if (cpu->tlb_diag && cpu->tlb_diag_disp) fprintf(cpu->tlb_diag, "D c %08x\n", lva);
#else
  #define SH4_TLB_DIAG_CHAIN(lva)
#endif

#if SH4_TAILCALL
  #define SH4_LINK_DISPATCH { \
      /* bakelink>=2 CI edge profiling: cur_block is the FINISHING block here and regs.PC its exit VA */ \
      if (__builtin_expect(cpu->jit_bakelink >= 2, 0) && !cpu->mmu_on) \
          if (sh4_block_t *_cb = cpu->cur_block; _cb && _cb->jit_state == 0) core::bake_prof_record(_cb, cpu->regs.PC); \
      if ((i64)*cpu->tmu.master_cycles >= cpu->scheduler->next_event_tc) return; \
      u32 _lva = cpu->regs.PC; \
      if (cpu->mmu_on) { SH4_TLB_DIAG_CHAIN(_lva) \
                         _lva = cpu->translate_slow<false,true>(_lva, _lva); if (!_lva) return; } \
      u32 _pa = _lva & 0x1FFF'FFFF; \
      if (static_cast<u32>(_pa - 0x0C00'0000) >= 0x0200'0000) return; \
      sh4_block_t *_s = cpu->link_fast(_pa & 0x00FF'FFFF, static_cast<u8>((cpu->regs.FPSCR.SZ << 1) | cpu->regs.FPSCR.PR)); \
      if (__builtin_expect(_s->has_fpu && cpu->regs.SR.FD, 0)) return; /* WinCE lazy FPU: run loop diverts to the interpreter -> 0x800 at the FPU op */ \
      cpu->cur_base_pc = cpu->regs.PC; \
      *cpu->tmu.master_cycles += cpu->clk_charge(_s->tcyc); \
      ins_t *_i0 = _s->ins.data(); \
      [[clang::musttail]] return _i0->exec(cpu, _i0); \
  }
#else
  #define SH4_LINK_DISPATCH return
#endif
#define DISPATCH_LINK if constexpr (chain) SH4_LINK_DISPATCH
#define fQ cpu->regs.SR.Q
#define fM cpu->regs.SR.M
#define fT cpu->regs.SR.T


SH4ins(EMPTY) {
    // Illegal opcode -> SH4 General Illegal Instruction exception, EXPEVT 0x180, PC=VBR+0x100.
    // 0x0000 acts as a NOP on real hardware: the MS WinCE compiler emits it in delay slots.
    {
        static i32 warned = 0;
        if (warned < 8) {
            warned++;
            printf("\n[SH4] illegal opcode %04x at %08x -> illegal-instruction exception", ins->opcode, CUR_PC);
        }
    }
    if constexpr (chain) cpu->regs.PC = CUR_PC;
    cpu->raise_exception(0x180, 0x100);
    if constexpr (chain) cpu->block_abort = true;
}

#include "opcodes_transfer.inc"
#include "opcodes_arithmetic.inc"
#include "opcodes_logic.inc"
#include "opcodes_shift.inc"

#if DC_BRANCH_STATS
#define BST_COND(taken) do { if (taken) cpu->branch_stats.cond_taken++; else cpu->branch_stats.cond_nottaken++; cpu->branch_stats_static_branch(false); } while (0)
#define BST_BRA() do { cpu->branch_stats.bra++; cpu->branch_stats_static_branch(true); } while (0)
#define BST_BSR(ret) do { cpu->branch_stats.bsr++; cpu->branch_stats_static_branch(false); cpu->branch_stats_push_return(ret); } while (0)
#define BST_JMP() do { cpu->branch_stats.jmp++; cpu->branch_stats_end_static_run(); } while (0)
#define BST_JSR(ret,tgt) do { cpu->branch_stats.jsr++; cpu->branch_stats_end_static_run(); cpu->branch_stats_push_return(ret); cpu->branch_stats_jsr_to_rts_nop(tgt); } while (0)
#define BST_RTS(tgt) do { cpu->branch_stats.rts++; cpu->branch_stats_end_static_run(); cpu->branch_stats_return(tgt); } while (0)
#define BST_RTE() do { cpu->branch_stats.rte++; cpu->branch_stats_end_static_run(); } while (0)
#define BST_BRAF() do { cpu->branch_stats.braf++; cpu->branch_stats_end_static_run(); } while (0)
#define BST_BSRF(ret) do { cpu->branch_stats.bsrf++; cpu->branch_stats_end_static_run(); cpu->branch_stats_push_return(ret); } while (0)
#else
#define BST_COND(taken)   ((void)0)
#define BST_BRA()         ((void)0)
#define BST_BSR(ret)      ((void)0)
#define BST_JMP()         ((void)0)
#define BST_JSR(ret,tgt)  ((void)0)
#define BST_RTS(tgt)      ((void)0)
#define BST_RTE()         ((void)0)
#define BST_BRAF()        ((void)0)
#define BST_BSRF(ret)     ((void)0)
#endif

#include "opcodes_branch.inc"
#include "opcodes_system.inc"
#include "opcodes_fpu.inc"
#undef fQ
#undef fM
#undef fT
#undef DELAY_SLOT
#undef SH4ins
#undef FP64SAVE
#undef FP64LOAD
#undef WRITE64
#undef WRITE32
#undef WRITE16
#undef WRITE8
#undef READ64
#undef READ32
#undef READ16
#undef READ8
#undef BADOPCODE
#undef fpXMTX
#undef fpDR
#undef fpDRU
#undef fpFR
#undef fpFRm
#undef fpFRn
#undef fpFRU
#undef fpFRUn
#undef fpFRUm
#undef fpXF
#undef fpXFU
#undef fpXD
#undef fpXDU
#undef fpFV
#undef fpMACL
#undef fpMACH
#undef IMM
#undef fFR
#undef rMACL
#undef rMACH
#undef DISP
#undef RM
#undef RN
#undef R
#undef PCinc
#undef rPC
#undef SH4args

} // namespace SH4
