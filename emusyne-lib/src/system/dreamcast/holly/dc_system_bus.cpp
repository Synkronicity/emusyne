#include <cstdio>

#include "../dc_bus.h"

namespace DREAMCAST {

#if DC_DIAG
namespace HOLLY { extern u64 g_holly_irq_cnt[3][32]; }
#endif

static void delayed_raise_interrupt(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<SYSTEM_BUS *>(ptr);
    th->raise_interrupt(static_cast<HOLLY::interruptmasks>(key), 0);
}

void SYSTEM_BUS::raise_interrupt(HOLLY::interruptmasks irq_num, i64 delay)
{
    if (delay > 0) {
        i64 raise_at = static_cast<i64>(bus->master_cycles) + delay;
        u64 key = irq_num;

        bus->scheduler.add_or_run_abs(raise_at, key, this, &delayed_raise_interrupt, nullptr);
        return;
    }
#if DC_DIAG
    HOLLY::g_holly_irq_cnt[(irq_num >> 8) & 3][irq_num & 0x1F]++;
#endif
    u32 imask = 1 << (irq_num & 0xFF);
    ///G2DTNRM
    if (irq_num & 0x100) {
        if (io.SB_G2DTEXT & imask) bus->g2.dma_irq_trigger();
        if (io.SB_PDTEXT & imask) bus->holly.pvr_dma_irq_trigger();
        io.SB_ISTEXT.u |= imask;
    }
    else if (irq_num & 0x200) {
        io.SB_ISTERR.u |= imask;
    }
    else {
        if (io.SB_G2DTNRM & imask) bus->g2.dma_irq_trigger();
        if (io.SB_PDTNRM & imask) bus->holly.pvr_dma_irq_trigger();
        io.SB_ISTNRM.u |= imask;
    }
#ifdef SH4_IRQ_DBG
    printf(DBGC_BLUE "\nHOLLY RAISE INTTERUPT %s val:%08x SB_ISTNRM:%08x SB_ISTEXT:%08x cyc:%llu" DBGC_RST, irq_strings[irq_num & 0xFF], imask, io.SB_ISTNRM.u, io.SB_ISTEXT.u, sh4.clock.trace_cycles);
#endif
    recalc_interrupts();
}


void SYSTEM_BUS::eval_interrupt(HOLLY::interruptmasks irq_num, bool is_true)
{
    if (is_true) raise_interrupt(irq_num, -1);
    else lower_interrupt(irq_num);
}

void SYSTEM_BUS::lower_interrupt(HOLLY::interruptmasks irq_num)
{
    u32 imask = (1 << (irq_num & 0xFF)) ^ 0xFFFFFFFF;
    if (irq_num & 0x100) io.SB_ISTEXT.u &= imask;
    else if (irq_num & 0x200) io.SB_ISTERR.u &= imask;
    else io.SB_ISTNRM.u &= imask;
    recalc_interrupts();
}

#define NI 0b1111
    static constexpr u32 IRQ_outputs[7] = {
    NI, // no interrupt
    NI, // no interrupt
    0b1101, // level 2
    NI, // no intterupt
    0b1011, // level 4
    NI, // no interrupt
    0b1001 // level 6
};
#undef NI

void SYSTEM_BUS::recalc_interrupts() {
    u32 level2 = (io.SB_IML2NRM & io.SB_ISTNRM.u) & 0x3FFFFF;
    level2 |= (io.SB_IML2EXT.u & io.SB_ISTEXT.u);
    level2 |= (io.SB_IML2ERR.u & io.SB_ISTERR.u);

    u32 level4 = (io.SB_IML4NRM & io.SB_ISTNRM.u);
    level4 |= (io.SB_IML4EXT.u & io.SB_ISTEXT.u);
    level4 |= (io.SB_IML4ERR.u & io.SB_ISTERR.u);

    u32 level6 = (io.SB_IML6NRM & io.SB_ISTNRM.u);
    level6 |= (io.SB_IML6EXT.u & io.SB_ISTEXT.u);
    level6 |= (io.SB_IML6ERR.u & io.SB_ISTERR.u);

    u32 highest_level = 0;
    if (level2) highest_level = 2;
    if (level4) highest_level = 4;
    if (level6) highest_level = 6;

    u32 irl_code = IRQ_outputs[highest_level];
#ifdef DCDBG_HOLLY_IRQ
    printf("\nSET HOLLY IRQ OUT LEVEL TO %d", irl_code);
#endif
    bus->cpu.set_IRL(irl_code);
}

u64 SYSTEM_BUS::read(u32 addr, u8 size, bool *success) {
    switch (addr) {
        case 0x005F6800: { return io.SB_C2DSTAT; }
        case 0x005F6804: { return io.SB_C2DLEN; }
        case 0x005F6808: { return io.SB_C2DST; }
        case 0x005F6810: { return io.SB_SDSTAW; }
        case 0x005F6814: { return io.SB_SDBAAW; }
        case 0x005F6818: { return io.SB_SDWLT; }
        case 0x005F681C: { return io.SB_SDLAS; }
        case 0x005F6820: { return io.SB_SDST; }
        case 0x005F6840: { return io.SB_DBREQM; }
        case 0x005F6844: { return io.SB_BAVLWC; }
        case 0x005F6848: { return io.SB_C2DPRYC; }
        case 0x005F684C: { return io.SB_C2DMAXL; }
        case 0x005F6884: { return io.SB_LMMODE0; }
        case 0x005F6888: { return io.SB_LMMODE1; }
        case 0x005F688C: // SB_FFST: G2/AICA/SH4/TA FIFO status -- Flycast returns 0
            return 0;
        case 0x005F689C: // SB_REVISION
            return 0x0B;
        case 0x005F68A0: { return io.SB_RBSPLT; }
        case 0x005F68A4: { return io.SB_UKN5F68A4; }
        case 0x005F68AC: { return io.SB_UKN5F68AC; }
        case 0x005F6900: { return (io.SB_ISTNRM.u) | ((io.SB_ISTEXT.u > 0) << 30) | ((io.SB_ISTERR.u > 0) << 31); }
        case 0x005F6904: { return io.SB_ISTEXT.u; }
        case 0x005F6908: { return io.SB_ISTERR.u; }
        case 0x005F6910: { return io.SB_IML2NRM; }
        case 0x005F6914: { return io.SB_IML2EXT.u; }
        case 0x005F6918: { return io.SB_IML2ERR.u; }
        case 0x005F6920: { return io.SB_IML4NRM; }
        case 0x005F6924: { return io.SB_IML4EXT.u; }
        case 0x005F6928: { return io.SB_IML4ERR.u; }
        case 0x005F6930: { return io.SB_IML6NRM; }
        case 0x005F6934: { return io.SB_IML6EXT.u; }
        case 0x005F6938: { return io.SB_IML6ERR.u; }
        case 0x005F6940: { return io.SB_PDTNRM; }
        case 0x005F6944: { return io.SB_PDTEXT; }
        case 0x005F6950: { return io.SB_G2DTNRM; }
        case 0x005F6954: { return io.SB_G2DTEXT; }
    }
    *success = false;
    printf("\nBUS read bad reg %08x(%d)", addr, size);
    return 0;
}

void SYSTEM_BUS::write_C2DST(u32 val)
{
    if (io.SB_C2DST) {
        u32 dst = io.SB_C2DSTAT & 0x03FFFFE0;
        u32 addr = 0x10000000 | dst;
        u32 len = io.SB_C2DLEN;

        if ((dst & 0x01000000) == 0) {
            if ((dst & 0x00800000) == 0) {
                bus->holly.TA_FIFO_DMA(bus->cpu.dmac.channels[2].SAR, len, bus->holly.RAM, (8 * 1024 * 1024));
            }
            else {
                bus->holly.yuv_dma(bus->cpu.dmac.channels[2].SAR, len); // sec. 3.8 YUV-data converter
                bus->cpu.dmac.channels[2].SAR += len;
            }
        }
        else {
            u32 src = bus->cpu.dmac.channels[2].SAR & 0x1FFFFFE0;
            for (u32 i = 0; i < len; i += 4) {
                bus->mainbus_write<4, false>(addr + i, bus->mainbus_read<4, false>(src + i));
            }
            bus->cpu.dmac.channels[2].SAR = src + len;
            io.SB_C2DSTAT = (dst + len) & 0x03FFFFE0;
        }
        io.SB_C2DLEN = 0;
        io.SB_C2DST = 0;

        bus->cpu.dmac.channels[2].end_transfer();
        raise_interrupt(HOLLY::hirq_ch2_dma, 200);
    }

}

void SYSTEM_BUS::write_SDST(u32 val)
{
    // PVR Sort-DMA (pre-sorted translucent path; sec. 3.7). Walks a link-address table at SB_SDSTAW and feeds
    // each referenced Global-Parameter block into the TA. Each block carries its own transfer size at
    // +0x18 ("Data Size for Sort DMA", in 32-byte units) and the next link at +0x1C ("Next Address for
    // Sort DMA"); a link of 1 fetches the next table entry, 2 ends the transfer. SB_SDBAAW is the block
    // base; SB_SDWLT picks 16/32-bit table entries; SB_SDLAS picks 32-byte-unit vs byte link addressing.
    // HL submits its frame geometry through this and waits on the completion IRQ (SB_ISTNRM bit 20).
    if (!(val & 1)) return;
    auto *ram = static_cast<u8 *>(bus->RAM);
    u32 sddiv = 0;
    auto next_table_link = [&]() -> u32 {
        u32 base = io.SB_SDSTAW & 0xFFFFFF;
        u32 entry_addr = base + sddiv * (io.SB_SDWLT == 0 ? 2u : 4u);
        u32 entry = (io.SB_SDWLT == 0) ? *reinterpret_cast<u16 *>(ram + (entry_addr)) : *reinterpret_cast<u32 *>(ram + (entry_addr));
        sddiv++;
        return entry;
    };
    u32 link = next_table_link();
    for (u32 guard = 0; link != 2 && guard < 0x40000; ++guard) {
        u32 block_addr = (io.SB_SDBAAW + (io.SB_SDLAS ? (link << 5) : (link & ~31u))) & 0xFFFFFF;
        u32 size = *reinterpret_cast<u32 *>(ram + (block_addr + 0x18)); // 32-byte units
        u32 next = *reinterpret_cast<u32 *>(ram + (block_addr + 0x1C));
        if (size) bus->holly.TA_FIFO_load(block_addr, size << 5, ram);
        link = (next == 1) ? next_table_link() : next;
    }
    io.SB_SDST = 0;
    io.SB_SDSTAW += 32;
    raise_interrupt(HOLLY::hirq_sort_dma, 200);
}


void SYSTEM_BUS::write(u32 addr, u8 size, u64 val, bool *success) {
    switch (addr) {
        case 0x005F6800: { io.SB_C2DSTAT = (val & 0x03FFFFE0); /*printf("\nSB-C2DSTAT WRITE %08llx cyc:%llu", val, sh4.trace_cycles)*/ (void)0; return; }
        case 0x005F6804: { io.SB_C2DLEN = (val & 0x00FFFFE0); return; }
        case 0x005F6808: { io.SB_C2DST = (val & 1); write_C2DST(val); return; }
        case 0x005F6810: { io.SB_SDSTAW = (val & 0x07FFFFE0); return; }
        case 0x005F6814: { io.SB_SDBAAW = (val & 0x07FFFFE0); return; }
        case 0x005F6818: { io.SB_SDWLT = (val & 1); return; }
        case 0x005F681C: { io.SB_SDLAS = (val & 1); return; }
        case 0x005F6820: { io.SB_SDST = (val & 1); write_SDST(val); return; }
        case 0x005F6840: { io.SB_DBREQM = (val & 1); return; }
        case 0x005F6844: { io.SB_BAVLWC = val; return; }
        case 0x005F6848: { io.SB_C2DPRYC = val; return; }
        case 0x005F684C: { io.SB_C2DMAXL = val; return; }
        case 0x005F6884: { io.SB_LMMODE0 = (val & 1); return; }
        case 0x005F6888: { io.SB_LMMODE1 = (val & 1); return; }
        case 0x005F68A0: { io.SB_RBSPLT = (val & 0x80000000); return; }
        case 0x005F68A4: { io.SB_UKN5F68A4 = val; return; }
        case 0x005F68AC: { io.SB_UKN5F68AC = val; return; }
        case 0x005F6900: { io.SB_ISTNRM.u &= ~val; recalc_interrupts() /*; printf("\nSB_ISTNRM wrote: %08llx cyc:%llu", val, sh4.trace_cycles);*/; return; }
        case 0x005F6904: { warn_printf("\nWarning, writes to SB_ISTEXT at 0x005F6904 are not allowed!"); return; }
        case 0x005F6908: { io.SB_ISTERR.u &= ~val; recalc_interrupts() /*; printf("\nSB_ISTERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6910: { io.SB_IML2NRM = val; recalc_interrupts(); /*printf("\nSB_IML2NRM wrote: %08llu cyc: %llx", val, sh4.trace_cycles)*/ ; return; }
        case 0x005F6914: { io.SB_IML2EXT.u = val & 0x0000000F; recalc_interrupts() /*; printf("\nSB_IML2EXT write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6918: { io.SB_IML2ERR.u = val & 0x9FFFFFFF; recalc_interrupts() /*; printf("\nSB_IML2ERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6920: { io.SB_IML4NRM = val; recalc_interrupts(); /*printf("\nSB_IML4NRM wrote: %08llx cyc: %llu", val, sh4.trace_cycles)*/ ; return; }
        case 0x005F6924: { io.SB_IML4EXT.u = val & 0x0000000F; recalc_interrupts() /*; printf("\nSB_IML4EXT write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6928: { io.SB_IML4ERR.u = val & 0x9FFFFFFF; recalc_interrupts() /*; printf("\nSB_IML4ERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6930: { io.SB_IML6NRM = val; recalc_interrupts(); /*printf("\nSB_IML6NRM wrote: %08llx cyc: %llu", val, sh4.trace_cycles)*/ ; return; }
        case 0x005F6934: { io.SB_IML6EXT.u = val & 0x0000000F; recalc_interrupts() /*; printf("\nSB_IML6EXT write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6938: { io.SB_IML6ERR.u = val & 0x9FFFFFFF; recalc_interrupts() /*; printf("\nSB_IML6ERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6940: { io.SB_PDTNRM = val & 0b111111'11111111'11111111; return; }
        case 0x005F6944: { io.SB_PDTEXT = val & 0b1111; return; }
        case 0x005F6950: { io.SB_G2DTNRM = val & 0b111111'11111111'11111111; return; }
        case 0x005F6954: { io.SB_G2DTEXT = val & 0b1111; return; }
    }

    *success = false;
    printf("\nBUS write bad reg %08x(%d): %08llx", addr, size, val);
}

}
