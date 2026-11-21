
#include <cstring>
#include "helpers/multisize_memaccess.h"

#include "dc_keyboard.h"
#include "../dc_bus.h"

namespace DREAMCAST::PERIPHERAL {

// USB-HID usage code; modifier bits:
//   0x01 LCtrl  0x02 LShift  0x04 LAlt  0x08 LGUI  0x10 RCtrl  0x20 RShift  0x40 RAlt  0x80 RGUI
struct dc_key { JKEYS jk; u8 hid; u8 mod; };
static const dc_key dc_keys[] = {
    {JK_A, 0x04, 0}, {JK_B, 0x05, 0}, {JK_C, 0x06, 0}, {JK_D, 0x07, 0}, {JK_E, 0x08, 0}, {JK_F, 0x09, 0}, {JK_G, 0x0A, 0},
    {JK_H, 0x0B, 0}, {JK_I, 0x0C, 0}, {JK_J, 0x0D, 0}, {JK_K, 0x0E, 0}, {JK_L, 0x0F, 0}, {JK_M, 0x10, 0}, {JK_N, 0x11, 0},
    {JK_O, 0x12, 0}, {JK_P, 0x13, 0}, {JK_Q, 0x14, 0}, {JK_R, 0x15, 0}, {JK_S, 0x16, 0}, {JK_T, 0x17, 0}, {JK_U, 0x18, 0},
    {JK_V, 0x19, 0}, {JK_W, 0x1A, 0}, {JK_X, 0x1B, 0}, {JK_Y, 0x1C, 0}, {JK_Z, 0x1D, 0},
    {JK_1, 0x1E, 0}, {JK_2, 0x1F, 0}, {JK_3, 0x20, 0}, {JK_4, 0x21, 0}, {JK_5, 0x22, 0}, {JK_6, 0x23, 0}, {JK_7, 0x24, 0},
    {JK_8, 0x25, 0}, {JK_9, 0x26, 0}, {JK_0, 0x27, 0},
    {JK_ENTER, 0x28, 0}, {JK_ESC, 0x29, 0}, {JK_BACKSPACE, 0x2A, 0}, {JK_TAB, 0x2B, 0}, {JK_SPACE, 0x2C, 0},
    {JK_MINUS, 0x2D, 0}, {JK_EQUALS, 0x2E, 0}, {JK_SQUARE_BRACKET_LEFT, 0x2F, 0}, {JK_SQUARE_BRACKET_RIGHT, 0x30, 0},
    {JK_SLASH_BW, 0x31, 0}, {JK_SEMICOLON, 0x33, 0}, {JK_APOSTROPHE, 0x34, 0}, {JK_TILDE, 0x35, 0},
    {JK_COMMA, 0x36, 0}, {JK_DOT, 0x37, 0}, {JK_SLASH_FW, 0x38, 0}, {JK_CAPS, 0x39, 0},
    {JK_F1, 0x3A, 0}, {JK_F2, 0x3B, 0}, {JK_F3, 0x3C, 0}, {JK_F4, 0x3D, 0}, {JK_F5, 0x3E, 0}, {JK_F6, 0x3F, 0}, {JK_F7, 0x40, 0},
    {JK_RIGHT, 0x4F, 0}, {JK_LEFT, 0x50, 0}, {JK_DOWN, 0x51, 0}, {JK_UP, 0x52, 0},
    {JK_NUM_LOCK, 0x53, 0}, {JK_NUM_DIVIDE, 0x54, 0}, {JK_NUM_STAR, 0x55, 0}, {JK_NUM_MINUS, 0x56, 0},
    {JK_NUM_PLUS, 0x57, 0}, {JK_NUM_ENTER, 0x58, 0},
    {JK_NUM1, 0x59, 0}, {JK_NUM2, 0x5A, 0}, {JK_NUM3, 0x5B, 0}, {JK_NUM4, 0x5C, 0}, {JK_NUM5, 0x5D, 0}, {JK_NUM6, 0x5E, 0},
    {JK_NUM7, 0x5F, 0}, {JK_NUM8, 0x60, 0}, {JK_NUM9, 0x61, 0}, {JK_NUM0, 0x62, 0}, {JK_NUM_DOT, 0x63, 0},
    {JK_CTRL, 0, 0x01}, {JK_SHIFT, 0, 0x02}, {JK_OPTION, 0, 0x04}, {JK_CMD, 0, 0x08}, {JK_RSHIFT, 0, 0x20},
};
static constexpr u32 DC_KEY_COUNT = sizeof(dc_keys) / sizeof(dc_keys[0]);

void KEYBOARD::setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected) {
    device->init(HID_KEYBOARD, 0, 0, 1, 0);
    device->id = num;
    device->kind = HID_KEYBOARD;
    device->connected = connected;
    device->enabled = connected;

    JSM_KEYBOARD &kbd = device->keyboard;
    kbd.num_keys = DC_KEY_COUNT;
    for (u32 i = 0; i < DC_KEY_COUNT; i++) kbd.key_defs[i] = dc_keys[i].jk;
    pio = device;
}

