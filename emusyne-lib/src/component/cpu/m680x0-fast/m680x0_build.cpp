#include "m680x0.h"

#include <map>

namespace M68x {

#include "builder/ea_helpers.inc"
#include "builder/integer_helpers.inc"
#include "builder/fpu_helpers.inc"
#include "builder/data_sequences.inc"
#include "builder/bit_status_sequences.inc"
#include "builder/extended_sequences.inc"
#include "builder/register_sequences.inc"
#include "builder/control_sequences.inc"
#include "builder/coprocessor_sequences.inc"
#include "builder/exception_sequences.inc"
#include "builder/mmu_state_sequences.inc"

template<M68x_kinds cpukind>
void core<cpukind>::build_uop_table()
{
    core<cpukind> &cpu = *this;
    if (uop_pool_top > 0) return;

    do_decode(cpu);
    if constexpr (cpu_traits<cpukind>::table_timing) {
        for (u32 op = 0; op < 65536; op++)
            decoded[op].base_cycles = cpu_traits<cpukind>::cycle_table[op];
    }
    build_ea_ext1_bd_seq(cpu);
    build_ea_ext1_indirect_seqs(cpu);
    build_ea_ext1_preshift_seq(cpu);
    {
        cpu.SEQ_REFILL_REWIND = push_uop(cpu, UOP_PF0);
        push_uop(cpu, UOP_PF1); push_uop(cpu, UOP_PF2); push_uop(cpu, UOP_PF3_SHIFT);
        push_uop(cpu, UOP_REFILL_REWIND_DONE);
    }
    build_branch_long_seq(cpu);
    build_branch_pf2_suppress_seq(cpu);
    build_branch_selfloop_seq(cpu);

    for (auto &s : opcode_seq) s = LEGACY_SEQ;

    build_data_sequences();
    build_bit_status_sequences();
    build_extended_sequences();
    build_register_sequences();
    build_control_sequences();
    build_coprocessor_sequences();
    build_exception_sequences();
    build_mmu_state_sequences();
    SEQ_PARKED = push_uop(cpu, UOP_PARKED);

    {
        u16 ill = push_uop(cpu, UOP_ILLEGAL);
        for (auto &s : opcode_seq) if (s == LEGACY_SEQ) s = ill;
    }

    {
        u16 tas_bug_seq[54];
        for (u16 &t : tas_bug_seq) t = NO_SEQ;
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family != FAM_TAS) continue;
            const M68x::address_modes k = d->ea[0].kind;
            if (k == M68x::AM_data_register_direct) continue;
            if (tas_bug_seq[k] == NO_SEQ) {
                tas_bug_seq[k] = emit_ea_read(cpu, k, 1, 0);
                push_uop(cpu, UOP_TAS_M);
                push_uop(cpu, UOP_WAIT_DYN);
                push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                push_uop(cpu, UOP_WAIT); push_uop(cpu, UOP_WAIT);
                push_uop(cpu, UOP_PF0); push_pf_tail_no_write(cpu);
            }
        }
        for (u32 opcode = 0; opcode < 65536; opcode++) {
            const M68x::ins_t *d = &decoded[opcode];
            if (d->family == FAM_TAS && d->ea[0].kind != M68x::AM_data_register_direct)
                opcode_seq_bug[opcode] = tas_bug_seq[d->ea[0].kind];
            else
                opcode_seq_bug[opcode] = opcode_seq[opcode];
        }
    }
}

}

namespace M68x {
template struct core<M68K_M68000>;
template struct core<M68K_M68010>;
template struct core<M68K_M68020>;
template struct core<M68K_M68040>;
}
