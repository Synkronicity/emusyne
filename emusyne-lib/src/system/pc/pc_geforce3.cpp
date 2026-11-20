#include "pc_geforce3.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace PC {
namespace {
constexpr u32 PRAMIN = NVxx::regs::PRAMIN, PRAMIN_BYTES = NVxx::regs::instance_bytes;
constexpr u32 PROM = 0x300000, PROM_BYTES = 0x10000;
constexpr u32 PBUS_PCI = NVxx::regs::PBUS_PCI_BASE, PBUS_PCI_END = NVxx::regs::PBUS_PCI_END;
constexpr u32 PRMVGA = 0x0a0000, PRMVGA_BYTES = 0x20000;

u32 rom_image_bytes(std::span<const u8> vbios) {
    u32 bytes = 2048; // smallest expansion ROM BAR
    while (bytes < vbios.size() && bytes < (16u << 20)) bytes <<= 1;
    return bytes;
}
}

geforce3::geforce3(const profile &card, std::span<const u8> vbios)
    : straps(card.straps), vram(card.vram_bytes), gpu(NVxx::nv20(card.straps), card.vram_bytes) {
    load_vbios(vbios);
    gpu.board_straps = straps;
    bind_port();
    reset();
}

geforce3::~geforce3() {
    set_trace(nullptr);
}

void geforce3::set_trace(std::FILE *file) {
    if (trace) {
        trace_flush();
        std::fclose(trace);
    }
    trace = file;
    trace_last = {};
    mmio_read_handler = trace ? &geforce3::mmio_read_as<true> : &geforce3::mmio_read_as<false>;
    mmio_write_handler = trace ? &geforce3::mmio_write_as<true> : &geforce3::mmio_write_as<false>;
    vram_write_handler = trace ? &geforce3::vram_write_as<true> : &geforce3::vram_write_as<false>;
    gpu.port.method_observed = !trace ? nullptr : +[](void *c, u32 subchannel, u32 method, u32 parameter, bool implemented) {
        auto &card = *static_cast<geforce3 *>(c);
        const u32 channel = card.gpu.pfifo.cache.push1 & 0x1f;
        card.trace_access('M', (channel << 24) | (subchannel << 16) | method, 4, parameter, implemented);
    };
}

void geforce3::trace_flush() {
    if (trace_last.repeats) std::fprintf(trace, "  x%llu\n", static_cast<unsigned long long>(trace_last.repeats));
    trace_last.repeats = 0;
}

void geforce3::trace_access(char direction, u32 offset, u8 width, u32 value, bool answered) {
    const trace_record record{direction, width, answered, offset, value, 0};
    if (record == trace_last) {
        ++trace_last.repeats;
        return;
    }
    trace_flush();
    trace_last = record;
    std::fprintf(trace, "%c %06x %u %08x%s\n", direction, offset, width, value, answered ? "" : " ?");
}

void geforce3::load_vbios(std::span<const u8> vbios) {
    rom.assign(rom_image_bytes(vbios), 0xff);
    std::copy_n(vbios.begin(), std::min(vbios.size(), rom.size()), rom.begin());
}

void geforce3::bind_port() {
    auto &p = gpu.port;
    p.context = this;
    p.memory = [](void *c) { return static_cast<geforce3 *>(c)->vram.data(); };
    p.backing_address = [](void *, u32 address) { return address; };
    p.coherent_write = [](void *c, u32 offset, const void *data, u32 size) {
        std::memcpy(static_cast<geforce3 *>(c)->vram.data() + offset, data, size);
    };
    // AGP targets need the chipset's GART.
    p.dma_memory = [](void *c, const NVxx::dma_address &at, u32 size) -> const u8 * {
        auto &card = *static_cast<geforce3 *>(c);
        return at.target == NVxx::dma_target::pci && card.system_memory ? card.system_memory(card.board, at.address, size)
                                                                          : nullptr;
    };
    // Raster status reads the beam: its line, and vertical blank from Input Status 1.
    p.beam = [](void *c, u32 &line, bool &vblank) {
        const auto &card = *static_cast<geforce3 *>(c);
        if (!card.scanline || !card.input_status1) return false;
        line = card.scanline(card.board);
        vblank = card.input_status1(card.board) & 0x08;
        return true;
    };
    // The card's own windows answer a PCI store before memory does. NVIDIA's drivers flip that way:
    // M2MF copies the next start address into PCRTC_START through a PCI DMA object aimed at BAR0,
    // so the flip lands in order with the frame's commands.
    p.dma_write = [](void *c, const NVxx::dma_address &at, const void *data, u32 size) {
        auto &card = *static_cast<geforce3 *>(c);
        if (at.target != NVxx::dma_target::pci) return false;
        if (card.own_window_write(at.address, data, size)) return true;
        return card.system_write && card.system_write(card.board, at.address, data, size);
    };
    p.renderer_wait = [](void *c) {
        auto &card = *static_cast<geforce3 *>(c);
        if (card.wake) card.wake(card.board, renderer_poll_ns);
    };
}

