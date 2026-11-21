#include <cstdio>
#include <cstring>
#include "helpers/multisize_memaccess.h"

#include "dc_controller.h"
#include "dc_vmu.h"
#include "../dc_bus.h"

namespace DREAMCAST::PERIPHERAL {
void CONTROLLER::setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected)
{
    device->init(HID_CONTROLLER, 0, 0, 1, 1);

    snprintf(device->controller.name, sizeof(device->controller.name), "%s", name);
    device->id = num;
    device->kind = HID_CONTROLLER;
    device->connected = connected;
    device->enabled = connected;

    JSM_CONTROLLER *controller = &device->controller;

    pio_new_button(controller, "up", DBCID_co_up);
    pio_new_button(controller, "down", DBCID_co_down);
    pio_new_button(controller, "left", DBCID_co_left);
    pio_new_button(controller, "right", DBCID_co_right);
    pio_new_button(controller, "a", DBCID_co_fire1);
    pio_new_button(controller, "b", DBCID_co_fire2);
    pio_new_button(controller, "x", DBCID_co_fire4);
    pio_new_button(controller, "y", DBCID_co_fire5);
    pio_new_button(controller, "start", DBCID_co_start);

    // Analog axes: stick X/Y then L/R triggers. value is 0..65535 and
    // get_condition takes the high byte, so 0x8000 -> 0x80 and 0 -> released
    // trigger. Sticks start centred. GUI host-axis mapping is still TODO.
    auto add_axis = [&](const char *axis_name, u32 id, u32 val) {
        auto &axis = controller->analog_axes.emplace_back();
        snprintf(axis.name, sizeof(axis.name), "%s", axis_name);
        axis.id = id;
        axis.min = 0;
        axis.max = 65535;
        axis.neutral = val;
        axis.physical_value = val;
        axis.value = val;
    };
    add_axis("stick_x", 0, 0x8000);
    add_axis("stick_y", 1, 0x8000);
    add_axis("trigger_left", 2, 0);
    add_axis("trigger_right", 3, 0);
    pio = device;
    for (u32 index = 0; index < 2; index++) {
        expansion_ports[index].owner = this;
        expansion_ports[index].index = index;
    }
}

static u32 device_read(void *ptr, bool &more) {
    auto *th = static_cast<CONTROLLER *>(ptr);
    return th->read(more);
}

static void device_write(void *ptr, u32 val) {
    auto *th = static_cast<CONTROLLER *>(ptr);
    return th->write(val);
}


void CONTROLLER::write(u32 val) {
    // The expansion-slot devices share this controller's maple port: the first word of a frame
    // selects the target slot by receiver address.
    if (relay_slot >= 0) {
        slot_write(relay_slot, val);
        return;
    }
    if (state == MAPLE::cstate_wait) {
        MAPLE::FRAME_WORD probe;
        probe.u = val;
        for (i32 i = 0; i < 2; i++) {
            if (slot_mounted(i) && probe.receiver_addr == slot_addr(i)) {
                relay_slot = i;
                slot_write(i, val);
                return;
            }
        }
    }
    switch (state) {
        case MAPLE::cstate_wait:
            frame_word.u = val;
            if (frame_word.receiver_addr != my_address) {
                printf("\nCONTROLLER: BAD ADDRES %02x", frame_word.receiver_addr);
                return;
            }
            tx_len = frame_word.num_words;
            cW32(buf, 0, val);
            buf_index = 4;
            if (tx_len == 0) cmd();
            else state = MAPLE::cstate_recv_cmd;
            return;
        case MAPLE::cstate_recv_cmd:
            if (tx_len < 1) {
                printf("\nBAD CMD TX LEN == 0!");
                return;
            }
            cW32(buf, buf_index, val);
            buf_index += 4;
            tx_len--;
            if (tx_len == 0) cmd();
            return;
        case MAPLE::cstate_transmit:
            printf("\nUH OH WRITE DURING TRANSMIT!?");
            break;
    }
    printf("\nMAPLE: BAD STATE %d", state);
}

void CONTROLLER::cmd() {

    CRC = 0xFF;
    state = MAPLE::cstate_transmit;
    if (waiting_for_device_info) {
        if (frame_word.cmd == MAPLE::CMD_host_device_info_request) cmd_device_info();
        else send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
        return;
    }
    switch (frame_word.cmd) {
        case MAPLE::CMD_host_device_info_request:
            cmd_device_info();
            return;
        case MAPLE::CMD_host_get_condition:
            cmd_get_condition();
            return;
        case MAPLE::CMD_host_reset:
            cmd_reset();
            return;
        default: break;
    }
    printf("\nUNKNOWN CMD %02x", frame_word.cmd);
}

void CONTROLLER::send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words) {
    u32 *b32 = reinterpret_cast<u32 *>(ptr);
    memset(buf, 0, sizeof(buf));
    buf_index = 0;
    tx_len = num_words + 2;
    MAPLE::FRAME_WORD header{};
    header.receiver_addr = 0;
    header.sender_addr = my_address | expansion_bits();
    header.num_words = num_words;
    header.cmd = cmd;
    CRC = 0;
    cW32(buf, 0, header.u);
    if (num_words > 0) {
        for (u32 i = 0; i < num_words; i++) {
            cW32(buf, 4 + (i * 4), b32[i]);
        }
    }
    for (u32 i = 0; i < (num_words * 4) + 4; i++) {
        CRC ^= (buf[i] >> (i * 8)) & 0xFF;
    }
    cW8(buf, 7 + (num_words * 4), CRC);
    state = MAPLE::cstate_transmit;
}

void CONTROLLER::cmd_reset() {
    reset();
    send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
}

