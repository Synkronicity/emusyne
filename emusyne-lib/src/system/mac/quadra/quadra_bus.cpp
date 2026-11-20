#include "quadra_bus.h"
#include "quadra_timing.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_session.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macquadra {

static inline u16 mem_read16(const u8 *mem, u32 mask, u32 off, u8 uds, u8 lds)
{
    if (off & 1) {
        if (!(uds && lds)) return mem[off];
        return static_cast<u16>((mem[off] << 8) | mem[(off + 1) & mask]);
    }
    return static_cast<u16>((mem[off] << 8) | mem[off | 1]);
}

static inline void mem_write16(u8 *mem, u32 mask, u32 off, u16 val, u8 uds, u8 lds)
{
    if (off & 1) {
        if (uds && lds) {
            mem[off] = static_cast<u8>(val >> 8);
            mem[(off + 1) & mask] = static_cast<u8>(val);
        } else if (lds) {
            mem[off] = static_cast<u8>(val);
        }
        return;
    }
    if (uds) mem[off] = static_cast<u8>(val >> 8);
    if (lds) mem[off | 1] = static_cast<u8>(val);
}

void core::apply_absolute_mouse()
{
    i32 x{};
    i32 y{};
    if (overlay || !adb.mouse_device.absolute_position(x, y)) return;

    static constexpr u32 mtemp_y = 0x0828;
    static constexpr u32 mtemp_x = 0x082A;
    static constexpr u32 rawmouse_y = 0x082C;
    static constexpr u32 rawmouse_x = 0x082E;
    static constexpr u32 crsrnew = 0x08CE;
    const u32 mask = static_cast<u32>(RAM.size()) - 1;

    if (!mouse_io.ready) {
        if (mem_read16(RAM.data(), mask, rawmouse_x, 1, 1) != 15 ||
            mem_read16(RAM.data(), mask, rawmouse_y, 1, 1) != 15)
            return;
        mouse_io.ready = true;
    }

    const i32 width = dafb.fb_width ? static_cast<i32>(dafb.fb_width) : 640;
    const i32 height = dafb.fb_height ? static_cast<i32>(dafb.fb_height) : 480;
    x = std::clamp(x, 0, width - 1);
    y = std::clamp(y, 0, height - 1);
    if (mouse_io.applied && x == mouse_io.last_x && y == mouse_io.last_y) return;
    mouse_io.applied = true;
    mouse_io.last_x = x;
    mouse_io.last_y = y;

    mem_write16(RAM.data(), mask, mtemp_x, static_cast<u16>(x), 1, 1);
    mem_write16(RAM.data(), mask, mtemp_y, static_cast<u16>(y), 1, 1);
    mem_write16(RAM.data(), mask, rawmouse_x, static_cast<u16>(x), 1, 1);
    mem_write16(RAM.data(), mask, rawmouse_y, static_cast<u16>(y), 1, 1);
    mem_write16(RAM.data(), mask, crsrnew, 1 << 8, 1, 0);
}

u16 core::bus_read16(u32 addr, u8 fc, bool has_effect, u8 uds, u8 lds)
{
    // ROM window: also the overlay's off-switch.
    if ((addr & 0xF0000000) == 0x40000000) {
        if (overlay && has_effect) {
            overlay = false;
        }
        const u32 rmask = static_cast<u32>(ROM.size()) - 1;
        return mem_read16(ROM.data(), rmask, addr & rmask, uds, lds);
    }

    if (addr < 0x40000000) {
        if (overlay) {
            const u32 rmask = static_cast<u32>(ROM.size()) - 1;
            return mem_read16(ROM.data(), rmask, addr & rmask, uds, lds);
        }
        if (addr < ram_limit) return mem_read16(RAM.data(), static_cast<u32>(RAM.size()) - 1, addr, uds, lds);
        // Past physical RAM: open bus, NOT a bus error; unpopulated DRAM banks have no
        // bus-error circuit; the ROM sizes memory by pattern/alias detection.
        return 0;
    }

    if ((addr & 0xFF000000) == 0x50000000) return io_read16(addr & 0x3FFFF, has_effect, uds, lds);

    if (addr >= 0xF9000000 && addr <= 0xF91FFFFF) {
        const u32 vmask = static_cast<u32>(VRAM.size()) - 1;
        return mem_read16(VRAM.data(), vmask, (addr - 0xF9000000) & vmask, uds, lds);
    }
    if (addr >= 0xF9800000 && addr <= 0xF98003FF) {
        const u32 r = addr & 0x3FC;
        u32 v;
        if (r >= 0x100 && r <= 0x1FC) v = dafb_swatch_read(r - 0x100, has_effect);
        else if (r == 0x1C) v = 1; // inverse monitor sense: 13" 640x480 (sense 6 ^ 7)
        else if (r == 0x24) {
            // TurboSCSI 539x #1 status. Bit 9 = SCSI DREQ; the rest are fixed interface-status
            // bits: the low bits are the constant 0x1EC. System 7.5 reads the register, sees a
            // dead 0x0000, concludes the blind/DMA path is unavailable and falls back to
            // one-byte-per-TRANSFER-INFO PIO.
            v = 0x1ECu | (scsi.dma_ready() ? 0x200u : 0);
        }
        else if (r == 0x2C) v = 1u << 9; // test/version: discrete DAFB (version 1)
        else v = dafb.regs[r >> 2];
        return static_cast<u16>((addr & 2) ? v : (v >> 16));
    }

    // Unmapped physical address: the 68040 takes a bus error. System 7's startup slot/device
    // probes rely on this to conclude "nothing there" -- e.g. the reads at 0x51001c00 / 0x58000000
    // while the "Mac OS Starting up..." bar loads. Returning open-bus junk instead left the probe
    // believing a device was present and spinning for it (the pre-Finder hang). Past-RAM open bus
    // is handled above (unpopulated DRAM is NOT a bus error); this is the genuinely-decoded-to-
    // nothing case.
    // Unmapped: open bus (return junk), matching MAME's Quadra -- its 68040 does not bus-error on
    // unmapped access either, so the OS's startup probes at 0x51001c00 / 0x58000000 read junk and
    // move on. (The pre-Finder hang is elsewhere; keep this open-bus.)
    return 0;
}

