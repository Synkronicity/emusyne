#pragma once
#include <cassert>
#include "helpers/int.h"
#include "helpers/debug.h"

struct serialized_state;

enum M68x_kinds {
    M68K_M68000, M68K_M68008, M68K_M68010, M68K_M68020, M68K_M68030, M68K_M68040,
};

namespace M68x {

template<M68x_kinds cpukind> struct core;
struct ins_t;

enum interrupt_vectors {
    IV_reset = 0,
    IV_bus_error = 2,
    IV_address_error = 3,
    IV_illegal_instruction = 4,
    IV_zero_divide = 5,
    IV_chk_instruction = 6,
    IV_trapv_instruction = 7,
    IV_privilege_violation = 8,
    IV_trace = 9,
    IV_line1010 = 10,
    IV_line1111 = 11,
    IV_uninitialized_irq = 15,
    IV_spurious_interrupt = 24,
    IV_trap_base = 32,
    IV_user_base = 64,
};

enum function_codes {
    FC_user_data = 1, FC_user_program = 2,
    FC_supervisor_data = 5, FC_supervisor_program = 6, FC_cpu_space = 7,
};

enum address_modes {
    AM_data_register_direct = 0,
    AM_address_register_direct = 1,
    AM_address_register_indirect = 2,
    AM_address_register_indirect_with_postincrement = 3,
    AM_address_register_indirect_with_predecrement = 4,
    AM_address_register_indirect_with_displacement = 5,
    AM_address_register_indirect_with_index = 6,
    AM_absolute_short_data = 7,
    AM_absolute_long_data = 8,
    AM_program_counter_with_displacement = 9,
    AM_program_counter_with_index = 10,
    AM_quick_immediate = 11,
    AM_imm16 = 51, AM_imm32 = 52, AM_immediate = 53,
};

enum operand_modes {
    OM_none = 0, OM_r = 1, OM_r_r = 2, OM_ea_r = 3, OM_r_ea = 4, OM_ea = 5,
    OM_ea_ea = 6, OM_qimm = 7, OM_qimm_qimm = 8, OM_qimm_r = 9, OM_qimm_ea = 10,
    OM_imm16 = 11,
};

enum states { S_decode = 6, S_exec = 9 };

#include "m680x0_families.inc"

struct EA {
    address_modes kind;
    u32 reg;
};

struct ctxt { u8 a{}; u8 d{}; };
typedef void (*disassemble_t)(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct);

struct ins_t {
    u16 opcode;
    u32 sz;
    u32 variant;
    ins_family family;
    disassemble_t disasm;
    operand_modes operand_mode;
    EA ea[2];
    u8 base_cycles;
};

template<M68x_kinds cpukind> void do_decode(core<cpukind> &cpu);

#define MAKE_FC(is_program) ((this->regs.SR.S ? 4 : 0) | ((is_program) ? 2 : 1))
#define M68K_RW_ORDER_NORMAL 0
#define M68K_RW_ORDER_REVERSE 1

struct REGS {
    void serialize(serialized_state &state);
    void deserialize(serialized_state &state);
    u32 D[8]{};
    u32 A[8]{};
    u32 IPC{};
    u32 PC{};
    u32 ASP{};
    union {
        struct {
            u16 C : 1; u16 V : 1; u16 Z : 1; u16 N : 1; u16 X : 1; u16 _ : 3;
            u16 I : 3; u16 _2 : 2; u16 S : 1; u16 _3 : 1; u16 T : 1;
        };
        u16 u{};
    } SR{};
    u32 IRC{};
    u32 IR{};
    u32 IRD{};
    u32 next_SR_T{};

    // 68010+ only
    u32 VBR{};
    u32 SFC{};
    u32 DFC{};
};

struct PINS {
    void serialize(serialized_state &state);
    void deserialize(serialized_state &state);
    u8 FC{};
    u32 Addr{};
    u16 D{};
    u8 DTACK{}; u8 VPA{}; u8 VMA{}; u8 AS{}; u8 RW{}; u8 IPL{};
    u8 UDS{}; u8 LDS{}; u8 RESET{};
};

typedef void (*iack_handler_f)(void *);
struct iack_handler {
    iack_handler_f handler[2];
    void *ptr;
};

}