bool geforce3::own_window_write(u32 address, const void *data, u32 size) {
    const u8 *bytes = static_cast<const u8 *>(data);
    u32 offset = 0;
    if (size && mmio_offset(address, size, offset)) {
        for (u32 done = 0; done < size;) {
            const u32 width = ((offset + done) & 3) == 0 && size - done >= 4 ? 4 : 1;
            u32 value = 0;
            std::memcpy(&value, bytes + done, width);
            mmio_write(offset + done, static_cast<u8>(width), value);
            done += width;
        }
        return true;
    }
    if (size && vram_offset(address, size, offset)) {
        for (u32 done = 0; done < size; ++done) vram_write(offset + done, 1, bytes[done]);
        return true;
    }
    return false;
}

void geforce3::reset() {
    gpu.reset();
    pci = {};
    rma_address = rma_data = 0;
    // Standalone cards load their subsystem id from ROM offset 54h (straps
    // bit 1); an onboard device leaves it zero for the system BIOS to write.
    if (straps & 2)
        for (u32 i = 0; i < 4; ++i) pci.subsystem |= static_cast<u32>(rom[0x54 + i]) << (i * 8);
}

// AGP 2.0 status: request depth 32, sideband addressing, fast writes and 4x
// unless the corresponding strap disables them. 1x/2x are always offered.
u32 geforce3::agp_status() const {
    u32 status = 0x1f000000u | 0x3;
    if (!(straps & (1u << 9))) status |= 0x4;
    if (!(straps & (1u << 10))) status |= 1u << 9;
    if (!(straps & (1u << 11))) status |= 1u << 4;
    return status;
}

// Type-0 header plus the NV configuration words: 40h subsystem write alias, 44h AGP,
// 50h ROM shadow, 54h VGA decode, 60h PM.
u32 geforce3::config_read(u8 reg) const {
    switch (reg & 0xfc) {
        case 0x00: return (static_cast<u32>(device_id()) << 16) | 0x10de;
        case 0x04: return 0x02b00000u | pci.command;
        case 0x08: return 0x03000000u | (gpu.model.pmc_boot_0 & 0xff);
        case 0x0c: return (static_cast<u32>(pci.latency) << 8) | pci.cache_line;
        case 0x10: return pci.bar0;
        case 0x14: return pci.bar1 | 0x8;
        case 0x18: return pci.bar2 | 0x8;
        case 0x2c: return pci.subsystem;
        case 0x30: return pci.rom_bar;
        case 0x34: return 0x60;
        case 0x3c: return 0x01050100u | pci.interrupt_line;
        case 0x40: return pci.subsystem;
        case 0x44: return 0x00200002u;
        case 0x48: return agp_status();
        case 0x4c: return pci.agp_command;
        case 0x50: return pci.rom_shadow;
        case 0x54: return pci.vga_enable;
        case 0x60: return 0x00024401u;
        case 0x64: return pci.power_state;
        default: return 0;
    }
}

