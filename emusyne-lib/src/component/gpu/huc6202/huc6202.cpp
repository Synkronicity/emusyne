#include "component/gpu/huc6270/huc6270.h"
#include "huc6202.h"

namespace HUC6202 {

void chip::reset()
{
    for (auto &w : io.win) { w.vdc0_en = 1; w.vdc1_en = 0; w.priority = 0; }
    io.window[0] = io.window[1] = 0;
    io.select = 0;
}

u8 chip::read(u32 addr, u8 old, bool has_effect)
{
    addr &= 0x1F;
    if (addr < 0x08) return vdc0->read(addr, old, has_effect);
    if (addr >= 0x10 && addr < 0x18) return vdc1->read(addr, old, has_effect);
    if (addr >= 0x18) return 0xFF;
    switch (addr) {
        case 0x08:
            return io.win[0].vdc0_en | (io.win[0].vdc1_en << 1) | (io.win[0].priority << 2)
                 | (io.win[1].vdc0_en << 4) | (io.win[1].vdc1_en << 5) | (io.win[1].priority << 6);
        case 0x09:
            return io.win[2].vdc0_en | (io.win[2].vdc1_en << 1) | (io.win[2].priority << 2)
                 | (io.win[3].vdc0_en << 4) | (io.win[3].vdc1_en << 5) | (io.win[3].priority << 6);
        case 0x0A: return io.window[0] & 0xFF;
        case 0x0B: return (io.window[0] >> 8) & 3;
        case 0x0C: return io.window[1] & 0xFF;
        case 0x0D: return (io.window[1] >> 8) & 3;
    }
    return 0;
}

template<bool do_debug>
void chip::write(u32 addr, u8 val)
{
    addr &= 0x1F;
    if (addr < 0x08) { vdc0->write<do_debug>(addr, val); return; }
    if (addr >= 0x10 && addr < 0x18) { vdc1->write<do_debug>(addr, val); return; }
    if (addr >= 0x18) return;
    switch (addr) {
        case 0x08:
            io.win[0].vdc0_en = val & 1; io.win[0].vdc1_en = (val >> 1) & 1; io.win[0].priority = (val >> 2) & 3;
            io.win[1].vdc0_en = (val >> 4) & 1; io.win[1].vdc1_en = (val >> 5) & 1; io.win[1].priority = (val >> 6) & 3;
            return;
        case 0x09:
            io.win[2].vdc0_en = val & 1; io.win[2].vdc1_en = (val >> 1) & 1; io.win[2].priority = (val >> 2) & 3;
            io.win[3].vdc0_en = (val >> 4) & 1; io.win[3].vdc1_en = (val >> 5) & 1; io.win[3].priority = (val >> 6) & 3;
            return;
        case 0x0A: io.window[0] = (io.window[0] & 0x300) | val; return;
        case 0x0B: io.window[0] = (io.window[0] & 0x0FF) | ((val & 3) << 8); return;
        case 0x0C: io.window[1] = (io.window[1] & 0x300) | val; return;
        case 0x0D: io.window[1] = (io.window[1] & 0x0FF) | ((val & 3) << 8); return;
        case 0x0E: io.select = val & 1; return;
        case 0x0F: return;
    }
}

template<bool do_debug>
void chip::store(u32 port, u8 val)
{
    if (io.select) vdc1->write<do_debug>(port, val);
    else vdc0->write<do_debug>(port, val);
}

template void chip::write<false>(u32 addr, u8 val);
template void chip::write<true>(u32 addr, u8 val);
template void chip::store<false>(u32 port, u8 val);
template void chip::store<true>(u32 port, u8 val);

u32 chip::mix(u32 dot)
{
    u32 b0 = vdc0->regs.px_out;
    u32 b1 = vdc1->regs.px_out;

    bool w0 = io.window[0] >= 64 && (io.window[0] - 64) >= (dot >> 1);
    bool w1 = io.window[1] >= 64 && (io.window[1] - 64) >= (dot >> 1);
    u32 mode = (!w0) | ((!w1) << 1);

    bool en0 = io.win[mode].vdc0_en && (b0 & 0x0F);
    bool en1 = io.win[mode].vdc1_en && (b1 & 0x0F);
    u32 src0 = (b0 >> 8) & 1;
    u32 src1 = (b1 >> 8) & 1;

    switch (io.win[mode].priority) {
        case 1:
            if (en0 && src0) return b0;
            if (en1 && src1) return b1;
            if (en0) return b0;
            if (en1) return b1;
            break;
        case 2:
            if (en0 && !src0) return b0;
            if (en1 && src1) return b1;
            if (en1) return b1;
            if (en0) return b0;
            break;
        default:
            if (en0) return b0;
            if (en1) return b1;
            break;
    }
    return 0;
}

}
