#include "helpers/multisize_memaccess.h"
#include "helpers/setbits.h"

#include "dc_debugger.h"
#include "dc_bus.h"
#include "system/dreamcast/dc_diag.h"

#define CHECK_SZ(z) if (sz != 4) printf("\nSIZE %d on " z " @ %08x", sz, addr);

namespace DREAMCAST {

void core::mmap_range(u32 range_start, u32 range_end, u32 do_debug, u32 sz, void *ptr, MEM_READ_FUNC read_fn, MEM_WRITE_FUNC write_fn) {
    range_start = getbits<20, 28>(range_start);
    range_end = getbits<20, 28>(range_end);
    for (u32 i = range_start; i <= range_end; i++) {
        mem.pages[do_debug][sz >> 1][i].read = read_fn;
        mem.pages[do_debug][sz >> 1][i].write = write_fn;
        mem.pages[do_debug][sz >> 1][i].ptr = ptr;
    }
}

void core::mmap_io_range(u32 range_start, u32 range_end, u32 do_debug, u32 sz, void *ptr, MEM_READ_FUNC read_fn, MEM_WRITE_FUNC write_fn) {
    // 0x005F'xx00 is what we care abut
    range_start = getbits<8, 15>(range_start);
    range_end = getbits<8, 15>(range_end);
    for (u32 i = range_start; i <= range_end; i++) {
        mem.iopages[do_debug][sz >> 1][i].read = read_fn;
        mem.iopages[do_debug][sz >> 1][i].write = write_fn;
        mem.iopages[do_debug][sz >> 1][i].ptr = ptr;
    }
}

#define RFUNC(n) template<u8 sz, bool do_debug> static u64 read_##n(void *ptr, u32 addr, bool *success)
#define WFUNC(n) template<u8 sz, bool do_debug> static void write_##n(void *ptr, u32 addr, u64 val, bool *success)

#include <unordered_map>
#include <vector>
#include <algorithm>
static std::unordered_map<u32, u64> g_iord_addr;
static std::unordered_map<u32, u64> g_iord_pc;
static std::unordered_map<u64, u32> g_iord_lastval;
static u64 g_iord_total = 0;
#if !DC_DIAG
static void note_io_rd(u32, u32, u64) {}
#else
static void note_io_rd(u32 addr, u32 pc, u64 val) {
    u32 phys_addr = addr & 0x1FFFFFFF;
    g_iord_addr[phys_addr]++;
    g_iord_pc[pc]++;
    g_iord_lastval[phys_addr] = static_cast<u32>(val);
    if (++g_iord_total >= 3000000) {
        std::vector<std::pair<u32, u64>> addrs(g_iord_addr.begin(), g_iord_addr.end());
        std::vector<std::pair<u32, u64>> pcs(g_iord_pc.begin(), g_iord_pc.end());
        std::sort(addrs.begin(), addrs.end(), [](auto &x, auto &y) { return x.second > y.second; });
        std::sort(pcs.begin(), pcs.end(), [](auto &x, auto &y) { return x.second > y.second; });
        printf("\n=== SH4 I/O read histogram (top addrs) ===");
        for (u32 i = 0; i < addrs.size() && i < 14; i++)
            printf("\n  addr %08x  x%-8llu  lastval=%08x", addrs[i].first, addrs[i].second, g_iord_lastval[addrs[i].first]);
        printf("\n=== top polling PCs ===");
        for (u32 i = 0; i < pcs.size() && i < 14; i++) printf("\n  pc %08x  x%llu", pcs[i].first, pcs[i].second);
        g_iord_addr.clear();
        g_iord_pc.clear();
        g_iord_lastval.clear();
        g_iord_total = 0;
    }
}
#endif

RFUNC(bad) {
    *success = false;
    printf("\nUnmapped read to %08x(%d)", addr, sz);
    return 0;
}

WFUNC(bad) {
    *success = false;
    printf("\nUnmapped write to %08x(%d): %08llx", addr, sz, val);
}

RFUNC(bios) {
    auto *th = static_cast<core *>(ptr);
    return cR[sz](th->BIOS.ptr, addr & 0x1FFFFF);
}

WFUNC(bios) {} // BIOS is read-only; guest writes are dropped

RFUNC(flash) {
    auto *th = static_cast<core *>(ptr);
    return th->flash.read(addr, sz);
}

WFUNC(flash) {
    *success = true;
    static_cast<core *>(ptr)->flash.write(addr, static_cast<u8>(val));
}

RFUNC(io) {
    auto *th = static_cast<core *>(ptr);
    auto &page = th->mem.iopages[do_debug][sz >> 1][getbits<8, 15>(addr)];
    return page.read(page.ptr, addr, success);
}

WFUNC(io) {
    auto *th = static_cast<core *>(ptr);
    auto &page = th->mem.iopages[do_debug][sz >> 1][getbits<8, 15>(addr)];
    page.write(page.ptr, addr, val, success);
}

RFUNC(modem) {
    // No modem fitted on the expansion port: the G2 bus floats high, so reads return all-ones,
    // which probes read as "no device".
    return 0xFFFFFFFFu;
}

WFUNC(modem) {
    // With no modem fitted the G2 bus floats, so a write goes nowhere.
    *success = true;
}

RFUNC(aica_reg) {
    auto *th = static_cast<core *>(ptr);
    u64 value = th->aica.read_reg<sz, do_debug>(addr, success);
    note_io_rd(addr, th->cpu.regs.PC, value);
    return value;
}

WFUNC(aica_reg) {
    auto *th = static_cast<core *>(ptr);
    th->aica.write_reg<sz, do_debug>(addr, val, success);
}

RFUNC(aica_mem) {
    void *RAM = static_cast<core *>(ptr)->aica.RAM;
    u64 value;
    if constexpr (sz == 1) value = static_cast<u8 *>(RAM)[addr & 0x1F'FFFF];
    else if constexpr (sz == 2) value = static_cast<u16 *>(RAM)[(addr & 0x1F'FFFF) >> 1];
    else if constexpr (sz == 4) value = static_cast<u32 *>(RAM)[(addr & 0x1F'FFFF) >> 2];
    else if constexpr (sz == 8) value = static_cast<u64 *>(RAM)[(addr & 0x1F'FFFF) >> 3];
    else { NOGOHERE; }
    note_io_rd(addr, 0, value);
    return value;
}

WFUNC(aica_mem) {
    auto *th = static_cast<core *>(ptr);
    void *RAM = th->aica.RAM;
    if constexpr (sz == 1) static_cast<u8 *>(RAM)[addr & 0x1F'FFFF] = val;
    else if constexpr (sz == 2) static_cast<u16 *>(RAM)[(addr & 0x1F'FFFF) >> 1] = val;
    else if constexpr (sz == 4) static_cast<u32 *>(RAM)[(addr & 0x1F'FFFF) >> 2] = val;
    else if constexpr (sz == 8) static_cast<u64 *>(RAM)[(addr & 0x1F'FFFF) >> 3] = val;
    else {
        NOGOHERE;
    }
    th->aica.mark_code_dirty(addr, sz);
}

using HOLLY::pvr_map32;

RFUNC(VRAM) {
    if constexpr(sz == 1) return static_cast<u8 *>(ptr)[addr & 0x7F'FFFF];
    if constexpr(sz == 2) return static_cast<u16 *>(ptr)[(addr & 0x7F'FFFF) >> 1];
    if constexpr(sz == 4) return static_cast<u32 *>(ptr)[(addr & 0x7F'FFFF) >> 2];
    if constexpr(sz == 8) return static_cast<u64 *>(ptr)[(addr & 0x7F'FFFF) >> 3];
}

WFUNC(VRAM) {
    if constexpr(sz == 1) static_cast<u8 *>(ptr)[addr & 0x7F'FFFF] = val;
    else if constexpr(sz == 2) static_cast<u16 *>(ptr)[(addr & 0x7F'FFFF) >> 1] = val;
    else if constexpr(sz == 4) static_cast<u32 *>(ptr)[(addr & 0x7F'FFFF) >> 2] = val;
    else if constexpr(sz == 8) static_cast<u64 *>(ptr)[(addr & 0x7F'FFFF) >> 3] = val;
    else {
        NOGOHERE;
    }
}

RFUNC(VRAM32) {
    auto *vram = static_cast<u8 *>(ptr);
    if constexpr(sz == 1) return vram[pvr_map32(addr)];
    if constexpr(sz == 2) return *reinterpret_cast<u16 *>(vram + (pvr_map32(addr) & ~1));
    if constexpr(sz == 4) return *reinterpret_cast<u32 *>(vram + (pvr_map32(addr) & ~3));
    if constexpr(sz == 8) {
        u64 lo = *reinterpret_cast<u32 *>(vram + (pvr_map32(addr) & ~3));
        u64 hi = *reinterpret_cast<u32 *>(vram + (pvr_map32(addr + 4) & ~3));
        return lo | (hi << 32);
    }
}

WFUNC(VRAM32) {
    auto *vram = static_cast<u8 *>(ptr);
    if constexpr(sz == 1) {
        return;
    }
    else if constexpr(sz == 2) {
        *reinterpret_cast<u16 *>(vram + (pvr_map32(addr) & ~1)) = val;
    }
    else if constexpr(sz == 4) {
        *reinterpret_cast<u32 *>(vram + (pvr_map32(addr) & ~3)) = val;
    }
    else if constexpr(sz == 8) {
        *reinterpret_cast<u32 *>(vram + (pvr_map32(addr) & ~3)) = val & 0xFFFFFFFF;
        *reinterpret_cast<u32 *>(vram + (pvr_map32(addr + 4) & ~3)) = val >> 32;
    }
    else {
        NOGOHERE;
    }
}

RFUNC(VRAM32_fb) {
    auto *th = static_cast<core *>(ptr);
    return read_VRAM32<sz, do_debug>(th->holly.RAM, addr, success);
}

WFUNC(VRAM32_fb) {
    auto *th = static_cast<core *>(ptr);
    th->holly.note_fb_write32(addr & 0x7FFFFF);
    th->holly.mark_framebuffer_written(addr & 0x7fffffu, sz);
    write_VRAM32<sz, do_debug>(th->holly.RAM, addr, val, success);
}

// 64-bit VRAM area (0x04/0x06)
RFUNC(VRAM_trk) {
    auto *th = static_cast<core *>(ptr);
    return read_VRAM<sz, do_debug>(th->holly.RAM, addr, success);
}

WFUNC(VRAM_trk) {
    auto *th = static_cast<core *>(ptr);
    th->holly.note_fb_write64(addr & 0x7FFFFF, sz);
    th->holly.mark_vram_written(addr & 0x7FFFFF, sz);
    write_VRAM<sz, do_debug>(th->holly.RAM, addr, val, success);
}

RFUNC(PVR_area4) {
    auto *th = static_cast<core *>(ptr);
    u32 area_addr = addr & 0x01FF'FFE0;

    if (area_addr < 0x0100'0000) {
        static u32 last_warned = 0xFFFFFFFF;
        if (addr != last_warned) {
            printf("\nWARN read TA/YUV FIFO!? %08x(%d)", addr, sz);
            last_warned = addr;
        }
        return 0;
    }

    bool access32 = ((addr & 0x0200'0000) ? th->sb.io.SB_LMMODE1 : th->sb.io.SB_LMMODE0) == 1;
    if (access32) return read_VRAM32<sz, do_debug>(th->holly.RAM, addr, success);
    return read_VRAM<sz, do_debug>(th->holly.RAM, addr, success);
}

WFUNC(PVR_area4) {
    auto *th = static_cast<core *>(ptr);
    u32 area_addr = addr & 0x01FF'FFE0;

    if (area_addr < 0x0080'0000) {
        th->holly.write_ta_fifo(addr, sz, val, success);
        return;
    }

    if (area_addr < 0x0100'0000) {
        th->holly.yuv_fifo_write(val, sz); // YUV converter input FIFO
        return;
    }

    // Store queues, channel-2 DMA: the direct texture path writes VRAM as the 0x04-0x07 windows do.
    bool access32 = ((addr & 0x0200'0000) ? th->sb.io.SB_LMMODE1 : th->sb.io.SB_LMMODE0) == 1;
    if (access32) {
        th->holly.note_fb_write32(addr & 0x7FFFFF);
        th->holly.mark_framebuffer_written(addr & 0x7fffffu, sz);
        return write_VRAM32<sz, do_debug>(th->holly.RAM, addr, val, success);
    }
    th->holly.note_fb_write64(addr & 0x7FFFFF, sz);
    th->holly.mark_vram_written(addr & 0x7FFFFF, sz);
    return write_VRAM<sz, do_debug>(th->holly.RAM, addr, val, success);
}

template<u8 sz> static void touch_vram32(core *th, u32 addr) {
    const u32 at = addr & 0x7F'FFFCu;
    if (th->holly.area32_page_pending(at)) th->holly.touch_area32(at, at + (sz == 8 ? 8 : 4));
}

// A 64-bit-order access: an 8-byte one is a word in each bank.
template<u8 sz> static void touch_vram64(core *th, u32 addr) {
    const u32 at = addr & 0x7F'FFFFu;
    bool pending = th->holly.area32_page_pending(HOLLY::pvr_unmap32(at & ~3u));
    if constexpr (sz == 8) pending = pending || th->holly.area32_page_pending(HOLLY::pvr_unmap32((at & ~3u) + 4));
    if (pending) th->holly.touch_linear(at, at + sz);
}

// The direct texture path, area 4 above the FIFOs, in the width SB_LMMODE picks.
template<u8 sz> static void touch_texture_path(core *th, u32 addr) {
    if ((addr & 0x01FF'FFE0) < 0x0100'0000) return;
    if (((addr & 0x0200'0000) ? th->sb.io.SB_LMMODE1 : th->sb.io.SB_LMMODE0) == 1) touch_vram32<sz>(th, addr);
    else touch_vram64<sz>(th, addr);
}

RFUNC(VRAM32_fb_pending) {
    touch_vram32<sz>(static_cast<core *>(ptr), addr);
    return read_VRAM32_fb<sz, do_debug>(ptr, addr, success);
}

WFUNC(VRAM32_fb_pending) {
    touch_vram32<sz>(static_cast<core *>(ptr), addr);
    write_VRAM32_fb<sz, do_debug>(ptr, addr, val, success);
}

RFUNC(VRAM_trk_pending) {
    touch_vram64<sz>(static_cast<core *>(ptr), addr);
    return read_VRAM_trk<sz, do_debug>(ptr, addr, success);
}

WFUNC(VRAM_trk_pending) {
    touch_vram64<sz>(static_cast<core *>(ptr), addr);
    write_VRAM_trk<sz, do_debug>(ptr, addr, val, success);
}

RFUNC(PVR_area4_pending) {
    touch_texture_path<sz>(static_cast<core *>(ptr), addr);
    return read_PVR_area4<sz, do_debug>(ptr, addr, success);
}

WFUNC(PVR_area4_pending) {
    touch_texture_path<sz>(static_cast<core *>(ptr), addr);
    write_PVR_area4<sz, do_debug>(ptr, addr, val, success);
}

template<u8 sz> u64 core::debugger_read(u32 addr) {
    addr &= 0x1FFF'FFFF;
    bool success = true;
    const u32 area = addr >> 24;
    if (area >= 0x04 && area <= 0x07)
        return (area & 1) ? read_VRAM32_fb<sz, true>(this, addr, &success) : read_VRAM_trk<sz, true>(this, addr, &success);
    if (area >= 0x10 && area <= 0x13) return read_PVR_area4<sz, true>(this, addr, &success);
    return mainbus_read<sz, true>(addr);
}

template u64 core::debugger_read<2>(u32 addr);
template u64 core::debugger_read<4>(u32 addr);

static constexpr u64 szmask[9] = { 0, 0xFF, 0xFFFF, 0, 0xFFFFFFFF, 0, 0, 0, 0xFFFFFFFFFFFFFFFF };

RFUNC(nothing) {
    return 0;//szmask[sz];
}

WFUNC(nothing) {

}

RFUNC(RAM) {
    u8 *ram = static_cast<u8 *>(ptr);
    u32 offset = addr & 0xFF'FFFF;
    if constexpr (sz == 1) return ram[(offset)];
    if constexpr (sz == 2) return *reinterpret_cast<u16 *>(ram + (offset & ~1u));
    if constexpr (sz == 4) return *reinterpret_cast<u32 *>(ram + (offset & ~3u));
    if constexpr (sz == 8) return *reinterpret_cast<u64 *>(ram + (offset & ~7u));
    NOGOHERE;
}

    static const u32 maskalign[9] = { 0, 0xFFFFFFFF, 0xFFFFFFFE, 0, 0xFFFFFFFC, 0, 0, 0, 0xFFFFFFF8 };

WFUNC(RAM) {
    u8 *ram = static_cast<u8 *>(ptr);
    u32 offset = addr & 0xFF'FFFF;
    if constexpr (sz == 1) ram[(offset)] = val;
    else if constexpr (sz == 2) *reinterpret_cast<u16 *>(ram + (offset & ~1u)) = val;
    else if constexpr (sz == 4) *reinterpret_cast<u32 *>(ram + (offset & ~3u)) = val;
    else if constexpr (sz == 8) *reinterpret_cast<u64 *>(ram + (offset & ~7u)) = val;
    else {
        NOGOHERE;
    }
}

RFUNC(io_sys) {
    CHECK_SZ("sysr");
    auto *th = static_cast<core *>(ptr);
    u64 value = th->sb.read(addr, sz, success);
    note_io_rd(addr, th->cpu.regs.PC, value);
    return value;
}

WFUNC(io_sys) {
    CHECK_SZ("sysw");
    auto *th = static_cast<core *>(ptr);
    th->sb.write(addr, sz, val, success);
}

RFUNC(io_maple) {
    CHECK_SZ("mapler");
    auto *th = static_cast<core *>(ptr);
    return th->maple.read_io(addr, sz, success);
}

WFUNC(io_maple) {
    CHECK_SZ("maplew");
    auto *th = static_cast<core *>(ptr);
    th->maple.write_io(addr, sz, val, success);
}

RFUNC(io_gdrom) {
    auto *th = static_cast<core *>(ptr);
    u64 value = th->gdrom.read_io(addr, sz, success);
    note_io_rd(addr, th->cpu.regs.PC, value);
    return value;
}

WFUNC(io_gdrom) {
    auto *th = static_cast<core *>(ptr);
    th->gdrom.write_io(addr, sz, val, success);
}

RFUNC(io_g1) {
    CHECK_SZ("g1r");
    auto *th = static_cast<core *>(ptr);
    u64 value = th->g1.read(addr, sz, success);
    note_io_rd(addr, th->cpu.regs.PC, value);
    return value;
}

WFUNC(io_g1) {
    CHECK_SZ("g1w");
    auto *th = static_cast<core *>(ptr);
    th->g1.write(addr, sz, val, success);
}

RFUNC(io_g2) {
    CHECK_SZ("g2r");
    auto *th = static_cast<core *>(ptr);
    u64 value = th->read_io_g2(addr, sz, success);
    note_io_rd(addr, th->cpu.regs.PC, value);
    return value;
}

WFUNC(io_g2) {
    CHECK_SZ("g2w");
    auto *th = static_cast<core *>(ptr);
    th->write_io_g2(addr, sz, val, success);
}

RFUNC(io_holly) {
    CHECK_SZ("hollyr");
    auto *th = static_cast<core *>(ptr);
    u64 value = th->holly.read_io(addr, sz, success);
    note_io_rd(addr, th->cpu.regs.PC, value);
    return value;
}

WFUNC(io_holly) {
    CHECK_SZ("hollyw");
    auto *th = static_cast<core *>(ptr);
    th->holly.write_io(addr, sz, val, success);
}

RFUNC(TAFIFO) {
    printf("\nWARN read TA FIFO!? %08x(%d)", addr, sz);
    return 0;
}

WFUNC(TAFIFO) {
    auto *th = static_cast<core *>(ptr);
    th->holly.write_ta_fifo(addr, sz, val, success);
}

void core::setup_mmap() {
#define bind(range_start, range_end, ptr, rf, wf) mmap_range(range_start, range_end, 0, 1, ptr, &rf<1, false>, &wf<1, false>); mmap_range(range_start, range_end, 1, 1, ptr, &rf<1, true>, &wf<1, true>); mmap_range(range_start, range_end, 0, 2, ptr, &rf<2, false>, &wf<2, false>); mmap_range(range_start, range_end, 1, 2, ptr, &rf<2, true>, &wf<2, true>); mmap_range(range_start, range_end, 0, 4, ptr, &rf<4, false>, &wf<4, false>); mmap_range(range_start, range_end, 1, 4, ptr, &rf<4, true>, &wf<4, true>); mmap_range(range_start, range_end, 0, 8, ptr, &rf<8, false>, &wf<8, false>); mmap_range(range_start, range_end, 1, 8, ptr, &rf<8, true>, &wf<8, true>)
    bind(0x0000'0000, 0xFFFF'FFFF, this, read_bad, write_bad);

    bind(0x0000'0000, 0x001F'FFFF, this, read_bios, write_bios);
    bind(0x0020'0000, 0x002F'FFFF, this, DREAMCAST::read_flash, DREAMCAST::write_flash);
    bind(0x0050'0000, 0x005F'FFFF, this, DREAMCAST::read_io, DREAMCAST::write_io);
    bind(0x0060'0000, 0x006F'FFFF, this, read_modem, write_modem);
    bind(0x0070'0000, 0x007F'FFFF, this, read_aica_reg, write_aica_reg);
    bind(0x0080'0000, 0x00FF'FFFF, this, read_aica_mem, write_aica_mem); // AICA wave RAM: 2MB mirrored across the full 8MB G2 window
    bind(0x0100'0000, 0x01FF'FFFF, this, read_nothing, write_nothing); // G2 Ext. Device area
    watch_vram(holly.vram_pending);
    bind(0x0C00'0000, 0x0FFF'FFFF, RAM, read_RAM, write_RAM); // 16MB system RAM, mirrored across the full 64MB area
    bind(0x1400'0000, 0x1FFF'FFFF, this, read_nothing, write_nothing); // areas 5-7 unused. Some games zero-clear buffers through area-7 aliases.

#define bindio(range_start, range_end, ptr, rf, wf) mmap_io_range(range_start, range_end, 0, 1, ptr, &rf<1, false>, &wf<1, false>); mmap_io_range(range_start, range_end, 1, 1, ptr, &rf<1, true>, &wf<1, true>); mmap_io_range(range_start, range_end, 0, 2, ptr, &rf<2, false>, &wf<2, false>); mmap_io_range(range_start, range_end, 1, 2, ptr, &rf<2, true>, &wf<2, true>); mmap_io_range(range_start, range_end, 0, 4, ptr, &rf<4, false>, &wf<4, false>); mmap_io_range(range_start, range_end, 1, 4, ptr, &rf<4, true>, &wf<4, true>); mmap_io_range(range_start, range_end, 0, 8, ptr, &rf<8, false>, &wf<8, false>); mmap_io_range(range_start, range_end, 1, 8, ptr, &rf<8, true>, &wf<8, true>)

    bindio(0x005F'0000, 0x005F'FFFF, this, read_bad, write_bad);
    bindio(0x005F'6800, 0x005F'69FF, this, read_io_sys, write_io_sys);
    bindio(0x005F'6C00, 0x005F'6CFF, this, read_io_maple, write_io_maple);
    bindio(0x005F'7000, 0x005F'70FF, this, read_io_gdrom, write_io_gdrom);
    bindio(0x005F'7400, 0x005F'74FF, this, DREAMCAST::read_io_g1, DREAMCAST::write_io_g1);
    bindio(0x005F'7800, 0x005F'78FF, this, DREAMCAST::read_io_g2, DREAMCAST::write_io_g2);
    bindio(0x005F'7C00, 0x005F'7CFF, this, DREAMCAST::read_io_holly, DREAMCAST::write_io_holly);
    bindio(0x005F'8000, 0x005F'9FFF, this, read_io_holly, write_io_holly);

}

void core::watch_vram(bool pending) {
    if (pending) {
        bind(0x0400'0000, 0x04FF'FFFF, this, read_VRAM_trk_pending, write_VRAM_trk_pending);
        bind(0x0500'0000, 0x05FF'FFFF, this, read_VRAM32_fb_pending, write_VRAM32_fb_pending);
        bind(0x0600'0000, 0x06FF'FFFF, this, read_VRAM_trk_pending, write_VRAM_trk_pending);
        bind(0x0700'0000, 0x07FF'FFFF, this, read_VRAM32_fb_pending, write_VRAM32_fb_pending);
        bind(0x1000'0000, 0x13FF'FFFF, this, read_PVR_area4_pending, write_PVR_area4_pending);
        return;
    }
    bind(0x0400'0000, 0x04FF'FFFF, this, read_VRAM_trk, write_VRAM_trk);
    bind(0x0500'0000, 0x05FF'FFFF, this, read_VRAM32_fb, write_VRAM32_fb);
    bind(0x0600'0000, 0x06FF'FFFF, this, read_VRAM_trk, write_VRAM_trk);
    bind(0x0700'0000, 0x07FF'FFFF, this, read_VRAM32_fb, write_VRAM32_fb);
    bind(0x1000'0000, 0x13FF'FFFF, this, read_PVR_area4, write_PVR_area4);
}

#undef bind
#undef bindio

}