void geforce3::config_write(u8 reg, u32 value, u32 mask) {
    const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
    switch (reg & 0xfc) {
        // I/O, memory, bus master, palette snoop, parity, SERR and fast
        // back-to-back enables are retained.
        case 0x04: pci.command = static_cast<u16>(merge(pci.command) & 0x0367); break;
        case 0x0c: {
            const u32 next = merge((static_cast<u32>(pci.latency) << 8) | pci.cache_line);
            pci.cache_line = static_cast<u8>(next);
            pci.latency = static_cast<u8>(next >> 8);
            break;
        }
        // Base registers keep only the bits above their size, which is what
        // makes the all-ones sizing probe read back the size mask.
        case 0x10: pci.bar0 = merge(pci.bar0) & ~(bar0_bytes() - 1); break;
        case 0x14: pci.bar1 = merge(pci.bar1) & ~(bar1_bytes() - 1); break;
        case 0x18: pci.bar2 = merge(pci.bar2) & ~(bar2_bytes - 1); break;
        case 0x30: pci.rom_bar = merge(pci.rom_bar) & (~static_cast<u32>(rom.size() - 1) | 1); break;
        case 0x3c: pci.interrupt_line = static_cast<u8>(merge(pci.interrupt_line)); break;
        case 0x40: pci.subsystem = merge(pci.subsystem); break;
        // Master command: request depth, SBA, AGP and FW enables, data rate.
        case 0x4c: pci.agp_command = merge(pci.agp_command) & 0xff000317u; break;
        case 0x50: pci.rom_shadow = static_cast<u8>(merge(pci.rom_shadow) & 1); break;
        case 0x54: pci.vga_enable = static_cast<u8>(merge(pci.vga_enable) & 1); break;
        case 0x64: pci.power_state = static_cast<u8>(merge(pci.power_state) & 3); break;
        default: break; // read-only identity and capability words
    }
}

bool geforce3::mmio_offset(u32 address, u32 width, u32 &offset) const {
    if (!(pci.command & 2) || !pci.bar0 || address < pci.bar0) return false;
    offset = address - pci.bar0;
    return offset < bar0_bytes() && width <= bar0_bytes() - offset;
}

bool geforce3::vram_offset(u32 address, u32 width, u32 &offset) const {
    if (!(pci.command & 2) || !pci.bar1 || address < pci.bar1) return false;
    offset = address - pci.bar1;
    // BAR1 is never smaller than VRAM; its upper part aliases.
    if (offset >= bar1_bytes() || width > bar1_bytes() - offset) return false;
    offset &= static_cast<u32>(vram.size() - 1);
    return width <= vram.size() - offset;
}

bool geforce3::rom_offset(u32 address, u32 width, u32 &offset) const {
    const u32 base = pci.rom_bar & ~static_cast<u32>(rom.size() - 1);
    if (!(pci.command & 2) || !(pci.rom_bar & 1) || !base || address < base) return false;
    offset = address - base;
    return offset < rom.size() && width <= rom.size() - offset;
}

// With the shadow enabled the ROM aperture shows the VBIOS copy at RAMIN
// offset 0 and PROM stops answering; otherwise both read the EEPROM image.
u8 geforce3::rom_read(u32 offset) const {
    if (pci.rom_shadow & 1) return vram[gpu.instance_address(offset & (PRAMIN_BYTES - 1))];
    return rom[offset & (rom.size() - 1)];
}

