#pragma once
#include "helpers/int.h"
#include "sh2.h"

namespace SH7604 {

struct DMAC;

struct DMAC_CHANNEL {
    DMAC *dmac{};
    u32 num{};

    u32 SAR{};
    u32 DAR{};
    u32 TCR{};

    union {
        struct {
            u32 DE : 1;
            u32 TE : 1;
            u32 IE : 1;
            u32 TA : 1;
            u32 TB : 1;
            u32 DL : 1;
            u32 DS : 1;
            u32 AL : 1;
            u32 AM : 1;
            u32 AR : 1;
            u32 TS : 2;
            u32 SM : 2;
            u32 DM : 2;
            u32 : 16;
        };
        u32 u{};
    } CHCR{};

    void try_transfer();

    void dreq(u32 units);

private:
    [[nodiscard]] bool ready() const;
    void transfer_units(u32 units);
};

struct DMAC {
    SH7604::core *cpu{};

    void *bus_ptr{};
    u64 (*bus_read)(void *, u32, u8, bool *){};
    void (*bus_write)(void *, u32, u8, u64, bool *){};

    void reset();
    [[nodiscard]] u64 read(u32 addr, u8 sz, bool *success) const;
    void write(u32 addr, u8 sz, u64 val, bool *success);

    DMAC_CHANNEL channels[2]{};

    union {
        struct {
            u32 DME : 1;
            u32 NMIF : 1;
            u32 AE : 1;
            u32 : 29;
        };
        u32 u{};
    } DMAOR{};
};

}
