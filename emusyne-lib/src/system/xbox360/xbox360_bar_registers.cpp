#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_bar_registers.h"

namespace XBOX360::BAR {

void block::reset() {
    values.assign(registers.size(), 0);
    written.assign(registers.size(), false);
}

int block::index(u32 offset) const {
    for (size_t i = 0; i < registers.size(); ++i)
        if (registers[i].offset == offset) return static_cast<int>(i);
    return -1;
}

bool block::peek(u32 offset, u32 &value) const {
    const int i = index(offset);
    if (i < 0 || !written[i]) return false;
    value = values[i];
    return true;
}

bool block::read(u32 offset, u32 &value, char *why, size_t why_size) {
    const int i = index(offset);
    if (i < 0) {
        std::snprintf(why, why_size, "%s +0x%x: no register is known there", name, offset);
        return false;
    }
    if (!written[i]) {
        switch (registers[i].before_write) {
            case unwritten::stop:
                std::snprintf(why, why_size, "%s +0x%x: read before it is written, and its reset value has no source",
                              name, offset);
                return false;
            case unwritten::flush: report_unmodelled(flush_area, registers[i].what); break;
            case unwritten::scratch: report_unmodelled(scratch_area, registers[i].what); break;
            case unwritten::rmw: report_unmodelled(rmw_area, registers[i].what); break;
        }
        value = 0;
        return true;
    }
    report_unmodelled(read_area, registers[i].what);
    value = values[i];
    return true;
}

bool block::write(u32 offset, u32 value, char *why, size_t why_size) {
    const int i = index(offset);
    if (i < 0) {
        std::snprintf(why, why_size, "%s +0x%x: no register is known there (writing %08x)", name, offset, value);
        return false;
    }
    report_unmodelled(written_area, registers[i].what, value);
    values[i] = value;
    written[i] = true;
    return true;
}

// The offsets CB 8192's script touches, in address order, from its listing (tools/x360_cb_script.py).
// Steps 0-27 write 0xE0020000/4, 0xE1020004, 0xE1010000 and 0xE1018020 and read each block back
// before a sync. 0xE1016000 takes commands for an indirect access whose result is at 0xE1016200;
// 0xE1040024 and 0xE1060034 are read-modify-written.
static constexpr declared bridge_registers[] = {
    {0x20000, "+0x20000", unwritten::stop},
    {0x20004, "+0x20004", unwritten::stop},
    {0x1003000, "+0x1003000", unwritten::stop},
    {0x1003100, "+0x1003100", unwritten::stop},
    {0x1003200, "+0x1003200", unwritten::stop},
    {0x1003300, "+0x1003300", unwritten::stop},
    {0x1010000, "+0x1010000", unwritten::stop},
    {0x1010010, "+0x1010010", unwritten::flush},
    {0x1013000, "+0x1013000", unwritten::stop},
    {0x1013100, "+0x1013100", unwritten::stop},
    {0x1013200, "+0x1013200", unwritten::stop},
    {0x1013300, "+0x1013300", unwritten::stop},
    {0x1016000, "+0x1016000", unwritten::stop},
    {0x1016100, "+0x1016100", unwritten::stop},
    {0x1016200, "+0x1016200", unwritten::stop},
    {0x1018000, "+0x1018000", unwritten::flush},
    {0x1018020, "+0x1018020", unwritten::stop},
    {0x1020000, "+0x1020000", unwritten::stop},
    {0x1020004, "+0x1020004", unwritten::stop},
    {0x1020008, "+0x1020008", unwritten::stop},
    // The 4532 kernel's interrupt set-up (0x80063F24, again at 0x801073F0, through its mapping at
    // 0x7FD20000) writes all ones here, then 0xFFFFFFF0 to +0x20 (0 on its other path): by the
    // pattern a status cleared by writing ones and a mask; neither is named in Linux's port or the
    // Xenon emulator, and whether a write of ones clears anything is not modelled (it is kept).
    {0x1020020, "+0x1020020", unwritten::stop},
    {0x1020028, "+0x1020028", unwritten::stop},
    {0x1040000, "+0x1040000", unwritten::stop},
    // The same routines' other pair: 0 to +0x2C (0x80063F6C), all ones to +0x34 (0x80107470).
    {0x104002c, "+0x104002C", unwritten::stop},
    {0x1040034, "+0x1040034", unwritten::stop},
    // Routing of the chip's own interrupt sources, as the PCI bridge's slots route its devices: the
    // kernel's connect routine (0x80065A94) writes code c's at +0x1040044 + 4 (c - 0x40), byte-
    // reversed, by its table at 0x800407FC: 0x40 the BIU (vector 0x64), 0x42 graphics (0x58), 0x44
    // the IOC (0x68), 0x45 + n thread n's XPS (0x54). Its first, 0x80000199: bit 31 on, thread 0,
    // vector 0x64. None of these sources is modelled, so none fires.
    {0x1040044, "+0x1040044 (BIU interrupt routing)", unwritten::stop},
    {0x1040048, "+0x1040048 (routing, code 0x41)", unwritten::stop},
    {0x104004c, "+0x104004C (graphics interrupt routing)", unwritten::stop},
    {0x1040050, "+0x1040050 (routing, code 0x43)", unwritten::stop},
    {0x1040054, "+0x1040054 (IOC interrupt routing)", unwritten::stop},
    {0x1040058, "+0x1040058 (thread 0's XPS interrupt routing)", unwritten::stop},
    {0x104005c, "+0x104005C (thread 1's XPS interrupt routing)", unwritten::stop},
    {0x1040060, "+0x1040060 (thread 2's XPS interrupt routing)", unwritten::stop},
    {0x1040064, "+0x1040064 (thread 3's XPS interrupt routing)", unwritten::stop},
    {0x1040068, "+0x1040068 (thread 4's XPS interrupt routing)", unwritten::stop},
    {0x104006c, "+0x104006C (thread 5's XPS interrupt routing)", unwritten::stop},
    {0x1040024, "+0x1040024", unwritten::rmw}, // sets bit 27 (step 5750)
    // The bus interface unit's pair the 4532 kernel (0x80107200) and Linux's xenon_iic_init_IRQ
    // write as they set up the PCI bridge's interrupts: 0x40000000, and 0xEA000050, an address in
    // the PCI bridge's registers.
    {0x1040074, "+0x1040074", unwritten::stop},
    {0x1040078, "+0x1040078", unwritten::stop},
    {0x1060030, "+0x1060030", unwritten::stop},
    {0x1060034, "+0x1060034", unwritten::rmw}, // sets bits 10-12 to 100b (step 5742)
};

// Before RAM is trained the script keeps its state in GPU registers. 0xE4000010-0x2C are written
// before they are read (0x2C takes byte 4 of the SMC's version reply, whose bits 4-6 choose one of
// eight values for +0x210 and +0x284). 0x15E0-0x15EC are SCRATCH_REG0-3 (Xenos register 0x578 and
// on; Xenia's register table, and where ATI's Radeons put them): +0x15E0 saves V0 across a
// subroutine, +0x15E8's bits 0-4 and +0x15EC's nibbles hold flags, read-modify-written from the
// start. The script's paired stores write 0x2000-0x20FF and the same at +0x100.
static constexpr declared gpu_registers[] = {
    {0x10, "+0x10", unwritten::stop},
    {0x14, "+0x14", unwritten::stop},
    {0x18, "+0x18", unwritten::stop},
    {0x1c, "+0x1c", unwritten::stop},
    {0x20, "+0x20", unwritten::stop},
    {0x24, "+0x24", unwritten::stop},
    {0x28, "+0x28", unwritten::stop},
    {0x2c, "+0x2c", unwritten::stop},
    {0xf0, "+0xf0", unwritten::stop},
    {0x1a8, "+0x1a8", unwritten::stop},
    {0x200, "+0x200", unwritten::stop},
    {0x210, "+0x210", unwritten::stop},
    {0x244, "+0x244", unwritten::stop},
    {0x248, "+0x248", unwritten::stop},
    {0x284, "+0x284", unwritten::stop},
    {0x288, "+0x288", unwritten::flush},
    {0x28c, "+0x28c", unwritten::stop},
    {0x2a0, "+0x2a0", unwritten::stop},
    {0x2a4, "+0x2a4", unwritten::stop},
    {0x2a8, "+0x2a8", unwritten::stop},
    {0x15e0, "+0x15e0 (SCRATCH_REG0)", unwritten::scratch},
    {0x15e4, "+0x15e4 (SCRATCH_REG1)", unwritten::scratch},
    {0x15e8, "+0x15e8 (SCRATCH_REG2)", unwritten::scratch},
    {0x15ec, "+0x15ec (SCRATCH_REG3)", unwritten::scratch},
    // Training results per bank (steps 3779-3781 and 4004-4006 store them at +0x1600 and +0x1610 plus
    // four times the bank); not in Xenia's register table.
    {0x1600, "+0x1600", unwritten::stop},
    {0x1604, "+0x1604", unwritten::stop},
    {0x1608, "+0x1608", unwritten::stop},
    {0x160c, "+0x160c", unwritten::stop},
    {0x1610, "+0x1610", unwritten::stop},
    {0x1614, "+0x1614", unwritten::stop},
    {0x1618, "+0x1618", unwritten::stop},
    {0x161c, "+0x161c", unwritten::stop},
    {0x2000, "+0x2000", unwritten::stop},
    {0x2004, "+0x2004", unwritten::stop},
    {0x2008, "+0x2008", unwritten::stop},
    {0x200c, "+0x200c", unwritten::stop},
    {0x2010, "+0x2010", unwritten::stop},
    {0x2014, "+0x2014", unwritten::stop},
    {0x2018, "+0x2018", unwritten::stop},
    {0x201c, "+0x201c", unwritten::stop},
    {0x2020, "+0x2020", unwritten::stop},
    {0x2024, "+0x2024", unwritten::stop},
    {0x2028, "+0x2028", unwritten::stop},
    {0x202c, "+0x202c", unwritten::stop},
    {0x2030, "+0x2030", unwritten::stop},
    {0x2034, "+0x2034", unwritten::stop},
    {0x203c, "+0x203c", unwritten::flush},
    {0x206c, "+0x206c", unwritten::stop},
    {0x2080, "+0x2080", unwritten::stop},
    {0x2084, "+0x2084", unwritten::stop},
    {0x2088, "+0x2088", unwritten::stop},
    {0x208c, "+0x208c", unwritten::stop},
    {0x2090, "+0x2090", unwritten::stop},
    {0x2094, "+0x2094", unwritten::stop},
    {0x209c, "+0x209c", unwritten::stop},
    {0x20a0, "+0x20a0", unwritten::stop},
    {0x20a4, "+0x20a4", unwritten::stop},
    {0x20a8, "+0x20a8", unwritten::stop},
    {0x20c0, "+0x20c0", unwritten::stop},
    {0x20c4, "+0x20c4", unwritten::stop},
    {0x20c8, "+0x20c8", unwritten::stop},
    {0x2100, "+0x2100", unwritten::stop},
    {0x2104, "+0x2104", unwritten::stop},
    {0x2108, "+0x2108", unwritten::stop},
    {0x210c, "+0x210c", unwritten::stop},
    {0x2110, "+0x2110", unwritten::stop},
    {0x2114, "+0x2114", unwritten::stop},
    {0x2118, "+0x2118", unwritten::stop},
    {0x211c, "+0x211c", unwritten::stop},
    {0x2120, "+0x2120", unwritten::stop},
    {0x2124, "+0x2124", unwritten::stop},
    {0x2128, "+0x2128", unwritten::stop},
    {0x212c, "+0x212c", unwritten::stop},
    {0x2130, "+0x2130", unwritten::stop},
    {0x2134, "+0x2134", unwritten::stop},
    {0x213c, "+0x213c", unwritten::flush},
    {0x216c, "+0x216c", unwritten::stop},
    {0x2180, "+0x2180", unwritten::stop},
    {0x2184, "+0x2184", unwritten::stop},
    {0x2188, "+0x2188", unwritten::stop},
    {0x218c, "+0x218c", unwritten::stop},
    {0x2190, "+0x2190", unwritten::stop},
    {0x2194, "+0x2194", unwritten::stop},
    {0x219c, "+0x219c", unwritten::stop},
    {0x21a0, "+0x21a0", unwritten::stop},
    {0x21a4, "+0x21a4", unwritten::stop},
    {0x21a8, "+0x21a8", unwritten::stop},
    {0x21c0, "+0x21c0", unwritten::stop},
    {0x21c4, "+0x21c4", unwritten::stop},
    {0x21c8, "+0x21c8", unwritten::stop},
    {0x2800, "+0x2800", unwritten::stop},
    {0x2804, "+0x2804", unwritten::stop},
};

block xenos_bridge() {
    return {"PCI Xenos bridge BAR0", bridge_registers,
            "xbox360 Xenos bridge register written: kept, no effect modelled",
            "xbox360 Xenos bridge register read back as last written",
            "xbox360 Xenos bridge register read before written (a flush read): 0",
            "xbox360 Xenos bridge scratch register read before written: power-on value unknown, 0",
            "xbox360 Xenos bridge register read-modify-written before written: power-on value unknown, 0"};
}

// The PCI bridge's own registers (0:0.0 BAR0, 0xEA000000), as the 4532 kernel (0x80107200) and
// Linux's xenon_iic_init_IRQ set them up: +0x0 written 0 then 3, +0x4 0x40000000, +0xC (Linux: the
// interrupt mask; the kernel writes all ones, Linux 0). Then sixteen interrupt routing slots from
// +0x10, one per source (Linux's xenon_pci_irq_map: 0 the clock, 1 the DVD drive's SATA, 2 the hard
// disk's, 3 the SMC, 4-7 USB, 10 Ethernet, 11 XMA, 12 audio, 13 the flash controller): bit 23
// enables, bit 21 latched, bits 8-13 the target threads, bit 7 level-sensitive, bits 0-5 the vector
// divided by 4. core::pci_interrupt reads them.
static constexpr declared pci_bridge_registers[] = {
    {0x00, "+0x0", unwritten::stop},
    {0x04, "+0x4", unwritten::stop},
    {0x0c, "+0xC", unwritten::stop},
    {0x10, "slot 0 (clock)", unwritten::stop},
    {0x14, "slot 1 (DVD SATA)", unwritten::stop},
    {0x18, "slot 2 (hard disk SATA)", unwritten::stop},
    {0x1c, "slot 3 (SMC)", unwritten::stop},
    {0x20, "slot 4 (OHCI 0)", unwritten::stop},
    {0x24, "slot 5 (EHCI 0)", unwritten::stop},
    {0x28, "slot 6 (OHCI 1)", unwritten::stop},
    {0x2c, "slot 7 (EHCI 1)", unwritten::stop},
    {0x30, "slot 8", unwritten::stop},
    {0x34, "slot 9", unwritten::stop},
    {0x38, "slot 10 (Ethernet)", unwritten::stop},
    {0x3c, "slot 11 (XMA)", unwritten::stop},
    {0x40, "slot 12 (audio)", unwritten::stop},
    {0x44, "slot 13 (flash controller)", unwritten::stop},
    {0x48, "slot 14", unwritten::stop},
    {0x4c, "slot 15", unwritten::stop},
};

block pci_bridge() {
    return {"PCI bridge BAR0", pci_bridge_registers, "xbox360 PCI bridge register written: kept",
            "xbox360 PCI bridge register read back as last written",
            "xbox360 PCI bridge register read before written (a flush read): 0",
            "xbox360 PCI bridge scratch register read before written: power-on value unknown, 0",
            "xbox360 PCI bridge register read-modify-written before written: power-on value unknown, 0"};
}

block xenos_gpu() {
    return {"PCI Xenos GPU BAR0", gpu_registers, "xbox360 Xenos GPU register written: kept, no effect modelled",
            "xbox360 Xenos GPU register read back as last written",
            "xbox360 Xenos GPU register read before written (a flush read): 0",
            "xbox360 Xenos GPU scratch register read before written: power-on value unknown, 0",
            "xbox360 Xenos GPU register read-modify-written before written: power-on value unknown, 0"};
}

// PCI 1:9.0's BAR0 (0xEA001600), the audio controller: four registers in libxenon's driver
// (drivers/xenon_sound/sound.c, documentation only): +0x0 the descriptor list's physical address,
// +0x4 the last valid descriptor (bits 8-12; read: the read descriptor in bits 0-4 and the current
// one's remaining length in 16-31), +0x8 control (0, 0x2000000, 0x1D08001C, then bit 24 to run),
// +0xC a setting (0x1C). The 4532 kernel (0x80107770), after the DAC's GPIO reset, read-modify-
// writes +0xC, setting bits 4-5 to 01 and passing the rest on. The Xenon emulator (documentation
// only, not checked on a console) gives the BAR 0x40 bytes; nothing gives the rest of it.
static constexpr declared audio_registers[] = {
    {0x0, "+0x0 (descriptor list address)", unwritten::stop},
    {0x4, "+0x4 (descriptor positions)", unwritten::stop},
    {0x8, "+0x8 (control)", unwritten::stop},
    {0xc, "+0xC (setting)", unwritten::rmw},
};

block audio() {
    return {"PCI audio controller BAR0", audio_registers,
            "xbox360 audio controller register written: kept, no playback modelled",
            "xbox360 audio controller register read back as last written",
            "xbox360 audio controller register read before written (a flush read): 0",
            "xbox360 audio controller scratch register read before written: power-on value unknown, 0",
            "xbox360 audio controller register read-modify-written before written: power-on value unknown, 0"};
}

} // namespace XBOX360::BAR
