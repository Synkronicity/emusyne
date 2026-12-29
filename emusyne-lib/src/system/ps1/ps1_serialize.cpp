#include "ps1_bus.h"
#include "component/cpu/r3000/r3000.h"
#include "helpers/serialize/serialize.h"

namespace PS1 {

enum SS_kinds {
    SS_console = 0,
    SS_cpu,
    SS_scheduler,
};

// The console section holds its parts as they lie in memory: any change of their layout is another version.
static constexpr u32 console_version = 2;

#define S(x) Sadd (state, &(x), sizeof(x))
#define L(x) Sload(state, &(x), sizeof(x))

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;

    state.new_section("console", SS_console, console_version);
    S(clock); S(IRQ_multiplexer); S(io); S(audio);
    S(already_scheduled); S(cycles_left);
    S(timers); S(sio0); S(sio1);
    S(gpu); S(spu); S(cdrom); S(mdec); S(dma); S(mem);
    if (gpu.display)
        for (u32 b = 0; b < 2; b++)
            if (gpu.display->output[b] && gpu.display->output_size[b])
                Sadd(state, gpu.display->output[b], gpu.display->output_size[b]);

    state.new_section("cpu", SS_cpu, 1);
    cpu.serialize(state);

    state.new_section("scheduler", SS_scheduler, 2);
    scheduler.serialize_stable(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;
    have_sched_section = false;
    u32 sched_off = 0;
    u32 sched_version = 0;

    for (const auto &sec : state.sections)
        if (sec.kind == SS_console && sec.version != console_version) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "made by an older version of the PlayStation");
            return;
        }

    for (auto &sec : state.sections) {
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console:
                L(clock); L(IRQ_multiplexer); L(io); L(audio);
                L(already_scheduled); L(cycles_left);
                L(timers); L(sio0); L(sio1);
                L(gpu); L(spu); L(cdrom); L(mdec); L(dma); L(mem);
                if (gpu.display)
                    for (u32 b = 0; b < 2; b++)
                        if (gpu.display->output[b] && gpu.display->output_size[b])
                            Sload(state, gpu.display->output[b], gpu.display->output_size[b]);
                break;
            case SS_cpu: cpu.deserialize(state); break;
            case SS_scheduler:
                have_sched_section = true;
                sched_off = sec.offset;
                sched_version = sec.version;
                break;
            default: break;
        }
    }

    scheduler.clear();
    register_scheduler_callbacks();
    if (have_sched_section) {
        if (sched_version != 2) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "unsupported PlayStation scheduler state version %u",
                sched_version);
            return;
        }
        state.iter.offset = sched_off;
        if (!scheduler.deserialize_stable(state)) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "PlayStation scheduler callback identity is unavailable");
            return;
        }
    } else {
        schedule_frame(0, 0);
    }

    ret.success = 1;
    ret.reason[0] = 0;
}

#undef S
#undef L
}
