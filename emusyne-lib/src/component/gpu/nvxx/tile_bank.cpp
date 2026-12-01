#include "tile_bank.h"

namespace NVxx {
bool tile_bank::read(u32 offset, u32 &value) const {
    if (offset & 3) return false;
    if (offset < 0x80) {
        const auto &r = regions[offset / 16];
        switch (offset & 15) {
            case 0: value = r.base; return true;
            case 4: value = r.limit; return true;
            case 8: value = r.pitch; return true;
            default: return false;
        }
    }
    if (offset >= 0xc0 && offset < 0xe0) {
        value = compression[(offset - 0xc0) / 4];
        return true;
    }
    if (offset == 0xe4) {
        value = compression_offset;
        return true;
    }
    return false;
}

bool tile_bank::write(u32 offset, u32 value) {
    if (!write_register(offset, value)) return false;
    ++changes;
    return true;
}

bool tile_bank::write_register(u32 offset, u32 value) {
    if (offset & 3) return false;
    if (offset < 0x80) {
        auto &r = regions[offset / 16];
        switch (offset & 15) {
            // Base-and-flags word: bits0-13 are flags (bit0 valid), the base occupies bits14-25.
            case 0: r.base = value; return true;
            // nxdk masks low14 when comparing unit copies.
            case 4: r.limit = value; return true;
            case 8: if (value & ~0xff00u) return false; r.pitch = value; return true;
            default: return false;
        }
    }
    if (offset >= 0xc0 && offset < 0xe0) {
        compression[(offset - 0xc0) / 4] = value;
        return true;
    }
    if (offset == 0xe4) {
        compression_offset = value;
        return true;
    }
    return false;
}

bool tile_bank::compressed(u32 address) const {
    for (u32 i = 0; i < regions.size(); ++i) {
        const auto &r = regions[i];
        if ((r.base & 1) && address >= (r.base & ~0x3fffu) && address <= r.limit && (compression[i] & 0x80000000u)) return true;
    }
    return false;
}

bool tile_bank::compressed_zeta(u32 address) const {
    if (address != zeta_address || changes != zeta_changes) {
        zeta_address = address;
        zeta_changes = changes;
        zeta_compressed = compressed(address);
    }
    return zeta_compressed;
}
}
