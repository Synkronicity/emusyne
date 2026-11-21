#pragma once

#include "helpers/physical_io.h"
#include "helpers/int.h"
#include "dc_maple.h"

namespace DREAMCAST::AICA { struct core; }

namespace DREAMCAST::PERIPHERAL {

struct VMU {
    physical_io_device *pio{};
    physical_io_device *rtc{};
    physical_io_device *lcd{};
    void update_lcd();
    AICA::core *aica{}; // buzzer: FC_timer SetCondition

    void setup_pio(physical_io_device *device, u32 num, const char *name, u32 connected,
                   u32 slot_index, const char *slot_id, bool per_game_capable);

    bool mounted() const {
        return pio && pio->connected && pio->removable_storage.store.ready_to_use && pio->removable_storage.store.data;
    }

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
    void reconcile();
    void *last_store{};
    bool was_mounted{};

    void cmd();
    void cmd_device_info();
    void cmd_get_media_info();
    void cmd_block_read();
    void cmd_block_write();
    void send_buffer(MAPLE::COMMANDS cmd, void *ptr, u32 num_words);

    u8 *flash() { return static_cast<u8 *>(pio->removable_storage.store.data); }
    u8 lcd_fb[192]{};

    bool waiting_for_device_info{true};
    MAPLE::FRAME_WORD frame_word{};
    u32 tx_len{};
    MAPLE::CSTATE state{};
    char buf[2048];
    u32 buf_index{};
    u8 my_address{0x01}; // first expansion slot on the controller's maple port
    u8 CRC{};
};

}
