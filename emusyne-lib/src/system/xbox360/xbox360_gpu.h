#pragma once
#include <array>
#include <cstddef>
#include <deque>

#include "helpers/int.h"
#include "xbox360_bar_registers.h"

// Xenos's registers behind PCI 0:2.0's BAR0 (CB: 0xE4000000). Most are kept as written (see
// xbox360_bar_registers.h). The memory controller's readback is modelled: CB 8192's board-init script
// trains the two memory channels, whose registers sit at +0x2000 and +0x2100, checks each setting
// it loads by reading it back, and tests RAM by writing patterns through the channels' raw command
// path and reading them with the CPU. Both are modelled as that use shows them.
namespace XBOX360::GPU {

struct core {
    BAR::block regs{BAR::xenos_gpu()};
    // Per channel, the setting last loaded through its control register (+0x2028 / +0x2128).
    std::array<u32, 2> loaded{};
    std::array<bool, 2> has_loaded{};

    // The raw command path, per channel: words queued at +0x2030 for the next writes, and each
    // bank's open row.
    struct channel {
        std::deque<u32> queued{};
        std::array<u32, 8> open_row{};
        std::array<bool, 8> row_open{};
        // Per chip group (command bits 13 and 14, active-low selects): driving its ID on DQ.
        std::array<bool, 2> id_out{};
    };
    std::array<channel, 2> channels{};
    // RAM, which the channels' writes reach.
    u8 *ram{};
    u64 ram_size{};
    // XBOX360_MC_TRACE set: every raw command printed.
    bool trace{};

    void reset();
    bool read(u32 offset, u32 &value, char *why, size_t why_size);
    bool write(u32 offset, u32 value, char *why, size_t why_size);

private:
    bool command(int ch, u32 value, char *why, size_t why_size);
};

} // namespace XBOX360::GPU
