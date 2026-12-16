#pragma once
#include <array>
#include <cstddef>

#include "helpers/int.h"

// PCI on the Xbox 360: configuration space is memory-mapped at I/O address 0xD0000000 in ECAM's
// layout (bus << 20, device << 15, function << 12, register), little-endian. CB 8192's board-init
// script writes it with stwbrx; libxenon's device addresses show the layout.
//
// A function's identity comes from pci.ids (vendor 1414, Microsoft) and its place on the bus from
// libxenon or from where CB's script puts its BAR. What no source gives (a revision, a class code, a
// BAR's size) is not made up: reading it, or probing a BAR's size, stops the machine.
namespace XBOX360::PCI {

// A Xenos's configuration space as read from a Jasper board at 0xD0010000 (quoted in the Xenon
// emulator's Core/XGPU/XGPUConfig.h, documentation only: the register values, a fact of the
// hardware). Its IDs and revision (5831, 0x11) are a Jasper's and are not used; its BAR0 is where
// software put it. Unimplemented registers read all ones there.
extern const std::array<u32, 64> XENOS_JASPER_SPACE;

static constexpr u32 CONFIG_BASE = 0xd0000000u;
static constexpr u32 CONFIG_END = 0xe0000000u;

struct identity {
    u16 vendor{}, device{};
    bool known{};
};

struct function {
    u8 bus{}, device{}, fn{};
    const char *name{};
    identity id{};
    // A bridge's header (type 1) has bus numbers at 0x18 and only two BARs.
    bool bridge{};
    // The revision and class code (0x08) have no source; where the boot code is seen to throw the
    // value away, it reads 0 and reports instead of stopping.
    bool revision_discarded{};
    // Where a source gives them after all: the dword at 0x08, and the source, reported when read.
    u32 class_revision{};
    const char *class_revision_source{};
    // A configuration space read from a console's device (its 64 dwords): where given, the header
    // registers nothing else sources (0x0C, 0x28-0x3C) and the device-specific ones before they are
    // written read as it does, reported with its source.
    const std::array<u32, 64> *observed{};
    const char *observed_source{};

    u16 command{};
    std::array<u32, 6> bars{};
    u32 bus_numbers{};
    // The device-specific dwords (0x40-0xFF): kept as written, with no effect modelled; one read
    // before anything wrote it reads 0, and says so, as no source gives their power-on values.
    std::array<u32, 48> specific{};
    u64 specific_written{};

