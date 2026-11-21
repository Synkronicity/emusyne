#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/int.h"

namespace DREAMCAST {
    struct core;
}


namespace DREAMCAST::MAPLE {
enum CSTATE {
    cstate_wait = 0,
    cstate_recv_cmd = 1,
    cstate_transmit = 2
};

enum COMMANDS : u32 {
    CMD_host_device_info_request = 0x01, // expect 05
    CMD_host_extended_device_info_request = 0x02, // expect 06
    CMD_host_reset = 0x03, // expect 07
    CMD_host_shutdown = 0x04, // expect 07
    CMD_guest_device_info = 0x05,
    CMD_guest_extended_device_info = 0x06,
    CMD_guest_ack = 0x07,
    CMD_guest_data_transfer = 0x08,
    CMD_host_get_condition = 0x09, // expect 0x08
    CMD_host_get_merory_info = 0x0A, // expect 0x08
    CMD_host_block_read = 0x0B, // expect 0x08
    CMD_host_block_write = 0x0C, // expect 0x07
    CMD_host_get_last_error = 0x0D, // expect 0x07
    CMD_host_set_condition = 0x0E, // expect 0x07
    CMD_guest_AR_error = 0xF9,
    CMD_guest_LCD_error = 0xFA,
    CMD_guest_file_error = 0xFB,
    CMD_request_resend = 0xFC,
    CMD_guest_unknown = 0xFD,
    CMD_guest_function_code_not_supported = 0xFE
};

union FRAME_WORD {
    struct {
        COMMANDS cmd : 8;
        u32 receiver_addr : 8;
        u32 sender_addr : 8;
        u32 num_words : 8;
    };
    u32 u{};
};

union LOCATION_WORD {
    struct {
        u32 block : 16;
        u32 phase : 8;
        u32 partition : 8;
    };
    u32 u{};
};

enum FUNCTION_CODES {
    FC_controller = 0x01,
    FC_storage = 0x02,
    FC_screen = 0x04,
    FC_timer = 0x08,
    FC_mic = 0x10,
    FC_AR_gun = 0x20,
    FC_keyboard = 0x40,
    FC_gun = 0x80,
    FC_vibration = 0x100,
    FC_mouse = 0x200
};

enum devices : u8 {
    DK_NONE,
    DK_CONTROLLER,
    DK_KEYBOARD,
    DK_MOUSE,
    DK_GUN
};

struct PORT;

struct endpoint_operations {
    devices kind{};
    bool (*connect)(void *device, PORT &port);
    void (*disconnect)(void *device);
    void (*per_frame)(void *device){};
};

struct PORT {
    explicit PORT(DREAMCAST::core *parent) : bus(parent) {}
    u32 read(bool &more);
    void write(u32 data);
    core *bus;
    PORT *port{};
    u32 num{};

    devices device_kind{};
    void *device_ptr{};

    u32 (*read_device)(void *, bool &){};
    void (*write_device)(void *, u32){};
    void (*per_frame_device)(void *){};
};

struct core {
    explicit core(DREAMCAST::core *parent) : bus(parent), ports{PORT(parent), PORT(parent), PORT(parent), PORT(parent)} {
        for (u32 i = 0; i < 4; i++) ports[i].num = i; // maple port index -> peripheral address bits [7:6] (A/B/C/D)
    }
    DREAMCAST::core *bus;

    void reset();
    void per_frame();
    u64 read_io(u32 addr, u8 sz, bool *success);
    void write_io(u32 addr, u8 sz, u64 val, bool *success);
    void dma_init();
    void do_dma_done();

    PORT ports[4];
    bool vblank_repeat_trigger{};
    struct { bool still_sch{}; } dma_done;
    u32 SB_MDSTAR{}; // 0x005F6C04
    u32 SB_MDTSEL{}; // 0x005F6C10
    u32 SB_MDEN{}; // 0x005F6C14
    u32 SB_MDST{}; // 0x005F6C18
    union { // SB_MSYS
        struct {
            u32 delay_time : 4;
            u32 : 4;
            u32 sending_rate : 2;
            u32 : 2;
            u32 single_hard_trigger : 1;
            u32 : 3;
            u32 time_out_counter : 16;
        };
        u32 u{};
    } SB_MSYS; // 0x005F6C80
    union { // SB_MDAPRO
        struct {
            u32 bottom_addr : 7;
            u32 : 1;
            u32 top_addr : 7;
        };
        u32 u{};
    } SB_MDAPRO; // 0x005F6C8C
    u32 SB_MMSEL{}; // 0x005F6CE8
};

attachment_port_binding bind_port(void *device, catalog_id port_id);

}
