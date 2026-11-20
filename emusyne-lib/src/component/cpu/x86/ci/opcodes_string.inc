// A4-A5
template<variants V>
void core<V>::ins_movs(core *cpu) {
    [[clang::always_inline]] ins_movs_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_movs_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;

    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(17);
    cpu->begin_rep_budget(iteration_cycles);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    u32 sseg = cpu->data_seg(SEG_DS);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static const bool overlap_log = std::getenv("X86_MOVS_OVERLAP_LOG") != nullptr;
    if (overlap_log && cpu->d.rep && !cpu->regs.F.DF) {
        static u64 overlaps = 0, logged = 0;
        const u32 count = cpu->d.asize32 ? cpu->regs.ECX : cpu->regs.CX;
        const u32 src = cpu->segd[sseg].base + (cpu->d.asize32 ? cpu->regs.ESI : cpu->regs.SI);
        const u32 dst = cpu->segd[SEG_ES].base + (cpu->d.asize32 ? cpu->regs.EDI : cpu->regs.DI);
        const u32 distance = dst - src;
        if (count > 1 && distance && distance < static_cast<u64>(count) * esz) {
            ++overlaps;
            if (logged < 20 || (overlaps & (overlaps - 1)) == 0) {
                ++logged;
                fprintf(stderr, "[movs-overlap] #%llu eip=%08x %s count=%u destination=source+%u (src %08x)\n",
                        static_cast<unsigned long long>(overlaps), cpu->d.start_IP,
                        w32 ? "movsd" : w ? "movsw" : "movsb", count, distance, src);
            }
        }
    }
#endif
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        u32 batched = 0;
        if (w32) batched = cpu->template batch_rep_movs<u32>(sseg);
        else if (w) batched = cpu->template batch_rep_movs<u16>(sseg);
        else batched = cpu->template batch_rep_movs<u8>(sseg);
        if (batched) {
            cpu->d.cyc += batched * iteration_cycles;
            cpu->consume_rep_budget(batched);
            if (cpu->yield_exhausted_rep()) break;
            continue;
        }
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32) {
            u32 v = cpu->template cached_string_read<u32, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            cpu->template cached_string_write<u32, AssumeHostMmu>(SEG_ES, cpu->str_di(), v);
        } else if (w) {
            u16 v = cpu->template cached_string_read<u16, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            cpu->template cached_string_write<u16, AssumeHostMmu>(SEG_ES, cpu->str_di(), v);
        } else {
            const u8 v = cpu->template cached_string_read<u8, AssumeHostMmu>(sseg, cpu->str_si());
            cpu->template cached_string_write<u8, AssumeHostMmu>(SEG_ES, cpu->str_di(), v);
        }
        // On 386+ the faulting iteration has not retired.
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_si(delta);
        cpu->adv_di(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        if (!cpu->d.rep) break;
        if (cpu->yield_exhausted_rep()) break;
    }
    cpu->finish_rep_cycles(iteration_cycles);
}

// A6-A7
template<variants V>
void core<V>::ins_cmps(core *cpu) {
    [[clang::always_inline]] ins_cmps_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_cmps_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;

    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(22);
    cpu->begin_rep_budget(iteration_cycles);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    u32 sseg = cpu->data_seg(SEG_DS);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (cpu->rep_dbg_log && cpu->d.rep) [[unlikely]]
        fprintf(stderr, "[cmps %c entry] op=%02x ecx=%08x esi=%08x edi=%08x fl=%08x\n",
                cpu->rep_dbg_side, cpu->d.opcode, cpu->regs.ECX, cpu->regs.ESI, cpu->regs.EDI, cpu->regs.F.pack());
#endif
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32) {
            u32 sval = cpu->template cached_string_read<u32, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            u32 dval = cpu->template cached_string_read<u32, AssumeHostMmu>(SEG_ES, cpu->str_di());
            if (cpu->d.abort_now) { cpu->adv_si(delta); cpu->adv_di(delta); break; }
            cpu->alu32(ALU_cmp, sval, dval);
        } else if (w) {
            if constexpr (traits::isa286 && !traits::isa386) {
                // The 286 microcode reads ES:DI, decrements a REP count, then reads DS:SI. A word
                // wrapping offset FFFF commits the pointer updates of every access so far before
                // its deferred #GP.
                u16 dval = cpu->template cached_string_read<u16, AssumeHostMmu>(SEG_ES, cpu->str_di());
                if (cpu->d.abort_now) {
                    if (cpu->d.rep) ++cpu->regs.CX;
                    cpu->adv_di(delta);
                    break;
                }
                u16 sval = cpu->template cached_string_read<u16, AssumeHostMmu>(sseg, cpu->str_si());
                if (cpu->d.abort_now) { cpu->adv_si(delta); cpu->adv_di(delta); break; }
                cpu->alu16(ALU_cmp, sval, dval);
            } else {
                u16 sval = cpu->template cached_string_read<u16, AssumeHostMmu>(sseg, cpu->str_si());
                if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
                u16 dval = cpu->template cached_string_read<u16, AssumeHostMmu>(SEG_ES, cpu->str_di());
                if (cpu->d.abort_now) { cpu->adv_si(delta); cpu->adv_di(delta); break; }
                cpu->alu16(ALU_cmp, sval, dval);
            }
        } else {
            // CMPS acquires the source before the destination, matching the Pentium exception
            // priority; the first read can expose an MMIO side effect or a page-table Accessed
            // transition before the second read faults.
            const u8 sval = cpu->template cached_string_read<u8, AssumeHostMmu>(sseg, cpu->str_si());
            const u8 dval = cpu->template cached_string_read<u8, AssumeHostMmu>(SEG_ES, cpu->str_di());
            cpu->alu8(ALU_cmp, sval, dval);
        }
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_si(delta);
        cpu->adv_di(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        if (!cpu->d.rep) break;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_ZF, flag_consumer::rep);
