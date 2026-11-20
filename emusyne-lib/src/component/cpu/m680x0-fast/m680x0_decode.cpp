#include <cstring>
#include <cassert>
#include "m680x0.h"
#include "m680x0_disassembler.h"

namespace M68x {

static void transform_ea(EA *ea) {
    if (ea->kind == 7) {
        if (ea->reg == 1) ea->kind = AM_absolute_long_data;
        else if (ea->reg == 2) ea->kind = AM_program_counter_with_displacement;
        else if (ea->reg == 3) ea->kind = AM_program_counter_with_index;
        else if (ea->reg == 4) ea->kind = AM_immediate;
    }
}

static ins_t *g_decode_target{};

static void bind_opcode(const char *inpt, u32 sz, ins_family family, disassemble_t disasm_func,
                        u32 op_or, EA *ea1, EA *ea2, u32 variant, enum operand_modes operand_mode) {
    u32 orer = 0x8000, out = 0;
    for (const char *ptr = inpt; orer != 0; ptr++) {
        if (*ptr == ' ') continue;
        if (*ptr == '1') out |= orer;
        orer >>= 1;
    }
    out |= op_or;
    assert(out < 65536);

    auto is_reg = [](address_modes k) { return k == AM_address_register_direct || k == AM_data_register_direct; };
    if (operand_mode == OM_ea) { if (is_reg(ea1->kind)) operand_mode = OM_r; }
    else if (operand_mode == OM_ea_r) { if (is_reg(ea1->kind)) operand_mode = OM_r_r; }
    else if (operand_mode == OM_r_ea) { if (is_reg(ea2->kind)) operand_mode = OM_r_r; }
    else if (operand_mode == OM_ea_ea) {
        if (is_reg(ea1->kind) && is_reg(ea2->kind)) operand_mode = OM_r_r;
        else if (is_reg(ea1->kind)) operand_mode = OM_r_ea;
        else if (is_reg(ea2->kind)) operand_mode = OM_ea_r;
    }
    else if (operand_mode == OM_qimm_ea) { if (is_reg(ea2->kind)) operand_mode = OM_qimm_r; }

    if (operand_mode == OM_ea) transform_ea(ea1);
    if (operand_mode == OM_r_ea) transform_ea(ea2);
    if (operand_mode == OM_ea_r) transform_ea(ea1);
    if (operand_mode == OM_ea_ea) { transform_ea(ea1); transform_ea(ea2); }
    if (operand_mode == OM_qimm_ea) transform_ea(ea2);

    ins_t *ins = &g_decode_target[out];
    ins->opcode = out;
    ins->disasm = disasm_func;
    ins->family = family;
    ins->sz = sz;
    ins->variant = variant;
    ins->operand_mode = operand_mode;
    if (ea1) memcpy(&ins->ea[0], ea1, sizeof(EA));
    if (ea2) memcpy(&ins->ea[1], ea2, sizeof(EA));
}

static EA mk_ea(u32 mode, u32 reg) {
    EA a{};
    a.kind = static_cast<address_modes>(mode);
    a.reg = reg;
    return a;
}

template<M68x_kinds cpukind>
void do_decode(core<cpukind> &cpu) {
    if (cpu.decode_ready) return;
    cpu.decode_ready = true;
    for (u32 i = 0; i < 65536; i++) {
        ins_t &d = cpu.decoded[i];
        d.opcode = i;
        d.family = FAM_NOINS;
        d.disasm = &disasm_BADINS;
        d.variant = 0;
    }
    g_decode_target = cpu.decoded;
    EA op1{}, op2{};
    #include "m680x0_decodes.inc"
    if constexpr (cpukind >= M68K_M68010) {
        #include "m680x0_decodes_010.inc"
    }
    if constexpr (cpukind >= M68K_M68020) {
        #include "m680x0_decodes_020.inc"
    }
    g_decode_target = nullptr;
}

template void do_decode<M68K_M68000>(core<M68K_M68000> &cpu);
template void do_decode<M68K_M68010>(core<M68K_M68010> &cpu);
template void do_decode<M68K_M68020>(core<M68K_M68020> &cpu);
template void do_decode<M68K_M68040>(core<M68K_M68040> &cpu);

}
