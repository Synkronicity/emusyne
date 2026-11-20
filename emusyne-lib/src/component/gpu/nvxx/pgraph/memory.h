#pragma once
#include "../texture/tiles.h"

namespace NVxx {
struct graphics_memory {
    tile_bank tiles;
    u32 config0{}, config1{};
    u8 configured{};
    // PGRAPH TILE0 (900)
    bool read(u32 offset, u32 &value) const;
    bool write(u32 offset, u32 value);
};
}
