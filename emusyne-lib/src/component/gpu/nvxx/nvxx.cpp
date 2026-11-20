#include "nvxx.h"
#include <memory>
#include "regs.h"

#include <bit>
#include <iterator>

namespace NVxx {
namespace {
constexpr i32 pbus_index(u32 offset) {
    switch (offset) {
        case 0x10b0: return 0;
        case 0x10cc: return 1;
        case 0x10b8: return 2;
        case 0x10d4: return 3;
        case 0x10b4: return 4;
        case 0x10bc: return 5;
        case 0x10c4: return 6;
        case 0x10c8: return 7;
        case 0x10d8: return 8;
        case 0x10dc: return 9;
        case 0x10e8: return 10;
        case 0x1220: return 11;
        case 0x1228: return 12;
        case 0x1264: return 13;
        case 0x1210: return 14;
        case 0x1214: return 15;
        case 0x122c: return 16;
        case 0x1230: return 17;
        case 0x1234: return 18;
        case 0x1238: return 19;
        case 0x123c: return 20;
        case 0x1240: return 21;
        case 0x1244: return 22;
        case 0x1248: return 23;
        case 0x124c: return 24;
        case 0x1250: return 25;
        case 0x1218: return 26;
        default: return -1;
    }
}

static_assert([] {
    for (u32 n = 0; n < core::pbus_boot_offsets.size(); ++n)
        if (pbus_index(core::pbus_boot_offsets[n]) != static_cast<i32>(n)) return false;
    return true;
}());
}

namespace {
// Assigning from {} built a value-initialized temporary on the stack first: a secondary thread's
// 512 KiB on macOS, Windows' 1 MiB main stack.
template<class T> void reinitialize(T &value) {
    std::destroy_at(&value);
    std::construct_at(&value);
}
}

void core::reset() {
    engines = regs::engine_mask;
    reinitialize(pmc);
    reinitialize(ptimer);
    reinitialize(pcrtc);
    cursor_position = 0;
    reinitialize(pbus);
    reinitialize(pfb);
    reinitialize(straps);
    reinitialize(nvpll);
    reinitialize(mpll);
    reinitialize(vpll);
    reinitialize(pfifo);
    software_bound = 0;
    reinitialize(channel_contexts);
    graphics_channel = no_graphics_channel;
    reinitialize(prmcio);
    reinitialize(pvideo);
    reinitialize(pgraph);
    ++draw_state_serial;
    reinitialize(g2d);
    clear_completions();
    reinitialize(push_view);
    reinitialize(push_ring);
    host.report_pages.clear();
    vblanks = 0;
    holding_for_renderer = false;
    video_subsystem = 0;
    misc_output = 0;
    reinitialize(vga);
    reinitialize(retained);
}

static_assert(std::size(nv20_retained_registers) <= core::retained_capacity);
static_assert(std::size(nv2a_retained_registers) <= core::retained_capacity);

i32 core::retained_index(u32 offset) const {
    for (size_t n = 0; n < model.retained_registers.size(); ++n)
        if (model.retained_registers[n] == offset) return static_cast<i32>(n);
    return -1;
}

namespace {
bool pfifo_block(u32 offset) { return (offset & regs::block_mask) == regs::PFIFO || (offset & regs::block_mask) == regs::PFIFO + 0x1000; }
bool user_space(u32 offset) { return offset >= regs::NV_USER && offset < regs::NV_USER + regs::user_bytes; }
}

// The pusher runs by itself on hardware.
bool core::read(u32 offset, u8 width, u32 &value) {
    if ((width != 1 && width != 2 && width != 4) ||
        static_cast<u64>(offset) + width > regs::aperture_size || !engine_registers_enabled(offset)) return false;
    if (read_modelled(offset, width, value)) {
        if (pfifo_block(offset)) pfifo_pull();
        return true;
    }
    // The bus reads registers a dword at a time: a byte or word read takes its lanes of the dword.
    // nxdk's interrupt handler tests PVIDEO's INTR with a byte read.
    if (width < 4 && (offset & 3) + width <= 4 && read_modelled(offset & ~3u, 4, value)) {
        value = (value >> ((offset & 3) * 8)) & ((1u << (width * 8)) - 1);
        if (pfifo_block(offset)) pfifo_pull();
        return true;
    }
    const i32 n = width == 4 ? retained_index(offset) : -1;
    if (n < 0) return false;
    value = retained[n];
    return true;
}

bool core::write(u32 offset, u8 width, u32 value) {
    if ((width != 1 && width != 2 && width != 4) ||
        static_cast<u64>(offset) + width > regs::aperture_size || !engine_registers_enabled(offset)) return false;
    if (write_modelled(offset, width, value)) {
        // TEMP: the job's, unless the channel is held: the CPU's thread looks at the hold, a word away, itself.
        if (pull_job_mode >= 2 && user_space(offset) && !pulling && !pfifo.held) pull_deferred = true;
        else if (pfifo_block(offset) || user_space(offset)) pfifo_pull();
        return true;
    }
    const i32 n = width == 4 ? retained_index(offset) : -1;
    if (n < 0) return false;
    retained[n] = value;
    return true;
}

bool core::read_modelled(u32 offset, u8 width, u32 &value) {
    if (offset >= regs::NV_USER && static_cast<u64>(offset) + width <= static_cast<u64>(regs::NV_USER) + regs::user_bytes)
        return user_read(offset - regs::NV_USER, width, value);
    if (offset >= regs::PGRAPH && offset < regs::PGRAPH + regs::pgraph_bytes)
        return pgraph.read(offset - regs::PGRAPH, width, value);
    switch (offset & regs::block_mask) {
        case regs::PMC: return pmc_read(offset, width, value);
        case regs::PBUS: return pbus_read(offset, width, value);
        case regs::PFIFO: case regs::PFIFO + 0x1000:
            if ((offset & ~7u) == regs::PFIFO + 0x1230) load_dma_cache(); // DMA_CTL, DMA_LIMIT
            return pfifo.read(offset - regs::PFIFO, width, value);
        case regs::PVIDEO: return pvideo.read(offset - regs::PVIDEO, width, value);
        case regs::PTIMER: {
            // Byte and word reads take their lanes of the 32-bit register; the NV20 driver's
            // delay loop tests TIME_0's low byte.
            u32 dword;
            if ((offset & 3) + width > 4 || !ptimer.read((offset - regs::PTIMER) & ~3u, dword)) return false;
            value = width == 4 ? dword : (dword >> (offset & 3) * 8) & ((1u << width * 8) - 1);
            return true;
        }
        case regs::PRMCIO: {
            const u32 io = offset & 0x3ff;
            if (io >= 0x3c0 && !(io >= 0x3d4 && io <= 0x3d5)) return prmvio_read(offset, width, value);
            return prmcio.read(offset - regs::PRMCIO, width, value);
        }
        case regs::PCRTC: return pcrtc_read(offset, width, value);
        case regs::PFB: return pfb_read(offset, width, value);
        case regs::PSTRAPS: return pstraps_read(offset, width, value);
        case regs::PRAMDAC: return pramdac_read(offset, width, value);
        case regs::PRMVIO: return prmvio_read(offset, width, value);
        case regs::PRMDIO: return prmvio_read(offset, width, value); // VGA DAC alias
        default: return false;
    }
}

bool core::write_modelled(u32 offset, u8 width, u32 value) {
    if (offset >= regs::NV_USER && static_cast<u64>(offset) + width <= static_cast<u64>(regs::NV_USER) + regs::user_bytes)
        return user_write(offset - regs::NV_USER, width, value);
    if (offset >= regs::PGRAPH && offset < regs::PGRAPH + regs::pgraph_bytes) {
        const bool written = pgraph.write(offset - regs::PGRAPH, width, value);
        ++draw_state_serial;
        if (pgraph.released) {
            pgraph.released = false;
            if (defer_flip_pull && offset == regs::PGRAPH + 0x71c) pull_deferred = true; // TEMP: the backlog runs later (take_deferred_pull)
            else pfifo_pull();
        }
        return written;
    }
    switch (offset & regs::block_mask) {
        case regs::PMC: return pmc_write(offset, width, value);
        case regs::PBUS: return pbus_write(offset, width, value);
        case regs::PFIFO: case regs::PFIFO + 0x1000:
            if (offset - regs::PFIFO == 0x1244) new_push_ring(value & 0x1ffffffcu); // CACHE1 DMA_GET
            return pfifo.write(offset - regs::PFIFO, width, value);
        case regs::PVIDEO: return pvideo.write(offset - regs::PVIDEO, width, value);
        case regs::PTIMER: return width == 4 && ptimer.write(offset - regs::PTIMER, value);
        case regs::PRMCIO: {
            const u32 io = offset & 0x3ff;
            if (io >= 0x3c0 && !(io >= 0x3d4 && io <= 0x3d5)) {
                // Reference documents attribute-index writes carrying the
                // palette-enable bit on this alias even when unset.
                if (io == 0x3c0 && width == 1 && !vga.attr_flip_flop) value |= 0x20;
                return prmvio_write(offset, width, value);
            }
            return prmcio.write(offset - regs::PRMCIO, width, value);
        }
        case regs::PCRTC: return pcrtc_write(offset, width, value);
        case regs::PFB: return pfb_write(offset, width, value);
        case regs::PSTRAPS: return pstraps_write(offset, width, value);
        case regs::PRAMDAC: return pramdac_write(offset, width, value);
        case regs::PRMVIO: return prmvio_write(offset, width, value);
        case regs::PRMDIO: return prmvio_write(offset, width, value); // VGA DAC alias
        default: return false;
    }
}

// USER exposes each DMA channel's PUT, GET and REF. The loaded channel answers from CACHE1;
// another channel in DMA mode answers from its RAMFC entry. A write to one is how software
// hands PFIFO new work, and with reassignment enabled PFIFO switches to that channel for it,
// once CACHE1 is free to change channels: until then the write waits in RAMFC.
bool core::user_read(u32 offset, u8 width, u32 &value) {
    if (width != 4 || (offset & 3)) return false;
    const u32 channel = offset >> 16;
    const auto &f = pfifo.cache;
    if (!(f.channel_mode & (1u << channel))) return false;
    if (channel != (f.push1 & 0x1f)) {
        if (!(pfifo.configured & 2)) return false;
        const u32 entry = ramfc_entry(channel);
        switch (offset & 0xffff) {
            case regs::USER_DMA_PUT: value = instance_dword(entry + 0x00); return true;
            case regs::USER_DMA_GET: value = instance_dword(entry + 0x04); return true;
            case regs::USER_REF: value = instance_dword(entry + 0x08); return true;
            default: return false;
        }
    }
    switch (offset & 0xffff) {
        case regs::USER_DMA_PUT: value = f.dma_put; return true;
        case regs::USER_DMA_GET: guard_ring_lap(f.dma_put, false); value = told_get(); return true;
        case regs::USER_REF: value = f.ref; return true;
        default: return false;
    }
}

bool core::user_write(u32 offset, u8 width, u32 value) {
    if (width != 4 || (offset & 3)) return false;
    const u32 channel = offset >> 16;
    auto &f = pfifo.cache;
    if (!(f.channel_mode & (1u << channel))) return false;
    if (channel != (f.push1 & 0x1f) && (cache1_busy() || !switch_channel(channel))) {
        if (!(pfifo.configured & 2)) return false;
        const u32 entry = ramfc_entry(channel);
        switch (offset & 0xffff) {
            case regs::USER_DMA_PUT:
                instance_write_dword(entry + 0x00, value & 0x1ffffffcu);
                pfifo.requested |= 1u << channel;
                return true;
            case regs::USER_DMA_GET: instance_write_dword(entry + 0x04, value & 0x1ffffffcu); return true;
            case regs::USER_REF: instance_write_dword(entry + 0x08, value); return true;
            default: return false;
        }
    }
    switch (offset & 0xffff) {
        case regs::USER_DMA_PUT: guard_ring_lap(value & 0x1ffffffcu, true); return f.write(0x1240, value);
        case regs::USER_DMA_GET: new_push_ring(value & 0x1ffffffcu); return f.write(0x1244, value);
        case regs::USER_REF: return f.write(0x1248, value);
        default: return false;
    }
}

// RAMFC holds each channel's CACHE1 context: 64-byte entries when bit 16 of the RAMFC register
// is set (the NV17-style layout, which adds acquire, semaphore and subroutine state), 32-byte
// ones otherwise. The instance and the DMA dword count share the fourth word.
u32 core::ramfc_entry(u32 channel) const {
    return pfifo.context_base() + channel * ((pfifo.ramfc & 0x10000) ? 64u : 32u);
}

void core::ramfc_save(u32 channel) {
    const auto &f = pfifo.cache;
    const u32 e = ramfc_entry(channel);
    instance_write_dword(e + 0x00, f.dma_put);
    instance_write_dword(e + 0x04, f.dma_get);
    instance_write_dword(e + 0x08, f.ref);
    instance_write_dword(e + 0x0c, (f.dma_instance & 0xffff) | (f.dcount << 16));
    instance_write_dword(e + 0x10, f.dma_state);
    instance_write_dword(e + 0x14, f.dma_fetch);
    instance_write_dword(e + 0x18, f.engine);
    instance_write_dword(e + 0x1c, f.pull1);
    if (!(pfifo.ramfc & 0x10000)) return;
    instance_write_dword(e + 0x20, f.acquire0);
    instance_write_dword(e + 0x24, f.acquire1);
    instance_write_dword(e + 0x28, f.acquire2);
    instance_write_dword(e + 0x2c, f.semaphore);
    instance_write_dword(e + 0x30, f.subroutine);
}

void core::ramfc_load(u32 channel) {
    auto &f = pfifo.cache;
    const u32 e = ramfc_entry(channel);
    f.dma_put = instance_dword(e + 0x00);
    f.dma_get = instance_dword(e + 0x04);
    new_push_ring(f.dma_get);
    f.ref = instance_dword(e + 0x08);
    const u32 instance = instance_dword(e + 0x0c);
    f.dma_instance = instance & 0xffff;
    f.dma_ctl &= ~f.dma_ctl_valid;
    f.dcount = instance >> 16;
    f.dma_state = instance_dword(e + 0x10);
    f.dma_fetch = instance_dword(e + 0x14);
    f.engine = instance_dword(e + 0x18);
    f.pull1 = instance_dword(e + 0x1c);
    if (!(pfifo.ramfc & 0x10000)) return;
    f.acquire0 = instance_dword(e + 0x20);
    f.acquire1 = instance_dword(e + 0x24);
    f.acquire2 = instance_dword(e + 0x28);
    f.semaphore = instance_dword(e + 0x2c);
    f.subroutine = instance_dword(e + 0x30);
}

// CACHE1 caches the pushbuffer's DMA object, and the pusher refills the cache from DMA_INSTANCE
// whenever it is invalid, whether or not the channel runs: the NV20 driver loads a channel (the
// null channel 31 too), clears VALID and polls DMA_CTL for up to five seconds for it to return.
void core::load_dma_cache() {
    auto &f = pfifo.cache;
    if (f.dma_ctl & f.dma_ctl_valid) return;
    const dma_object object = dma_decode((f.dma_instance & 0xffffu) << 4);
    f.dma_ctl = f.dma_ctl_valid | (object.adjust & 0xffcu) | static_cast<u32>(object.page_table) << 12 | static_cast<u32>(object.linear) << 13 |
              static_cast<u32>(object.target) << 16;
    f.dma_limit = object.limit;
}

// PFIFO reassigns CACHE1 only while CACHES allows it, to a channel in DMA mode, once software has
// placed RAMFC, and only while CACHE1 is free to change channels. The outgoing channel's context
// goes back to its entry. The switch also opens DMA_PUSH access for the incoming channel. Drivers
// retire a channel by loading the null context with access closed and start the next one with
// nothing but its PUT, so the hardware must reopen it: nouveau's channel stop, and the 45.23
// driver's channel 0.
bool core::switch_channel(u32 channel) {
    auto &f = pfifo.cache;
    if (!(f.caches & 1) || !(pfifo.configured & 2) || !(f.channel_mode & (1u << channel))) return false;
    const u32 outgoing = f.push1 & 0x1f;
    ramfc_save(outgoing);
    if (f.dma_get != f.dma_put && (f.channel_mode & (1u << outgoing))) pfifo.unfinished |= 1u << outgoing;
    ramfc_load(channel);
    pfifo.unfinished &= ~(1u << channel);
    pfifo.requested &= ~(1u << channel);
    pfifo.held = false;
    f.push1 = 0x100 | channel;
    f.dma_push |= 1;
    return true;
}

// Before NV40 CACHE1 has no backing store, so PFIFO gives it to another channel only once it is
// empty. The NV20 RM's own channel waits at the NOP completing its NOTIFY: had the next PUT taken
// CACHE1 there, the NOP would never run and the RM would reset the GPU as hung.
bool core::cache1_busy() const {
    const auto &f = pfifo.cache;
    return pfifo.held || (f.pull0 & 0x100) || (f.dma_state & 0xe0000000u);
}

bool core::switch_to_requested_channel() {
    pfifo.requested &= ~(1u << (pfifo.cache.push1 & 0x1f));
    while (pfifo.requested) {
        const u32 channel = static_cast<u32>(std::countr_zero(pfifo.requested));
        pfifo.requested &= ~(1u << channel);
        if (switch_channel(channel)) return true;
    }
    return false;
}

bool core::resume_unfinished_channel() {
    const u32 current = pfifo.cache.push1 & 0x1f;
    for (u32 channel = 0; channel < 32; ++channel)
        if (channel != current && (pfifo.unfinished & (1u << channel))) return switch_channel(channel);
    return false;
}

bool core::pbus_read(u32 offset, u8 width, u32 &value) const {
    if (offset == regs::PBUS_CALIBRATION_SAMPLE) {
        constexpr i32 enable = pbus_index(regs::PBUS_CALIBRATION_ENABLE);
        constexpr i32 select = pbus_index(regs::PBUS_CALIBRATION_SELECT);
        constexpr u32 initialized = (1u << enable) | (1u << select);
        if (width != 4 || (pbus.written & initialized) != initialized ||
            pbus.controls[enable] != 0x000f0f0f ||
            (pbus.controls[select] & ~7u) != 0x00040000) return false;
        if (model.calibration_samples.size() < 8) return false;
        value = model.calibration_samples[pbus.controls[select] & 7];
        return true;
    }
    const i32 n = pbus_index(offset);
    if (width != 4 || n < 0 || !(pbus.written & (1u << n))) return false;
    value = pbus.controls[n];
    return true;
}

bool core::pbus_write(u32 offset, u8 width, u32 value) {
    const i32 n = pbus_index(offset);
    if (width != 4 || n < 0) return false;
    pbus.controls[n] = value;
    pbus.written |= 1u << n;
    return true;
}

bool core::pstraps_read(u32 offset, u8 width, u32 &value) const {
    if (width != 4 || offset != regs::PSTRAPS_CONFIG) return false;
    value = straps.overridden ? straps.value : board_straps;
    return true;
}

bool core::pstraps_write(u32 offset, u8 width, u32 value) {
    if (width != 4 || offset != regs::PSTRAPS_CONFIG) return false;
    straps.overridden = value & regs::strap_override;
    straps.value = straps.overridden ? value : board_straps;
    return true;
}

}