void CONTROLLER::cmd_get_condition() {
    auto pressed = [&](u32 button) -> bool {
        return button < buttons.size() && buttons[button]->state;
    };
    // DC kcode is ACTIVE-LOW, bit==0 => pressed.
    u16 kcode = 0xFFFF;
    if (pressed(0)) kcode &= ~(1u << 4); // up
    if (pressed(1)) kcode &= ~(1u << 5); // down
    if (pressed(2)) kcode &= ~(1u << 6); // left
    if (pressed(3)) kcode &= ~(1u << 7); // right
    if (pressed(4)) kcode &= ~(1u << 2); // a
    if (pressed(5)) kcode &= ~(1u << 1); // b
    if (pressed(6)) kcode &= ~(1u << 10); // x
    if (pressed(7)) kcode &= ~(1u << 9); // y
    if (pressed(8)) kcode &= ~(1u << 3); // start

    auto &axes = pio->controller.analog_axes;
    auto axis_byte = [&](u32 axis, u8 fallback) -> u8 { return axis < axes.size() ? static_cast<u8>(axes[axis].value >> 8) : fallback; };
    u8 joyx = axis_byte(0, 0x80);
    u8 joyy = axis_byte(1, 0x80);
    u8 ltrig = axis_byte(2, 0x00);
    u8 rtrig = axis_byte(3, 0x00);

    // Response: function code, then kcode+rtrig+ltrig, then the four analog bytes.
    u32 b32[3];
    b32[0] = bswap_32(MAPLE::FC_controller);
    b32[1] = static_cast<u32>(kcode) | (static_cast<u32>(rtrig) << 16) | (static_cast<u32>(ltrig) << 24);
    b32[2] = static_cast<u32>(joyx) | (static_cast<u32>(joyy) << 8) | (0x80u << 16) | (0x80u << 24);
    send_buffer(MAPLE::CMD_guest_data_transfer, b32, 3);
}

void CONTROLLER::cmd_device_info() {
    waiting_for_device_info = false;
    u32 b32[28] = {};
    b32[0] = bswap_32(MAPLE::FC_controller);

    // Function-data block: which buttons/axes this controller has. The game reads this to build its
    // button map, so it must match a real Dreamcast pad, 0xfe060f00. Big-endian byte layout:
    //   byte0 0xfe = R L D U Start A B   byte1 0x06 = X Y   byte2 0x0f = 4 analog axes (a0-a3)
    b32[1] = 0xfe060f00;
    b32[2] = 0;
    b32[3] = 0;
    b32[4] = (0 << 8) | 0xFF;
    strcpy(reinterpret_cast<char *>(b32) + 18, "Dreamcast Controller         ");
    strcpy(reinterpret_cast<char *>(b32) + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.    ");
    b32[27] = 0x01AE | (0x01F4 << 16);
    send_buffer(MAPLE::CMD_guest_device_info, b32, 28);
}

u32 CONTROLLER::read(bool &more) {
    if (relay_slot >= 0) {
        u32 v = slot_read(relay_slot, more);
        if (!more) relay_slot = -1;
        return v;
    }
    if (state != MAPLE::cstate_transmit) {
        printf("\nWARN BAD TRANSMIT!?!?!");
    }
    u32 v = 0xFFFFFFFF;
    if (tx_len) {
        v = cR32(buf, buf_index);
        buf_index += 4;
        tx_len--;
        if (tx_len == 0) {
            more = false;
            state = MAPLE::cstate_wait;
        }
        else more = true;
    }
    else more = false;
    for (u32 i = 0; i < 4; i++) {
        CRC ^= (v >> (i * 8)) & 0xFF;
    }
    return v;
}


bool CONTROLLER::connect_to_port(MAPLE::PORT *p) {
    if (!pio_bind_buttons(pio->controller, buttons,
        {"up", "down", "left", "right", "a", "b", "x", "y", "start"}))
        return false;
    state = MAPLE::cstate_wait;
    buf_index = 0;
    tx_len = 0;
    relay_slot = -1;
    for (i32 i = 0; i < 2; i++) {
        if (VMU *active = slot_vmu(i)) active->wire_reset();
        if (PURUPURU *active = slot_puru(i)) active->wire_reset();
    }
    // A game running when the port is re-wired just sends GET_CONDITION. On a cold boot the BIOS
    // asks for device info.
    waiting_for_device_info = false;
    p->device_ptr = this;
    p->device_kind = MAPLE::DK_CONTROLLER;
    p->read_device = &device_read;
    p->write_device = &device_write;
    // Maple peripheral address is port-relative: bits [7:6] = port A/B/C/D, bit 5 = main device.
    port_base = static_cast<u8>(p->num << 6);
    my_address = static_cast<u8>(port_base | 0x20);
    bus = p->bus;
    setup_slots();
    return true;
}

void CONTROLLER::disconnect() {
    buttons.clear();
    bus = nullptr;
}

void CONTROLLER::setup_slots() {
    for (i32 i = 0; i < 2; i++) {
        PURUPURU *active_puru = slot_puru(i);
        VMU *active_vmu = slot_vmu(i);
        if (active_puru) {
            active_puru->setup(pio, i, true);
            active_puru->my_address = slot_addr(i);
        }
        if (active_vmu) {
            active_vmu->my_address = slot_addr(i);
            active_vmu->aica = bus ? &bus->aica : nullptr;
            if (active_vmu->pio) {
                active_vmu->pio->connected = true;
                active_vmu->pio->enabled = true;
                const char port = static_cast<char>('A' + (port_base >> 6));
                auto &card = active_vmu->pio->removable_storage;
                snprintf(card.slot_id, sizeof(card.slot_id), "%c%d", port, i + 1);
                snprintf(card.name, sizeof(card.name), "VMU %c%d", port, i + 1);
                card.per_game_capable = port == 'A' && i == 0;
            }
        }
    }
}

}
