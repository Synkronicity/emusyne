#pragma once
#include "helpers/int.h"
#include <array>

namespace NVxx {
struct tile_bank {
    struct region { u32 base{}, limit{}, pitch{}; };
    std::array<region, 8> regions{};
    std::array<u32, 8> compression{};
    u32 compression_offset{};
    // Offsets relative to PFB TILE0 (240): regions0..7F, compression C0..DC, compression offset E4.
    bool read(u32 offset, u32 &value) const;
    bool write(u32 offset, u32 value);
    // Z compression is on (ZCOMP bit 31).
    bool compressed(u32 address) const;
    // compressed() for a draw's zeta, which draws ask about in turn: the last answer while the address and the
    // registers stay the same.
    bool compressed_zeta(u32 address) const;
    u32 changes{}; // register writes

private:
    bool write_register(u32 offset, u32 value);
    mutable u32 zeta_address{~0u}, zeta_changes{~0u};
    mutable bool zeta_compressed{};
};
}
