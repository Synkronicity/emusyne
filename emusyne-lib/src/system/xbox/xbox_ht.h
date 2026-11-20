#pragma once
#include "helpers/int.h"

namespace XBOX::HT {
// One NV2A/MCPX link endpoint's capability+4 register pair. HT 1.03 sections 7.5.4/7.5.5;
// Xbox: 8-bit physical widths and doubleword flow-control capability.
struct endpoint {
    u32 flow_enable{};
    u16 errors{}; // LinkFail and the single implemented CRC byte lane

    u32 read() const { return 0x00880020 | flow_enable | (errors & 0x110); }
    bool write(u32 value, u32 mask) {
        // Wider/narrower link negotiation, CRC test injection, transmitter
        // shutdown, EOC and optional electrical modes
        constexpr u32 unsupported = 0x77000000 | 0x000070ce;
        if (value & mask & unsupported) return false;
        constexpr u32 writable = 0x88000000;
        flow_enable = (flow_enable & ~(mask & writable)) | (value & mask & writable);
        // R/C means write one to clear. RO capability/Init and reserved bits:
        // writing them cannot clear Init or change widths.
        errors &= ~(value & mask & 0x110);
        return true;
    }
};
}
