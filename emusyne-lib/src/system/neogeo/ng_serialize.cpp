#include "ng_serialize.h"
#include "ng_bus.h"
#include "helpers/serialize/serialize.h"

namespace NEOGEO {

void core::serialize_console(serialized_state &state)
{
    state.new_section("console", SS_console, 1);
#define S(x) Sadd(state, &(x), sizeof(x))
    S(RAM); S(PRAM); S(MVS_backup_RAM); S(VRAM); S(z80_RAM);
    S(io); S(card_slot);
    S(clock); S(master_clock); S(is_MVS); S(samples_pushed);
    S(cart.P_bank);
#undef S
}

void core::deserialize_console(serialized_state &state)
{
#define L(x) Sload(state, &(x), sizeof(x))
    L(RAM); L(PRAM); L(MVS_backup_RAM); L(VRAM); L(z80_RAM);
    L(io); L(card_slot);
    L(clock); L(master_clock); L(is_MVS); L(samples_pushed);
    L(cart.P_bank);
#undef L
}

void core::serialize_m68k(serialized_state &state) { state.new_section("m68k", SS_m68k, 1); m68k.serialize(state); }
void core::deserialize_m68k(serialized_state &state) { m68k.deserialize(state); }

void core::serialize_z80(serialized_state &state) { state.new_section("z80", SS_z80, 1); z80.serialize(state); }
void core::deserialize_z80(serialized_state &state) { z80.deserialize(state); }

void core::serialize_ym2610(serialized_state &state) { state.new_section("ym2610", SS_ym2610, 1); ym2610.serialize(state); }
void core::deserialize_ym2610(serialized_state &state) { ym2610.deserialize(state); }

void core::serialize_lpsc(serialized_state &state) { state.new_section("lpsc", SS_lpsc, 1); lpsc.serialize(state); }
void core::deserialize_lpsc(serialized_state &state) { lpsc.deserialize(state); }

void core::save_state(serialized_state &state)
{
    state.version = save_state_version();
    state.opt.len = 0;
    serialize_console(state);
    serialize_m68k(state);
    serialize_z80(state);
    serialize_ym2610(state);
    serialize_lpsc(state);

    state.new_section("scheduler", SS_scheduler, 1);
    scheduler.serialize(state);
}

void core::load_state(serialized_state &state, deserialize_ret &ret)
{
    state.iter.offset = 0;
    bool have_sched = false; u32 sched_off = 0;
    for (auto &sec : state.sections) {
        state.iter.offset = sec.offset;
        switch (sec.kind) {
            case SS_console: deserialize_console(state); break;
            case SS_m68k: deserialize_m68k(state); break;
            case SS_z80: deserialize_z80(state); break;
            case SS_ym2610: deserialize_ym2610(state); break;
            case SS_lpsc: deserialize_lpsc(state); break;
            case SS_scheduler: have_sched = true; sched_off = sec.offset; break;
            default: break;
        }
    }
    if (have_sched) {
        lpsc.cur_output = static_cast<u32 *>(lpsc.display->output[lpsc.display->active_draw_buffer]);
        scheduler.clear();
        register_scheduler_callbacks();
        state.iter.offset = sched_off;
        if (!scheduler.deserialize(state)) {
            ret.success = 0;
            snprintf(ret.reason, sizeof(ret.reason), "invalid Neo Geo scheduler state or event registry");
            return;
        }
    } else {
        reschedule_from_state();
    }
    ret.reason[0] = 0;
    ret.success = 1;
}

}
