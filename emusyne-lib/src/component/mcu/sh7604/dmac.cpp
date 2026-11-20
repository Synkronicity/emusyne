#include "sh7604.h"

namespace SH7604 {

static constexpr u32 TS_UNIT[4] = {1, 2, 4, 16};

void DMAC::reset()
{
    DMAOR.u = 0;
    for (u32 i = 0; i < 2; i++) {
        channels[i].dmac = this;
        channels[i].num = i;
        channels[i].SAR = 0;
        channels[i].DAR = 0;
        channels[i].TCR = 0;
        channels[i].CHCR.u = 0;
    }
}

bool DMAC_CHANNEL::ready() const
{
    return CHCR.DE && !CHCR.TE && dmac->DMAOR.DME && !dmac->DMAOR.NMIF && !dmac->DMAOR.AE;
}

void DMAC_CHANNEL::transfer_units(u32 units)
{
    u32 unit = TS_UNIT[CHCR.TS];
    u32 count = TCR & 0xFFFFFF;
    if (units > count) units = count;

    if (unit == 16) {
        u32 blocks = units / 4;
        for (u32 b = 0; b < blocks; b++) {
            for (u32 j = 0; j < 4; j++) {
                bool ok = true;
                u64 data = dmac->bus_read(dmac->bus_ptr, SAR + j * 4, 4, &ok);
                dmac->bus_write(dmac->bus_ptr, DAR + j * 4, 4, data, &ok);
            }
            SAR += 16;
            if (CHCR.DM == 1) DAR += 16;
            else if (CHCR.DM == 2) DAR -= 16;
            count -= 4;
        }
    } else {
        u8 bus_sz = static_cast<u8>(unit);
        for (u32 i = 0; i < units; i++) {
            bool ok = true;
            u64 data = dmac->bus_read(dmac->bus_ptr, SAR, bus_sz, &ok);
            dmac->bus_write(dmac->bus_ptr, DAR, bus_sz, data, &ok);
            if (CHCR.SM == 1) SAR += unit;
            else if (CHCR.SM == 2) SAR -= unit;
            if (CHCR.DM == 1) DAR += unit;
            else if (CHCR.DM == 2) DAR -= unit;
            count--;
        }
    }

    TCR = (TCR & ~0xFFFFFF) | (count & 0xFFFFFF);
    if (count == 0) {
        CHCR.TE = 1;
        if (CHCR.IE) {
            auto src = static_cast<IRQ_SOURCES>(IRQ_dmac_dmte0 + static_cast<i32>(num));
            dmac->cpu->interrupt_pend(src, 1);
        }
    }
}

void DMAC_CHANNEL::try_transfer()
{
    if (!ready()) return;
    if (CHCR.AR) transfer_units(TCR & 0xFFFFFF);
}

void DMAC_CHANNEL::dreq(u32 units)
{
    if (!ready() || CHCR.AR) return;
    transfer_units(units);
}

u64 DMAC::read(u32 addr, u8, bool *success) const
{
    switch (addr) {
        case 0xFFFFFF80: return channels[0].SAR;
        case 0xFFFFFF84: return channels[0].DAR;
        case 0xFFFFFF88: return channels[0].TCR;
        case 0xFFFFFF8C: return channels[0].CHCR.u;
        case 0xFFFFFF90: return channels[1].SAR;
        case 0xFFFFFF94: return channels[1].DAR;
        case 0xFFFFFF98: return channels[1].TCR;
        case 0xFFFFFF9C: return channels[1].CHCR.u;
        case 0xFFFFFFB0: return DMAOR.u;
        default: break;
    }
    *success = false;
    return 0;
}

void DMAC::write(u32 addr, u8, u64 val, bool *success)
{
    switch (addr) {
        case 0xFFFFFF80: channels[0].SAR = static_cast<u32>(val); return;
        case 0xFFFFFF84: channels[0].DAR = static_cast<u32>(val); return;
        case 0xFFFFFF88: channels[0].TCR = static_cast<u32>(val) & 0xFFFFFF; return;
        case 0xFFFFFF8C: {
            auto &ch = channels[0];
            u32 prev = ch.CHCR.DE, te = ch.CHCR.TE;
            ch.CHCR.u = static_cast<u32>(val);
            ch.CHCR.TE &= te;
            if (!prev && ch.CHCR.DE) ch.try_transfer();
            return;
        }
        case 0xFFFFFF90: channels[1].SAR = static_cast<u32>(val); return;
        case 0xFFFFFF94: channels[1].DAR = static_cast<u32>(val); return;
        case 0xFFFFFF98: channels[1].TCR = static_cast<u32>(val) & 0xFFFFFF; return;
        case 0xFFFFFF9C: {
            auto &ch = channels[1];
            u32 prev = ch.CHCR.DE, te = ch.CHCR.TE;
            ch.CHCR.u = static_cast<u32>(val);
            ch.CHCR.TE &= te;
            if (!prev && ch.CHCR.DE) ch.try_transfer();
            return;
        }
        case 0xFFFFFFB0: {
            u32 v = static_cast<u32>(val);
            DMAOR.DME = v & 1;
            DMAOR.NMIF &= (v >> 1) & 1;
            DMAOR.AE &= (v >> 2) & 1;
            if (DMAOR.DME) {
                for (auto &ch : channels) ch.try_transfer();
            }
            return;
        }
        default: break;
    }
    *success = false;
}

}