static u32 device_read(void *ptr, bool &more) { return static_cast<KEYBOARD *>(ptr)->read(more); }
static void device_write(void *ptr, u32 val) { static_cast<KEYBOARD *>(ptr)->write(val); }

void KEYBOARD::write(u32 val) {
    switch (state) {
        case MAPLE::cstate_wait:
            frame_word.u = val;
            if (frame_word.receiver_addr != my_address) {
                printf("\nKEYBOARD: BAD ADDRESS %02x", frame_word.receiver_addr);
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
            printf("\nKEYBOARD: write during transmit!?");
            break;
    }
}

void KEYBOARD::cmd() {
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
    printf("\nKEYBOARD: unknown cmd %02x", frame_word.cmd);
}

void KEYBOARD::send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words) {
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

void KEYBOARD::cmd_device_info() {
    waiting_for_device_info = false;
    u32 b32[28] = {};
    b32[0] = bswap_32(MAPLE::FC_keyboard);
    // function data, bytes: [region][key-count code][0][LED-control]. US 104-key, keyboard-controlled LEDs.
    b32[1] = 0x02 | (0x05 << 8) | (0u << 16) | (0x80u << 24);
    b32[2] = 0;
    b32[3] = 0;
    b32[4] = (0 << 8) | 0xFF; // area code 0xFF, direction 0
    strcpy(reinterpret_cast<char *>(b32) + 18, "Dreamcast Keyboard           ");
    strcpy(reinterpret_cast<char *>(b32) + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.    ");
    b32[27] = 0x01AE | (0x01F5 << 16); // standby 43 mA / max 50.1 mA
    send_buffer(MAPLE::CMD_guest_device_info, b32, 28);
}

void KEYBOARD::cmd_get_condition() {
    JSM_KEYBOARD &kbd = pio->keyboard;
    u8 shift = 0;
    u8 keys[6] = {};
    u32 nkeys = 0;
    for (u32 i = 0; i < kbd.num_keys && i < DC_KEY_COUNT; i++) {
        if (!kbd.key_states[i]) continue;
        const dc_key &key = dc_keys[i];
        if (key.mod) {
            shift |= key.mod;
            continue;
        }
        if (nkeys < 6) keys[nkeys++] = key.hid;
    }
    // function code, then [modifier|led|key0|key1], [key2|key3|key4|key5].
    u32 b32[3] = {};
    b32[0] = bswap_32(MAPLE::FC_keyboard);
    b32[1] = static_cast<u32>(shift) | (static_cast<u32>(led) << 8) | (static_cast<u32>(keys[0]) << 16) | (static_cast<u32>(keys[1]) << 24);
    b32[2] = static_cast<u32>(keys[2]) | (static_cast<u32>(keys[3]) << 8) | (static_cast<u32>(keys[4]) << 16) | (static_cast<u32>(keys[5]) << 24);
    send_buffer(MAPLE::CMD_guest_data_transfer, b32, 3);
}

u32 KEYBOARD::read(bool &more) {
    if (state != MAPLE::cstate_transmit) printf("\nKEYBOARD: read in bad state");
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

void KEYBOARD::connect_to_port(MAPLE::PORT *p) {
    state = MAPLE::cstate_wait;
    buf_index = 0;
    tx_len = 0;
    waiting_for_device_info = false;
    p->device_ptr = this;
    p->device_kind = MAPLE::DK_KEYBOARD;
    p->read_device = &device_read;
    p->write_device = &device_write;
    my_address = static_cast<u8>(0x20 | (p->num << 6)); // main device on this maple port (A/B/C/D)
}

}
