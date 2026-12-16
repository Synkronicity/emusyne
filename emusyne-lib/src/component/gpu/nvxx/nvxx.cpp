#include "nvxx.h"
#include <memory>
#include "regs.h"
#include "helpers/report_unmodelled.h"

#include <iterator>

namespace NVxx {
namespace {
// Assigning from {} built a value-initialized temporary on the stack first: a secondary thread's
// 512 KiB on macOS, Windows' 1 MiB main stack.
template<class T> void reinitialize(T &value) {
    std::destroy_at(&value);
    std::construct_at(&value);
}
}

void core::reset() {
    engines = enable_kept = regs::engine_mask;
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
    graphics_channel = context_channel = no_graphics_channel;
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
    commands_done_at = 0;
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
bool user_space(u32 offset) { return offset >= regs::NV_USER; }

// USER fills the aperture's upper 8 MiB: 128 64 KiB strides for 32 channels. A stride above 31 is taken as channel
// (stride & 31). Inferred, not measured: envytools documents 32 strides from NV10 on and nothing above them, NV1-NV3
// decoded all 128 (7-bit channel ids), and a channel id narrowed to 5 bits in a decoder that still takes the whole
// window aliases so. Under xemu, WTA Tour Tennis (pausing, issue 14) and Unreal Championship 2 read up there.
u32 user_offset(const char *chip, u32 offset) {
    const u32 at = offset - regs::NV_USER;
    if (at < regs::user_bytes) return at;
    report_unmodelled(chip, "a USER access above channel 31 (the channel's low 5 bits assumed; offset)", offset);
    return at & (regs::user_bytes - 1);
}
}

// The pusher runs by itself on hardware.
bool core::read(u32 offset, u8 width, u32 &value) {
    if ((width != 1 && width != 2 && width != 4) || static_cast<u64>(offset) + width > regs::aperture_size) return false;
    if (!engine_registers_enabled(offset)) {
        // A register of an engine PMC_ENABLE holds off: the console goes on (pbkit's interrupt handler reads PFIFO's
        // DEBUG_0 within its own PFIFO reset); what the read returns there is unmeasured.
        report_unmodelled("NV2A", "a read of an engine's register while PMC_ENABLE holds the engine off (0 assumed)", offset);
        value = 0;
        return true;
    }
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
    const i32 slot = width == 4 ? retained_index(offset) : -1;
    if (slot < 0) return false;
    value = retained[slot];
    return true;
}

bool core::write(u32 offset, u8 width, u32 value) {
    if ((width != 1 && width != 2 && width != 4) ||
        static_cast<u64>(offset) + width > regs::aperture_size || !engine_registers_enabled(offset)) return false;
    if (write_modelled(offset, width, value)) {
        // The job's, unless the channel is held: the CPU's thread looks at the hold, a word away, itself.
        if (pull_job_mode >= 2 && !pull_inline && user_space(offset) && !pulling && !pfifo.held) pull_deferred = true;
        else if (pfifo_block(offset) || user_space(offset)) pfifo_pull();
        return true;
    }
    const i32 slot = width == 4 ? retained_index(offset) : -1;
    if (slot < 0) return false;
    retained[slot] = value;
    return true;
}

bool core::read_modelled(u32 offset, u8 width, u32 &value) {
    if (offset >= regs::NV_USER) return user_read(user_offset(model.name, offset), width, value); // read/write bound the aperture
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
    if (offset >= regs::NV_USER) return user_write(user_offset(model.name, offset), width, value); // read/write bound the aperture
    if (offset >= regs::PGRAPH && offset < regs::PGRAPH + regs::pgraph_bytes) {
        const u32 at = offset - regs::PGRAPH;
        if (model.driver_switches_contexts && at == 0x788) return width == 4 && graphics_context_transfer(value);
        const bool written = pgraph.write(at, width, value);
        if (model.driver_switches_contexts && (at == 0x144 || at == 0x148)) graphics_context_registers_changed();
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
}
