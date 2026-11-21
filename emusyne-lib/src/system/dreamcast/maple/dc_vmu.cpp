// Sega Visual Memory maple peripheral. Storage function over a 128 KB flash.

#include <cstring>
#include <ctime>
#include "helpers/multisize_memaccess.h"

#include "dc_vmu.h"
#include "../dc_bus.h"

namespace DREAMCAST::PERIPHERAL {

// A freshly-formatted blank VMU image (256 blocks x 512 B). Root/system block 0xFF, format magic +
// media info; FAT block 0xFE, directory blocks 0xFD..0xF1, everything else free.
static const u8 *formatted_vmu() {
    static u8 img[128 * 1024];
    static bool built = false;
    if (built) return img;
    memset(img, 0, sizeof(img));

    u8 *root = img + 0xFF * 512;
    memset(root, 0x55, 16); // format check magic
    root[0x30] = 0x19; root[0x31] = 0x99; // BCD timestamp: 1999/01/01 00:00:00 Fri
    root[0x32] = 0x01;
    root[0x33] = 0x01;
    auto rw16 = [&](u32 off, u16 v) {
        root[off] = v & 0xFF;
        root[off + 1] = v >> 8;
    };
    rw16(0x40, 0x00FF); // total size
    rw16(0x42, 0x0000); // partition number
    rw16(0x44, 0x00FF); // system area block
    rw16(0x46, 0x00FE); // fat area block
    rw16(0x48, 0x0001); // number of fat areas
    rw16(0x4A, 0x00FD); // file info block
    rw16(0x4C, 0x000D); // number of info blocks
    rw16(0x50, 0x00C8); // save area block
    rw16(0x52, 0x001F); // number of save blocks

    u8 *fat = img + 0xFE * 512;
    auto fatset = [&](u32 blk, u16 v) {
        fat[blk * 2] = v & 0xFF;
        fat[blk * 2 + 1] = v >> 8;
    };
    for (u32 b = 0; b < 256; b++) fatset(b, 0xFFFC); // 0xFFFC = unallocated
    fatset(0xFF, 0xFFFA); // system block: last of its chain
    fatset(0xFE, 0xFFFA); // fat block: last
    for (u32 b = 0xFD; b > 0xF1; b--) fatset(b, b - 1); // directory chain 0xFD..0xF2 -> next
    fatset(0xF1, 0xFFFA); // last directory block

    built = true;
    return img;
}

void VMU::setup_pio(physical_io_device *d, u32 num, const char *name, u32 connected,
                    u32 slot_index, const char *slot_id, bool per_game_capable) {
    d->init(HID_REMOVABLE_STORAGE, connected, connected, true, true);
    snprintf(d->removable_storage.name, sizeof(d->removable_storage.name), "%s", name);
    snprintf(d->removable_storage.slot_id, sizeof(d->removable_storage.slot_id), "%s", slot_id ? slot_id : "");
    d->removable_storage.per_game_capable = per_game_capable;
    d->id = num;
    d->kind = HID_REMOVABLE_STORAGE;
    d->connected = connected;
    d->enabled = connected;
    my_address = static_cast<u8>(1u << slot_index);

    persistent_store &ps = d->removable_storage.store;
    ps.persistent = true;
    ps.requested_size = 128 * 1024;
    ps.fill_value = 0;
    ps.init_data = formatted_vmu();
    ps.init_data_size = 128 * 1024;
    snprintf(ps.ext, sizeof(ps.ext), "vmu");
    pio = d;
}

void VMU::write(u32 val) {
    switch (state) {
        case MAPLE::cstate_wait:
            fw.u = val;
            if (fw.receiver_addr != my_address) {
                printf("\nVMU: BAD ADDRESS %02x", fw.receiver_addr);
                return;
            }
            tx_len = fw.num_words;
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
            printf("\nVMU: WRITE DURING TRANSMIT!?");
            return;
    }
}

void VMU::cmd() {
    state = MAPLE::cstate_transmit;
    if (waiting_for_device_info) {
        if (fw.cmd == MAPLE::CMD_host_device_info_request) cmd_device_info();
        else send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
        return;
    }
    switch (fw.cmd) {
        case MAPLE::CMD_host_device_info_request: cmd_device_info(); return;
        case MAPLE::CMD_host_get_merory_info: cmd_get_media_info(); return;
        case MAPLE::CMD_host_block_read: cmd_block_read(); return;
        case MAPLE::CMD_host_block_write: cmd_block_write(); return;
        case MAPLE::CMD_host_get_last_error: send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        case MAPLE::CMD_host_reset:               if (aica) aica->set_vmu_beep(0, 0); reset(); send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        case MAPLE::CMD_host_shutdown:            if (aica) aica->set_vmu_beep(0, 0); send_buffer(MAPLE::CMD_guest_ack, nullptr, 0); return;
        case MAPLE::CMD_host_set_condition: { // VMU timer function drives the buzzer: T1LR/T1LC in the condition word
            u32 function = fw.num_words >= 1 ? bswap_32(static_cast<u32>(cR32(buf, 4))) : 0;
            if (function != MAPLE::FC_timer) {
                send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
                return;
            }
            if (aica && fw.num_words >= 2) {
                u8 alw = static_cast<u8>(buf[8]); // T1LR: low bytes of the condition word
                u8 ald = static_cast<u8>(buf[9]); // T1LC
                aica->set_vmu_beep(alw, ald);
            }
            send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
            return;
        }
        default: break;
    }
    send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
}

void VMU::send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words) {
    u32 *b32 = reinterpret_cast<u32 *>(ptr);
    memset(buf, 0, sizeof(buf));
    buf_index = 0;
    tx_len = num_words + 2;
    MAPLE::FRAME_WORD f{};
    // A reply is FROM this device TO the host that queried it, i.e. swap the command's addresses.
    f.receiver_addr = fw.sender_addr;
    f.sender_addr = fw.receiver_addr;
    f.num_words = num_words;
    f.cmd = cmd;
    CRC = 0;
    cW32(buf, 0, f.u);
    for (u32 i = 0; i < num_words; i++) cW32(buf, 4 + (i * 4), b32[i]);
    for (u32 i = 0; i < (num_words * 4) + 4; i++) CRC ^= (buf[i] >> (i * 8)) & 0xFF;
    cW8(buf, 7 + (num_words * 4), CRC);
    state = MAPLE::cstate_transmit;
}

