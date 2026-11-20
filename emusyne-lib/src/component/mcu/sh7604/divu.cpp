#include "sh7604.h"

namespace SH7604 {

// SH7604 divider runs 39 cycles in the background; reading a result register
// before completion stalls the CPU until the quotient is ready
static constexpr u64 DIVIDE_CYCLES = 41;

void DIVU::set_ovf()
{
    DVCR.OVF = 1;
    if (DVCR.OVFIE) cpu->interrupt_pend(IRQ_divu_ovfi, 1);
}

void DIVU::stall_for_result()
{
    if (cpu->sh2_clk < finish) cpu->waitstates += static_cast<i32>(finish - cpu->sh2_clk);
}

void DIVU::write(u32 addr, u8, u64 val, bool *success)
{
    switch (addr) {
        case 0xFFFFFF00: DVSR = static_cast<u32>(val); return;
        case 0xFFFFFF04: DVDNT = static_cast<u32>(val); do_div32(); finish = cpu->sh2_clk + DIVIDE_CYCLES; return;
        case 0xFFFFFF08: {
            bool was_ovf = DVCR.OVF != 0;
            DVCR.u = static_cast<u32>(val) & 0x3;
            if (was_ovf && !DVCR.OVF)
                cpu->interrupt_pend(IRQ_divu_ovfi, 0);
            return;
        }
        case 0xFFFFFF10: DVDNTH = static_cast<u32>(val); return;
        case 0xFFFFFF14: DVDNTL = static_cast<u32>(val); do_div64(); finish = cpu->sh2_clk + DIVIDE_CYCLES; return;
        case 0xFFFFFF18: DVDNTH = static_cast<u32>(val); return;
        case 0xFFFFFF1C: DVDNTL = static_cast<u32>(val); do_div64(); finish = cpu->sh2_clk + DIVIDE_CYCLES; return;
        default: break;
    }
    *success = false;
}

void DIVU::do_div32()
{
    i32 dividend = static_cast<i32>(DVDNT);
    i32 divisor = static_cast<i32>(DVSR);

    if (divisor != 0) {
        if (dividend == INT32_MIN && divisor == -1) {
            DVDNT = DVDNTL = static_cast<u32>(INT32_MIN);
            DVDNTH = 0;
        } else {
            DVDNT = DVDNTL = static_cast<u32>(dividend / divisor);
            DVDNTH = static_cast<u32>(dividend % divisor);
        }
    } else {
        DVDNTH = static_cast<u32>(dividend >> 29);
        if (DVCR.OVFIE)
            DVDNT = DVDNTL = static_cast<u32>((dividend << 3) | ((~dividend >> 31) & 7));
        else
            DVDNT = DVDNTL = static_cast<u32>(dividend < 0 ? INT32_MIN : INT32_MAX);
        set_ovf();
    }
}

void DIVU::do_div64()
{
    i64 dividend = (static_cast<i64>(DVDNTH) << 32) | static_cast<i64>(DVDNTL);
    i32 divisor = static_cast<i32>(DVSR);

    bool overflow = false;
    if (divisor == 0) {
        overflow = true;
    } else if (dividend == -0x80000000ll && (divisor == 1 || divisor == -1)) {
        DVDNTH = 0;
        DVDNT = DVDNTL = 0x80000000;
        return;
    } else if (dividend == INT64_MIN && divisor == -1) {
        overflow = true;
    } else {
        i64 quot = dividend / divisor;
        i32 rem = static_cast<i32>(dividend % divisor);
        bool exact_edge = ((quot == INT32_MIN && divisor > 0) ||
                           (quot == 0x80000000ll && divisor < 0)) && rem == 0;
        if (exact_edge) {
            DVDNT = DVDNTL = static_cast<u32>(static_cast<i32>(quot));
            DVDNTH = static_cast<u32>(rem);
        } else if (quot <= INT32_MIN || quot > INT32_MAX) {
            overflow = true;
        } else {
            DVDNT = DVDNTL = static_cast<u32>(static_cast<i32>(quot));
            DVDNTH = static_cast<u32>(rem);
        }
    }

    if (overflow) {
        i64 orig = dividend;
        bool Q = dividend < 0;
        bool M = divisor < 0;
        for (i32 i = 0; i < 3; i++) {
            if (Q == M) dividend -= static_cast<i64>(divisor) << 32;
            else dividend += static_cast<i64>(divisor) << 32;
            Q = dividend < 0;
            dividend = (dividend << 1) | (Q == M ? 1 : 0);
        }
        if (DVCR.OVFIE)
            DVDNT = DVDNTL = static_cast<u32>(dividend);
        else
            DVDNT = DVDNTL = (static_cast<i32>((orig >> 32) ^ divisor) < 0)
                           ? static_cast<u32>(INT32_MIN) : static_cast<u32>(INT32_MAX);
        DVDNTH = static_cast<u32>(dividend >> 32);
        set_ovf();
    }
}

}
