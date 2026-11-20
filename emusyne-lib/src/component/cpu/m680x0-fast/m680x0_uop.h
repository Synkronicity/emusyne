#pragma once
#include "helpers/int.h"


namespace M68x {

enum alu_op : u8 {
    AOP_ADD, AOP_ADDX, AOP_SUB, AOP_SUBX, AOP_AND, AOP_OR, AOP_EOR, AOP_CMP,
};

enum alu_src : u8 {
    ASRC_DR, ASRC_QIMM, ASRC_MEM, ASRC_RMW,
};

enum unary_op : u8 { UNA_CLR, UNA_NEG, UNA_NOT, UNA_NEGX, UNA_TST };

enum exc_val : u8 { EV_PC_LO, EV_SR, EV_PC_HI, EV_IR, EV_ADDR_LO, EV_FIRST, EV_ADDR_HI, EV_FORMAT,
                    EV_SSW, EV_FA_HI, EV_FA_LO, EV_ZERO, // format-$7 access-fault extras
                    EV_G0FMT, // 68010 format-$8 group0: (format<<12)|(2<<2)=0x8008 (format-word vector always 2)
                    EV_G0SSW020 }; // 020/040 format-$B group0 SSW word (constant 0x0100 for an instruction-fetch address error)

enum uop_op : u16 {
    UOP_PF0,
    UOP_PF1,
    UOP_PF2,
    UOP_PF3,

    UOP_WAIT,
    UOP_WAIT_DYN,

    UOP_ALU,

    UOP_MOVE_DR_DR,
    UOP_MOVEQ,
    UOP_TST_DR,
    UOP_SWAP,
    UOP_EXT,
    UOP_CLR_DR,
    UOP_NOT_DR,
    UOP_NEG_DR,
    UOP_NEGX_DR,
    UOP_SCC_DR,
    UOP_SCC_M,
    UOP_FROM_SR,
    UOP_TO_CCR,
    UOP_TO_SR,
    UOP_LOGI_CCR,
    UOP_LOGI_SR,
    UOP_MOVE_USP,
    UOP_TRAP,
    UOP_TRAPV_PF0,
    UOP_STOP,
    UOP_TAS_DR,
    UOP_TAS_M,
    UOP_RESET,
    UOP_RESET_DONE,
    UOP_CHK,
    UOP_MOVEP_EA,
    UOP_MOVEP_WR,
    UOP_MOVEP_RD,
    UOP_NBCD,
    UOP_ADDQ_AR,
    UOP_MOVEA,
    UOP_LEA,
    UOP_PEA_PUSH,
    UOP_LINK_SETUP,
    UOP_LINK_PUSH,
    UOP_UNLK_READ,
    UOP_UNLK_WRITE,
    UOP_BITOP,
    UOP_BITOP_DI,
    UOP_FETCH_BIT,
    UOP_FETCH_BIT_HI,
    UOP_FETCH_BIT_LO,
    UOP_ALUI_M,
    UOP_BITOP_M,
    UOP_ADDA_RA,
    UOP_SUBA_RA,
    UOP_CMPA_RA,
    UOP_CMPM,

    UOP_ASL_DR, UOP_ASR_DR, UOP_LSL_DR, UOP_LSR_DR,
    UOP_ROL_DR, UOP_ROR_DR, UOP_ROXL_DR, UOP_ROXR_DR,

    UOP_MUL,
    UOP_DIVU,
    UOP_DIVS,
    UOP_DIV_WRITE,
    UOP_SHIFT_M,
    UOP_EXG,
    UOP_BCDX_M,
    UOP_ABCD_DR,
    UOP_SBCD_DR,

