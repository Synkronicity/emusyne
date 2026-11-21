#include "snes_serialize.h"
#include "snes_bus.h"
#include "r5a22.h"
#include "snes_apu.h"
#include "snes_ppu.h"
#include "helpers/serialize/serialize.h"

namespace SNES {

#define S(x) Sadd (state, &(x), sizeof(x))
#define L(x) Sload(state, &(x), sizeof(x))

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;

    state.new_section("console", SS_console, 1);
    S(clock);
    Sadd(state, mem.WRAM, sizeof(mem.WRAM));
    S(audio);
    S(block_cycles_to_run);

    state.new_section("r5a22", SS_r5a22, 1);
    r5a22.serialize(state);

    state.new_section("apu", SS_apu, 1);
    apu.serialize(state);

    state.new_section("ppu", SS_ppu, 1);
    ppu.serialize(state);

    state.new_section("scheduler", SS_scheduler, 1);
    scheduler.serialize(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;
    have_sched_section = false; u32 sched_off = 0;
    audio_output_ring *const output_ring = audio.output_ring;

    for (auto &sec : state.sections) {
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console:
                L(clock);
                Sload(state, mem.WRAM, sizeof(mem.WRAM));
                L(audio);
                L(block_cycles_to_run);
                break;
            case SS_r5a22: r5a22.deserialize(state); break;
            case SS_apu: apu.deserialize(state); break;
            case SS_ppu: ppu.deserialize(state); break;
            case SS_scheduler: have_sched_section = true; sched_off = sec.offset; break;
            default: break;
        }
    }
    audio.output_ring = output_ring;

    scheduler.clear();
    register_scheduler_callbacks();
    if (have_sched_section) {
        state.iter.offset = sched_off;
        if (!scheduler.deserialize(state)) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "invalid SNES scheduler state or event registry");
            return;
        }
    } else {
        apu.reschedule_from_state();
        ppu.schedule_first();
        r5a22.reschedule_from_state();
    }

    ret.success = 1;
    ret.reason[0] = 0;
}

#undef S
#undef L
}
