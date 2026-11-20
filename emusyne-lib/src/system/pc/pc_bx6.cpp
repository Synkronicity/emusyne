#include "pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"

#include <algorithm>
#include <cstring>

namespace PC {
namespace {

void put16(std::array<u8, 256> &config, u8 reg, u16 value) {
    config[reg] = static_cast<u8>(value);
    config[reg + 1] = static_cast<u8>(value >> 8);
}

void put32(std::array<u8, 256> &config, u8 reg, u32 value) {
    for (u8 i = 0; i != 4; ++i) config[reg + i] = static_cast<u8>(value >> (i * 8));
}

void identify(std::array<u8, 256> &config, u16 device, u8 revision,
              u8 base_class, u8 sub_class, u8 prog_if = 0) {
    put16(config, 0x00, 0x8086);
    put16(config, 0x02, device);
    config[0x08] = revision;
    config[0x09] = prog_if;
    config[0x0a] = sub_class;
    config[0x0b] = base_class;
}

} // namespace

void bx6_chipset::reset(u32 ram_bytes) {
    host.fill(0);
    agp.fill(0);
    isa.fill(0);
    usb.fill(0);
    pm.fill(0);
    smbus.reset(ram_bytes);
    flash.reset();
    smbus_irq_level = false;
    pm_status = pm_enable = pm_control = pm_global_enable = 0;
    pm_gpio_output = 0x7fff'bfffu;
    pm_timer_last_half = 0;

    // Intel 82443BX host bridge power-on register map, device 0. BX6 has AGP enabled and SDRAM
    // DIMM slots; BIOS derives actual row boundaries from SPD.
    identify(host, 0x7190, 0x02, 0x06, 0x00);
    put16(host, 0x04, 0x0006);
    put16(host, 0x06, 0x0210);
    put32(host, 0x10, 0x00000008);
    host[0x34] = 0xa0;
    host[0x57] = 0x28;
    host[0x58] = 0x03;
    std::fill(host.begin() + 0x60, host.begin() + 0x68, 0x01);
    host[0x71] = 0x1f; // Intel reserved, read-only power-on value
    host[0x72] = 0x02;
    host[0x73] = 0x38;
    host[0x7b] = 0x38;
    host[0x90] = 0x80;
    host[0xa0] = 0x02; // AGP capability ID
    host[0xa2] = 0x10; // AGP capability register version
    host[0xa4] = 0x03;
    host[0xa5] = 0x02;
    host[0xa7] = 0x1f;

    // The AGP bus is a distinct PCI-to-PCI bridge at device 1.
    identify(agp, 0x7191, 0x00, 0x06, 0x04);
    put16(agp, 0x06, 0x0220);
    agp[0x0e] = 0x01;
    agp[0x1c] = 0xf0;
    put16(agp, 0x1e, 0x02a0);
    put16(agp, 0x20, 0xfff0);
    put16(agp, 0x24, 0xfff0);
    agp[0x3e] = 0x80;

    // 82371EB PIIX4E lives at device 7.
    identify(isa, 0x7110, 0x02, 0x06, 0x01);
    put16(isa, 0x04, 0x0007);
    put16(isa, 0x06, 0x0280);
    isa[0x0e] = 0x80;
    isa[0x4c] = 0x4d;
    isa[0x4e] = 0x03;
    std::fill(isa.begin() + 0x60, isa.begin() + 0x64, 0x80);
    isa[0x64] = 0x10;
    isa[0x69] = 0x02;
    isa[0xb0] = 0x00;
    isa[0xcb] = 0x21;

    identify(usb, 0x7112, 0x02, 0x0c, 0x03);
    put16(usb, 0x06, 0x0280);
    usb[0x20] = 0x01; // UHCI I/O BAR type
    usb[0x3d] = 0x04;

    identify(pm, 0x7113, 0x02, 0x06, 0x80);
    put16(pm, 0x06, 0x0280);
    pm[0x40] = 0x01; // PMBASE I/O BAR, 64-byte aligned
    pm[0x90] = 0x01; // SMBBA I/O BAR, BIOS selects the actual 16-byte base
}

u8 core::bx6_pci_read8(u8 dev, u8 fn, u8 reg) const {
    if (dev == 0 && fn == 0) {
        if (reg >= 0x59 && reg <= 0x5f) return io.pci_pam[reg - 0x59];
        return bx6.host[reg];
    }
    if (dev == 1 && fn == 0) return bx6.agp[reg];
    if (dev != 7) return 0xff;
    if (fn == 0) {
        if (reg >= 0x60 && reg <= 0x63) return io.pci_pirq[reg - 0x60];
        return bx6.isa[reg];
    }
    if (fn == 1) {
        if (reg < 4) return static_cast<u8>(0x71118086u >> (8 * reg));
        if (reg == 4) return static_cast<u8>(io.pci_ide_command);
        if (reg == 5) return static_cast<u8>(io.pci_ide_command >> 8);
        if (reg == 6) return 0x80;
        if (reg == 7) return 0x02;
        if (reg == 8) return 0x02;
        if (reg == 9) return 0x80; // compatibility channels; PIIX4 PCI class value
        if (reg == 0x0a) return 0x01;
        if (reg == 0x0b) return 0x01;
        if (reg >= 0x10 && reg < 0x20) return 0; // legacy compatibility ports
        if (reg >= 0x20 && reg < 0x24)
            return static_cast<u8>(io.pci_ide_bar4 >> (8 * (reg - 0x20)));
        if (reg >= 0x40 && reg < 0x44) return io.pci_ide_idetim[reg - 0x40];
        if (reg == 0x3c) return io.pci_ide_intline;
        return 0;
    }
    if (fn == 2) return bx6.usb[reg];
    if (fn == 3) return bx6.pm[reg];
    return 0xff;
}

void core::bx6_pci_write8(u8 dev, u8 fn, u8 reg, u8 val) {
    if (dev == 0 && fn == 0) {
        if (reg >= 0x59 && reg <= 0x5f) {
            io.pci_pam[reg - 0x59] = val & (reg == 0x59 ? 0x30 : 0x33);
            return;
        }
        // These are the Intel 82443BX's documented software-programmable controls.
        // POST can write and read back the DRAM geometry it learned from SPD.
        if ((reg >= 0x04 && reg <= 0x05) || reg == 0x0d ||
            (reg >= 0x10 && reg <= 0x13) || (reg >= 0x2c && reg <= 0x2f) ||
            (reg >= 0x50 && reg <= 0x53) || (reg >= 0x57 && reg <= 0x58) ||
            (reg >= 0x60 && reg <= 0x70) || (reg >= 0x72 && reg <= 0x7a) ||
            (reg >= 0xa8 && reg <= 0xb9)) {
            bx6.host[reg] = val;
            if (reg == 0x10) bx6.host[reg] = (val & 0xf0) | 0x08;
        }
        return;
    }
    if (dev == 1 && fn == 0) {
        if ((reg >= 0x04 && reg <= 0x05) || reg == 0x0d ||
            (reg >= 0x19 && reg <= 0x1d) || (reg >= 0x20 && reg <= 0x27) ||
            reg == 0x3e) bx6.agp[reg] = val;
        return;
    }
    if (dev != 7) return;
    if (fn == 0) {
        if (reg >= 0x60 && reg <= 0x63) {
            io.pci_pirq[reg - 0x60] = val & 0x8f;
            if (reg == 0x60 && agp_card) bx6_card_update_irq();
            return;
        }
        if ((reg >= 0x04 && reg <= 0x05) || reg == 0x0d ||
            (reg >= 0x4c && reg <= 0x4f) || (reg >= 0x64 && reg <= 0x78) ||
            (reg >= 0x80 && reg <= 0x8f) || (reg >= 0xa0 && reg <= 0xaf) ||
            reg == 0xb0 || reg == 0xcb) bx6.isa[reg] = val;
        return;
    }
    if (fn == 1) {
        if (reg == 4 || reg == 5) {
            const u32 shift = (reg - 4) * 8;
            io.pci_ide_command = static_cast<u16>((io.pci_ide_command & ~(0xffu << shift)) |
                                                  (static_cast<u16>(val) << shift));
        } else if (reg >= 0x20 && reg < 0x24) {
            const u32 shift = (reg - 0x20) * 8;
            const u32 candidate = (io.pci_ide_bar4 & ~(0xffu << shift)) |
                                  (static_cast<u32>(val) << shift);
            io.pci_ide_bar4 = (candidate & 0xfff0u) | 1u;
        } else if (reg >= 0x40 && reg < 0x44) {
            io.pci_ide_idetim[reg - 0x40] = val;
        } else if (reg == 0x3c) {
            io.pci_ide_intline = val;
        }
        return;
    }
    if (fn == 2) {
        if (reg == 0x0d || reg == 0x3c) bx6.usb[reg] = val;
        return;
    }
    if (fn == 3) {
        const bool was_decoding = (bx6.pm[4] & 1) && (bx6.pm[0xd2] & 1);
        if (reg == 4) bx6.pm[reg] = val & 1; // SMBus I/O decode gate
        else if (reg == 5 || reg == 0x0d || reg == 0x3c)
            bx6.pm[reg] = val;
        else if (reg == 0x80) bx6.pm[reg] = val & 1; // PMIOSE, independent of PCI IOSE
        else if (reg >= 0x40 && reg <= 0x43)
            bx6.pm[reg] = reg == 0x40 ? static_cast<u8>((val & 0xc0) | 1)
                           : reg == 0x41         ? val : 0;
        else if (reg >= 0x90 && reg <= 0x93)
            bx6.pm[reg] = reg == 0x90        ? static_cast<u8>((val & 0xf0) | 1)
                                           : reg == 0x92 || reg == 0x93 ? 0 : val;
        else if (reg == 0xd2) bx6.pm[reg] = val & 0x0f;
        if (was_decoding && !((bx6.pm[4] & 1) && (bx6.pm[0xd2] & 1))) {
            bx6_smbus_cancel_event();
            bx6.smbus.reset(RAM_size);
        }
        bx6_smbus_update_irq();
    }
}

// The AGP bridge claims type-1 cycles for its secondary bus; the fitted card
// is device 0 there. Unclaimed functions read as absent.
u8 core::bx6_secondary_read8(u8 bus, u8 dev, u8 fn, u8 reg) const {
    if (!agp_card || bus != bx6.agp[0x19] || dev != 0 || fn != 0) return 0xff;
    return static_cast<u8>(agp_card->config_read(reg) >> (8 * (reg & 3)));
}

void core::bx6_secondary_write8(u8 bus, u8 dev, u8 fn, u8 reg, u8 val) {
    if (!agp_card || bus != bx6.agp[0x19] || dev != 0 || fn != 0) return;
    const u32 shift = 8 * (reg & 3);
    agp_card->config_write(reg, static_cast<u32>(val) << shift, 0xffu << shift);
}

// Only the BX6 has an AGP slot.
bool core::fit_agp_card(const geforce3::profile &card, std::span<const u8> vbios) {
    if (board != board_kind::bx6) return false;
    agp_card = std::make_unique<geforce3>(card, vbios);
    agp_card->vga = &vga;
    agp_card->board = this;
    agp_card->input_status1 = [](void *board) { return static_cast<const core *>(board)->vga_input_status1(); };
    agp_card->scanline = [](void *board) { return static_cast<const core *>(board)->vga_scanline(); };
    agp_card->clock_ns = [](void *board) { return static_cast<const core *>(board)->bx6_now_ns(); };
    agp_card->irq_changed = [](void *board) { static_cast<core *>(board)->bx6_card_update_irq(); };
    agp_card->wake = [](void *board, u64 ns) { static_cast<core *>(board)->bx6_card_wake(ns); };
    agp_card->system_memory = [](void *board, u32 physical, u32 size) -> const u8 * {
        const auto &pc = *static_cast<const core *>(board);
        return static_cast<u64>(physical) + size <= pc.RAM_size ? pc.ram_at(physical) : nullptr;
    };
    agp_card->system_write = [](void *board, u32 physical, const void *data, u32 size) {
        auto &pc = *static_cast<core *>(board);
        if (static_cast<u64>(physical) + size > pc.RAM_size) return false;
        pc.device_write(physical, data, size);
        return true;
    };
    return true;
}

// A memory cycle crosses the bridge when it lies in the memory or prefetchable
// window (bases/limits in 1 MiB units, limit inclusive). The bridge's command
// enables are storage only on the 82443BX (PCICMD1: "Not applicable"). The
// target BAR decides whether anything answers.
bool core::agp_forwards(u32 address, u32 width) const {
    if (board != board_kind::bx6 || !width) return false;
    const u64 end = static_cast<u64>(address) + width - 1;
    const auto window = [&](u8 reg) {
        const u32 base = (bx6.agp[reg] | (static_cast<u32>(bx6.agp[reg + 1]) << 8)) & 0xfff0;
        const u32 limit = (bx6.agp[reg + 2] | (static_cast<u32>(bx6.agp[reg + 3]) << 8)) & 0xfff0;
        return base <= limit && address >= (static_cast<u64>(base) << 16) && end <= ((static_cast<u64>(limit) << 16) | 0xfffff);
    };
    return window(0x20) || window(0x24);
}

// BCTRL VGA_EN sends the legacy VGA ranges across the bridge whatever its
// windows say; NBXCFG MDAP keeps the MDA subset on PCI for a second,
// monochrome adapter (82443BX datasheet 3.3.14, 3.4.21, 4.1.5.3). A cycle the
// card does not decode ends in a master abort: reads float high.
bool core::agp_vga_port(u16 port) const {
    if (board != board_kind::bx6 || !(bx6.agp[0x3e] & 8)) return false;
    const u16 legacy = port & 0x3ff; // A[15:10] are not decoded
    if (!((legacy >= 0x3b0 && legacy <= 0x3bb) || (legacy >= 0x3c0 && legacy <= 0x3df))) return false;
    const bool mda = legacy == 0x3b4 || legacy == 0x3b5 || legacy == 0x3b8 || legacy == 0x3b9 ||
                     legacy == 0x3ba || legacy == 0x3bf;
    return !(mda && (bx6.host[0x50] & 0x20));
}

bool core::agp_vga_memory(u32 address) const {
    if (board != board_kind::bx6 || !(bx6.agp[0x3e] & 8)) return false;
    return !(address >= 0xb0000 && address < 0xb8000 && (bx6.host[0x50] & 0x20));
}

bool core::agp_card_read(u32 address, u8 width, u32 &value) {
    // The legacy window reaches the card through VGA_EN, or nothing answers it.
    if (address >= 0xa0000 && address < 0xc0000) {
        if (address + width > 0xc0000) return false;
        const bool decoded = agp_vga_memory(address) && agp_card->vga_decodes(true);
        value = 0;
        for (u32 i = 0; i < width; ++i)
            value |= static_cast<u32>(decoded ? agp_card->vga_mem_read(address + i) : 0xff) << (8 * i);
        return true;
    }
    if (!agp_forwards(address, width)) return false;
    auto &card = *agp_card;
    u32 offset;
    if (card.mmio_offset(address, width, offset)) {
        if (!card.mmio_read(offset, width, value)) {
            card.note_unsupported(offset, 0, width, false);
            value = 0;
        }
        return true;
    }
    if (card.vram_offset(address, width, offset)) { value = card.vram_read(offset, width); return true; }
    if (card.rom_offset(address, width, offset)) {
        value = 0;
        for (u32 i = 0; i < width; ++i) value |= static_cast<u32>(card.rom_read(offset + i)) << (8 * i);
        return true;
    }
    return false;
}

bool core::agp_card_write(u32 address, u8 width, u32 value) {
    if (address >= 0xa0000 && address < 0xc0000) {
        if (address + width > 0xc0000) return false;
        if (agp_vga_memory(address) && agp_card->vga_decodes(true))
            for (u32 i = 0; i < width; ++i) agp_card->vga_mem_write(address + i, static_cast<u8>(value >> (8 * i)));
        return true;
    }
    if (!agp_forwards(address, width)) return false;
    auto &card = *agp_card;
    u32 offset;
    if (card.mmio_offset(address, width, offset)) {
        if (!card.mmio_write(offset, width, value)) card.note_unsupported(offset, value, width, true);
        return true;
    }
    if (card.vram_offset(address, width, offset)) { card.vram_write(offset, width, value); return true; }
    return card.rom_offset(address, width, offset); // expansion ROM ignores writes
}

u64 core::bx6_now_ns() const { return clock.now_ns(); }

bool core::bx6_pm_decodes(u16 port) const {
    if (board != board_kind::bx6 || !(bx6.pm[0x80] & 1)) return false;
    // PMBA uses bits 15:6. PMIOSE is independent of PCI function 3's IOSE.
    const u16 base = static_cast<u16>((bx6.pm[0x41] << 8) | (bx6.pm[0x40] & 0xc0));
    return port >= base && static_cast<u32>(port) < static_cast<u32>(base) + 0x40;
}

u8 core::bx6_pm_read8(u16 port) {
    const u16 base = static_cast<u16>((bx6.pm[0x41] << 8) | (bx6.pm[0x40] & 0xc0));
    const u8 offset = static_cast<u8>(port - base);
    // PIIX4E's 24-bit free-running PM timer.
    const u64 ticks = static_cast<u64>(static_cast<unsigned __int128>(clock.now()) *
                                       3'579'545u / clock.timing_hz());
    const u64 half = ticks >> 23;
    if (half != bx6.pm_timer_last_half) bx6.pm_status |= 1;
    bx6.pm_timer_last_half = half;
    switch (offset) {
        case 0: return static_cast<u8>(bx6.pm_status);
        case 1: return static_cast<u8>(bx6.pm_status >> 8);
        case 2: return static_cast<u8>(bx6.pm_enable);
        case 3: return static_cast<u8>(bx6.pm_enable >> 8);
        case 4: return static_cast<u8>(bx6.pm_control);
        case 5: return static_cast<u8>(bx6.pm_control >> 8); // SUS_EN always reads zero
        case 8: case 9: case 10:
            return static_cast<u8>(ticks >> (8 * (offset - 8)));
        case 0x20: return static_cast<u8>(bx6.pm_global_enable);
        case 0x21: return static_cast<u8>(bx6.pm_global_enable >> 8);
        case 0x30: case 0x31: case 0x32:
            // Board input levels, not a PIIX4E reset register: GPIREG samples
            // pins directly. In particular Award tests GPI19 before POST.
            return static_cast<u8>(0x001d'ffffu >> (8 * (offset - 0x30)));
        case 0x34: case 0x35: case 0x36: case 0x37:
            return static_cast<u8>(bx6.pm_gpio_output >> (8 * (offset - 0x34)));
        default: return 0;
    }
}

void core::bx6_pm_write8(u16 port, u8 value) {
    const u16 base = static_cast<u16>((bx6.pm[0x41] << 8) | (bx6.pm[0x40] & 0xc0));
    const u8 offset = static_cast<u8>(port - base);
    const u64 ticks = static_cast<u64>(static_cast<unsigned __int128>(clock.now()) *
                                       3'579'545u / clock.timing_hz());
    const u64 half = ticks >> 23;
    if (half != bx6.pm_timer_last_half) bx6.pm_status |= 1;
    bx6.pm_timer_last_half = half;
    switch (offset) {
        case 0: case 1: {
            // PMSTS is write-one-to-clear.
            const u16 clear = static_cast<u16>(value) << (8 * offset);
            bx6.pm_status &= ~(clear & 0x8d31u);
            break;
        }
        case 2: case 3: {
            const u16 shift = static_cast<u16>(8 * (offset - 2));
            bx6.pm_enable = static_cast<u16>((bx6.pm_enable & ~(0xffu << shift)) |
                                             (static_cast<u16>(value) << shift)) & 0x0521u;
            break;
        }
        case 4:
            bx6.pm_control = static_cast<u16>((bx6.pm_control & 0xff00u) | (value & 7u));
            break;
        case 5:
            // The high byte carries SUS_TYP in bits 4:2 and write-only SUS_EN
            // in bit 5. Type 000 asks the PIIX4E to enter Soft Off.
            bx6.pm_control = static_cast<u16>((bx6.pm_control & 0x00ffu) |
                                               (static_cast<u16>(value & 0x1cu) << 8));
            if ((value & 0x20u) && !(value & 0x1cu)) {
                guest_power_off = true;
                printf("\n[pc] guest requested power off (PIIX4E PM)");
            }
            break;
        case 0x20: case 0x21: {
            const u16 shift = static_cast<u16>(8 * (offset - 0x20));
            bx6.pm_global_enable = static_cast<u16>(
                (bx6.pm_global_enable & ~(0xffu << shift)) |
                (static_cast<u16>(value) << shift)) & 0x8d1fu;
            break;
        }
        case 0x34: case 0x35: case 0x36: case 0x37: {
            const u32 shift = 8 * (offset - 0x34);
            bx6.pm_gpio_output = (bx6.pm_gpio_output & ~(0xffu << shift)) |
                                  (static_cast<u32>(value) << shift);
            bx6.pm_gpio_output &= 0x7fff'ffffu;
            break;
        }
        default: break;
    }
}

bool core::bx6_smbus_decodes(u16 port) const {
    if (board != board_kind::bx6 || !(bx6.pm[4] & 1) || !(bx6.pm[0xd2] & 1)) return false;
    const u16 base = static_cast<u16>((bx6.pm[0x91] << 8) | (bx6.pm[0x90] & 0xf0));
    return port >= base && static_cast<u32>(port) < static_cast<u32>(base) + 16;
}

u8 core::bx6_smbus_read8(u16 port) {
    const u16 base = static_cast<u16>((bx6.pm[0x91] << 8) | (bx6.pm[0x90] & 0xf0));
    const u64 before = bx6.smbus.deadline_ns();
    const u8 value = bx6.smbus.read(static_cast<u8>(port - base), bx6_now_ns());
    if (before && !bx6.smbus.pending()) bx6_smbus_cancel_event();
    bx6_smbus_update_irq();
    return value;
}

void core::bx6_smbus_write8(u16 port, u8 value) {
    const u16 base = static_cast<u16>((bx6.pm[0x91] << 8) | (bx6.pm[0x90] & 0xf0));
    const u64 before = bx6.smbus.deadline_ns();
    bx6.smbus.write(static_cast<u8>(port - base), value, bx6_now_ns());
    if (before != bx6.smbus.deadline_ns()) bx6_smbus_reschedule();
    bx6_smbus_update_irq();
}

void core::bx6_smbus_update_irq() {
    const bool enabled = (bx6.pm[4] & 1) && (bx6.pm[0xd2] & 1);
    const bool irq9_route = ((bx6.pm[0xd2] >> 1) & 7) == 4;
    const bool level = enabled && irq9_route && bx6.smbus.irq_pending();
    if (level == bx6.smbus_irq_level) return;
    bx6.smbus_irq_level = level;
    pic[1].raise(1, level); // IRQ9 = slave PIC input 1
    update_intr();
}

// The card's INTA reaches the PIIX4E as PIRQA# (the AGP bridge's first pin, unswizzled for
// device 0), which the route register sends to an ISA IRQ; POST marks that line level-triggered
// in ELCR. Moving the route releases the line the card was holding.
void core::bx6_card_update_irq() {
    const bool level = agp_card && agp_card->irq();
    const u8 route = io.pci_pirq[0];
    const i32 irq = (route & 0x80) ? -1 : route & 0x0f;
    if (irq == bx6_card_irq && level == bx6_card_irq_level) return;
    if (bx6_card_irq >= 0 && bx6_card_irq_level) pic[bx6_card_irq >> 3].raise(bx6_card_irq & 7, false);
    bx6_card_irq = irq;
    bx6_card_irq_level = level;
    if (irq >= 0 && level) pic[irq >> 3].raise(irq & 7, true);
    update_intr();
}

void core::bx6_card_wake(u64 ns) {
    if (ev_card_poll_live) return;
    const u64 ticks = static_cast<u64>((static_cast<unsigned __int128>(ns) * clock.timing_hz() + 999'999'999u) /
                                       1'000'000'000u);
    scheduler.only_add_abs(static_cast<i64>(clock.now() + std::max<u64>(1, ticks)), 0, this, &ev_card_poll,
                           &ev_card_poll_live);
}

void core::bx6_smbus_cancel_event() {
    if (ev_bx6_smbus_id) scheduler.delete_if_exist(ev_bx6_smbus_id);
    ev_bx6_smbus_id = 0;
    ev_bx6_smbus_live = false;
}

void core::bx6_smbus_reschedule() {
    bx6_smbus_cancel_event();
    if (!bx6.smbus.pending()) return;
    const u64 now_ns = bx6_now_ns();
    const u64 deadline_ns = bx6.smbus.deadline_ns();
    const u64 wait_ns = deadline_ns > now_ns ? deadline_ns - now_ns : 0;
    const u64 ticks = static_cast<u64>((static_cast<unsigned __int128>(wait_ns) *
                                        clock.timing_hz() + 999'999'999u) / 1'000'000'000u);
    ev_bx6_smbus_id = scheduler.only_add_abs(static_cast<i64>(clock.now() + std::max<u64>(1, ticks)),
                                              0, this, &ev_bx6_smbus, &ev_bx6_smbus_live);
}

} // namespace PC
