#pragma once
#include "memory_config.h"

namespace NVxx {
// Indexed interface to internal unit state. EA is the memory-configuration copy.
struct graphics_rdi {
    graphics_memory memory;
    // EA B0h-10Ch have no known function; nxdk's pbkit writes them in its startup block copy.
    std::array<u32, 24> memory_tail{};
    u32 index{};
    bool index_written{};
    bool select(u32 value);
    bool read(u32 &value);
    bool write(u32 value);
private:
    i32 memory_offset() const;
    void advance() { index = (index & 0x01ff0000) | ((index + 4) & 0x1ffc); }
};
}