void geforce3::advance_timer() {
    if (clock_ns) gpu.ptimer.advance(clock_ns(board), gpu.timer_clock_hz(), 1'000'000'000);
}

void geforce3::poll() {
    advance_timer(); // the notifiers carry PTIMER's time
    gpu.advance_renderer();
    gpu.pfifo_pull();
    if (irq_changed) irq_changed(board);
    if (gpu.renderer_waiting() && wake) wake(board, renderer_poll_ns);
}

void geforce3::vblank() {
    if (trace) {
        trace_flush();
        std::fprintf(trace, "V start=%08x commands=%zu\n", scanout_state().start, gpu.host.render_commands.size());
    }
    gpu.vblank();
    if (irq_changed) irq_changed(board);
}

template<bool traced>
bool geforce3::mmio_read_as(u32 offset, u8 width, u32 &value) {
    advance_timer();
    const bool answered = bar0_read(offset, width, value);
    if (irq_changed) irq_changed(board);
    // TIME and the PFB 100080h poll are the driver's delay loops.
    if constexpr (traced)
        if (offset != 0x9400 && offset != 0x9410 && offset != 0x100080)
            trace_access('R', offset, width, answered ? value : 0, answered);
    return answered;
}

template<bool traced>
bool geforce3::mmio_write_as(u32 offset, u8 width, u32 value) {
    advance_timer();
    const bool answered = bar0_write(offset, width, value);
    if constexpr (traced) trace_access('W', offset, width, value, answered);
    if (irq_changed) irq_changed(board);
    return answered;
}

bool geforce3::bar0_read(u32 offset, u8 width, u32 &value) {
    if (offset >= PRAMIN && offset < PRAMIN + PRAMIN_BYTES) {
        value = 0;
        for (u32 i = 0; i < width; ++i)
            value |= static_cast<u32>(vram[gpu.instance_address((offset - PRAMIN + i) & (PRAMIN_BYTES - 1))]) << (i * 8);
        return true;
    }
    if (offset >= PROM && offset < PROM + PROM_BYTES) {
        value = 0;
        if (pci.rom_shadow & 1) return true; // EEPROM disconnected while shadowed
        for (u32 i = 0; i < width; ++i) value |= static_cast<u32>(rom[(offset - PROM + i) & (rom.size() - 1)]) << (i * 8);
        return true;
    }
    if (offset >= PBUS_PCI && offset < PBUS_PCI_END) {
        if ((offset & 3) + width > 4) return false;
        value = config_read(static_cast<u8>(offset - PBUS_PCI)) >> ((offset & 3) * 8);
        if (width < 4) value &= (1u << (width * 8)) - 1;
        return true;
    }
    // The VGA side also answers in BAR0, so drivers reach it without legacy
    // decode: PRMVIO, PRMCIO and PRMDIO at the port numbers, PRMVGA as the
    // A0000 window.
    if (const i32 port = vga_alias_port(offset); port >= 0) {
        value = 0;
        for (u32 i = 0; i < width; ++i) value |= static_cast<u32>(vga_port_read(static_cast<u16>(port + i))) << (i * 8);
        return true;
    }
    if (offset >= PRMVGA && offset + width <= PRMVGA + PRMVGA_BYTES) {
        value = 0;
        for (u32 i = 0; i < width; ++i) value |= static_cast<u32>(vga_mem_read(0xa0000 + offset - PRMVGA + i)) << (i * 8);
        return true;
    }
    return gpu.read(offset, width, value);
}

bool geforce3::bar0_write(u32 offset, u8 width, u32 value) {
    if (offset >= PRAMIN && offset < PRAMIN + PRAMIN_BYTES) {
        for (u32 i = 0; i < width; ++i)
            vram[gpu.instance_address((offset - PRAMIN + i) & (PRAMIN_BYTES - 1))] = static_cast<u8>(value >> (i * 8));
        return true;
    }
    if (offset >= PROM && offset < PROM + PROM_BYTES) return true;
    if (offset >= PBUS_PCI && offset < PBUS_PCI_END) {
        if ((offset & 3) + width > 4) return false;
        const u32 shift = (offset & 3) * 8;
        const u32 mask = width == 4 ? 0xffffffffu : ((1u << (width * 8)) - 1) << shift;
        config_write(static_cast<u8>(offset - PBUS_PCI), value << shift, mask);
        return true;
    }
    if (const i32 port = vga_alias_port(offset); port >= 0) {
        for (u32 i = 0; i < width; ++i) vga_port_write(static_cast<u16>(port + i), static_cast<u8>(value >> (i * 8)));
        return true;
    }
    if (offset >= PRMVGA && offset + width <= PRMVGA + PRMVGA_BYTES) {
        for (u32 i = 0; i < width; ++i) vga_mem_write(0xa0000 + offset - PRMVGA + i, static_cast<u8>(value >> (i * 8)));
        return true;
    }
    return gpu.write(offset, width, value);
}

void geforce3::note_unsupported(u32 offset, u32 value, u8 width, bool write) {
    for (const unsupported_access &seen : unsupported)
        if (seen.offset == offset && seen.write == write) return;
    if (unsupported.size() >= 256) return;
    unsupported.push_back({offset, value, width, write});
    if (write) std::fprintf(stderr, "[geforce3] unsupported write %06x = %08x (%u bytes)\n", offset, value, width);
    else std::fprintf(stderr, "[geforce3] unsupported read %06x (%u bytes)\n", offset, width);
}

u32 geforce3::vram_read(u32 offset, u8 width) const {
    gpu.settle_memory(offset, offset + width);
    u32 value = 0;
    std::memcpy(&value, vram.data() + offset, width);
    return value;
}

template<bool traced>
void geforce3::vram_write_as(u32 offset, u8 width, u32 value) {
    gpu.settle_memory(offset, offset + width);
    if constexpr (traced)
        if (offset >= vram.size() - NVxx::regs::instance_bytes) trace_access('V', offset, width, value, true);
    std::memcpy(vram.data() + offset, &value, width);
}

}
