#pragma once
#include <array>
#include <cstddef>

#include "helpers/int.h"
#include "xbox360_bar_registers.h"

// Xenos's registers behind PCI 0:2.0's BAR0 (CB: 0xE4000000). Most are kept as written (see
// xbox360_bar_registers.h). The memory controller's readback is modelled: CB 8192's board-init script
// trains the two memory channels, whose registers sit at +0x2000 and +0x2100, and checks each
// setting it loads by reading it back.
namespace XBOX360::GPU {

struct core {
    BAR::block regs{BAR::xenos_gpu()};
    // Per channel, the setting last loaded through its control register (+0x2028 / +0x2128).
    std::array<u32, 2> loaded{};
    std::array<bool, 2> has_loaded{};

    void reset();
    bool read(u32 offset, u32 &value, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);
};

} // namespace XBOX360::GPU
