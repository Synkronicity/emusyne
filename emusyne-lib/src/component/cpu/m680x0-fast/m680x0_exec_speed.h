#pragma once

template<M68x_kinds cpukind>
template<bool do_debug>
inline i64 core<cpukind>::step_one_uop_speed() {
    const UOP &u = uop_pool[uop_pc];
    const u8 op = u.op;
    i64 consumed = 0;

    auto bump = [&](i64 n) {
        consumed += n;
        live_icount += static_cast<u64>(n);
        if constexpr (do_debug) {
            if (trace.ok && trace.cycles) *trace.cycles += static_cast<u64>(n);
        }
    };

    if ((op == UOP_WAIT_DYN || op == UOP_WAIT_DYN_DONE || op == UOP_WAIT_DYN_DONE_WR) && waits > 1) {
        if constexpr (!cpu_traits<cpukind>::table_timing) bump(static_cast<i64>(waits - 1));
        waits = 1;
    }

    cycle<do_debug>();
    if constexpr (cpu_traits<cpukind>::table_timing) {
        if (pending_cycle_charge > 0) {
            bump(pending_cycle_charge);
            pending_cycle_charge = 0;
        }
    } else {
        bump(1);
    }

    if (pins.AS && !pins.DTACK) {
        const u32 out_wait = memory_policy<cpukind>::template service_pending_access<core<cpukind>, do_debug>(*this);
        if (op != UOP_FAULT_AS) bump(static_cast<i64>(out_wait));
    }

    return consumed;
}

template<M68x_kinds cpukind>
template<bool do_debug>
i64 core<cpukind>::run_speed(i64 cycle_budget) {
    i64 consumed = 0;
    speed_break = false;
    while (consumed < cycle_budget) {
        consumed += step_one_uop_speed<do_debug>();
        if (speed_break) { speed_break = false; break; }
        if (halted) break;
    }
    return consumed;
}

template<M68x_kinds cpukind>
template<bool do_debug>
i64 core<cpukind>::step_instruction_speed() {
    ins_decoded = 0;
    i64 consumed = 0;
    for (i32 guard = 0; guard < 64; guard++) {
        consumed += step_one_uop_speed<do_debug>();
        if (ins_decoded) break;
        if (halted) break;
    }
    return consumed;
}
