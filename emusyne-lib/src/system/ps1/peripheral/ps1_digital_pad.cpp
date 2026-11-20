#include <cstring>
#include "ps1_digital_pad.h"
#include "../ps1_bus.h"
#include "helpers/debug.h"

namespace PS1::SIO {
enum cmd_kinds {
    PCMD_read,
    PCMD_unknown
};

void digital_gamepad::latch_buttons()
{
    physical_io_device* p = pio;
    if (p->connected) {
        buttons[0] = 0;
        buttons[1] = 0;
        // buttons are 0=pressed
#define B_GET(button_num, byte_num, bit_num) buttons[byte_num] |= button_inputs.at(button_num)->state << bit_num
        B_GET(0, 0, 0); // select
        B_GET(1, 0, 3); // start
        B_GET(2, 0, 4); // up
        B_GET(3, 0, 5); // down
        B_GET(4, 0, 6); // left
        B_GET(5, 0, 7); // right
        B_GET(6, 1, 0); // L2
        B_GET(7, 1, 1); // R2
        B_GET(8, 1, 2); // L1
        B_GET(9, 1, 3); // R1
        B_GET(10, 1, 4); // triangle
        B_GET(11, 1, 5); // circle
        B_GET(12, 1, 6); // cross
        B_GET(13, 1, 7); // square
#undef B_GET
        //printf("\nBUTTONS: %02x", buttons[0]);
        buttons[0] ^= 0xFF;
        buttons[1] ^= 0xFF;

        // Analog sticks. Protocol order is right X/Y then left X/Y.
        auto &ax = pio->controller.analog_axes;
        auto hi = [&](u32 i) -> u8 { return i < ax.size() ? static_cast<u8>(ax[i].value >> 8) : 0x80; };
        analog_vals[0] = hi(2); // right X
        analog_vals[1] = hi(3); // right Y
        analog_vals[2] = hi(0); // left X
        analog_vals[3] = hi(1); // left Y
    }
    else {
        buttons[0] = 0xFF;
        buttons[1] = 0xFF;
        analog_vals[0] = analog_vals[1] = analog_vals[2] = analog_vals[3] = 0x80;
    }
}

static void set_CS(void *ptr, u32 level, u64 clock_cycle) {
    auto *th = static_cast<digital_gamepad *>(ptr);
    //printf("\npad: set CS new:%d  old:%d", level, th->interface.CS);
    u32 old_CS = th->interface.CS;
    th->interface.CS = level;
    if (old_CS != th->interface.CS) {
        th->selected = 0;
        th->protocol_step = 0;
        if (th->interface.CS) {
            printif(ps1.pad, "\npad: CS 0->1, latch buttons");
            th->latch_buttons();
        }
        else {
            printif(ps1.pad, "\npad: CS 1->0");
            if (th->interface.ACK) {
                printif(ps1.pad, "\npad: ACK asserted");
                //if (still_sched && sch_id)
                //    scheduler_delete_if_exist(&bus->scheduler, sch_id);
                SIO0_device p = th->sio_port == 1 ? SIO0_controller1 : SIO0_controller2;
                th->bus->sio0.update_ACKs(p, 0);
            }
        }
    }
}

static void scheduler_call(void *ptr, u64 key, u64 current_clock, u32 jitter);

void digital_gamepad::schedule_ack(u64 clock_cycle, u64 time, u32 level)
{
    /*if (level == 1) {
        auto p = pio->id == 1 ? SIO0_controller1 : SIO0_controller2;
        bus->sio0.update_ACKs(p, 1);
        level = 0;
    }*/

    sch_id = bus->scheduler.add_or_run_abs(clock_cycle + time, level, this, &scheduler_call, &still_sched,
        {
            .device_id = &scheduler_device_id,
            .callback_id = scheduler_ack_callback,
        });
}

static void scheduler_call(void *ptr, u64 key, u64 current_clock, u32 jitter)
{
    digital_gamepad *th = static_cast<digital_gamepad *>(ptr);
    auto p = th->sio_port == 1 ? SIO0_controller1 : SIO0_controller2;
    //printf("\ncyc:%lld Callback execute ack: %lld", current_clock, key);
    th->interface.ACK = key;
    th->bus->sio0.update_ACKs(p, key);

    if (key) { // Also schedule to de-assert
        th->schedule_ack(current_clock-jitter, 96, 0);
    }
    else th->sch_id = 0;
}

static u8 sch_exchange_byte(void *ptr, u8 byte, u64 clock_cycle) {
    digital_gamepad *th = static_cast<digital_gamepad *>(ptr);
    return th->exchange_byte(byte, clock_cycle);
}

u8 digital_gamepad::exchange_byte(u8 byte, u64 clock_cycle) {
    if (!interface.CS) return 0xFF;

    if (protocol_step == 0) {
        if (byte == 0x01) {
            selected = 1;
            protocol_step++;

            //printf("\nSELECT PAD, DO ACK.");
            schedule_ack(clock_cycle, 96, 1);
            return 0xFF;
        }
    }

    u8 r = 0xFF;

    if (selected) {
        u32 do_ack = 0;
        if (protocol_step == 1) { // send ID lo, recv Read Command (42h)
            // ID: 0x41 = digital pad (1 halfword data), 0x73 = DualShock analog
            // (3 halfwords: buttons + 4 analog bytes).
            r = analog ? 0x73 : 0x41;
            cmd = (byte == 0x42) ? PCMD_read : PCMD_unknown;
            if (cmd == PCMD_unknown && byte != 0x43) printf("\nUnknown command %02x to controller %d", byte, pio->id);
            if (cmd == PCMD_read) do_ack = 1;
        }
        else if (protocol_step == 2) { // send ID hi
            r = 0x5A;
            do_ack = 1;
        }
        else {
            // Data bytes: 3 = switches lo, 4 = switches hi, 5..8 = analog
            // (right X, right Y, left X, left Y) in DualShock mode.
            const u32 ndata = analog ? 6u : 2u; // data bytes after the 0x5A
            const u32 di = protocol_step - 3;
            if (cmd == PCMD_read) {
                if (di == 0) r = buttons[0];
                else if (di == 1) r = buttons[1];
                else if (di < ndata) r = analog_vals[di - 2];
            }
            if (protocol_step < 2 + ndata) do_ack = 1; // ACK every data byte except the last
        }
        if (do_ack) schedule_ack(clock_cycle, 100, 1);
    }

    protocol_step++;
    return r;
}

digital_gamepad::digital_gamepad(PS1::core *parent) : bus(parent)
{
    interface.device_ptr = this;
    interface.kind = DK_digital_pad;
    interface.exchange_byte = &sch_exchange_byte;
    interface.set_CS = &set_CS;
}

bool digital_gamepad::attach(PS1::core *parent) {
    if (!pio_bind_buttons(pio->controller, button_inputs,
        {"select", "start", "up", "down", "left", "right", "l2", "r2", "l1", "r1",
         "triangle", "circle", "cross", "square"}))
        return false;
    bus = parent;
    const scheduler_event_identity identity{
        .device_id = &scheduler_device_id,
        .callback_id = scheduler_ack_callback,
    };
    bus->scheduler.register_callback(identity, this, &scheduler_call, &scheduler_call, &still_sched);
    bus->scheduler.register_cancellation_pointer(&sch_id, &scheduler_device_id, 1);
    return true;
}

void digital_gamepad::detach() {
    if (bus) bus->scheduler.unregister_callbacks_for_device(scheduler_device_id);
    reset_protocol();
    bus = nullptr;
    button_inputs.clear();
}

void digital_gamepad::reset_protocol() {
    sch_id = 0;
    still_sched = false;
    protocol_step = 0;
    selected = 0;
    interface.CS = 0;
    interface.ACK = 0;
}

static const u8 *formatted_memcard_block0() {
    static u8 buf[8192]{};
    static bool built = false;
    if (built) return buf;
    for (u32 n = 0; n < 64; n++) {
        u8 *f = buf + n * 128;
        if (n == 0 || n == 63) {
            f[0] = 'M'; f[1] = 'C';
        } else if (n <= 15) {
            f[0] = 0xA0;
            f[8] = 0xFF; f[9] = 0xFF;
        } else if (n <= 35) {
            f[0] = f[1] = f[2] = f[3] = 0xFF;
            f[8] = 0xFF; f[9] = 0xFF;
        }
        u8 c = 0;
        for (u32 i = 0; i < 127; i++) c ^= f[i];
        f[127] = c;
    }
    built = true;
    return buf;
}

void initialize_memcard_pio(physical_io_device &pio, u32 num, const char *name) {
    pio.init(HID_REMOVABLE_STORAGE, false, false, true, true);
    snprintf(pio.removable_storage.name, sizeof(pio.removable_storage.name), "%s", name);
    pio.removable_storage.per_game_capable = true;
    pio.id = num;
    pio.kind = HID_REMOVABLE_STORAGE;
    pio.connected = false;
    pio.enabled = false;

    JSM_REMOVABLE_STORAGE *storage = &pio.removable_storage;
    storage->store.persistent = true;
    storage->store.requested_size = 128 * 1024;
    storage->store.fill_value = 0;
    storage->store.init_data = formatted_memcard_block0();
    storage->store.init_data_size = 8192;
    snprintf(storage->store.ext, sizeof(storage->store.ext), "mcd");
    storage->store.dirty = true;
}

void initialize_gamepad_pio(physical_io_device &pio, u32 num, const char *name)
{
    pio.init(HID_CONTROLLER, false, false, true, false);

    snprintf(pio.controller.name, sizeof(pio.controller.name), "%s", name);
    pio.id = num;
    pio.kind = HID_CONTROLLER;
    pio.connected = false;
    pio.enabled = false;

    JSM_CONTROLLER *cnt = &pio.controller;

    // up down left right a b start select. in that order
    pio_new_button(cnt, "select", DBCID_co_select);
    pio_new_button(cnt, "start", DBCID_co_start);
    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "l2", DBCID_co_shoulder_left2);
    pio_new_button(cnt, "r2", DBCID_co_shoulder_right2);
    pio_new_button(cnt, "l1", DBCID_co_shoulder_left);
    pio_new_button(cnt, "r1", DBCID_co_shoulder_right);
    pio_new_button(cnt, "triangle", DBCID_co_fire4); // upper
    pio_new_button(cnt, "circle", DBCID_co_fire5); // right
    pio_new_button(cnt, "cross", DBCID_co_fire2); // lower
    pio_new_button(cnt, "square", DBCID_co_fire1); // left

}

void digital_gamepad::set_dualshock(bool on)
{
    analog = on;
    if (!pio) return;
    auto &ax = pio->controller.analog_axes;
    if (on && ax.empty()) {
        auto add = [&](const char *nm, u32 id) {
            auto &a = ax.emplace_back();
            snprintf(a.name, sizeof(a.name), "%s", nm);
            a.id = id;
            a.min = 0;
            a.max = 65535;
            a.neutral = 0x8000;
            a.physical_value = a.neutral;
            a.value = a.neutral;
        };
        add("lstick_x", 0); add("lstick_y", 1);
        add("rstick_x", 2); add("rstick_y", 3);
    } else if (!on && !ax.empty()) {
        ax.clear();
    }
}
}
