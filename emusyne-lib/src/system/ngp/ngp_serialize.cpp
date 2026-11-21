#include "ngp_bus.h"
#include "helpers/serialize/serialize.h"

namespace NGP {

enum SS_kinds {
    SS_console = 0,
    SS_cpu,
    SS_z80,
    SS_kxge,
    SS_apu,
    SS_scheduler,
};

#define S(x) Sadd (state, &(x), sizeof(x))
#define L(x) Sload(state, &(x), sizeof(x))

void core::register_scheduler_callbacks()
{
    cpu.register_scheduler_callbacks(scheduler);
    kxge.register_scheduler_callbacks(scheduler);
    apu.register_scheduler_callbacks(scheduler);
    register_z80_scheduler_callback();
    register_debug_scheduler_callbacks();
}

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;

    state.new_section("console", SS_console, 1);
    S(is_color);
    S(master_clock);
    Sadd(state, work_ram, WORK_RAM_SIZE);
    S(io);
    S(audio);
    S(boot_pending);
    S(power_pressed);
    S(power_press_hold);
    S(power_nmi_done);
    S(next_z80_memaccess);
    for (auto &f : cart.flash) { S(f.vendor_id); S(f.device_id); S(f.modified); S(f.state); S(f.index); }

    state.new_section("cpu", SS_cpu, 1);
    cpu.serialize(state);

    state.new_section("z80", SS_z80, 1);
    z80.serialize(state);

    state.new_section("kxge", SS_kxge, 1);
    kxge.serialize(state);

    state.new_section("apu", SS_apu, 1);
    apu.serialize(state);

    state.new_section("scheduler", SS_scheduler, 1);
    scheduler.serialize(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;
    have_sched_section = false; u32 sched_off = 0;

    for (auto &sec : state.sections) {
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console:
                L(is_color);
                L(master_clock);
                Sload(state, work_ram, WORK_RAM_SIZE);
                L(io);
                L(audio);
                L(boot_pending);
                L(power_pressed);
                L(power_press_hold);
                L(power_nmi_done);
                L(next_z80_memaccess);
                for (auto &f : cart.flash) { L(f.vendor_id); L(f.device_id); L(f.modified); L(f.state); L(f.index); }
                break;
            case SS_cpu: cpu.deserialize(state); break;
            case SS_z80: z80.deserialize(state); break;
            case SS_kxge: kxge.deserialize(state); break;
            case SS_apu: apu.deserialize(state); break;
            case SS_scheduler: have_sched_section = true; sched_off = sec.offset; break;
            default: break;
        }
    }

    scheduler.clear();
    register_scheduler_callbacks();
    if (have_sched_section) {
        state.iter.offset = sched_off;
        if (!scheduler.deserialize(state)) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "invalid Neo Geo Pocket scheduler state or event registry");
            return;
        }
    } else {
        schedule_first(master_clock);
    }

    ret.success = 1;
    ret.reason[0] = 0;
}

#undef S
#undef L
}
