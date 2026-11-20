#pragma once

#define PCinc rPC += 2
#define rPC cpu->regs.PC

#define R(x) cpu->regs.R[x]
#define RM R(ins->Rm)
#define RN R(ins->Rn)

#define IMM ins->imm
#define DISP ins->disp

#define rMACL cpu->regs.MACL
#define rMACH cpu->regs.MACH

#define BADOPCODE { printf("\nUNIMPLEMENTED INSTRUCTION %s", __func__); fflush(stdout); }

#define READ8(addr) cpu->mem_read<1, do_debug>(addr)
#define READ16(addr) cpu->mem_read<2, do_debug>(addr)
#define READ32(addr) cpu->mem_read<4, do_debug>(addr)
#define WRITE8(addr, val) cpu->mem_write<1, do_debug>(addr, (val) & 0xFF)
#define WRITE16(addr, val) cpu->mem_write<2, do_debug>(addr, (val) & 0xFFFF)
#define WRITE32(addr, val) cpu->mem_write<4, do_debug>(addr, (val) & 0xFFFFFFFF)

#define SH2ins(x) template<bool do_debug> void core::ins_##x(core *cpu, ins_t *ins)

#define DELAY_SLOT(tgt) { cpu->delay_pc = (tgt); PCinc; cpu->fetch_and_exec<do_debug>(true); }

#define EXEC_NEXT_NO_INT { PCinc; if (!cpu->in_delay_slot) cpu->fetch_and_exec<do_debug>(false); }
#define fQ cpu->regs.SR.Q
#define fM cpu->regs.SR.M
#define fT cpu->regs.SR.T


#include "ops/memory.inc"
#include "ops/arithmetic.inc"
#include "ops/logic_shift.inc"
#include "ops/branch.inc"
#include "ops/system.inc"
#undef fQ
#undef fM
#undef fT
#undef DELAY_SLOT
#undef SH2ins
#undef WRITE32
#undef WRITE16
#undef WRITE8
#undef READ32
#undef READ16
#undef READ8
#undef BADOPCODE
#undef PCREL_BASE
#undef rMACL
#undef rMACH
#undef IMM
#undef DISP
#undef RM
#undef RN
#undef R
#undef PCinc
#undef rPC