void VMU::cmd_device_info() {
    waiting_for_device_info = false;
    u32 b32[28] = {};
    b32[0] = bswap_32(MAPLE::FC_storage | MAPLE::FC_screen | MAPLE::FC_timer); // a VMU is storage + LCD + clock
    b32[1] = 0x403f7e7e; // clock function data
    b32[2] = 0x00100500; // LCD function data
    b32[3] = 0x00410f00; // storage function data
    b32[4] = 0xFF; // area code 0xFF (byte 16), direction 0 (byte 17)
    strcpy(reinterpret_cast<char *>(b32) + 18, "Visual Memory                ");
    strcpy(reinterpret_cast<char *>(b32) + 48, "Produced By or Under License From SEGA ENTERPRISES,LTD.    ");
    b32[27] = 0x007C | (0x0082 << 16); // standby 12.4 mA, max 13 mA
    send_buffer(MAPLE::CMD_guest_device_info, b32, 28);
}

void VMU::cmd_get_media_info() {
    if (!mounted()) {
        send_buffer(MAPLE::CMD_guest_file_error, nullptr, 0);
        return;
    }
    u32 function = bswap_32(static_cast<u32>(cR32(buf, 4)));
    if (function == MAPLE::FC_storage) {
        // function code word + 24-byte storage media info; matches the root block's 0x40 area
        u8 resp[28] = {};
        cW32(resp, 0, bswap_32(MAPLE::FC_storage));
        memcpy(resp + 4, flash() + 0xFF * 512 + 0x40, 24);
        send_buffer(MAPLE::CMD_guest_data_transfer, resp, 7);
        return;
    }
    if (function == MAPLE::FC_screen) { // LCD media info: 48x32 mono panel
        u8 resp[8] = {};
        cW32(resp, 0, bswap_32(MAPLE::FC_screen));
        resp[4] = 47; // X dots - 1
        resp[5] = 31; // Y dots - 1
        resp[6] = (1 << 4) | 0; // 1 colour, 0 contrast levels
        resp[7] = 2; // padding
        send_buffer(MAPLE::CMD_guest_data_transfer, resp, 2);
        return;
    }
    send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
}

