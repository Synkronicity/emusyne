#pragma once
#include "../sh4.h"

namespace SH4 {

// SH4 FP ops round each operation separately.
#pragma clang fp contract(off)

// Hardware sqrt: the instruction honors the current rounding mode but does not change it.
static inline f32 sh4_sqrtf(f32 x) {
#if defined(__aarch64__)
    asm("fsqrt %s0, %s0" : "+w"(x)); return x;
#elif defined(__x86_64__) || defined(__i386__)
    asm("sqrtss %0, %0" : "+x"(x)); return x;
#else
    return sqrtf(x);
#endif
}

static inline f64 sh4_sqrt(f64 x) {
#if defined(__aarch64__)
    asm("fsqrt %d0, %d0" : "+w"(x)); return x;
#elif defined(__x86_64__) || defined(__i386__)
    asm("sqrtsd %0, %0" : "+x"(x)); return x;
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
    { static i32 warned = 0; if (warned < 8) { warned++;
        printf("\n[SH4] illegal opcode %04x at %08x -> illegal-instruction exception", ins->opcode, CUR_PC); } }
    if constexpr (chain) cpu->regs.PC = CUR_PC;
    cpu->raise_exception(0x180, 0x100);
    if constexpr (chain) cpu->block_abort = true;
}

SH4ins(MOV) {
    RN = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVI) {
    RN = sign_extend<8>(IMM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVA) {
    cpu->regs.R[0] = (CUR_PC & 0xFFFFFFFC) + (DISP * 4) + 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWI) {
    u32 addr = CUR_PC + (DISP * 2) + 4;
    u32 val = READ16(addr);
    RN = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLI) {
    u32 addr = (CUR_PC & 0xFFFFFFFC) + (DISP * 4) + 4;
    RN = READ32(addr);
    PCinc;
    DISPATCH_NEXT;
}

#define BAKED_OFF(ins) ((static_cast<u32>(static_cast<u16>((ins)->disp)) << 16) | static_cast<u32>((ins)->imm))
#if SH4_BAKE_AUDIT
#define BAKE_AUDIT_LIT(ins) g_bake_audit.on_lit_exec(BAKED_OFF(ins));
#else
#define BAKE_AUDIT_LIT(ins)
#endif
SH4ins(MOVLI_RAM) { BAKE_AUDIT_LIT(ins) auto *p = cpu->ram_at(BAKED_OFF(ins)); RN = *reinterpret_cast<u32 *>(p); PCinc; DISPATCH_NEXT; }
SH4ins(MOVWI_RAM) { BAKE_AUDIT_LIT(ins) auto *p = cpu->ram_at(BAKED_OFF(ins)); RN = sign_extend<16>(*reinterpret_cast<u16 *>(p)); PCinc; DISPATCH_NEXT; }
#define BAKED_VAL(ins) ((static_cast<u32>(static_cast<u16>((ins)->disp)) << 16) | static_cast<u32>((ins)->imm))
SH4ins(MOVLI_CONST) { RN = BAKED_VAL(ins); PCinc; DISPATCH_NEXT; }
SH4ins(MOVWI_CONST) { RN = sign_extend<16>(static_cast<u16>((ins)->imm)); PCinc; DISPATCH_NEXT; }

SH4ins(MOVBL)
{
    u32 val = READ8(RM);
    RN = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWL)
{
    u32 val = READ16(RM);
    RN = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLL)
{
    RN = READ32(RM);
    /*R[n] = Read_32 (R[m]);
    PC += 2;*/
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBS)
{
    WRITE8(RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWS)
{
    WRITE16(RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLS)
{
    WRITE32(RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBP)
{
    u32 val = READ8(RM);
    RN = sign_extend<8>(val);
    if (ins->Rn != ins->Rm)
        RM += 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWP)
{
    u32 val = READ16(RM);
    RN = sign_extend<16>(val);
    if (ins->Rn != ins->Rm)
        RM += 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLP)
{
    RN = READ32(RM);
    if (ins->Rn != ins->Rm)
        RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBM)
{
    WRITE8(RN - 1, RM);
    RN -= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWM)
{
    WRITE16(RN - 2, RM);
    RN -= 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLM)
{
    WRITE32(RN - 4, RM);
    RN -= 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBL4)
{
    u32 val = READ8(RM + DISP);
    R(0) = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWL4)
{
    u32 val = READ16(RM + (DISP * 2));
    R(0) = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLL4)
{
    RN = READ32(RM + (DISP * 4));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBS4)
{
    WRITE8(RN + DISP, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWS4) {
    WRITE16(RN + (DISP * 2), R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLS4) {
    WRITE32(RN + (DISP << 2), RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBL0) {
    u32 val = READ8(R(0) + RM);
    RN = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWL0) {
    RN = READ16(RM + R(0));
    RN = sign_extend<16>(RN);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLL0) {
    RN = READ32(R(0) + RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBS0) {
    WRITE8(R(0) + RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWS0) {
    WRITE16(R(0) + RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLS0) {
    WRITE32(R(0) + RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBLG) {
    u32 val = READ8(ins->disp + cpu->regs.GBR);
    R(0) = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWLG) {
    u32 val = READ16((ins->disp * 2) + cpu->regs.GBR);
    R(0) = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLLG) {
    R(0) = READ32((ins->disp * 4) + cpu->regs.GBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBSG) {
    WRITE8(ins->disp + cpu->regs.GBR, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWSG) {
    WRITE16((ins->disp << 1) + cpu->regs.GBR, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLSG) {
    WRITE32((ins->disp << 2) + cpu->regs.GBR, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVT) {
    RN = cpu->regs.SR.T;
    assert(RN < 2); // TODO: remove
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SWAPB) {
    u32 tmp = RM;
    RN = tmp & 0xFFFF0000;
    RN |= ((tmp >> 8) & 0xFF);
    RN |= (tmp << 8) & 0xFF00;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SWAPW) {
    RN = ((RM & 0xFFFF0000) >> 16) | ((RM & 0xFFFF) << 16);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XTRCT) {
    RN = ((RM << 16) & 0xFFFF0000) | ((RN >> 16) & 0x0000FFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADD) {
    RN += RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADDI) {
    u32 val = IMM;
    RN += sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADDC) {
    u32 tmp1 = RN + RM;
    u32 tmp0 = RN;
    RN = tmp1 + cpu->regs.SR.T;

    cpu->regs.SR.T = tmp0 > tmp1;

    if (tmp1 > RN)
        cpu->regs.SR.T = 1;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ADDV) {
    // Thanks Reicast!
    i64 br = static_cast<i64>(static_cast<i32>(RN)) + static_cast<i64>(static_cast<i32>(RM));

    cpu->regs.SR.T = (br >= 0x80000000) || (br < static_cast<i64>(0xFFFFFFFF80000000u));

    RN += RM;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPIM) {
    cpu->regs.SR.T = R(0) == sign_extend<8>(IMM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPEQ) {
    cpu->regs.SR.T = RN == RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPHS) {
    cpu->regs.SR.T = RN >= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPGE) {
    cpu->regs.SR.T = (static_cast<i32>(RN) >= static_cast<i32>(RM));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPHI) {
    cpu->regs.SR.T = RN > RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPGT) {
    cpu->regs.SR.T = static_cast<i32>(RN) > static_cast<i32>(RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPPL) {
    cpu->regs.SR.T = static_cast<i32>(RN) > 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPPZ) {
    cpu->regs.SR.T = static_cast<i32>(RN) >= 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CMPSTR) {
    u32 r = RN ^ RM;
    cpu->regs.SR.T = (!(r & 0xFF000000)) || (!(r & 0xFF0000)) || (!(r & 0xFF00)) || (!(r & 0xFF));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DIV0S) {
    cpu->regs.SR.Q = (RN & 0x80000000) != 0;

    cpu->regs.SR.M = (RM & 0x80000000) != 0;

    cpu->regs.SR.T = cpu->regs.SR.M != cpu->regs.SR.Q;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DIV0U) {
    cpu->regs.SR.M = cpu->regs.SR.Q = cpu->regs.SR.T = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DIV1) {
    unsigned long tmp0;
    u8 tmp1;

    u8 old_q = fQ;
    fQ = (0x80000000 & RN) != 0;
    unsigned long tmp2 = RM;
    RN <<= 1;
    RN |= fT;

    if (old_q == 0) {
        if (fM == 0) {
            tmp0 = RN;
            RN -= tmp2;
            tmp1 = RN > tmp0;

            if (fQ == 0)
                fQ = tmp1;
            else if (fQ == 1)
                fQ = tmp1 == 0;
        } else if (fM == 1) {
            tmp0 = RN;
            RN += tmp2;
            tmp1 = RN < tmp0;

            if (fQ == 0)
                fQ = tmp1 == 0;
            else if (fQ == 1)
                fQ = tmp1;
        }
    } else if (old_q == 1) {
        if (fM == 0) {
            tmp0 = RN;
            RN += tmp2;
            tmp1 = RN < tmp0;

            if (fQ == 0)
                fQ = tmp1;
            else if (fQ == 1)
                fQ = tmp1 == 0;
        } else if (fM == 1) {
            tmp0 = RN;
            RN -= tmp2;
            tmp1 = RN > tmp0;

            if (fQ == 0)
                fQ = tmp1 == 0;
            else if (fQ == 1)
                fQ = tmp1;
        }
    }

    fT = (fQ == fM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DMULS) {
    const i64 rn = static_cast<i64>(static_cast<i32>(RN));
    const i64 rm = static_cast<i64>(static_cast<i32>(RM));
    const i64 r = rn * rm;
    cpu->regs.MACH = static_cast<u32>(r >> 32);
    cpu->regs.MACL = static_cast<u32>(r & 0xFFFFFFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DMULU) {
    // TODO: this appears correct...but...maybe try weird sh4-instrs version?
    u64 n = RN;
    u64 m = RM;
    u64 r = n * m;
    cpu->regs.MACH = ((r >> 32) & 0xFFFFFFFF);
    cpu->regs.MACL = r & 0xFFFFFFFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(DT) {
    RN--;
    cpu->regs.SR.T = RN == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTSB) {
    RN = RM & 0xFF;
    RN = sign_extend<8>(RN);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTSW) {
    RN = RM & 0xFFFF;
    RN = sign_extend<16>(RN);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTUB) {
    RN = RM & 0xFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(EXTUW) {
    RN = RM & 0xFFFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MACL) {
    i64 rn = static_cast<i64>(static_cast<i32>(READ32(RN)));
    i64 rm = static_cast<i64>(static_cast<i32>(READ32(RM)));
    RM += 4;
    RN += 4;
    i64 mac = (static_cast<i64>(cpu->regs.MACH) << 32) | cpu->regs.MACL;
    i64 r = (rn * rm) + mac;
    cpu->regs.MACH = (r >> 32);
    cpu->regs.MACL = (r & 0xFFFFFFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MACW) {
    i64 rn = static_cast<i64>(static_cast<i16>(READ16(RN)));
    i64 rm = static_cast<i64>(static_cast<i16>(READ16(RM)));
    RN += 2;
    RM += 2;
    i64 mac = (static_cast<i64>(cpu->regs.MACH) << 32) | cpu->regs.MACL;
    i64 r = (rn * rm) + mac;
    cpu->regs.MACH = static_cast<u32>(static_cast<i32>(r >> 32));
    cpu->regs.MACL = static_cast<u32>(static_cast<i32>(r & 0xFFFFFFFF));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MULL) {
    rMACL = RN * RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MULS) {
    cpu->regs.MACL = static_cast<u32>(static_cast<i32>(static_cast<i16>(RN)) * static_cast<i32>(static_cast<i16>(RM)));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MULU) {
    cpu->regs.MACL = (RN & 0xFFFF) * (RM & 0xFFFF);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NEG) {
    RN = static_cast<u32>(0 - static_cast<i32>(RM));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NEGC) {
    u32 temp = 0 - RM;
    RN = temp - cpu->regs.SR.T;

    if (0 < temp)
        cpu->regs.SR.T = 1;
    else
        cpu->regs.SR.T = 0;

    if (temp < RN)
        cpu->regs.SR.T = 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SUB) {
    RN -= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SUBC) {
    u32 tmp1 = RN - RM;
    u32 tmp0 = RN;
    RN = tmp1 - cpu->regs.SR.T;

    cpu->regs.SR.T = tmp0 < tmp1;
    if (tmp1 < RN)
        cpu->regs.SR.T = 1;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SUBV) {
    i64 br = static_cast<i64>(static_cast<i32>(RN)) - static_cast<i64>(static_cast<i32>(RM));

    cpu->regs.SR.T = (br >= 0x80000000) || (br < static_cast<i64>(0xFFFFFFFF80000000u));
    RN -= RM;

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(AND) {
    RN &= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ANDI) {
    R(0) &= IMM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ANDM) {
    u32 r = READ8(R(0) + cpu->regs.GBR) & IMM & 0xFF;
    WRITE8(R(0) + cpu->regs.GBR, r);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NOT) {
    RN = ~RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OR) {
    RN |= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ORI) {
    R(0) |= IMM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ORM) {
    u32 addr = cpu->regs.GBR + R(0);
    WRITE8(addr, READ8(addr) | IMM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TAS) {
    u32 val = READ8(RN);
    cpu->regs.SR.T = val == 0;
    val |= 0x80;
    WRITE8(RN, val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TST) {
    cpu->regs.SR.T = (RN & RM) == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TSTI) {
    cpu->regs.SR.T = (R(0) & IMM) == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TSTM) {
    u32 tmp = READ8(R(0) + cpu->regs.GBR);
    cpu->regs.SR.T = (tmp & IMM) == 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XOR) {
    RN ^= RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XORI) {
    R(0) ^= IMM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XORM) {
    u32 tmp = READ8(R(0) + cpu->regs.GBR) ^ IMM;
    WRITE8(R(0) + cpu->regs.GBR, tmp);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTCL) {
    u32 v = (RN >> 31);
    assert(cpu->regs.SR.T < 2);
    RN = (RN << 1) | cpu->regs.SR.T;
    cpu->regs.SR.T = v;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTCR) {
    u32 tmp = RN & 1;
    assert(cpu->regs.SR.T < 2);
    RN = (RN >> 1) | (cpu->regs.SR.T << 31);
    cpu->regs.SR.T = tmp;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTL) {
    cpu->regs.SR.T = RN >> 31;
    RN <<= 1;
    RN |= cpu->regs.SR.T;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(ROTR) {
    cpu->regs.SR.T = RN & 1;
    RN = (RN >> 1) | (cpu->regs.SR.T << 31);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHAD) {
    u32 s = RM & 0x80000000;

    if (s == 0)
        RN <<= RM & 0x1F;
    else if ((RM & 0x1F) == 0)
    {
        //RN=(u32)(((i32)RN)>>31);
        if ((RN & 0x80000000) == 0)
            RN = 0;
        else
            RN = 0xFFFFFFFF;
    }
    else
        RN = static_cast<u32>(static_cast<i32>(RN) >> ((~RM & 0x1F) + 1));

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHAL) {
    cpu->regs.SR.T = RN >> 31;
    RN <<= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHAR) {
    cpu->regs.SR.T = RN & 1;
    RN = (RN >> 1) | (RN & 0x80000000);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLD) {
    u32 sgn = RM & 0x80000000;

    if (sgn == 0)
        RN <<= (RM & 0x1F);
    else if ((RM & 0x1F) == 0)
        RN = 0;
    else
        RN = static_cast<u32>(RN) >> ((~RM & 0x1F) + 1);

    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL) {
    cpu->regs.SR.T = (RN >> 31) & 1;
    RN <<= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL2) {
    RN <<= 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL8) {
    RN <<= 8;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLL16) {
    RN <<= 16;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR) {
    cpu->regs.SR.T = RN & 1;
    RN >>= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR2) {
    RN >>= 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR8) {
    RN >>= 8;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SHLR16) {
    RN >>= 16;
    PCinc;
    DISPATCH_NEXT;
}

#if DC_BRANCH_STATS
#define BST_COND(taken) do { if (taken) cpu->bst.cond_taken++; else cpu->bst.cond_nottaken++; cpu->bst_static(false); } while (0)
#define BST_BRA() do { cpu->bst.bra++; cpu->bst_static(true); } while (0)
#define BST_BSR(ret) do { cpu->bst.bsr++; cpu->bst_static(false); cpu->bst_push(ret); } while (0)
#define BST_JMP() do { cpu->bst.jmp++; cpu->bst_break_static(); } while (0)
#define BST_JSR(ret,tgt) do { cpu->bst.jsr++; cpu->bst_break_static(); cpu->bst_push(ret); cpu->bst_jsr_rtsnop(tgt); } while (0)
#define BST_RTS(tgt) do { cpu->bst.rts++; cpu->bst_break_static(); cpu->bst_ret(tgt); } while (0)
#define BST_RTE() do { cpu->bst.rte++; cpu->bst_break_static(); } while (0)
#define BST_BRAF() do { cpu->bst.braf++; cpu->bst_break_static(); } while (0)
#define BST_BSRF(ret) do { cpu->bst.bsrf++; cpu->bst_break_static(); cpu->bst_push(ret); } while (0)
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

SH4ins(BF) {
    assert(cpu->regs.SR.T < 2);

    i32 disp = static_cast<i32>(sign_extend<8>(DISP));

    u32 cur = CUR_PC;
    if (cpu->regs.SR.T == 0)
        rPC = cur + 4 + (disp << 1);
    else
        rPC = cur + 2;
    BST_COND(cpu->regs.SR.T == 0);
    DISPATCH_LINK;
}

SH4ins(BFS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 temp = CUR_PC;
    if (fT == 0)
        temp += 4 + (disp << 1);
    else
        temp += 4;

    DELAY_SLOT;

    rPC = temp;
    BST_COND(cpu->regs.SR.T == 0);
    DISPATCH_LINK;
}

SH4ins(BT) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));

    u32 cur = CUR_PC;
    if (fT == 1)
        rPC = cur + 4 + (disp << 1);
    else
        rPC = cur + 2;
    BST_COND(cpu->regs.SR.T == 1);
    DISPATCH_LINK;
}

SH4ins(BTS) {
    i32 disp = static_cast<i32>(sign_extend<8>(DISP));
    u32 temp = CUR_PC;

    if (fT == 1)
        temp += 4 + (disp << 1);
    else
        temp += 4;

    DELAY_SLOT;
    rPC = temp;
    BST_COND(cpu->regs.SR.T == 1);
    DISPATCH_LINK;
}

SH4ins(BRA) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 temp = CUR_PC;
    temp += 4 + (disp << 1);
    DELAY_SLOT;
    rPC = temp;
    BST_BRA();
    DISPATCH_LINK;
}

SH4ins(BRAF) {
    u32 val = CUR_PC + 4 + RM;
    DELAY_SLOT;
    rPC = val;
    BST_BRAF();
    DISPATCH_LINK;
}

SH4ins(BSR) {
    i32 disp = static_cast<i32>(sign_extend<12>(DISP));
    u32 temp = CUR_PC;

    cpu->regs.PR = temp + 4;
    temp += 4 + (disp << 1);
    DELAY_SLOT;
    rPC = temp;
    BST_BSR(cpu->regs.PR);
    DISPATCH_LINK;
}

SH4ins(BSRF) {
    u32 cur = CUR_PC;
    cpu->regs.PR = cur + 4;
    u32 val = RM + cur + 4;
    DELAY_SLOT;
    rPC = val;
    BST_BSRF(cpu->regs.PR);
    DISPATCH_LINK;
}

SH4ins(JMP) {
    u32 val = RM;
    DELAY_SLOT;
    rPC = val;
    BST_JMP();
    DISPATCH_LINK;
}

SH4ins(JSR) {
    cpu->regs.PR = CUR_PC + 4;
    u32 val = RM;
    DELAY_SLOT;
    rPC = val;
    BST_JSR(cpu->regs.PR, rPC);
    DISPATCH_LINK;
}

SH4ins(RTS) {
    u32 val = cpu->regs.PR;
    DELAY_SLOT;
    rPC = val;
    BST_RTS(rPC);
    DISPATCH_LINK;
}

SH4ins(CLRMAC) {
    cpu->regs.MACH = cpu->regs.MACL = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CLRS) {
    cpu->regs.SR.S = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CLRT) {
    cpu->regs.SR.T = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCSR) {
#if DC_DIAG
    cpu->dbg_ldcsr_count++;
#endif
    cpu->sr_write(RM & 0x700083F3);
    PCinc;
    cpu->irq_recheck();
    DISPATCH_NEXT;
}

SH4ins(LDCMSR) {
#if DC_DIAG
    cpu->dbg_ldcsr_count++;
#endif
    u32 r = READ32(RM) & 0x700083F3;
    RM += 4;
    cpu->sr_write(r);
   PCinc;
    cpu->irq_recheck();
    DISPATCH_NEXT;
}

SH4ins(LDCGBR) {
    cpu->regs.GBR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMGBR) {
    cpu->regs.GBR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCVBR) {
    cpu->regs.VBR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMVBR) {
    cpu->regs.VBR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCSSR) {
    cpu->regs.SSR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMSSR) {
    cpu->regs.SSR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCSPC) {
    cpu->regs.SPC = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMSPC) {
    cpu->regs.SPC = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCDBR) {
    cpu->regs.DBR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMDBR) {
    cpu->regs.DBR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCRn_BANK) {
    cpu->regs.R_[ins->Rn] = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMRn_BANK) {
    cpu->regs.R_[ins->Rn] = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMACH) {
    rMACH = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMMACH) {
    rMACH = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

// 0x4X36 = lds.l @Rm+,SGR: an undocumented but real SH4 instruction, lds register selector 3.
// SGR is normally written only by exceptions, but selector 3 lets lds.l load it: reads a
// longword through Rm, writes it to SGR, and post-increments Rm by 4.
SH4ins(LDSMSGR) {
    cpu->regs.SGR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMACL) {
    rMACL = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMMACL) {
    cpu->regs.MACL = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSPR) {
    cpu->regs.PR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMPR) {
    cpu->regs.PR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDTLB) {
#if DC_DIAG
    cpu->dbg_ldtlb_count++;
#endif
    cpu->utlb_load_ldtlb();
    cpu->update_sq_remap(cpu->regs.PTEH.vpn, cpu->regs.PTEL.ppn);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVCAL) {
    WRITE32(RN, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NOP) {
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OCBI) {
    // We don't emulate operand cache except on-chip RAM mode. Writes will have already just happened as they were done
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OCBP) {
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OCBWB) {
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(PREF) {
    u32 addr = RN;
    if ((addr & 0xEC000000) == 0xE0000000) {
        u32 sq = (addr >> 5) & 1;
        bool mp = cpu->mmio_probe; cpu->mmio_probe = false;
#if DC_DIAG
#if DC_DIAG
        cpu->dbg_sq_flushes++;
#endif
#endif
        if (cpu->regs.MMUCR.at) {
            // MMU on: the SQ external address is translated once. One UTLB associative access: URC advances.
            cpu->regs.MMUCR.urc++; if (cpu->regs.MMUCR.urb == cpu->regs.MMUCR.urc) cpu->regs.MMUCR.urc = 0;
            u32 naddr = cpu->sq_remap[(addr >> 20) & 0x3F] | (addr & 0x000FFFE0);
#if SH4_BAKE_AUDIT
            if (static_cast<u32>((naddr & 0x1FFF'FFFF) - 0x0C00'0000) < 0x0200'0000) g_bake_audit.on_store(naddr & 0x00FF'FFFF);
#endif
            if (!cpu->sq_flush_phys_enable || !cpu->sq_flush_phys || !cpu->sq_flush_phys(cpu->mptr, naddr, cpu->SQ[sq]))
                for (u32 i = 0; i < 8; i++)
                    cpu->mem_write<4, do_debug, cached>(naddr + (i << 2), *reinterpret_cast<u32 *>(&cpu->SQ[sq][i << 2]));
        } else {
            u32 naddr = (addr & 0x03FFFFE0) | ((cpu->regs.QACR[sq] & 0x1C) << 24);
#if SH4_BAKE_AUDIT
            if (static_cast<u32>((naddr & 0x1FFF'FFFF) - 0x0C00'0000) < 0x0200'0000) g_bake_audit.on_store(naddr & 0x00FF'FFFF);
#endif
            if (cpu->sq_flush[sq])
                cpu->sq_flush[sq](cpu->mptr, naddr, cpu->SQ[sq]);
            else
                for (u32 i = 0; i < 8; i++)
                    WRITE32(naddr + (i << 2), *reinterpret_cast<u32 *>(&cpu->SQ[sq][i << 2]));
        }
        cpu->mmio_probe = mp;
    }
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(RTE) {
#if DC_DIAG
    cpu->dbg_rte_count++;
#endif
    u32 val = cpu->regs.SPC;
    DELAY_SLOT;
    cpu->sr_write(cpu->regs.SSR);
    rPC = val;
    BST_RTE();
    cpu->irq_recheck();
    DISPATCH_LINK;
}

SH4ins(SETS) {
    cpu->regs.SR.S = 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SETT) {
    cpu->regs.SR.T = 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SLEEP) {
#if SH4_REFINE_STATS
    g_refine.sleep_ci++;
#endif
    rPC = CUR_PC + 2;
}

SH4ins(STCSR) {
    RN = cpu->regs.SR_get();
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSR) {
    PUSH32(RN, cpu->regs.SR_get());
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCGBR) {
    RN = cpu->regs.GBR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMGBR) {
    PUSH32(RN, cpu->regs.GBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCVBR) {
    RN = cpu->regs.VBR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMVBR) {
    PUSH32(RN, cpu->regs.VBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCSGR) {
    RN = cpu->regs.SGR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSGR) {
    PUSH32(RN, cpu->regs.SGR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCSSR) {
    RN = cpu->regs.SSR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSSR) {
    PUSH32(RN, cpu->regs.SSR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCSPC) {
    RN = cpu->regs.SPC;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSPC) {
    PUSH32(RN, cpu->regs.SPC);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCDBR) {
    RN = cpu->regs.DBR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMDBR) {
    PUSH32(RN, cpu->regs.DBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCRm_BANK) {
    RN = cpu->regs.R_[ins->Rm];
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMRm_BANK) {
    PUSH32(RN, cpu->regs.R_[ins->Rm]);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMACH) {
    RN = cpu->regs.MACH;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMMACH) {
    PUSH32(RN, cpu->regs.MACH);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMACL) {
    RN = rMACL;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMMACL) {
    PUSH32(RN, cpu->regs.MACL);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSPR) {
    RN = cpu->regs.PR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMPR) {
    PUSH32(RN, cpu->regs.PR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TRAPA) {
    rPC = CUR_PC + 2;
}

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
