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

    u16 command{};
    std::array<u32, 6> bars{};
    u32 bus_numbers{};

    void reset() {
        command = 0;
        bars.fill(0);
        bus_numbers = 0;
    }
    // A dword of configuration space, `mask` the bytes the access touches. False where the
    // register is not known, which stops the machine.
    bool read(u16 reg, u32 &value, const char *&why) const;
    bool write(u16 reg, u32 value, u32 mask, const char *&why);
};

struct core {
    // Bus 0 is Xenos (the northbridge); bus 1, behind the host bridge, the southbridge.
    std::array<function, 10> functions{{
        // CB writes the host bridge's bus numbers (0x18): a bridge to bus 1. pci.ids does not list it.
        {0, 0, 0, "host bridge", {}, true},
        // CB reads its device ID and takes (ID >> 4) & 0xF as the Xenos generation (1 for Xenon),
        // the numbering of pci.ids' Xenos IDs (5811, 5821, 5831, 5841): so Xenos's 5811 here, an
        // inference. Its BAR0 (CB: 0xE0000000) holds the registers CB writes at 0xE0020000.
        // CB reads its revision (script step 1291) into SCRATCH_REG0 and, on a first-generation Xenos,
        // overwrites it unused (step 1381).
        {0, 1, 0, "Xenos bridge", {0x1414, 0x5811, true}, false, true},
        // libxenon reads the Xenos ID here (0xD0010000); pci.ids: 5811, Xenos GPU (Xenon).
        {0, 2, 0, "Xenos GPU", {0x1414, 0x5811, true}},
        // libxenon's addresses (ata.c, usbmain.c); pci.ids' IDs.
        {1, 1, 0, "SATA (DVD)", {0x1414, 0x5802, true}},
        {1, 2, 0, "SATA (hard disk)", {0x1414, 0x5803, true}},
        {1, 4, 0, "USB OHCI 0", {0x1414, 0x5804, true}},
        {1, 4, 1, "USB EHCI 0", {0x1414, 0x5805, true}},
        {1, 5, 0, "USB OHCI 1", {0x1414, 0x5806, true}},
        {1, 5, 1, "USB EHCI 1", {0x1414, 0x5807, true}},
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

private:
    function *at(u32 offset);
};

} // namespace XBOX360::PCI
