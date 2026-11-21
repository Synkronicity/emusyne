#pragma once

#include "helpers/physical_io.h"
#include "helpers/int.h"
#include "dc_maple.h"

// Dreamcast mouse: movement is reported as accumulated deltas centred at 0x200;
// buttons are active-low.
namespace DREAMCAST::PERIPHERAL {

struct MOUSE {
    physical_io_device *pio{};

    void setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected);
    void connect_to_port(MAPLE::PORT *p);

    void write(u32 val);
    u32 read(bool &more);
    void reset() { waiting_for_device_info = true; }
    void cmd();
    void cmd_device_info();
    void cmd_get_condition();
    void send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words);

    bool waiting_for_device_info{true};
    MAPLE::FRAME_WORD frame_word{};
    u32 tx_len{};
    MAPLE::CSTATE state{};
    char buf[2048];
    u8 buf_index{};
    u8 my_address{0x20}; // main device of its maple port
    u8 CRC{};
};

}