    UOP_BRA,
    UOP_BCC,
    UOP_PF3_MOVEM,
    UOP_MOVEM_STEP,
    UOP_MOVEM_WORD2,
    UOP_MOVEM_T3_AFTER,
    UOP_MOVEM_WRITEBACK,
    // 68020+ MOVEM.l READ from an odd element base reads byte@base/word@base+1/byte@base+3.
    UOP_MOVEM_MRD_CAP0,
    UOP_MOVEM_MRD_CAP1,
    UOP_MOVEM_MRD_DONE,
    UOP_DBCC_SETUP,
    UOP_BSR_START,
    UOP_BSR_PUSH,
    UOP_JMP_SETUP,
    UOP_JSR_ABSL_SETUP,
    UOP_JSR_ABSL_ASM,
    UOP_JSR_SETUP,
    UOP_LINEA,
    UOP_LINEF,
    UOP_RTE_SR,
    UOP_RTE_SETSR,
    UOP_RTE_PCHI,
    UOP_RTS_POP,
    UOP_RTR_CCR,

    UOP_RD_EA,
    UOP_RD1,
    UOP_RD2,
    UOP_RD3,
    UOP_RD3_HI,
    UOP_RD_LO,
    UOP_RD3_LO,
    UOP_RD_EA_RL,
    UOP_RD3_RLO,
    UOP_RD_RHI,
    UOP_RD3_RHI,

    UOP_MOVE_M_SETUP,
    UOP_WR1,
    UOP_WR2,
    UOP_WR3,
    UOP_WR_LO,

    UOP_WR_RMW,
    UOP_WR_RMW_HI,
    UOP_WR_RMW_LO,

    UOP_EA_EXT1,
    UOP_RD_AT,
    UOP_WR_MOVE_AT,

    UOP_EA_ABSL,
    UOP_EA_ABSL_LO,

    UOP_FETCH_IMM,
    UOP_FETCH_IMM_HI,
    UOP_FETCH_IMM_LO,
    UOP_ALUI,
    UOP_UNARY_M,
    UOP_MOVE_PREDEC_SETUP,

    UOP_EXC_WR,
    UOP_EXC_VEC_RD,
    UOP_EXC_SETPC_PF0,
    UOP_IAQ0,
    UOP_IAQ1,
    UOP_IAQ2,
    UOP_IAQ3,
    UOP_IACK,
    UOP_RST_RD,
    UOP_RST_RD3,
    UOP_STOPPED,
    UOP_ILLEGAL,
    UOP_PARKED,

    UOP_PF3_SHIFT,
    UOP_PF3_DONE,
    UOP_PF3_DONE_HALT,
    UOP_PF3_DONE_WR,
    UOP_PF3_LOOP,
    UOP_WR3_END,
    UOP_WAIT_DONE,
    UOP_WAIT_DONE_WR,
    UOP_WAIT_DYN_DONE,
    UOP_WAIT_DYN_DONE_WR,

    UOP_JMP_GO_PF0,
    UOP_JMP_ABSL_GO_PF0,
    UOP_BSR_JUMP_PF0,
    UOP_DBCC_FALL_PF0,
    UOP_DBCC_TAKEN_JMP, // 010+ DBcc branch-taken: after the fall-through read, jump to target
    UOP_RTE_PCLO_PF0,
    UOP_JMP_AN_GO_PF0,
    UOP_JSR_AN_GO_RD,
    UOP_JSR_JUMP1_RD,
    UOP_RD3_RTR,
    UOP_RD3_CMPM,
    UOP_RD3_MOVEP,
    UOP_PF3_ABSL_END,
    UOP_PF3_ABSL_ASM,
    UOP_PF3_TRAPV,
    UOP_FAULT_T0,
    UOP_FAULT_AS,
    UOP_FAULT_T2,
    UOP_FAULT_T3,
    UOP_G0_FRAME,
    UOP_PF3_DYNDONE_WR,

    UOP_RTD_FETCH_DISP,
    UOP_RTD_JMP_PF0,
    UOP_FROM_CCR,
    UOP_MOVEC_FETCH_EXT,
    UOP_MOVEC_RC_TO_RN,
    UOP_MOVEC_RN_TO_RC,
    UOP_MOVES_FETCH_EXT,
    UOP_MOVES_DISPATCH,
    UOP_MOVES_RD_SETUP,
    UOP_MOVES_RD_AT,
    UOP_MOVES_RD_LO,
    UOP_MOVES_RD_DONE,
    UOP_MOVES_WR_SETUP,
    UOP_MOVES_WR_AT,
    UOP_MOVES_WR_LO,

