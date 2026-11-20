#include "atari2600_bus.h"
#include "atari2600_serialize.h"

namespace atari2600 {

void core::serialize_console(serialized_state &state)
{
    state.new_section("console", SS_console, 1);
#define S(x) Sadd(state, &(x), sizeof(x))
    S(master_clock);
    S(cycles_left);
    S(display_enabled);
    S(case_switches);
    S(cart.addr_mask);
#undef S
}

void core::serialize_cpu(serialized_state &state)
{
    state.new_section("m6502", SS_m6502, 1);
    cpu.serialize(state);
}

void core::serialize_riot(serialized_state &state)
{
    state.new_section("riot", SS_riot, 1);
#define S(x) Sadd(state, &(riot. x), sizeof(riot. x))
    S(RAM);
    S(timer);
    S(io);
#undef S
}

void core::serialize_tia(serialized_state &state)
{
    state.new_section("tia", SS_tia, 1);
#define S(x) Sadd(state, &(tia. x), sizeof(tia. x))
    S(missed_vblank);
    S(cpu_RDY);
    S(hcounter);
    S(pcounter);
    S(vcounter);
    S(CLK);
    S(master_frame);
    S(frames_since_restart);
    S(clock_div);
    S(hblank);
    S(x);
    S(hsync);
    S(timing);
    S(col);
    S(io);
    S(m);
    S(ball);
    S(P);
    S(write_queue);
#undef S
}

void core::deserialize_console(serialized_state &state)
{
#define L(x) Sload(state, &(x), sizeof(x))
    L(master_clock);
    L(cycles_left);
    L(display_enabled);
    L(case_switches);
    L(cart.addr_mask);
#undef L

    JSM_CHASSIS &chassis = pios.chassis.chassis;
    auto restore = [&chassis](JKEYS id, u32 value) {
        if (HID_digital_button *button = chassis.find_button(id)) button->state = value;
    };
    restore(DBCID_ch_reset, case_switches.reset);
    restore(DBCID_ch_game_select, case_switches.select);
    restore(DBCID_ch_diff_left, case_switches.p0_difficulty);
    restore(DBCID_ch_diff_right, case_switches.p1_difficulty);
    restore(DBCID_ch_color, case_switches.color);
}

void core::deserialize_cpu(serialized_state &state)
{
    cpu.deserialize(state);
}

void core::deserialize_riot(serialized_state &state)
{
#define L(x) Sload(state, &(riot. x), sizeof(riot. x))
    L(RAM);
    L(timer);
    L(io);
#undef L
}

void core::deserialize_tia(serialized_state &state)
{
#define L(x) Sload(state, &(tia. x), sizeof(tia. x))
    L(missed_vblank);
    L(cpu_RDY);
    L(hcounter);
    L(pcounter);
    L(vcounter);
    L(CLK);
    L(master_frame);
    L(frames_since_restart);
    L(clock_div);
    L(hblank);
    L(x);
    L(hsync);
    L(timing);
    L(col);
    L(io);
    L(m);
    L(ball);
    L(P);
    L(write_queue);
#undef L
}

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;

    serialize_console(state);
    serialize_cpu(state);
    serialize_riot(state);
    serialize_tia(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;

    for (u32 i = 0; i < state.sections.size(); i++) {
        serialized_state_section &sec = state.sections.at(i);
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console: deserialize_console(state); break;
            case SS_m6502: deserialize_cpu(state); break;
            case SS_riot: deserialize_riot(state); break;
            case SS_tia: deserialize_tia(state); break;
            default: break;
        }
    }

    tia.cur_output = static_cast<u8 *>(tia.display->output[tia.display->active_draw_buffer]);

    ret.reason[0] = 0;
    ret.success = 1;
}

}