void VMU::cmd_block_read() {
    if (!mounted()) {
        send_buffer(MAPLE::CMD_guest_file_error, nullptr, 0);
        return;
    }
    u32 function = bswap_32(static_cast<u32>(cR32(buf, 4)));
    u32 loc = cR32(buf, 8);
    if (function == MAPLE::FC_storage) {
        u32 block = bswap_32(loc) & 0xFFFF;
        if (block > 255) block &= 255;
        u32 resp[130]; // func(1) + location(1) + 512 bytes (128 words)
        resp[0] = bswap_32(MAPLE::FC_storage);
        resp[1] = loc;
        memcpy(&resp[2], flash() + block * 512, 512);
        send_buffer(MAPLE::CMD_guest_data_transfer, resp, 130);
        return;
    }
    if (function == MAPLE::FC_screen) { // LCD read-back: func + location echo + the 192-byte framebuffer
        u32 resp[50];
        resp[0] = bswap_32(MAPLE::FC_screen);
        resp[1] = loc;
        memcpy(&resp[2], lcd_fb, sizeof(lcd_fb));
        send_buffer(MAPLE::CMD_guest_data_transfer, resp, 50);
        return;
    }
    if (function == MAPLE::FC_timer) { // VMU RTC read: func + 8-byte datetime: y_lo,y_hi,mon,day,h,m,s,0
        rtc_datetime dt{};
        if (rtc) {
            JSM_RTC &r = rtc->rtc;
            dt = (r.source == RTC_SOURCE_USER) ? r.user : r.wall;
        }
        if (dt.year < 1900) {
            time_t now = time(nullptr);
            struct tm lt = *localtime(&now);
            dt.year = static_cast<u16>(lt.tm_year + 1900);
            dt.month = static_cast<u8>(lt.tm_mon + 1);
            dt.day = static_cast<u8>(lt.tm_mday);
            dt.hour = static_cast<u8>(lt.tm_hour);
            dt.minute = static_cast<u8>(lt.tm_min);
            dt.second = static_cast<u8>(lt.tm_sec);
        }
        u8 resp[12] = {};
        cW32(resp, 0, bswap_32(MAPLE::FC_timer));
        resp[4] = dt.year & 0xFF;
        resp[5] = (dt.year >> 8) & 0xFF;
        resp[6] = dt.month;
        resp[7] = dt.day;
        resp[8] = dt.hour;
        resp[9] = dt.minute;
        resp[10] = dt.second;
        resp[11] = 0;
        send_buffer(MAPLE::CMD_guest_data_transfer, resp, 3);
        return;
    }
    send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
}

void VMU::cmd_block_write() {
    if (!mounted()) {
        send_buffer(MAPLE::CMD_guest_file_error, nullptr, 0);
        return;
    }
    u32 function = bswap_32(static_cast<u32>(cR32(buf, 4)));
    u32 write_len = (fw.num_words >= 2 ? fw.num_words - 2 : 0) * 4;

    if (function == MAPLE::FC_screen) {
        // LCD icon update: the game pushes a 48x32 mono framebuffer (192 bytes) to the VMU screen and
        // waits for the device to acknowledge.
        u32 n = write_len < sizeof(lcd_fb) ? write_len : static_cast<u32>(sizeof(lcd_fb));
        memcpy(lcd_fb, buf + 12, n); // data follows header + func + location
        update_lcd();
        send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
        return;
    }
    if (function == MAPLE::FC_timer) {
        send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
        return;
    }
    if (function != MAPLE::FC_storage) {
        send_buffer(MAPLE::CMD_guest_function_code_not_supported, nullptr, 0);
        return;
    }

    u32 loc = cR32(buf, 8);
    u32 swapped = bswap_32(loc);
    u32 block = swapped & 0xFFFF;
    u32 phase = (swapped >> 16) & 0xFF;
    u32 write_adr = block * 512 + phase * (512 / 4);
    if (write_adr + write_len > 128 * 1024) {
        send_buffer(MAPLE::CMD_guest_file_error, nullptr, 0);
        return;
    }
    memcpy(flash() + write_adr, buf + 12, write_len);
    pio->removable_storage.store.dirty = true;
    send_buffer(MAPLE::CMD_guest_ack, nullptr, 0);
}

// 48x32 1bpp LCD framebuffer. Row = 6 bytes; LSB = leftmost pixel; a set bit is a lit LCD pixel.
void VMU::update_lcd() {
    if (!lcd) return;
    physical_io_device &ld = *lcd;
    auto *out = static_cast<u32 *>(ld.display.output[0]);
    if (!out) return;
    const u32 ON = 0xFF101510;
    const u32 OFF = 0xFFC8E0C8;
    for (u32 y = 0; y < 32; y++)
        for (u32 x = 0; x < 48; x++) {
            u8 byte = static_cast<u8>(lcd_fb[y * 6 + (5 - (x >> 3))]);
            out[(31 - y) * 48 + x] = ((byte >> (x & 7)) & 1) ? ON : OFF; // row 0 is the bottom scanline
        }
    ld.display.cur_output_width = 48;
    ld.display.cur_output_height = 32;
    ld.connected = true;
    ld.enabled = true;
}

void VMU::reconcile() {
    bool m = mounted();
    void *data = pio ? pio->removable_storage.store.data : nullptr;
    bool ejected = was_mounted && !m;
    bool swapped = m && data != last_store;
    if (ejected || swapped) {
        reset();
        tx_len = 0;
        buf_index = 0;
        memset(lcd_fb, 0, sizeof(lcd_fb));
        if (lcd) {
            physical_io_device &ld = *lcd;
            ld.display.clear_output(0);
            ld.connected = false;
        }
    }
    was_mounted = m;
    last_store = data;
}

u32 VMU::read(bool &more) {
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
