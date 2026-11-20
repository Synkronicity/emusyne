//
// Created by . on 11/29/25.
//

#include "helpers/int.h"
#include "helpers/physical_io.h"

namespace C64 {

struct KEYBOARD {
    u8 read_cols(u8 val);

    u8 scan_col(u32 num);

    void setup();

    u8 last_val{}, last_out{};
    bool new_data{};

    physical_io_device pio{};
    // CIA1
};
}
