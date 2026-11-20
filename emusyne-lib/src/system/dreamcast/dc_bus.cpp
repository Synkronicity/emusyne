#include <chrono>

#include "helpers/multisize_memaccess.h"
#include "dc_bus.h"
#include "dc_fastmem.h"
#include "dc_debugger.h"


namespace DREAMCAST {

[[maybe_unused]] static inline u64 dbg_now_ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()) .count());
}

// Per-block host-ns timing in run_block feeds only the cpu frame-timing breakdown. It reads the
// host clock TWICE per block, and the scheduler caps blocks at max_block_size=300 cycles -> ~22k clock
// reads/frame. ~3% on macOS but can ~2x the frame on Windows, where
// std::chrono::steady_clock -> QueryPerformanceCounter + a ticks->ns 64-bit divide is far costlier
// taxed the very benchmark it fed). OFF by default; flip to 1 only when you want the subsystem split.
#ifndef DC_SUBSYS_TIMING
#define DC_SUBSYS_TIMING 0
#endif

template<u8 sz, bool do_debug>
static u64 cpu_read(void *ptr, u32 addr) {
    auto *th = static_cast<core *>(ptr);
    return th->mainbus_read<sz, do_debug>(addr);
}

template<u8 sz, bool do_debug>
static void cpu_write(void *ptr, u32 addr, u64 val) {
    auto *th = static_cast<core *>(ptr);
    th->mainbus_write<sz, do_debug>(addr, val);
}

template<bool do_debug>
static u32 cpu_fetch_ins(void *ptr, u32 addr) {
    return cpu_read<2, do_debug>(ptr, addr);
}