    // 68010+ RTE, format/vector word variant.
    UOP_RTE010_FORMAT,
    UOP_RTE010_SR,
    UOP_RTE010_SETSR,
    UOP_RTE010_PCHI,
    UOP_RTE010_END,
    // 68010-only RTE: read A7+6 FIRST, format-error before ANY SR/PC read if format not in {0,8}.
    UOP_RTE10_PEEK,
    UOP_RTE10_DISP,
    UOP_RTE10_RDSR,
    UOP_RTE10_RDPCHI,
    UOP_RTE10_FIN,

    // 68020+ EXTB.L: sign-extend byte directly to long.
    UOP_EXTB_L,

    // 68020+ TRAPcc.
    UOP_TRAPCC_PF0,
    UOP_TRAPCC_PF3,

    // 68020+ 32x32 MUL.L/DIV.L. Ext word (best-recollection layout, M68000 PRM): bit15=0,
    // bits14-12=Dh(mul)/Dr(div), bit11=signed, bit10=64-bit-result/64-bit-dividend,
    // bits2-0=Dl(mul)/Dq(div). Fetched into `moves_ext` (reused scratch, unrelated to MOVES
    // itself -- name is generic "last-fetched-ext-word" in practice).
    UOP_MUL_L_EXT,
    UOP_MUL_L,
    UOP_DIV_L_EXT,
    UOP_DIV_L,

    // 68020+ CMP2/CHK2 extension word: bits15-12 select Dn/An, bit11 selects CHK2
    // trap-on-out-of-range.
    UOP_CHK2CMP2_FETCH_EXT,
    UOP_CHK2CMP2_RD_LOWER,
    UOP_CHK2CMP2_RD_UPPER,
    UOP_CHK2CMP2_DONE,

    // 68020+ full-format EA base-displacement fetch, BDSIZE=word/long.
    UOP_EA_EXT1_BD_FETCH,
    UOP_EA_EXT1_BD_APPLY_WORD,
    UOP_EA_EXT1_BD_FETCH_HI,
    UOP_EA_EXT1_BD_FETCH_LO,
    UOP_EA_EXT1_BD_APPLY_LONG,

    // 68020+ full-format EA memory-indirect: IIS bits2-0 != 0, pre/post-indexed and IS-suppressed
    // variants, any outer displacement size. The indirect longword read at the intermediate
    // address is 2 DATA-space 16-bit bus reads.
    UOP_EA_EXT1_IND_BD_FETCH,
    UOP_EA_EXT1_IND_BD_APPLY_WORD,
    UOP_EA_EXT1_IND_BD_FETCH_HI,
    UOP_EA_EXT1_IND_BD_FETCH_LO,
    UOP_EA_EXT1_IND_BD_APPLY_LONG,
    UOP_EA_EXT1_IND_OUTER_FETCH,
    UOP_EA_EXT1_IND_OUTER_APPLY_WORD,
    UOP_EA_EXT1_IND_OUTER_FETCH_HI,
    UOP_EA_EXT1_IND_OUTER_FETCH_LO,
    UOP_EA_EXT1_IND_OUTER_APPLY_LONG,
    UOP_EA_EXT1_IND_RD_HI,
    UOP_EA_EXT1_IND_RD1,
    UOP_EA_EXT1_IND_RD2,
    UOP_EA_EXT1_IND_RD_LO,
    UOP_EA_EXT1_IND_RD1B,
    UOP_EA_EXT1_IND_RD2B,
    UOP_EA_EXT1_IND_APPLY,
    // 68020+ odd intermediate-pointer address: reads the pointer as LDS byte@ea + word@ea+1 +
    // UDS byte@ea+3.
    UOP_EA_EXT1_IND_MRD_SETUP0,
    UOP_EA_EXT1_IND_MRD_CAP0,
    UOP_EA_EXT1_IND_MRD_CAP1,
    UOP_EA_EXT1_IND_MRD_APPLY,

