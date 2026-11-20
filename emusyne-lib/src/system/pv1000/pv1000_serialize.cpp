#include "pv1000_bus.h"
#include "pv1000_serialize.h"

namespace CASIO_PV1000 {

void core::serialize_console(serialized_state &state)
{
    state.new_section("console", SS_console, 1);
#define S(x) Sadd(state, &(x), sizeof(x))
    S(RAM);
    S(clock.master_cycle_count);
    S(clock.z80_div);
    S(clock.vdp_div);
    S(clock.psg_div);
    S(io.z80.bus_request);
    S(io.z80.bus_ack);
    S(io.regs);
    S(audio.master_cycles_per_audio_sample);
    S(audio.next_sample_cycle);
    S(audio.cycles);
#undef S
}

void core::serialize_z80(serialized_state &state)
{
    state.new_section("z80", SS_z80, 1);
    cpu.serialize(state);
}

void core::serialize_vdp(serialized_state &state)
{
    state.new_section("vdp", SS_vdp, 1);
    vdp.serialize(state);
}

void core::deserialize_console(serialized_state &state)
{
#define L(x) Sload(state, &(x), sizeof(x))
    L(RAM);
    L(clock.master_cycle_count);
    L(clock.z80_div);
    L(clock.vdp_div);
    L(clock.psg_div);
    L(io.z80.bus_request);
    L(io.z80.bus_ack);
    L(io.regs);
    L(audio.master_cycles_per_audio_sample);
    L(audio.next_sample_cycle);
    L(audio.cycles);
#undef L
}

void core::deserialize_z80(serialized_state &state)
{
    cpu.deserialize(state);
}

void core::deserialize_vdp(serialized_state &state)
{
    vdp.deserialize(state);
}

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;

    serialize_console(state);
    serialize_z80(state);
    serialize_vdp(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;

    for (u32 i = 0; i < state.sections.size(); i++) {
        serialized_state_section &sec = state.sections.at(i);
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console: deserialize_console(state); break;
            case SS_z80: deserialize_z80(state); break;
            case SS_vdp: deserialize_vdp(state); break;
            default: break;
        }
    }

    vdp.cur_output = static_cast<u8 *>(vdp.display->output[vdp.display->active_draw_buffer]);
    vdp.cur_line = vdp.cur_output + (256 * vdp.vpos);

    ret.reason[0] = 0;
    ret.success = 1;
}

}