#endif

        const bool repeat =
            !((cpu->d.rep == 0xF3 && !cpu->regs.F.ZF) || (cpu->d.rep == 0xF2 && cpu->regs.F.ZF));
        if (cpu->yield_exhausted_rep(repeat) || !repeat) break;
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (cpu->rep_dbg_log && cpu->d.rep) [[unlikely]]
        fprintf(stderr, "[cmps %c exit ] op=%02x ecx=%08x esi=%08x edi=%08x fl=%08x\n",
                cpu->rep_dbg_side, cpu->d.opcode, cpu->regs.ECX, cpu->regs.ESI, cpu->regs.EDI, cpu->regs.F.pack());
#endif
    cpu->finish_rep_cycles(iteration_cycles);
}

// AA-AB
template<variants V>
void core<V>::ins_stos(core *cpu) {
    [[clang::always_inline]] ins_stos_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_stos_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;
    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(10);
    cpu->begin_rep_budget(iteration_cycles);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        u32 batched = 0;
        if (w32) batched = cpu->template batch_rep_stos<u32>(cpu->regs.EAX);
        else if (w) batched = cpu->template batch_rep_stos<u16>(cpu->regs.AX);
        else batched = cpu->template batch_rep_stos<u8>(cpu->regs.AL);
        if (batched) {
            cpu->d.cyc += batched * iteration_cycles;
            cpu->consume_rep_budget(batched);
            if (cpu->yield_exhausted_rep()) break;
            continue;
        }
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32)
            cpu->template cached_string_write<u32, AssumeHostMmu>(SEG_ES, cpu->str_di(), cpu->regs.EAX);
        else if (w)
            cpu->template cached_string_write<u16, AssumeHostMmu>(SEG_ES, cpu->str_di(), cpu->regs.AX);
        else
            cpu->template cached_string_write<u8, AssumeHostMmu>(SEG_ES, cpu->str_di(), cpu->regs.AL);
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_di(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        if (!cpu->d.rep) break;
        if (cpu->yield_exhausted_rep()) break;
    }
    cpu->finish_rep_cycles(iteration_cycles);
}

// AC-AD
template<variants V>
void core<V>::ins_lods(core *cpu) {
    [[clang::always_inline]] ins_lods_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_lods_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;

    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(12);
    cpu->begin_rep_budget(iteration_cycles);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    u32 sseg = cpu->data_seg(SEG_DS);
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32) {
            u32 v = cpu->template cached_string_read<u32, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            cpu->regs.EAX = v;
        } else if (w) {
            u16 v = cpu->template cached_string_read<u16, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            cpu->regs.AX = v;
        } else cpu->regs.AL = cpu->template cached_string_read<u8, AssumeHostMmu>(sseg, cpu->str_si());
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_si(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        if (!cpu->d.rep) break;
        if (cpu->yield_exhausted_rep()) break;
    }
    cpu->finish_rep_cycles(iteration_cycles);
}

// AE-AF
template<variants V>
void core<V>::ins_scas(core *cpu) {
    [[clang::always_inline]] ins_scas_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_scas_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;
    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(15);
    cpu->begin_rep_budget(iteration_cycles);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32) {
            u32 dval = cpu->template cached_string_read<u32, AssumeHostMmu>(SEG_ES, cpu->str_di());
            if (cpu->d.abort_now) { cpu->adv_di(delta); break; }
            cpu->alu32(ALU_cmp, cpu->regs.EAX, dval);
        } else if (w) {
            u16 dval = cpu->template cached_string_read<u16, AssumeHostMmu>(SEG_ES, cpu->str_di());
            if (cpu->d.abort_now) { cpu->adv_di(delta); break; }
            cpu->alu16(ALU_cmp, cpu->regs.AX, dval);
        } else {
            const u8 dval = cpu->template cached_string_read<u8, AssumeHostMmu>(SEG_ES, cpu->str_di());
            cpu->alu8(ALU_cmp, cpu->regs.AL, dval);
        }
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_di(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        if (!cpu->d.rep) break;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_ZF, flag_consumer::rep);
#endif

        const bool repeat =
            !((cpu->d.rep == 0xF3 && !cpu->regs.F.ZF) || (cpu->d.rep == 0xF2 && cpu->regs.F.ZF));
        if (cpu->yield_exhausted_rep(repeat) || !repeat) break;
    }
    cpu->finish_rep_cycles(iteration_cycles);
}

