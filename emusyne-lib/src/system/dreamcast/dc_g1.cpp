#include <cstdio>

#include "dc_bus.h"

namespace DREAMCAST {

u64 core::read_io_g1(u32 addr, u8 sz, bool *success) {
    switch (addr) {
        case 0x005F7404: { return g1.SB_GDSTAR; }
        case 0x005F7408: { return g1.SB_GDLEN; }
        case 0x005F740C: { return g1.SB_GDDIR; }
        case 0x005F7414: { return g1.SB_GDEN; }
        case 0x005F7418: { return g1.SB_GDST; }
        case 0x005F74F8: { return g1.SB_GDLEND; } // GD-DMA transferred byte count
        case 0x005F74F4: { return g1.SB_GDSTAR + g1.SB_GDLEND; } // SB_GDSTARD: GD-DMA address count; boot ROM checks it after the disc-validation read
        case 0x005F74EC: return 3; // Part of GDROM unlock voodoo magic, 3 means success
        case 0x005f74b0: return (0x0 << 4) | (0x1);

    }
    *success = false;
    printf("\nG1 read bad reg %08x(%d)", addr, sz);
    return 0;
}

void core::write_io_g1(u32 addr, u8 sz, u64 val, bool *success) {
    switch (addr) {
        case 0x005F7404: { g1.SB_GDSTAR = (val & 0x1FFFFFE0); return; }
        case 0x005F7408: { g1.SB_GDLEN = (val & 0x01FFFFFF); return; }
        case 0x005F740C: { g1.SB_GDDIR = (val & 1); return; }
        case 0x005F7414: { g1.SB_GDEN = (val & 1); return; }
        case 0x005F7418: {
            g1.SB_GDST = (val & 1);
            if (g1.SB_GDST) gdrom.dma_start();
            return;
        }
        case 0x005F7480: { g1.SB_G1RRC = val; return; }
        case 0x005F7484: { g1.SB_G1RWC = val; return; }
        case 0x005F7488: { g1.SB_G1FRC = val; return; }
        case 0x005F748C: { g1.SB_G1FWC = val; return; }
        case 0x005F7490: { g1.SB_G1CRC = val; return; }
        case 0x005F7494: { g1.SB_G1CWC = val; return; }
        case 0x005F74A0: { g1.SB_G1GDRC = val; return; }
        case 0x005F74A4: { g1.SB_G1GDWC = val; return; }
        case 0x005F74B4: { g1.SB_G1CRDYC = val; return; }
        case 0x005F74B8: { if ((val >> 16) == 0x8843) { g1.SB_GDAPRO.u = val & 0x00007FFF; } return; }
        case 0x005F74E4: // Secret GDROM unlock register!
            return;
    }
    *success = false;
    printf("\nG1 write bad reg %08x(%d): %08llx", addr, sz, val);
}

}
