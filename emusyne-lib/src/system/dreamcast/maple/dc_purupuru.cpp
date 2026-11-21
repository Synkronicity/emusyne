#include <cstring>
#include "helpers/multisize_memaccess.h"

#include "dc_purupuru.h"

namespace DREAMCAST::PERIPHERAL {

void PURUPURU::setup(physical_io_device *controller_pio, u32 slot_index, bool is_present) {
    ctrl_pio = controller_pio;
    my_address = static_cast<u8>(1u << slot_index);
    present = is_present;
    reset();
}

void PURUPURU::write(u32 val) {
    switch (state) {
        case MAPLE::cstate_wait:
            frame_word.u = val;
            if (frame_word.receiver_addr != my_address) {
                printf("\nPURUPURU: BAD ADDRESS %02x", frame_word.receiver_addr);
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
            printf("\nPURUPURU: WRITE DURING TRANSMIT!?");
            return;
    }
}

void PURUPURU::cmd() {
    state = MAPLE::cstate_transmit;
    if (waiting_for_device_info) {
        if (frame_word.cmd == MAPLE::CMD_host_device_info_request) cmd_device_info(false);
        else send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
        return;
    }
    switch (frame_word.cmd) {
        case MAPLE::CMD_host_device_info_request: cmd_device_info(false); return;
        case MAPLE::CMD_host_extended_device_info_request: cmd_device_info(true); return;
        case MAPLE::CMD_host_get_condition: cmd_get_condition(); return;
        case MAPLE::CMD_host_get_merory_info: cmd_get_media_info(); return;
        case MAPLE::CMD_host_block_read: cmd_block_read(); return;
        case MAPLE::CMD_host_block_write: cmd_block_write(); return;
        case MAPLE::CMD_host_set_condition: cmd_set_condition(); return;
        case MAPLE::CMD_host_get_last_error: send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        case MAPLE::CMD_host_reset: reset(); send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        case MAPLE::CMD_host_shutdown: send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        default: break;
    }
    send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
}

void PURUPURU::send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words) {
    u32 *b32 = reinterpret_cast<u32 *>(ptr);
    memset(buf, 0, sizeof(buf));
    buf_index = 0;
    tx_len = num_words + 2;
    MAPLE::FRAME_WORD header{};
    header.receiver_addr = frame_word.sender_addr;
    header.sender_addr = frame_word.receiver_addr;
    header.num_words = num_words;
    header.cmd = cmd;
    CRC = 0;
    cW32(buf, 0, header.u);
    for (u32 i = 0; i < num_words; i++) cW32(buf, 4 + (i * 4), b32[i]);
    for (u32 i = 0; i < (num_words * 4) + 4; i++) CRC ^= (buf[i] >> (i * 8)) & 0xFF;
    cW8(buf, 7 + (num_words * 4), CRC);
    state = MAPLE::cstate_transmit;
}

void PURUPURU::cmd_device_info(bool extended) {
    waiting_for_device_info = false;
    u32 b32[28] = {};
    b32[0] = bswap_32(MAPLE::FC_vibration);
    b32[1] = 0x00000101; // vibration function data
    b32[2] = 0;
    b32[3] = 0;
    b32[4] = 0xFF; // area code 0xFF (byte 16), direction 0 (byte 17)
    strcpy(reinterpret_cast<char *>(b32) + 18, "Puru Puru Pack               ");
    strcpy(reinterpret_cast<char *>(b32) + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.    ");
    b32[27] = 0x00C8 | (0x0640 << 16); // standby 20 mA, max 160 mA
    send_buffer(extended ? MAPLE::CMD_guest_extended_device_info : MAPLE::CMD_guest_device_info, b32, 28);
}

void PURUPURU::cmd_get_condition() {
    u32 resp[2];
    resp[0] = bswap_32(MAPLE::FC_vibration);
    resp[1] = VIBSET;
    send_buffer(MAPLE::CMD_guest_data_transfer, resp, 2);
}

void PURUPURU::cmd_get_media_info() {
    u32 resp[2];
    resp[0] = bswap_32(MAPLE::FC_vibration);
    resp[1] = 0x3B07E010; // PuruPuru vibration specs
    send_buffer(MAPLE::CMD_guest_data_transfer, resp, 2);
}

void PURUPURU::cmd_block_read() {
    u32 resp[3];
    resp[0] = bswap_32(MAPLE::FC_vibration);
    resp[1] = 0;
    resp[2] = 2u | (static_cast<u32>(AST) << 16);
    send_buffer(MAPLE::CMD_guest_data_transfer, resp, 3);
}

void PURUPURU::cmd_block_write() {
    AST = static_cast<u8>(buf[14]); // auto-stop time: payload byte 10 (frame header 4 + 10)
    AST_ms = AST * 250 + 250;
    send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
}

void PURUPURU::cmd_set_condition() {
    u32 function = bswap_32(static_cast<u32>(cR32(buf, 4)));
    if (function != MAPLE::FC_vibration) {
        send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
        return;
    }
    VIBSET = cR32(buf, 8);

    u8 POW_POS = (VIBSET >> 8) & 0x7;
    u8 POW_NEG = (VIBSET >> 12) & 0x7;
    u8 FREQ = (VIBSET >> 16) & 0xFF;
    i32 INC = (VIBSET >> 24) & 0xFF;
    if (VIBSET & 0x8000) INC = -INC; // INH: decreasing ramp
    else if (!(VIBSET & 0x0800)) INC = 0; // not EXH: no ramp
    bool CNT = VIBSET & 1;

    f32 power = (POW_POS + POW_NEG) / 7.0f;
    if (power > 1.0f) power = 1.0f;

    i32 pmax = POW_POS > POW_NEG ? POW_POS : POW_NEG;
    u32 duration_ms;
    if (FREQ > 0 && (!CNT || INC)) {
        i32 absinc = INC < 0 ? -INC : INC;
        i32 ramp_ms = static_cast<i32>(1000 * (INC ? absinc * pmax : 1) / FREQ);
        duration_ms = static_cast<u32>(ramp_ms < static_cast<i32>(AST_ms) ? ramp_ms : static_cast<i32>(AST_ms));
    } else {
        duration_ms = AST_ms;
    }

    if (ctrl_pio) {
        ctrl_pio->controller.rumble.low = ctrl_pio->controller.rumble.high = power;
        ctrl_pio->controller.rumble.duration_ms = duration_ms;
        ctrl_pio->controller.rumble.seq++;
    }
    send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
}

u32 PURUPURU::read(bool &more) {
    u32 v = 0xFFFFFFFF;
    if (tx_len) {
        v = cR32(buf, buf_index);
        buf_index += 4;
        tx_len--;
        more = tx_len != 0;
        if (!more) state = MAPLE::cstate_wait;
    } else {
        more = false;
    }
    for (u32 i = 0; i < 4; i++) CRC ^= (v >> (i * 8)) & 0xFF;
    return v;
}

}