    UOP_EA_EXT1_PRESHIFT_PF1,
    UOP_EA_EXT1_PRESHIFT_PF2,
    UOP_EA_EXT1_PRESHIFT_DONE,

    // 68020+ Bcc.L/BRA.L/BSR.L 32-bit displacement.
    UOP_BRANCH_LONG_FETCH_HI,
    UOP_BRANCH_LONG_FETCH_LO,

    // 68020+ bitfield ops BFTST/BFCHG/BFCLR/BFSET/BFEXTU/BFEXTS/BFFFO/BFINS; the real yyy field:
    // 0=BFTST..7=BFINS.
    UOP_BITFIELD_FETCH_EXT,
    UOP_BITFIELD_DN,

    UOP_BITFIELD_MEM_PATCH,
    // Real 68020+ never faults on unaligned bitfield word/long access.
    UOP_BITFIELD_RD_SETUP,
    UOP_BITFIELD_WR_SETUP,
    // A 5th byte is needed if offset+width>32.
    UOP_BITFIELD_RL_MAYBE_BYTE,
    UOP_BITFIELD_RL_STASH_BYTE,
    UOP_BITFIELD_RL_COMPUTE,

    UOP_BITFIELD_ASSEMBLE1,
    UOP_BITFIELD_ASSEMBLE2,
    UOP_BITFIELD_ASSEMBLE3_STASH,
    UOP_BITFIELD_ASSEMBLE3_FINAL,
    UOP_BITFIELD_ASSEMBLE4,
    UOP_BITFIELD_ASSEMBLE5_STASH,
    UOP_BITFIELD_ASSEMBLE5_FINAL,
    UOP_BITFIELD_RW_COMPUTE,

    // 68020+ CAS.b/CAS.w/CAS.l, Compare-And-Swap. Ext word: Dc bits2-0, Du bits8-6. The EA read
    // happens BEFORE the ext-word's own prefetch refill.
    UOP_CAS_FETCH_EXT,
    UOP_CAS_COMPARE,

    // 68020+ PACK/UNPK. Memory form -(An),-(An) is built from independent BYTE bus accesses,
    // never a combined word access; each access predecrements its address register by 1, or by 2
    // if that register is A7. PACK reads 2 bytes, hi=first byte read, lo=second, forming an
    // internal word, adds #adj, packs the low nibble of each resulting byte into the destination
    // byte. UNPK reads 1 byte, splits into 2 nibbles, hi=high nibble, lo=low nibble, forming an
    // internal word, adds #adj, writes the hi byte first to the not-yet-final address, then the
    // lo byte to the final, lower address. No condition codes affected.
    UOP_PACK_FETCH_EXT,
    UOP_PACK_REG_COMPUTE,
    UOP_UNPK_REG_COMPUTE,
    UOP_PACK_M_RD_HI,
    UOP_PACK_M_RD_LO,
    UOP_PACK_M_WRITE,
    UOP_UNPK_M_RD,
    UOP_UNPK_M_WRITE_HI,
    UOP_UNPK_M_WRITE_LO,

    // CALLM's argument-count word: verified against Musashi's own m68k_op_callm_32_* source
    // (a bare `REG_PC += 2`, no m68ki_read call at all) -- real hardware would fetch this word
    // as a genuine bus cycle, but Musashi's stub implementation never does, and jocasta matches
    // the oracle's actual (simplified) behavior here rather than the real-hardware one. Silently
    // advances PC with NO bus activity/pins touched at all -- unlike every other "consume a
    // word" uop in this file, this one must NOT show up as a logged transaction.
    UOP_CALLM_SKIP_ARGCOUNT,