static void dc_sq_flush_ram(void *ptr, u32 naddr, const u8 *sq) {
    auto *th = static_cast<core *>(ptr);
    SH4::sh4_ram_wr(th->RAM, naddr & 0xFF'FFFF, sq, 32);
    if (th->cpu.cached_mode) th->cpu.dma_wrote_code(naddr & 0xFF'FFFF, 32);
}
static void dc_sq_flush_pvr(void *ptr, u32 naddr, const u8 *sq) {
    auto *th = static_cast<core *>(ptr);
    if ((naddr & 0x01FF'FFE0) < 0x0080'0000) {
        th->holly.ta_fifo_burst32(sq);
        return;
    }
    for (u32 i = 0; i < 8; i++)
        th->mainbus_write<4, false>(naddr + (i << 2), *reinterpret_cast<const u32 *>(sq + (i << 2)));
}
static bool dc_sq_flush_phys(void *ptr, u32 naddr, const u8 *sq) {
    auto *th = static_cast<core *>(ptr);
    u32 addr = naddr & 0x1FFF'FFFF;
    if (static_cast<u32>(addr - 0x0C00'0000u) < 0x0400'0000u) {
        SH4::sh4_ram_wr(th->RAM, addr & 0xFF'FFFF, sq, 32); // 16MB main RAM, mirrored across 0x0C-0x0F
        if (th->cpu.cached_mode) th->cpu.dma_wrote_code(addr & 0xFF'FFFF, 32);
        return true;
    }
    if (static_cast<u32>(addr - 0x1000'0000u) < 0x0400'0000u) {
        dc_sq_flush_pvr(ptr, addr, sq);
        return true;
    }
    return false;
}
static void dc_sq_select(void *ptr, u8 sq, u32 qacr) {
    auto *th = static_cast<core *>(ptr);
    u32 area = qacr >> 2; // naddr[28:26]: 3 = RAM, 4 = PVR; else generic
    th->cpu.sq_flush[sq] = area == 3 ? &dc_sq_flush_ram
                         : area == 4                  ? &dc_sq_flush_pvr
                                     : nullptr;
}

void core::pause_cpu_for(u32 num) {
    cpu_pause_cycles += num;
}

template<bool do_debug>
static void sch_run_block(void *bound_ptr, u64 num, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<core *>(bound_ptr);
    th->run_block<do_debug>(num);
}

template<bool do_debug>
void core::run_block(u64 num) {
    i32 n = static_cast<i32>(num);
    n -= cpu_pause_cycles;
    cpu_pause_cycles = 0;
    cpu.elfs = &elf_symbols;
    cpu.regs.FPSCR_update(0, 0); // re-assert the SH4 rounding mode each run slice: the host FPCR is a
    // (Over/underclock now scales the SH4 timing charge directly -- see core::clk_charge / sh4_clock_pct --
    //  which works in both directions; the old <1.0-only instruction-skip that assumed IPC=1.0 is gone.)
    // DIAG: count REAL SH4 cycles advanced. The cached loop now runs to scheduler.next_event_tc
    // passed `n` budget), so `n` no longer equals work done -- measure the master_cycles delta around the run
    //.
    u64 mc0 = master_cycles;
#if DC_SUBSYS_TIMING
    u64 _t0 = dbg_now_ns();
#endif
    if constexpr (!do_debug) {
        if (cpu.cached_mode) {
            dbg_run_cached += static_cast<u64>(n); cpu.run_cycles_cached(n);
            dbg_sh4_executed += master_cycles - mc0;
#if DC_SUBSYS_TIMING
            dbg_t_sh4 += dbg_now_ns() - _t0;
#endif
            return;
        }
    }
    dbg_run_slow += static_cast<u64>(n);
    cpu.run_cycles<do_debug>(n);
    dbg_sh4_executed += master_cycles - mc0;
#if DC_SUBSYS_TIMING
    dbg_t_sh4 += dbg_now_ns() - _t0;
#endif
}
template void core::run_block<false>(u64 num);
template void core::run_block<true>(u64 num);

static u32 read_trace_cpu(void *ptr, u32 addr, u8 sz)
{
    auto *th = static_cast<core *>(ptr);
    switch (sz) {
        case 1: return th->mainbus_read<1, false>(addr);
        case 2: return th->mainbus_read<2, false>(addr);
        case 4: return th->mainbus_read<4, false>(addr);
        case 8: return th->mainbus_read<8, false>(addr);
    }
    NOGOHERE;
}

u64 core::read_flash(u32 addr, u8 sz) {
    //*success = true;
    u32 full_addr = addr;
    addr &= 0x1FFFF;
    u8 *m = flash_mem ? flash_mem : flash.buf.ptr;
    u64 v = cR[sz](m, addr);

    // The factory partition's region/language/broadcast bytes are overridden by settings. Patch them
    // into the result for ANY access size: the boot ROM reads the region as a 4-byte access at 0x1A000,
    // so a byte-only override is missed and it would see the factory value
    // for an import disc). Mirrors Flycast writing these into the flash image.
    auto patch = [&](u32 ra, u8 byte) {
        if (ra >= addr && ra < addr + sz) {
            u32 shift = (ra - addr) * 8;
            v = (v & ~(static_cast<u64>(0xFF) << shift)) | (static_cast<u64>(byte) << shift);
        }
    };
    if (settings.region <= 2) { patch(0x1A002, '0' + settings.region); patch(0x1A0A2, '0' + settings.region); }
    if (settings.language <= 5) { patch(0x1A003, '0' + settings.language); patch(0x1A0A3, '0' + settings.language); }
    if (settings.broadcast <= 3) { patch(0x1A004, '0' + settings.broadcast); patch(0x1A0A4, '0' + settings.broadcast); }
    return v;
}

void core::ensure_flash_bound() {
    persistent_store &ps = pios.flash.nvram.store;
    if (ps.ready_to_use && ps.data) flash_mem = static_cast<u8 *>(ps.data);
}

// DC flash block CRC (CCITT-ish, over the first 62 bytes of a 64-byte block). From Flycast.
static u16 dc_flash_crc(const u8 *buf) {
    i32 n = 0xFFFF;
    for (i32 i = 0; i < 62; i++) {
        n ^= (buf[i] << 8);
        for (i32 c = 0; c < 8; c++) n = (n & 0x8000) ? ((n << 1) ^ 4129) : (n << 1);
    }
    return static_cast<u16>(~n & 0xFFFF);
}

// Ensure the flash USER partition (0x1C000, 16KB) holds a valid syscfg block with autostart=1 and
// the current RTC time, so the BIOS treats the console as configured and skips the Set Date/Time
// setup (it would otherwise overwrite the RTC). Mirrors Flycast fixUpDCFlash / WriteBlock. The USER
// partition is block-allocated: block0 = "KATANA_FLASH____" header, blocks 1..254 = data, block255
// = allocation bitmap. We write the syscfg as data block 1. Runs once, after the store is bound and
// the RTC is seeded; persists via the store (dirty), so later boots find it already valid.
void core::fixup_flash() {
    u8 *m = flash_mem ? flash_mem : flash.buf.ptr;
    if (!m) return;
    constexpr u32 OFF = 0x1C000, SZ = 0x4000, BLK = 0x40, BITMAP = 255;
    // Overwrite unconditionally: the syscfg's "last set time" must equal the RTC we seeded, or the
    // BIOS treats the clock as un-set and runs Set Date/Time
    // ~year 2000). Rewriting it every boot with time = current RTC is what Flycast does.
    memset(m + OFF, 0xFF, SZ); // erase USER partition
    memcpy(m + OFF, "KATANA_FLASH____", 16); // block 0: partition header
    m[OFF + 16] = 2; // part_id = FLASH_PT_USER
    m[OFF + 17] = 0; // version

    u8 blk[BLK];
    memset(blk, 0xFF, sizeof(blk));
    u32 now = rtc_base; // absolute wall-clock base
    blk[0] = 0x05; blk[1] = 0x00; // block_id = SYSCFG
    blk[2] = now & 0xFF; blk[3] = (now >> 8) & 0xFF; // time_lo
    blk[4] = (now >> 16) & 0xFF; blk[5] = (now >> 24) & 0xFF; // time_hi
    blk[6] = 0; // time_zone
    blk[7] = (settings.language <= 5) ? static_cast<u8>(settings.language) : 1; // BIOS UI language
    blk[8] = 1; // audio: 0 = mono, 1 = stereo (KOS flashrom syscfg). Hardware default is stereo;
                // this block is rewritten every boot, so 0 here forced every syscfg-honoring game to mono.
    blk[9] = 1; // autostart -> BIOS boots the disc without the menu
    u16 crc = dc_flash_crc(blk);
    blk[62] = crc & 0xFF; blk[63] = (crc >> 8) & 0xFF;
    memcpy(m + OFF + 1 * BLK, blk, BLK); // data block 1 = syscfg

    u8 *bm = m + OFF + BITMAP * BLK; // block 255: allocation bitmap
    memset(bm, 0xFF, BLK);
    bm[0] = 0x7F; // mark phys block 1 allocated (clear bit 0x80)

    pios.flash.nvram.store.dirty = true;
}

// AMD/JEDEC flash write command FSM (ported from reicast DCFlashChip). The BIOS uses this to save
// system settings (date/time, language) into the flash; without it the settings-save hit the
// unmapped-write breakpoint. Program ANDs (flash only clears bits); erase fills 0xFF. 16KB sectors.
void core::write_flash(u32 addr, u8 val) {
    u8 *m = flash_mem ? flash_mem : flash.buf.ptr;
    if (!m) return;
    addr &= 0x1FFFF;
    u8 v = val & 0xFF;
    auto set_dirty = [&] { pios.flash.nvram.store.dirty = true; };
    switch (flash.state) {
        case 0: // normal
            if (v == 0xF0 || v == 0xFF) flash.state = 0; // reset
            else if (v == 0xAA && ((addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) flash.state = 1;
            break;
        case 1: // got AA
            if (v == 0x55 && ((addr & 0xFFFF) == 0x2AAA || (addr & 0xFFF) == 0x2AA || (addr & 0xFFF) == 0x555)) flash.state = 2;
            else flash.state = 0;
            break;
        case 2: // got AA,55 -> command
            if (v == 0xA0 && ((addr & 0xFFFF) == 0x5555 || (addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) flash.state = 3; // byte program
            else if (v == 0x80 && ((addr & 0xFFFF) == 0x5555 || (addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) flash.state = 4; // erase setup
            else flash.state = 0;
            break;
        case 3: // byte program
            m[addr] &= v;
            set_dirty();
            flash.state = 0;
            break;
        case 4: // erase: got 80, expect AA
            if (v == 0xAA && ((addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) flash.state = 5;
            else flash.state = 0;
            break;
        case 5: // erase: got 80,AA, expect 55
            if (v == 0x55 && ((addr & 0xFFFF) == 0x2AAA || (addr & 0xFFF) == 0x2AA || (addr & 0xFFF) == 0x555)) flash.state = 6;
            else flash.state = 0;
            break;
        case 6: // erase command
            if (v == 0x10) { memset(m, 0xFF, flash.buf.sz); set_dirty(); } // chip erase
            else if (v == 0x30) { memset(&m[addr & ~0x3FFFu], 0xFF, 0x4000); set_dirty(); } // sector erase
            flash.state = 0;
            break;
        default: flash.state = 0; break;
    }
}

u64 core::read_io(u32 addr, u8 sz, bool *success) {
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
    printf("\nBUS read bad reg %08x(%d)", addr, sz);
    return 0;
}

void core::write_C2DST(u32 val)
{
    if (io.SB_C2DST) {
        u32 dst = io.SB_C2DSTAT & 0x03FFFFE0;
        u32 addr = 0x10000000 | dst;
        u32 len = io.SB_C2DLEN;

        if ((dst & 0x01000000) == 0) {
            if ((dst & 0x00800000) == 0) {
                holly.TA_FIFO_DMA(cpu.dmac.channels[2].SAR, len, holly.RAM, (8 * 1024 * 1024));
            }
            else {
                holly.yuv_dma(cpu.dmac.channels[2].SAR, len); // sec. 3.8 YUV-data converter
                cpu.dmac.channels[2].SAR += len;
            }
        }
        else {
            u32 src = cpu.dmac.channels[2].SAR & 0x1FFFFFE0;
            for (u32 i = 0; i < len; i += 4) {
                mainbus_write<4, false>(addr + i, mainbus_read<4, false>(src + i));
            }
            cpu.dmac.channels[2].SAR = src + len;
            io.SB_C2DSTAT = (dst + len) & 0x03FFFFE0;
        }
        io.SB_C2DLEN = 0;
        io.SB_C2DST = 0;

        cpu.dmac.channels[2].end_transfer();
        holly.raise_interrupt(HOLLY::hirq_ch2_dma, 200);
    }

}

void core::write_SDST(u32 val)
{
    // PVR Sort-DMA (pre-sorted translucent path; sec. 3.7). Walks a link-address table at SB_SDSTAW and feeds
    // each referenced Global-Parameter block into the TA. Each block carries its own transfer size at
    // +0x18 ("Data Size for Sort DMA", in 32-byte units) and the next link at +0x1C ("Next Address for
    // Sort DMA"); a link of 1 fetches the next table entry, 2 ends the transfer. SB_SDBAAW is the block
    // base; SB_SDWLT picks 16/32-bit table entries; SB_SDLAS picks 32-byte-unit vs byte link addressing.
    // HL submits its frame geometry through this and waits on the completion IRQ (SB_ISTNRM bit 20).
    if (!(val & 1)) return;
    auto *ram = static_cast<u8 *>(RAM);
    u32 sddiv = 0;
    auto next_table_link = [&]() -> u32 {
        u32 base = io.SB_SDSTAW & 0xFFFFFF;
        u32 boff = base + sddiv * (io.SB_SDWLT == 0 ? 2u : 4u);
        u32 v = (io.SB_SDWLT == 0) ? *reinterpret_cast<u16 *>(ram + (boff))
                                   : *reinterpret_cast<u32 *>(ram + (boff));
        sddiv++;
        return v;
    };
    u32 link = next_table_link();
    for (u32 guard = 0; link != 2 && guard < 0x40000; ++guard) {
        u32 ea = (io.SB_SDBAAW + (io.SB_SDLAS ? (link << 5) : (link & ~31u))) & 0xFFFFFF;
        u32 size = *reinterpret_cast<u32 *>(ram + (ea + 0x18)); // 32-byte units
        u32 next = *reinterpret_cast<u32 *>(ram + (ea + 0x1C));
        if (size) holly.TA_FIFO_load(ea, size << 5, ram);
        link = (next == 1) ? next_table_link() : next;
    }
    io.SB_SDST = 0;
    io.SB_SDSTAW += 32;
    holly.raise_interrupt(HOLLY::hirq_sort_dma, 200);
}


void core::write_io(u32 addr, u8 sz, u64 val, bool *success) {
    switch (addr) {
        case 0x005F6800: { io.SB_C2DSTAT = (val & 0x03FFFFE0); /*printf("\nSB-C2DSTAT WRITE %08llx cyc:%llu", val, sh4.trace_cycles)*/ (void)0; return; }
        case 0x005F6804: { io.SB_C2DLEN = (val & 0x00FFFFE0); return; }
        case 0x005F6808: { io.SB_C2DST = (val & 1);  write_C2DST(val); return; }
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
        case 0x005F6900: { io.SB_ISTNRM.u &= ~val; holly.recalc_interrupts() /*; printf("\nSB_ISTNRM wrote: %08llx cyc:%llu", val, sh4.trace_cycles);*/; return; }
        case 0x005F6904: { warn_printf("\nWarning, writes to SB_ISTEXT at 0x005F6904 are not allowed!"); return; }
        case 0x005F6908: { io.SB_ISTERR.u &= ~val; holly.recalc_interrupts() /*; printf("\nSB_ISTERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6910: { io.SB_IML2NRM = val; holly.recalc_interrupts(); /*printf("\nSB_IML2NRM wrote: %08llu cyc: %llx", val, sh4.trace_cycles)*/ ; return; }
        case 0x005F6914: { io.SB_IML2EXT.u = val & 0x0000000F; holly.recalc_interrupts() /*; printf("\nSB_IML2EXT write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6918: { io.SB_IML2ERR.u = val & 0x9FFFFFFF; holly.recalc_interrupts() /*; printf("\nSB_IML2ERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6920: { io.SB_IML4NRM = val; holly.recalc_interrupts(); /*printf("\nSB_IML4NRM wrote: %08llx cyc: %llu", val, sh4.trace_cycles)*/ ; return; }
        case 0x005F6924: { io.SB_IML4EXT.u = val & 0x0000000F; holly.recalc_interrupts() /*; printf("\nSB_IML4EXT write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6928: { io.SB_IML4ERR.u = val & 0x9FFFFFFF; holly.recalc_interrupts() /*; printf("\nSB_IML4ERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6930: { io.SB_IML6NRM = val; holly.recalc_interrupts(); /*printf("\nSB_IML6NRM wrote: %08llx cyc: %llu", val, sh4.trace_cycles)*/ ; return; }
        case 0x005F6934: { io.SB_IML6EXT.u = val & 0x0000000F; holly.recalc_interrupts() /*; printf("\nSB_IML6EXT write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6938: { io.SB_IML6ERR.u = val & 0x9FFFFFFF; holly.recalc_interrupts() /*; printf("\nSB_IML6ERR write: %08llx cyc:%llu", val, sh4.trace_cycles)*/; return; }
        case 0x005F6940: { io.SB_PDTNRM = val & 0b111111'11111111'11111111; return; }
        case 0x005F6944: { io.SB_PDTEXT = val & 0b1111; return; }
        case 0x005F6950: { io.SB_G2DTNRM = val & 0b111111'11111111'11111111; return; }
        case 0x005F6954: { io.SB_G2DTEXT = val & 0b1111; return; }
    }

    *success = false;
    printf("\nBUS write bad reg %08x(%d): %08llx", addr, sz, val);
}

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

u64 core::read_io_g2(u32 addr, u8 sz, bool *success) {
    return g2.read_io(addr, sz, success);
}

void core::write_io_g2(u32 addr, u8 sz, u64 val, bool *success) {
    g2.write_io(addr, sz, val, success); ;
}

static void aica_irq(void *ptr, bool is_true) {
    // Raise OR lower the Holly AICA->SH4 line, but only touch it when the current state disagrees with
    // the requested one -- matches Flycast UpdateSh4Ints. This
    // keeps the recalc cost to actual edges, while still lowering on MCIPD-clear so the
    // SCPU doorbell no longer storms the SH4. hirq_aica = holly_ext|1 -> SB_ISTEXT bit 1.
    auto *th = static_cast<core *>(ptr);
    bool cur = (th->io.SB_ISTEXT.u >> 1) & 1;
    if (is_true) { if (!cur) th->holly.raise_interrupt(HOLLY::hirq_aica, -1); }
    else { if (cur) th->holly.lower_interrupt(HOLLY::hirq_aica); }
}
    
core::core() :
    scheduler(&master_cycles),
    cpu(&scheduler, &master_cycles),
    holly(this),
    maple(this),
    g2(this),
    gdrom(this),
    aica(&scheduler, &master_cycles)
{
    has.load_BIOS = true;
    has.max_loaded_files = 0;
    has.max_loaded_folders = 0;
    has.save_state = false;
    has.set_audio_ring = true;

    scheduler.max_block_size = 300;
    scheduler.run.func[0] = &sch_run_block<false>;
    scheduler.run.func[1] = &sch_run_block<true>;
    scheduler.run.ptr = this;

    cpu.mptr = this;
    cpu.read8 = &cpu_read<1, false>;
    cpu.read16 = &cpu_read<2, false>;
    cpu.read32 = &cpu_read<4, false>;
    cpu.read64 = &cpu_read<8, false>;
    cpu.write8 = &cpu_write<1, false>;
    cpu.write16 = &cpu_write<2, false>;
    cpu.write32 = &cpu_write<4, false>;
    cpu.write64 = &cpu_write<8, false>;
    cpu.fetch_ins = &cpu_fetch_ins<false>;

    cpu.read8_debug = &cpu_read<1, true>;
    cpu.read16_debug = &cpu_read<2, true>;
    cpu.read32_debug = &cpu_read<4, true>;
    cpu.read64_debug = &cpu_read<8, true>;
    cpu.write8_debug = &cpu_write<1, true>;
    cpu.write16_debug = &cpu_write<2, true>;
    cpu.write32_debug = &cpu_write<4, true>;
    cpu.write64_debug = &cpu_write<8, true>;
    cpu.fetch_ins_debug = &cpu_fetch_ins<true>;
    cpu.sq_select = &dc_sq_select;
    cpu.sq_flush_phys = &dc_sq_flush_phys;
    cpu.mmu_relayout = [](void *ctx) { static_cast<core *>(ctx)->mmu_relayout_now(); };
    cpu.mmu_relayout_ctx = this;

    aica.ext_irq = &aica_irq;
    aica.ext_irq_ptr = this;

    snprintf(label, sizeof(label), "Dreamcast");
    jsm_debug_read_trace dt;
    dt.read_trace_arm = &read_trace_cpu;
    dt.ptr = this;
    cpu.setup_tracing(dt, &master_cycles);

    described_inputs = false;

    RAM = calloc(1, 0x1000000);
    cpu.ram_base = static_cast<u8 *>(RAM);
    setup_mmap();
}

core::~core() {
    // Stop the async compile workers BEFORE tearing down the fastmem/host-MMU RAM they read via ram_at:
    // the SH4 core (cpu) is a member, so ITS destructor (which stops async) runs AFTER this body -- too
    // late, teardown_mmu would already have unmapped the shared RAM backing out from under an in-flight worker.
    cpu.stop_async_jit();
    if (cpu.fastmem_base) dc_fastmem::teardown(cpu.fastmem_base);
    else if (cpu.mmu_win_base) dc_fastmem::teardown_mmu();
    else if (RAM) free(RAM);
    RAM = nullptr;
}
}