void core::bus_write16(u32 addr, u16 val, u8 uds, u8 lds)
{
    if (addr < 0x40000000) {
        if (!overlay && addr < ram_limit) {
            // A .b write drives the value on both halves of the data bus but asserts only one
            // select; the ROM's RAM lane test not.b's single bytes and checks the pattern after.
            mem_write16(RAM.data(), static_cast<u32>(RAM.size()) - 1, addr, val, uds, lds);
            return;
        }
        if (overlay) return; // ROM-as-RAM writes: dropped, like the real overlay
        return; // past physical RAM: open bus, write dropped
    }
    if ((addr & 0xF0000000) == 0x40000000) return; // ROM writes: ignored

    if ((addr & 0xFF000000) == 0x50000000) { io_write16(addr & 0x3FFFF, val, uds, lds); return; }

    if (addr >= 0xF9000000 && addr <= 0xF91FFFFF) {
        const u32 vmask = static_cast<u32>(VRAM.size()) - 1;
        mem_write16(VRAM.data(), vmask, (addr - 0xF9000000) & vmask, val, uds, lds);
        return;
    }
    if (addr >= 0xF9800000 && addr <= 0xF98003FF) {
        const u32 r = (addr >> 2) & 0xFF;
        if (addr & 2) dafb.regs[r] = (dafb.regs[r] & 0xFFFF0000) | val;
        else dafb.regs[r] = (dafb.regs[r] & 0x0000FFFF) | (static_cast<u32>(val) << 16);
        // DAFB registers act on the full longword; the ROM/OS writes these as .l, high half then
        // low half. Swatch at +0x100; framebuffer base/stride at +0x00 and the AC842 RAMDAC,
        // depth + CLUT, at +0x200 drive the monitor scanout.
        const u32 byter = addr & 0x3FC;
        if (addr & 2) {
            if (byter >= 0x100 && byter <= 0x1FC) dafb_swatch_write(byter - 0x100, dafb.regs[r]);
            else if (byter < 0x100 || (byter >= 0x200 && byter <= 0x2FC)) dafb_reg_write(byter, dafb.regs[r]);
        }
        return;
    }

 // unmapped write: open bus
}

