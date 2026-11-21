#pragma once

#include "helpers/physical_io.h"
#include "helpers/int.h"
#include "dc_maple.h"

namespace DREAMCAST::PERIPHERAL {

struct PURUPURU {
    physical_io_device *ctrl_pio{};
    bool present{};

    u16 AST{19}; // auto-stop time setting; AST_ms = AST * 250 + 250
    u32 AST_ms{5000};
    u32 VIBSET{};

    // expansion socket 0/1: maple sub-address 0x01 / 0x02
    void setup(physical_io_device *controller_pio, u32 slot_index, bool is_present);
    bool mounted() const { return present; }

    void write(u32 val);
    u32 read(bool &more);
    void reset() {
        waiting_for_device_info = true;
        state = MAPLE::cstate_wait;
    }

    void wire_reset() {
        state = MAPLE::cstate_wait;
        buf_index = 0;
        tx_len = 0;
    }

    void cmd();
    void cmd_device_info(bool extended);
    void cmd_get_condition();
    void cmd_get_media_info();
    void cmd_block_read();
    void cmd_block_write();
    void cmd_set_condition();
    void send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words);

    bool waiting_for_device_info{true};
    MAPLE::FRAME_WORD frame_word{};
    u32 tx_len{};
    MAPLE::CSTATE state{};
    char buf[512];
    u32 buf_index{};
    u8 my_address{0x02};
    u8 CRC{};
};

}