// 6C-6D INS (186+): port DX -> ES:DI
template<variants V>
void core<V>::ins_ins(core *cpu) {
    [[clang::always_inline]] ins_ins_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_ins_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;
    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(8);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    if (!cpu->io_permitted(cpu->regs.DX, static_cast<u32>(esz))) cpu->fault(13);
    cpu->begin_rep_budget(iteration_cycles);
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32) {
            auto dst = cpu->template resolve_write<u32, AssumeHostMmu, AssumeHostMmu, true>(SEG_ES, cpu->str_di());
            const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
            const u32 value = cpu->io_r32(cpu->regs.DX);
            cpu->retract_call_out_clock(published);
            cpu->commit_rmw(dst, value);
        } else if (w) {
            auto dst = cpu->template resolve_write<u16, AssumeHostMmu, AssumeHostMmu, true>(SEG_ES, cpu->str_di());
            const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
            const u16 value = cpu->io_r16(cpu->regs.DX);
            cpu->retract_call_out_clock(published);
            cpu->commit_rmw(dst, value);
        } else {
            auto dst = cpu->template resolve_write<u8, AssumeHostMmu, AssumeHostMmu, true>(SEG_ES, cpu->str_di());
            const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
            const u8 value = cpu->io_r8(cpu->regs.DX);
            cpu->retract_call_out_clock(published);
            cpu->commit_rmw(dst, value);
        }
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_di(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        if (!cpu->d.rep) break;
        if (cpu->yield_exhausted_rep()) break;
    }
    cpu->finish_rep_cycles(iteration_cycles);
}

// 6E-6F OUTS (186+): seg:SI -> port DX
template<variants V>
void core<V>::ins_outs(core *cpu) {
    [[clang::always_inline]] ins_outs_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_outs_impl(core *cpu) {
    cpu->d.string_op = true;
    if constexpr (traits::isa386) cpu->restart_eip_only = true;

    bool w = cpu->d.opcode & 1;
    bool w32 = w && cpu->d.osize32;
    const u32 iteration_cycles = cpu->rep_iteration_cycles(8);
    i32 esz = w ? (w32 ? 4 : 2) : 1;
    if (!cpu->io_permitted(cpu->regs.DX, static_cast<u32>(esz))) cpu->fault(13);
    cpu->begin_rep_budget(iteration_cycles);
    i32 delta = cpu->regs.F.DF ? -esz : esz;
    u32 sseg = cpu->data_seg(SEG_DS);
    for (;;) {
        if (cpu->d.gp_after) { if (cpu->d.rep) cpu->cx_dec(); break; } // trap delivery decrements CX even through 0
        if (cpu->d.rep && cpu->cx_zero()) break;
        if constexpr (!traits::isa386) cpu->checkpoint();
        if constexpr (!traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        if (w32) {
            u32 v = cpu->template cached_string_read<u32, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
            cpu->io_w32(cpu->regs.DX, v);
            cpu->retract_call_out_clock(published);
        } else if (w) {
            u16 v = cpu->template cached_string_read<u16, AssumeHostMmu>(sseg, cpu->str_si());
            if (cpu->d.abort_now) { cpu->adv_si(delta); break; }
            const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
            cpu->io_w16(cpu->regs.DX, v);
            cpu->retract_call_out_clock(published);
        } else {
            const u8 v = cpu->template cached_string_read<u8, AssumeHostMmu>(sseg, cpu->str_si());
            const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
            cpu->io_w8(cpu->regs.DX, v);
            cpu->retract_call_out_clock(published);
        }
        if constexpr (traits::isa386) { if (cpu->d.rep) cpu->cx_dec(); }
        cpu->adv_si(delta);
        cpu->d.cyc += iteration_cycles;
        cpu->consume_rep_budget();
        // A port may assert the 8042/port-92 RESET line; no later REP iteration may touch the device.
        if (cpu->guest_reset_pending) break;
        if (!cpu->d.rep) break;
        if (cpu->yield_exhausted_rep()) break;
    }
    cpu->finish_rep_cycles(iteration_cycles);
}
