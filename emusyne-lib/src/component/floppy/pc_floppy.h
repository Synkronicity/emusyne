#pragma once

#include <vector>
#include "helpers/int.h"

namespace floppy::pc {

static constexpr i32 PC_SECSZ = 512;

struct geom {
    u32 cyls, heads, spt;
};

inline bool geom_for_size(size_t size, geom &g) {
    switch (size) {
        case 163840: g = {40, 1, 8}; return true; // 160K
        case 184320: g = {40, 1, 9}; return true; // 180K
        case 327680: g = {40, 2, 8}; return true; // 320K
        case 368640: g = {40, 2, 9}; return true; // 360K
        case 737280: g = {80, 2, 9}; return true; // 720K
        case 1228800: g = {80, 2, 15}; return true; // 1.2M
        case 1474560: g = {80, 2, 18}; return true; // 1.44M
        case 2949120: g = {80, 2, 36}; return true; // 2.88M
        default: return false;
    }
}

struct DISC {
    std::vector<u8> raw;
    geom g{80, 2, 18};
    bool write_protect{};
    bool present{};

    bool load_img(const u8 *src, size_t size) {
        present = false;
        if (!geom_for_size(size, g)) return false;
        raw.assign(src, src + size);
        present = true;
        return true;
    }

    // s is 1-based, address-mark numbering
    [[nodiscard]] u8 *sector_data(u32 c, u32 h, u32 s) {
        if (!present || c >= g.cyls || h >= g.heads || s < 1 || s > g.spt) return nullptr;
        size_t lba = (static_cast<size_t>(c) * g.heads + h) * g.spt + (s - 1);
        return raw.data() + lba * PC_SECSZ;
    }
};

} // namespace floppy::pc