    // 68040 FPU, fpgen_rm_reg class (0xF200-0xF23F). The extension word's R/M (bit14) selects a
    // memory source; SRC (bits13-10) is the format specifier when R/M=1, SRC==7 FMOVECR.
    UOP_FPGEN_EXT,
    UOP_FPGEN_DISPATCH,
    UOP_FPGEN_EXEC,
    UOP_FPGEN_JOIN,
    UOP_FPGEN_CTRL_EXEC,
    UOP_FPGEN_EA_ZX16,

    UOP_FPGEN_RD_SETUP,
    UOP_FPGEN_RD_CAP_W,
    UOP_FPGEN_RD_CAP_HI,
    UOP_FPGEN_RD_CAP_LO,

    // 68040 FPU stores do not update integer condition codes like MOVE.
    UOP_FPGEN_WR_EA_SETUP,
    UOP_FPGEN_WR_PREP,
    UOP_FPGEN_WR_AT,
    UOP_FPGEN_WR_LO,
    UOP_FPGEN_WIDE_PREP,
    UOP_FPGEN_WW_AT,

    // FMOVEM FP data registers, subop 6 = mem->FP, 7 = FP->mem; 12-byte Extended images.
    UOP_FPGEN_FPE_INIT,
    UOP_FPGEN_FPE_STEP,
    UOP_FPGEN_FPE_LOAD,
    UOP_FPGEN_FPE_AGAIN,
    UOP_FPGEN_A7_FIX,
    UOP_REFILL_REWIND_DONE,
    UOP_PFLUSH, // 68040 ATC flush
    UOP_PTEST, // 68040 table-walk probe
    UOP_FSAVE_SETUP,
    UOP_FRESTORE_SETUP,
    UOP_FRESTORE_APPLY, // NULL frame resets the FPU
    UOP_FSAVE_WW,

    // 68040 MOVE16: 16-byte-aligned source/destination line addresses; all reads complete before
    // the first write, matching real hardware.
    UOP_CHK_REFILL_SETUP,
    UOP_CHK_REFILL_END,
    UOP_CHK_TRAP_ENTER,
    UOP_CHK2CMP2_REFILL_SETUP,
    UOP_CHK2CMP2_TRAP_ENTER,
    UOP_JSR_ODD_FAULT, // after the return-address push, take the odd-target address error
    UOP_REDIRECT_REFILL_SETUP,
    UOP_REDIRECT_FAULT,
    UOP_EXC_WR_L,
    UOP_EXC_WR_L2,

    UOP_MOVE16_SETUP,
    UOP_MOVE16_RD_AT,
    UOP_MOVE16_RD_CAP,
    UOP_MOVE16_WR_AT,

    // CLR's dummy-read errata: 68000 keeps the RMW read; 68010+ silicon dropped the read entirely.
    UOP_CLR_EA_SETUP,

    UOP_CLR_FAULT_CHECK,

    UOP_MOVEM_RESOLVE_EA,

    UOP_JMP_EA_TO_TARGET,

    UOP_JSR_SNAPSHOT_RESULT,

    UOP_JMP_RESOLVE_EA,

    UOP_CALLM_AN_ADDR,

    UOP_BRANCH_SELFLOOP_DONE,

    // 68020+ LINK.L An,#imm32: the A7-is-both-source-and-SP quirk applies unconditionally.
    UOP_LINKL_PUSH,

    // 68020+ CAS2, Dual Compare-And-Swap. Both ea1/ea2 are ALWAYS read.
    UOP_CAS2_STASH_EXT,
    UOP_CAS2_RD_SETUP,
    UOP_CAS2_RD1_DONE,
    // Sets flags res1 first, then res2 if res1 matched; mismatch updates Dc1/Dc2 with the
    // actual memory values.
    UOP_CAS2_FINISH,
    UOP_CAS2_WR_SETUP,

    UOP_CHK_REFILL_PF0,

    UOP_PEA_SKIP_SHIFT_IF_FULL,
};

struct UOP {
    u16 op;
    u8 a, b, c;
};

static constexpr u16 LEGACY_SEQ = 0xFFFF;
static constexpr u16 NO_SEQ = 0xFFFE;
static constexpr u32 UOP_POOL_MAX = 57344;


}