// IO space, 256KB decode. The VIAs sit on the upper byte of the 16-bit bus with their
// register select on address bits 12-9 (0x200 stride, same wiring as the classic Macs).
u16 core::io_read16(u32 offset, bool has_effect, u8 uds, u8 lds)
{
    const u32 block = offset & 0x3E000;
    switch (block) {
        case 0x00000: { // VIA1: port A = machine ID (0xC1 = Quadra 700); port B = RTC/ADB
            via1.pins.PRA_in = 0xC1;
            // PB3 is the ADB transceiver's interrupt, active low; PB0 is the RTC data line, which
            // the chip always drives with its data_out latch: 0 when idle, NOT pulled high.
            // Presenting 1 when idle put a spurious set bit into the ROM's hardware-info word and
            // mis-identified the machine.
            via1.pins.PRB_in = static_cast<u8>((adb.irq ? 0x00 : 0x08) | (rtc.data_out & 1));
            return static_cast<u16>(via1.read((offset >> 9) & 15, 0, has_effect)) << 8;
        }
        case 0x02000: // VIA2: port A = 0x80|slot IRQ state (active low); port B = no NuBus error
            via2.pins.PRA_in = static_cast<u8>(0x80 | nubus_irq_state);
            via2.pins.PRB_in = 0xCF;
            // VIA2's 8 data pins hang off the BOTTOM byte lane of the 040's 32-bit bus (D0-7),
            // unlike VIA1, top lane. The ROM reads VIA2 at odd byte addresses, +3/+$13, e.g. the
            // level-2 IRQ dispatcher's `and.b $1a03(a1),d0`.
            { const u16 v = via2.read((offset >> 9) & 15, 0, has_effect);
              return static_cast<u16>((v << 8) | v); }
        case 0x08000: // board ID / ethernet MAC PROM
            return 0;
        case 0x0A000: // SONIC DP83932 Ethernet controller
            return 0; // System 7 .ENET driver's reset/command-register poll sees "command done"
        case 0x0C000: { // SCC: control ports at +0/+2 (chan B/A); data ports at +4/+6.
            const u32 r = (offset >> 1) & 3; // 0=B ctrl, 1=A ctrl, 2=B data, 3=A data
            if (r < 2) return static_cast<u16>(scc_ctrl_read(r)) << 8;
            return static_cast<u16>(scc_data_read(r & 1)) << 8;
        }
        case 0x0E000: {
            // This 0x2000 block holds TWO devices: the Orwell memory controller at +0xE000
            // and TurboSCSI at +0xF000, register file offset>>4; DAFB's pseudo-DMA window
            // just above at +0xF100.
            const u32 sub = offset & 0x1FFF;
            if (sub < 0x1000) return 0;
            if (sub >= 0x1100 && sub < 0x1200) { // pseudo-DMA window: 16-bit, TWO bytes
                if (!has_effect) return 0;
                if (uds && lds) {
                    const u8 hi = scsi.dma_read();
                    const u8 lo = scsi.dma_read();
                    return static_cast<u16>((hi << 8) | lo);
                }
                const u8 b = scsi.dma_read();
                return uds ? static_cast<u16>(b) << 8 : b;
            }
            const u8 v = scsi.read((sub & 0xFF) >> 4, has_effect);
            return static_cast<u16>(v) << 8;
        }
        case 0x14000: return easc_read16(offset, has_effect);
        case 0x1E000: // SWIM
            return static_cast<u16>(swim_access((offset >> 9) & 0xF, 0, false, has_effect)) << 8;
        default:
            return 0;
    }
}

void core::io_write16(u32 offset, u16 val, u8 uds, u8 lds)
{
    const u32 block = offset & 0x3E000;
    switch (block) {
        case 0x00000: {
            const u32 r = (offset >> 9) & 15;
            via1.write(r, static_cast<u8>(val >> 8));
            if (r == 0) {
                const u8 pb = static_cast<u8>(val >> 8);
                rtc_port_write(pb, via1.regs.DDRB); // PB0-2: RTC serial lines
                adb.set_state(static_cast<u8>((pb >> 4) & 3)); // PB4/PB5: ADB state
            } else if (r == 1 || r == 15) {
                // VIA1 port A bit5 = Sony drive head/side select, PA5, same as the classic Mac.
                iwm.write_HEADSEL(static_cast<u8>((val >> 8) >> 5) & 1);
            } else if (r == 10) {
                // loading the shift register is what starts a send
            }
            field_interrupts();
            return;
        }
        case 0x02000: // VIA2 lives on the bottom byte lane
            // its data on the low half for an odd address, the high half for an even one.
            via2.write((offset >> 9) & 15, static_cast<u8>((offset & 1) ? val : (val >> 8)));
            field_interrupts(); return;
        case 0x14000: easc_write16(offset, val, uds, lds); return;
        case 0x1E000: // SWIM
            swim_access((offset >> 9) & 0xF, static_cast<u8>(val >> 8), true, true);
            return;
        case 0x0E000: { // Orwell at +0xE000, TurboSCSI at +0xF000
            const u32 sub = offset & 0x1FFF;
            if (sub < 0x1000) return;
            if (sub >= 0x1100 && sub < 0x1200) {
                // 16-bit pseudo-DMA: one bus write carries TWO bytes, e.g. System 7's driver sends
                // a 6-byte CDB as 4 FIFO bytes + the last 2 via one 16-bit DMA write, TC=2.
                if (uds) { scsi.dma_write(static_cast<u8>(val >> 8)); }
                if (lds) { scsi.dma_write(static_cast<u8>(val & 0xFF)); }
            }
            else {
                scsi.write((sub & 0xFF) >> 4, static_cast<u8>(val >> 8));
            }
            return;
        }
        case 0x0C000: { // SCC
            const u32 r = (offset >> 1) & 3;
            if (r < 2) scc_ctrl_write(r, static_cast<u8>(val >> 8));
            else scc_data_write(r & 1, static_cast<u8>(val >> 8));
            return;
        }
        case 0x08000:
        case 0x0A000: // SONIC Ethernet
            return;
        default:
            return;
    }
}


} // namespace macquadra
