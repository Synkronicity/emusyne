#pragma once

#include "helpers/int.h"

namespace SH7604 {

struct ins_t;
struct core;
typedef void (*ins_func)(core *cpu, ins_t *ins);

struct alignas(16) ins_t {
    ins_func exec{};
    u16 opcode{};
    u8 Rm{};
    u8 Rn{};
    i16 disp{};
    u16 imm{};
};

struct sh2_str_ret {
    u32 n_max{}, m_max{}, d_max{}, i_max{};
    u32 n_shift{}, m_shift{}, d_shift{}, i_shift{};
    u32 n_mask{}, m_mask{}, d_mask{}, i_mask{};
    u32 mask{};
};

// EX-stage ops stall on a pending load writeback to any of their register operands;
// memory/branch/system ops consume operands late enough to never stall.
// Multiplies contend only with each other.
enum : u16 {
    HZ_EX_RN = 0x01,
    HZ_EX_RM = 0x02,
    HZ_EX_R0 = 0x04,
    HZ_LOAD_RN = 0x08,
    HZ_LOAD_R0 = 0x10,
    HZ_MUL_W = 0x20,
    HZ_MUL_L = 0x40,
    HZ_MM_USE = 0x80,
    HZ_MAC_W = 0x100, // sts after mac.w +2
    HZ_MAC_L = 0x200, // chained mac.l +2
    HZ_STORE = 0x400, // stalls on a just-issued load
};

extern ins_t decoded[2][65536];
extern ins_func step_exec[65536];
enum : u8 {
    RA_NO = 0, RA_ALU,
    RA_LD_PCW, RA_LD_PCL, // @(disp,PC)
    RA_LD_RM, // @Rm, @Rm+
    RA_LD_DRM1, RA_LD_DRM2, RA_LD_DRM4, // @(disp,Rm)
    RA_LD_R0RM, // @(R0,Rm)
    RA_LD_GBR1, RA_LD_GBR2, RA_LD_GBR4, // @(disp,GBR)
    RA_LD_R0GBR, // tst.b #imm,@(R0,GBR)
    RA_MACL, RA_MACW, // @Rn+ then @Rm+
    RA_DS, // delayed branch
    RA_XN, RA_XN_WN, RA_XN_GBR, RA_XN_LD, RA_XN_LDGBR,
};
extern u8 ra_class[65536];
extern u8 cycle_states[65536];
extern u16 hazard_flags[65536];
extern char disassembled[65536][30];
extern char mnemonic[65536][30];

}