    void reset() {
        command = 0;
        bars.fill(0);
        bus_numbers = 0;
        specific.fill(0);
        specific_written = 0;
    }
    // A dword of configuration space, `mask` the bytes the access touches. False where the
    // register is not known, which stops the machine.
    bool read(u16 reg, u32 &value, const char *&why) const;
    bool write(u16 reg, u32 value, u32 mask, const char *&why);
};

struct core {
    // Bus 0 is Xenos (the northbridge); bus 1, behind the host bridge, the southbridge.
    std::array<function, 14> functions{{
        // CB writes the host bridge's bus numbers (0x18): a bridge to bus 1. pci.ids does not list
        // it; the Xenon emulator (Core/PCI/Bridge, documentation only) gives it 1414:5800, class
        // 0x060400 (a PCI-to-PCI bridge) and revision 0x02 on a Xenon board, which the 4532 kernel
        // reads and compares with 0x30 (kernel 0x80107150).
        {0, 0, 0, "host bridge", {0x1414, 0x5800, true}, true, false, 0x06040002, "the Xenon emulator's table, not checked on a console"},
        // CB reads its device ID and takes (ID >> 4) & 0xF as the Xenos generation (1 for Xenon),
        // the numbering of pci.ids' Xenos IDs (5811, 5821, 5831, 5841): so Xenos's 5811 here, an
        // inference. Its BAR0 (CB: 0xE0000000) holds the registers CB writes at 0xE0020000.
        // CB reads its revision (script step 1291) into SCRATCH_REG0 and, on a first-generation Xenos,
        // overwrites it unused (step 1381).
        {0, 1, 0, "Xenos bridge", {0x1414, 0x5811, true}, false, true},
        // libxenon reads the Xenos ID here (0xD0010000); pci.ids: 5811, Xenos GPU (Xenon). The 4532
        // kernel reads its whole configuration space (0x801093D8), checks the IDs, and keeps the
        // revision as the GPU's (0x80109444): alone for a 5811, device << 16 | revision otherwise.
        // Its every use compares that word with 0x58200000 or 0x58200002, so on a 5811 no
        // revision is told from another. The 1888 kernel reads the whole space too (0x800DE5F8) and
        // takes fatal error E78, an unsupported GPU, on a revision below 0x11 (0x800DE6A4). No source
        // gives a Xenon's: 0x11, the lowest 1888 takes, is assumed (a decision, 2026-12-02). (The
        // Xenon emulator's table gave 0x02, unchecked, which 1888 refuses.) The class, 0x038000 (a
        // display controller), is the Xenon emulator's dump of a Jasper's space. Its other registers:
        // that Jasper's space (XENOS_JASPER_SPACE); the 4532 kernel reads them all there and uses none.
        {0, 2, 0, "Xenos GPU", {0x1414, 0x5811, true}, false, false, 0x03800011,
         "revision 0x11 assumed (the lowest the 1888 kernel takes; no source gives a Xenon's), the class from a Jasper dump",
         &XENOS_JASPER_SPACE, "a Jasper's Xenos, read at 0xD0010000 (quoted by the Xenon emulator): unchecked on a Xenon"},
        // libxenon's addresses (ata.c, usbmain.c); pci.ids' IDs.
        {1, 1, 0, "SATA (DVD)", {0x1414, 0x5802, true}},
        {1, 2, 0, "SATA (hard disk)", {0x1414, 0x5803, true}},
        {1, 4, 0, "USB OHCI 0", {0x1414, 0x5804, true}},
        {1, 4, 1, "USB EHCI 0", {0x1414, 0x5805, true}},
        {1, 5, 0, "USB OHCI 1", {0x1414, 0x5806, true}},
        {1, 5, 1, "USB EHCI 1", {0x1414, 0x5807, true}},
        // The 4532 kernel's PCI table (kernel 0x80040700) lists these too; their places are the Xenon
        // emulator's (Core/PCI/Bridge/PCIBridge.cpp), the flash controller's confirmed by its BAR1 at
        // the flash window (0xC8000000); their IDs pci.ids'. The audio controller's ID has no source.
        {1, 0, 0, "XMA decoder", {0x1414, 0x5801, true}},
        {1, 7, 0, "Fast Ethernet", {0x1414, 0x580a, true}},
        {1, 8, 0, "Secure Flash Controller", {0x1414, 0x580b, true}},
        {1, 9, 0, "audio controller", {}},
        // CB's script puts its BAR0 at 0xEA001000, where Free60 places the SMC's FIFO (0xEA001080)
        // and XeLL the UART (0xEA00101C); pci.ids: 580D, System Management Controller.
        {1, 10, 0, "System Management Controller", {0x1414, 0x580d, true}},
    }};

    void reset() {
        for (auto &f : functions) f.reset();
    }
    // An access of `size` bytes at configuration offset `offset` (from CONFIG_BASE). Values are the
    // register's own (little-endian) value. False with `why` set where the machine stops.
    bool config_read(u32 offset, u32 size, u32 &value, char *why, size_t why_size);
    bool config_write(u32 offset, u32 size, u32 value, char *why, size_t why_size);

    // The function whose enabled BAR is nearest at or below `address`: for naming an access no
    // device model claims yet.
    const function *nearest_bar(u32 address, u32 &bar, u32 &offset) const;
    // The memory BARs set, the highest base first (of two at one, the first function's first), made at each configuration
    // write: every device access looks its own up. None before the first such write: the functions gone through.
    struct placed_bar {
        u32 base{};
        u8 function{}, bar{};
    };
    std::array<placed_bar, 84> placed{};
    u32 placed_count{};
    void place_bars();
    // The lowest memory BAR base above `base` (where nearest_bar stops choosing that one), or
    // 0xFFFFFFFF.
    u32 base_above(u32 base) const;

private:
    function *at(u32 offset);
};

} // namespace XBOX360::PCI
