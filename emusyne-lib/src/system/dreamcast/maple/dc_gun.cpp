
#include <cstring>
#include "helpers/multisize_memaccess.h"

#include "dc_gun.h"
#include "dc_controller.h"
#include "../dc_bus.h"
#include "../holly/dc_holly.h"

namespace DREAMCAST::PERIPHERAL {

void GUN::setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected) {
    device->init(HID_LIGHTGUN, 0, 0, 1, 0);
    device->id = num;
    device->kind = HID_LIGHTGUN;
    device->connected = connected;
    device->enabled = connected;
    device->lightgun.params.width = 640;
    device->lightgun.params.height = 480;
    device->lightgun.params.x_offset = 0;
    device->lightgun.params.y_offset = 0;
    pio = device;
}

static u32 device_read(void *ptr, bool &more) { return static_cast<GUN *>(ptr)->read(more); }
static void device_write(void *ptr, u32 val) { static_cast<GUN *>(ptr)->write(val); }

void GUN::write(u32 val) {
    if (host_ctl) {
        if (relay_slot >= 0) {
            host_ctl->slot_write(relay_slot, val);
            return;
        }
        if (state == MAPLE::cstate_wait) {
            MAPLE::FRAME_WORD probe;
            probe.u = val;
            for (i32 i = 0; i < 2; i++) {
                if (host_ctl->slot_mounted(i) && probe.receiver_addr == host_ctl->slot_addr(i)) {
                    relay_slot = i;
                    host_ctl->slot_write(i, val);
                    return;
                }
            }
        }
    }
    switch (state) {
        case MAPLE::cstate_wait:
            frame_word.u = val;
            if (frame_word.receiver_addr != my_address) {
                printf("\nGUN: BAD ADDRESS %02x", frame_word.receiver_addr);
                return;
            }
            tx_len = frame_word.num_words;
            cW32(buf, 0, val);
            buf_index = 4;
            if (tx_len == 0) cmd();
            else state = MAPLE::cstate_recv_cmd;
            return;
        case MAPLE::cstate_recv_cmd:
            cW32(buf, buf_index, val);
            buf_index += 4;
            tx_len--;
            if (tx_len == 0) cmd();
            return;
        case MAPLE::cstate_transmit:
            printf("\nGUN: write during transmit!?");
            break;
    }
}

void GUN::cmd() {
    CRC = 0xFF;
    state = MAPLE::cstate_transmit;
    if (waiting_for_device_info) {
        if (frame_word.cmd == MAPLE::CMD_host_device_info_request) cmd_device_info();
        else send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
        return;
    }
    switch (frame_word.cmd) {
        case MAPLE::CMD_host_device_info_request: cmd_device_info(); return;
        case MAPLE::CMD_host_get_condition: cmd_get_condition(); return;
        case MAPLE::CMD_host_reset: reset(); send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        default: break;
    }
    printf("\nGUN: unknown cmd %02x", frame_word.cmd);
}

void GUN::send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words) {
    u32 *b32 = reinterpret_cast<u32 *>(ptr);
    memset(buf, 0, sizeof(buf));
    buf_index = 0;
    tx_len = num_words + 2;
    MAPLE::FRAME_WORD header{};
    header.receiver_addr = 0;
    header.sender_addr = my_address | (host_ctl ? host_ctl->expansion_bits() : 0);
    header.num_words = num_words;
    header.cmd = cmd;
    CRC = 0;
    cW32(buf, 0, header.u);
    for (u32 i = 0; i < num_words; i++) cW32(buf, 4 + (i * 4), b32[i]);
    for (u32 i = 0; i < (num_words * 4) + 4; i++) CRC ^= (buf[i] >> (i * 8)) & 0xFF;
    cW8(buf, 7 + (num_words * 4), CRC);
    state = MAPLE::cstate_transmit;
}

