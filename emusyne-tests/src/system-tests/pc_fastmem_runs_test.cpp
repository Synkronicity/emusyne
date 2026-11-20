#include "component/cpu/x86/host_mmu/runs.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <random>
#include <vector>

int main() {
    constexpr size_t size = 1024;
    std::array<uint8_t, size> flags{};
    std::array<uint32_t, size> pages{};
    for (size_t n = 0; n < size; ++n) pages[n] = static_cast<uint32_t>(n);
    std::mt19937 random(0xC033);
    unsigned checks = 0;
    for (unsigned trial = 0; trial < 10000; ++trial) {
        // Include forward, descending, and shuffled lists; flags may contain unrelated bits.
        if (trial % 3 == 0) std::sort(pages.begin(), pages.end());
        if (trial % 3 == 1) std::sort(pages.rbegin(), pages.rend());
        if (trial % 3 == 2) std::shuffle(pages.begin(), pages.end(), random);
        for (auto &flag : flags) flag = static_cast<uint8_t>(random() & 0xff);
        const size_t count = trial % (size+1);
        std::array<uint8_t, size> expected{}, actual{};
        for (size_t n = 0; n < count; ++n) expected[pages[n]] = flags[pages[n]] & 3;
        bool good = true;
        X86::host_mmu::detail::protection_runs(pages.data(), count, flags.data(),
            [&](uint64_t first, uint64_t count, uint8_t mask) {
                if (!count || first+count > size || !mask || mask > 3) { good = false; return; }
                for (uint64_t page = first; page < first+count; ++page) {
                    if (actual[page]) good = false; // duplicate or overlapping revocation
                    actual[page] = mask;
                }
            });
        if (!good || actual != expected) {
            std::fprintf(stderr, "protection run mismatch trial %u\n", trial);
            return 1;
        }
        ++checks;
    }
    // A full contiguous, identically protected list must become exactly one syscall range.
    std::sort(pages.begin(), pages.end());
    flags.fill(3);
    unsigned calls = 0;
    X86::host_mmu::detail::protection_runs(pages.data(), size, flags.data(),
        [&](uint64_t first, uint64_t count, uint8_t mask) {
            if (first != 0 || count != size || mask != 3) calls += 100;
            ++calls;
        });
    if (calls != 1) return 2;
    std::printf("pc-fastmem-runs: %u exact coverage checks, contiguous coalescing PASS\n", checks);
    return 0;
}
