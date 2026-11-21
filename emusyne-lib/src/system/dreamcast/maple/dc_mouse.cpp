
#include <cstring>
#include "helpers/multisize_memaccess.h"

#include "dc_mouse.h"
#include "../dc_bus.h"

namespace DREAMCAST::PERIPHERAL {

void MOUSE::setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected) {
    device->init(HID_MOUSE, 0, 0, 1, 0);
    device->id = num;
    device->kind = HID_MOUSE;
    device->connected = connected;
    device->enabled = connected;
    pio = device;
}

static u32 device_read(void *ptr, bool &more) { return static_cast<MOUSE *>(ptr)->read(more); }
static void device_write(void *ptr, u32 val) { static_cast<MOUSE *>(ptr)->write(val); }

void MOUSE::write(u32 val) {
    switch (state) {
        case MAPLE::cstate_wait:
            frame_word.u = val;
            if (frame_word.receiver_addr != my_address) {
                printf("\nMOUSE: BAD ADDRESS %02x", frame_word.receiver_addr);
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
            printf("\nMOUSE: write during transmit!?");
            break;
    }
}

void MOUSE::cmd() {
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
    printf("\nMOUSE: unknown cmd %02x", frame_word.cmd);
}

void MOUSE::send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words) {
    u32 *b32 = reinterpret_cast<u32 *>(ptr);
    memset(buf, 0, sizeof(buf));
    buf_index = 0;
    tx_len = num_words + 2;
    MAPLE::FRAME_WORD header{};
    header.receiver_addr = 0;
    header.sender_addr = my_address;
    header.num_words = num_words;
    header.cmd = cmd;
    CRC = 0;
    cW32(buf, 0, header.u);
    for (u32 i = 0; i < num_words; i++) cW32(buf, 4 + (i * 4), b32[i]);
    for (u32 i = 0; i < (num_words * 4) + 4; i++) CRC ^= (buf[i] >> (i * 8)) & 0xFF;
    cW8(buf, 7 + (num_words * 4), CRC);
    state = MAPLE::cstate_transmit;
}

void MOUSE::cmd_device_info() {
    waiting_for_device_info = false;
    u32 b32[28] = {};
    b32[0] = bswap_32(MAPLE::FC_mouse);
    b32[1] = 0x00070E00; // function data: 3 buttons + 3 axes
    b32[2] = 0;
    b32[3] = 0;
    b32[4] = (0 << 8) | 0xFF; // area code 0xFF, direction 0
    strcpy(reinterpret_cast<char *>(b32) + 18, "Dreamcast Mouse              ");
    strcpy(reinterpret_cast<char *>(b32) + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.    ");
    b32[27] = 0x0190 | (0x01F4 << 16); // standby 40 mA / max 50 mA
    send_buffer(MAPLE::CMD_guest_device_info, b32, 28);
}

void MOUSE::cmd_get_condition() {
    i32 dx = 0, dy = 0, dw = 0;
    u32 btn = 0;
    auto &mouse = pio->mouse;
    if (mouse.poll) {
        mouse.poll(mouse.poll_ctx, dx, dy, dw, btn);
    } else {
        dx = mouse.new_x;
        dy = mouse.new_y;
        dw = mouse.new_wheel;
        btn = mouse.buttons;
        mouse.new_x = mouse.new_y = mouse.new_wheel = 0;
    }

    auto to_axis = [](i32 delta) -> u16 {
        i32 centered = delta + 0x200;
        return static_cast<u16>(centered < 0 ? 0 : centered > 0x3FF ? 0x3FF : centered);
    };
    u16 axis_x = to_axis(dx), axis_y = to_axis(dy), axis_wheel = to_axis(dw);

    // Buttons byte (active-low, 1 = released): bit2 = left (A), bit1 = right (B), bit3 = middle (S).
    u8 buttons = 0xFF;
    if (btn & 1) buttons &= ~(1u << 2);
    if (btn & 2) buttons &= ~(1u << 1);
    if (btn & 4) buttons &= ~(1u << 3);

    // function code, [buttons|options|overflow|reserved], then 8 little-endian u16 axes: X, Y,
    // wheel, then axis4..8 unused. Unused axes report CENTER 0x200, not 0.
    const u16 center = 0x200;
    u32 b32[6] = {};
    b32[0] = bswap_32(MAPLE::FC_mouse);
    b32[1] = static_cast<u32>(buttons);
    b32[2] = static_cast<u32>(axis_x) | (static_cast<u32>(axis_y) << 16); // axis1 X, axis2 Y
    b32[3] = static_cast<u32>(axis_wheel) | (static_cast<u32>(center) << 16); // axis3 wheel, axis4
    b32[4] = static_cast<u32>(center) | (static_cast<u32>(center) << 16);
    b32[5] = static_cast<u32>(center) | (static_cast<u32>(center) << 16);
    send_buffer(MAPLE::CMD_guest_data_transfer, b32, 6);
}

u32 MOUSE::read(bool &more) {
    if (state != MAPLE::cstate_transmit) printf("\nMOUSE: read in bad state");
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

void MOUSE::connect_to_port(MAPLE::PORT *p) {
    state = MAPLE::cstate_wait;
    buf_index = 0;
    tx_len = 0;
    waiting_for_device_info = false;
    p->device_ptr = this;
    p->device_kind = MAPLE::DK_MOUSE;
    p->read_device = &device_read;
    p->write_device = &device_write;
    my_address = static_cast<u8>(0x20 | (p->num << 6)); // main device on this maple port (A/B/C/D)
}

}
