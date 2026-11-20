#pragma once
#include <climits>
#include "helpers/int.h"
#include "sh2.h"

namespace SH7604 {

struct DIVU {
    SH7604::core *cpu{};

    void reset() { DVSR = DVDNT = DVCR.u = DVDNTH = DVDNTL = 0; finish = 0; }

    [[nodiscard]] u64 read(u32 addr, u8, bool *success)
    {
        switch (addr) {
            case 0xFFFFFF00: return DVSR;
            case 0xFFFFFF04: stall_for_result(); return DVDNT;
            case 0xFFFFFF08: return DVCR.u;
            case 0xFFFFFF10: stall_for_result(); return DVDNTH;
            case 0xFFFFFF14: stall_for_result(); return DVDNTL;
            case 0xFFFFFF18: stall_for_result(); return DVDNTH;
            case 0xFFFFFF1C: stall_for_result(); return DVDNTL;
            default: break;
        }
        *success = false;
        return 0;
    }

    void write(u32 addr, u8 sz, u64 val, bool *success);

    u32 DVSR{};
    u32 DVDNT{};
    union {
        struct { u32 OVF : 1; u32 OVFIE : 1; u32 : 30; };
        u32 u{};
    } DVCR{};
    u32 DVDNTH{};
    u32 DVDNTL{};

    u64 finish{};

private:
    void set_ovf();
    void do_div32();
    void do_div64();
    void stall_for_result();
};

}
