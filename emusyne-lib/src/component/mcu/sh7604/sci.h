#pragma once
#include "helpers/int.h"
#include "sh2.h"

namespace SH7604 {

struct SCI {
    SH7604::core *cpu{};
    SCI *peer{};

    void reset()
    {
        SMR = 0;
        BRR = 0xFF;
        SCR.u = 0;
        TDR = 0xFF;
        SSR.u = 0x84;
        RDR = 0;
        ssr_read_mask = 0;
    }

    union SCR_t {
        struct { u8 CKE : 2; u8 TEIE : 1; u8 MPIE : 1; u8 RE : 1; u8 TE : 1; u8 RIE : 1; u8 TIE : 1; };
        u8 u{};
    } SCR{};

    union SSR_t {
        struct { u8 MPBT : 1; u8 MPB : 1; u8 TEND : 1; u8 PER : 1; u8 FER : 1; u8 ORER : 1; u8 RDRF : 1; u8 TDRE : 1; };
        u8 u{};
    } SSR{};

    u8 SMR{};
    u8 BRR{0xFF};
    u8 TDR{0xFF};
    u8 RDR{};

    [[nodiscard]] u64 read(u32 addr, u8 sz, bool *success);
    void write(u32 addr, u8 sz, u64 val, bool *success);

private:
    u8 ssr_read_mask{};
    void transmit(u8 data);
};

}
