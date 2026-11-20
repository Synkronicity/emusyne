#pragma once
#include "helpers/int.h"

namespace X86 {
// Pentium III PAT, Intel SDM vol. 3A 10.12.
struct pat_state {
    static constexpr u64 reset_value = 0x0007040600070406ull;
    u64 value{reset_value};
    bool write(u64 next) {
        for (u32 byte = 0; byte < 8; ++byte) {
            const u8 type = static_cast<u8>(next >> (8 * byte));
            if (type > 7 || type == 2 || type == 3) return false;
        }
        value = next;
        return true;
    }
    bool operator==(const pat_state &) const = default;
};
}