void GUN::cmd_device_info() {
    waiting_for_device_info = false;
    u32 b32[28] = {};
    b32[0] = bswap_32(MAPLE::FC_gun | MAPLE::FC_controller); // reports as a light gun AND a standard input device
    // Function data: one word per advertised function, ordered highest function bit FIRST. Word 1
    // is the GUN function's, word 2 the INPUT function's button map.
    b32[1] = 0; // FC_gun function data
    b32[2] = 0xFE000000; // FC_controller: A/B/Start/D-pad
    b32[3] = 0;
    // area_code 0x01, connector_direction 1: DOWN. A real light gun reports DOWN;
    // with direction 0 the US region check rejects it as an unsupported peripheral:
    // "NOT SUPPORTED IN NORTH AMERICA".
    b32[4] = (1 << 8) | 0x01;

    strcpy(reinterpret_cast<char *>(b32) + 18, "Dreamcast Gun                ");
    strcpy(reinterpret_cast<char *>(b32) + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.    ");
    b32[27] = 0x0069 | (0x0120 << 16); // standby 10.5 mA / max 28.8 mA
    send_buffer(MAPLE::CMD_guest_device_info, b32, 28);
}

void GUN::cmd_get_condition() {
    // DC kcode is active-low.
    u16 kcode = 0xFFFF;
    if (!buttons.empty()) {
        auto pressed = [&](u32 button) -> bool {
            return button < buttons.size() && buttons[button]->state;
        };
        if (pressed(0)) kcode &= ~(1u << 4); // up
        if (pressed(1)) kcode &= ~(1u << 5); // down
        if (pressed(2)) kcode &= ~(1u << 6); // left
        if (pressed(3)) kcode &= ~(1u << 7); // right
        if (pressed(4)) kcode &= ~(1u << 2); // a
        if (pressed(5)) kcode &= ~(1u << 1); // b
        if (pressed(8)) kcode &= ~(1u << 3); // start
    }

    i32 gun_x = -1, gun_y = -1;
    if (pio) {
        auto &lightgun = pio->lightgun;
        if (lightgun.aim.trigger) kcode &= ~(1u << 2); // trigger pull == button A
        if (lightgun.aim.start) kcode &= ~(1u << 3); // gun Start button
        if (lightgun.aim.b) kcode &= ~(1u << 1); // gun B button
        if (lightgun.aim.up) kcode &= ~(1u << 4); // gun D-pad
        if (lightgun.aim.down) kcode &= ~(1u << 5);
        if (lightgun.aim.left) kcode &= ~(1u << 6);
        if (lightgun.aim.right) kcode &= ~(1u << 7);
        if (lightgun.aim.onscreen) {
            gun_x = lightgun.aim.x;
            gun_y = lightgun.aim.y;
        }
    }
    if (bus) bus->holly.arm_lightgun(gun_x, gun_y);

    u32 b32[3];
    b32[0] = bswap_32(MAPLE::FC_controller);
    b32[1] = static_cast<u32>(kcode); // triggers stay 0
    b32[2] = 0x80808080; // stick1 X/Y + stick2 X/Y all centred
    send_buffer(MAPLE::CMD_guest_data_transfer, b32, 3);
}

u32 GUN::read(bool &more) {
    if (relay_slot >= 0 && host_ctl) {
        u32 v = host_ctl->slot_read(relay_slot, more);
        if (!more) relay_slot = -1;
        return v;
    }
    if (state != MAPLE::cstate_transmit) printf("\nGUN: read in bad state");
    u32 v = 0xFFFFFFFF;
    if (tx_len) {
        v = cR32(buf, buf_index);
        buf_index += 4;
        tx_len--;
        if (tx_len == 0) {
            more = false;
            state = MAPLE::cstate_wait;
        } else more = true;
    } else {
        more = false;
    }
    for (u32 i = 0; i < 4; i++) CRC ^= (v >> (i * 8)) & 0xFF;
    return v;
}

bool GUN::connect_to_port(MAPLE::PORT *p) {
    if (btn_pio && !pio_bind_buttons(btn_pio->controller, buttons,
        {"up", "down", "left", "right", "a", "b", "x", "y", "start"}))
        return false;
    state = MAPLE::cstate_wait;
    buf_index = 0;
    tx_len = 0;
    waiting_for_device_info = false;
    p->device_ptr = this;
    p->device_kind = MAPLE::DK_GUN;
    p->read_device = &device_read;
    p->write_device = &device_write;
    bus = p->bus;
    port_base = static_cast<u8>(p->num << 6);
    my_address = static_cast<u8>(port_base | 0x20); // main device on this maple port (A/B/C/D)
    return true;
}

void GUN::disconnect() {
    buttons.clear();
    bus = nullptr;
}

}
