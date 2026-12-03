#pragma once
#include <cstddef>
#include <span>
#include <vector>

#include "helpers/int.h"

// Register blocks behind a PCI BAR whose registers are known only from how CB 8192's board-init
// script uses them (notes_recipes: design-docs/X360_BRINGUP.md, "the script map"). A declared
// register keeps what is written and reports each value it is given, as its effect on the machine
// is not modelled; reading it back reports too. Reading one that was never written stops the
// machine, as nothing gives its reset value, with three exceptions that read 0 and report: where
// the script reads it only to flush its posted writes and discards the value; a scratch register,
// plain storage whose power-on value no source gives; and a register the script only
// read-modify-writes, passing on bits it never looks at. Any offset not declared stops.
namespace XBOX360::BAR {

// What a read of a register never written does.
enum class unwritten : u8 {
    stop,    // its value would be used, and nothing gives it
    flush,   // the script's read only flushes posted writes and throws the value away: 0
    scratch, // plain storage, power-on value unknown: 0, reported
    rmw,     // read only to be modified and written back, its other bits unused: 0, reported
};

struct declared {
    u32 offset;
    const char *what;
    unwritten before_write;
};

struct block {
    const char *name;
    std::span<const declared> registers;
    // Report areas, one each so that report_unmodelled says which block spoke.
    const char *written_area, *read_area, *flush_area, *scratch_area, *rmw_area;

    std::vector<u32> values{};
    std::vector<bool> written{};

    void reset();
    // A 32-bit register's own (little-endian) value at `offset` into the BAR. False with `why` set
    // where the machine stops.
    bool read(u32 offset, u32 &value, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);
    // The value last written at `offset`, without a read's effects; false if none was.
    bool peek(u32 offset, u32 &value) const;
    // Every value written so far with its bytes reversed (a byte-order switch; the GPU's +0xE0).
    void reverse_written();

private:
    int index(u32 offset) const;
};

// PCI 0:1.0's BAR0 (CB: 0xE0000000), the Xenos bridge's registers.
block xenos_bridge();
// PCI 0:2.0's BAR0 (CB: 0xE4000000), the Xenos GPU's registers.
block xenos_gpu();
// PCI 0:0.0's BAR0 (the kernel: 0xEA000000), the PCI bridge's registers and interrupt routing.
block pci_bridge();
// PCI 1:0.0's BAR0 (0xEA001800), the XMA decoder's registers.
block xma();

} // namespace XBOX360::BAR
