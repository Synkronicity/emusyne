#ifndef EMUSYNE_X86_HOST_MMU_PROTECTION_H
#define EMUSYNE_X86_HOST_MMU_PROTECTION_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace X86::host_mmu::detail {

struct ram_protection {
    enum : uint8_t { table = 1, fetch_a = 2, write_log = 4 };
    std::vector<uint8_t> reasons;

    void hold(uint32_t page, uint8_t reason) { reasons[page] |= reason; }

    void drop(uint32_t page, uint8_t reason) { reasons[page] &= static_cast<uint8_t>(~reason); }

    bool release(uint32_t page, uint8_t reason) {
        drop(page, reason);
        return !reasons[page];
    }

    bool held(uint32_t page, uint8_t reasons_mask) const {
        return page < reasons.size() && (reasons[page] & reasons_mask);
    }
};

}
#endif
