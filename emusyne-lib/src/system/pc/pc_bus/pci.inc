u8 core::pci_config_read8(u16 port) const {
    if (port >= 0xCF8 && port <= 0xCFB)
        return static_cast<u8>(io.pci_config_addr >> ((port - 0xCF8) * 8));
    if (port < 0xCFC || port > 0xCFF || !(io.pci_config_addr & 0x80000000u)) return 0xFF;

    const u8 bus = static_cast<u8>(io.pci_config_addr >> 16);
    const u8 dev = static_cast<u8>((io.pci_config_addr >> 11) & 31);
    const u8 fn = static_cast<u8>((io.pci_config_addr >> 8) & 7);
    const u8 reg = static_cast<u8>((io.pci_config_addr & 0xFC) + (port - 0xCFC));
    if (board == board_kind::bx6)
        return bus == 0 ? bx6_pci_read8(dev, fn, reg) : bx6_secondary_read8(bus, dev, fn, reg);
    if (bus != 0) return 0xFF;

    auto byte = [reg](u32 value, u8 base) -> u8 {
        return reg >= base && reg < base + 4 ? static_cast<u8>(value >> ((reg - base) * 8)) : 0xFF;
    };
    // Intel 82441FX (Natoma) host bridge.
    if (dev == 0 && fn == 0) {
        if (reg < 4) return byte(0x12378086u, 0);
        if (reg >= 8 && reg < 12) return byte(0x06000002u, 8); // rev 2, host bridge
        if (reg == 0x0E) return 0x00;
        // PAM shadow-RAM control: POST opens these to build its runtime tables (BIOS32
        // directory, $PIR, MP, SMBIOS) in the F segment, then locks them read-only.
        if (reg >= 0x59 && reg <= 0x5F) return io.pci_pam[reg - 0x59];
        return 0x00;
    }
    // Intel 82371SB PIIX3 ISA bridge.
    if (dev == 1 && fn == 0) {
        if (reg < 4) return byte(0x70008086u, 0);
        if (reg >= 8 && reg < 12) return byte(0x06010000u, 8);
        if (reg == 0x0E) return 0x80; // multifunction device
        // PIRQA#-PIRQD# route control. POST steers each link to an ISA IRQ here and the OS's PCI
        // enumerator reads the routing back; Windows flags "routed to IRQ 0" as a conflict with
        // the timer and marks the whole bus as broken.
        if (reg >= 0x60 && reg < 0x64) return io.pci_pirq[reg - 0x60];
        return 0x00;
    }
    // Intel 82371SB PIIX3 IDE, compatibility mode, primary IRQ14/secondary IRQ15.
    if (dev == 1 && fn == 1) {
        if (reg < 4) return byte(0x70108086u, 0);
        if (reg == 4) return static_cast<u8>(io.pci_ide_command);
        if (reg == 5) return static_cast<u8>(io.pci_ide_command >> 8);
        if (reg == 6) return 0x80; // status: fast back-to-back capable
        if (reg == 7) return 0x02; // DEVSEL medium
        if (reg >= 8 && reg < 12) return byte(0x01018000u, 8); // bus-master IDE
        if (reg == 0x0E) return 0x00;
        // BARs 0-3 read ZERO in compatibility mode, like the real part: the zeros are what tell
        // the OS to synthesize the legacy resource set (1F0-1F7/3F6/IRQ14, 170-177/376/IRQ15).
        if (reg >= 0x10 && reg < 0x20) return 0x00;
        if (reg >= 0x20 && reg < 0x24) return byte(io.pci_ide_bar4, 0x20);
        // IDETIM: the channel-enable state POST left behind. Zero here told the OS's PCI IDE
        // miniport that the BIOS never enabled either channel.
        if (reg >= 0x40 && reg < 0x44) return io.pci_ide_idetim[reg - 0x40];
        if (reg == 0x3C) return io.pci_ide_intline;
        // Compatibility-mode IDE raises ISA IRQ14/15 directly and reports NO PCI interrupt pin.
        // Claiming INTA here sent the OS to the routing table for an IRQ grant that never
        // comes, Code 29.
        if (reg == 0x3D) return 0;
        return 0x00;
    }
    // No PCI display function: the video card is a plain ISA SVGA, an ET4000, the way the real
    // chip shipped.
    return 0xFF;
}

void core::pci_config_write8(u16 port, u8 val) {
    if (port >= 0xCF8 && port <= 0xCFB) {
        const u32 shift = (port - 0xCF8) * 8;
        io.pci_config_addr = (io.pci_config_addr & ~(0xFFu << shift)) | (static_cast<u32>(val) << shift);
        return;
    }
    if (port < 0xCFC || port > 0xCFF || !(io.pci_config_addr & 0x80000000u)) return;
    const u8 bus = static_cast<u8>(io.pci_config_addr >> 16);
    const u8 dev = static_cast<u8>((io.pci_config_addr >> 11) & 31);
    const u8 fn = static_cast<u8>((io.pci_config_addr >> 8) & 7);
    const u8 reg = static_cast<u8>((io.pci_config_addr & 0xFC) + (port - 0xCFC));
    if (board == board_kind::bx6) {
        if (bus == 0) bx6_pci_write8(dev, fn, reg, val);
        else bx6_secondary_write8(bus, dev, fn, reg, val);
        return;
    }
    if (bus == 0 && dev == 0 && fn == 0 && reg >= 0x59 && reg <= 0x5F) {
        io.pci_pam[reg - 0x59] = val & 0x33; // two attribute pairs per register: RE/WE per granule
        return;
    }
    if (bus == 0 && dev == 1 && fn == 0 && reg >= 0x60 && reg < 0x64) {
        io.pci_pirq[reg - 0x60] = val & 0x8F; // bit 7 disables the link, bits 3:0 pick the IRQ
        return;
    }
    if (bus == 0 && dev == 1 && fn == 1) {
        if (reg == 4 || reg == 5) {
            const u32 shift = (reg - 4) * 8;
            io.pci_ide_command = static_cast<u16>((io.pci_ide_command & ~(0xFFu << shift)) |
                                                  (static_cast<u16>(val) << shift));
        } else if (reg >= 0x20 && reg < 0x24) {
            // Bus-master IDE base: a real 16-byte I/O BAR. Masking to the BAR's alignment is
            // what makes the standard all-ones size probe read back the size mask.
            const u32 shift = (reg - 0x20) * 8;
            u32 v = (io.pci_ide_bar4 & ~(0xFFu << shift)) | (static_cast<u32>(val) << shift);
            io.pci_ide_bar4 = (v & 0xFFF0u) | 0x01u; // 16-bit I/O space, 16-byte aligned
        } else if (reg >= 0x40 && reg < 0x44) {
            io.pci_ide_idetim[reg - 0x40] = val;
        } else if (reg == 0x3C) {
            io.pci_ide_intline = val;
        }
    }
}

// FERR# from the FPU, driven when the CPU is not configured to take the error internally as #MF:
// CR0.NE=0, or any pre-486 part. The AT chipset latches it and drives IRQ 13 on the slave PIC;
// the OS handler clears the latch by writing port 0xF0. It is the latch, not the pin, that holds
// the request.