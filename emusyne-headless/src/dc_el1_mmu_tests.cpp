#include "dc_el1_mmu.h"
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace {
unsigned checks{}, failures{};
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::fprintf(stderr, "%d: %s\n", __LINE__, #x); } } while (0)
struct leaf { const void *backing; bool writable; };
struct mappings {
    std::unordered_map<uint64_t, leaf> pages;
    bool fail_map{}, fail_unmap{};
    unsigned maps{}, unmaps{};
    struct translation { uint32_t pa, cookie; bool writable; };
    std::unordered_map<uint32_t, translation> translations;
    static bool validate(void *p, uint32_t va, uint32_t pa, bool rw, uint32_t &cookie) {
        auto &m = *static_cast<mappings *>(p);
        auto it = m.translations.find(va);
        if (it == m.translations.end() || it->second.pa != pa || (rw && !it->second.writable)) return false;
        cookie = it->second.cookie;
        return true;
    }

    static bool map(void *p, uint64_t va, const void *ram, size_t n, bool rw) {
        auto &m = *static_cast<mappings *>(p); ++m.maps;
        if (m.fail_map) return false;
        for (size_t i = 0; i < n; i += 4096)
            m.pages[va + i] = {static_cast<const uint8_t *>(ram) + i, rw};
        return true;
    }

    static bool unmap(void *p, uint64_t va, size_t n) {
        auto &m = *static_cast<mappings *>(p); ++m.unmaps;
        if (m.fail_unmap) return false;
        for (auto it = m.pages.begin(); it != m.pages.end(); )
            if (it->first >= va && it->first - va < n) it = m.pages.erase(it);
            else ++it;
        return true;
    }
};
}

int main() {
    using el1::dc_flat_mmu;
    constexpr uint64_t pool = 1ull << 36;
    std::vector<uint8_t> ram(dc_flat_mmu::ram_bytes);
    mappings m;
    dc_flat_mmu mmu;
    mmu.initialize(pool, ram.data(), &m, mappings::map, mappings::unmap);
    CHECK(mmu.select(1)); const auto first = mmu.base();
    CHECK(mmu.map(0x1000, 0x2000, 2, 4096));
    CHECK(m.pages.at(first + 0x1000).backing == ram.data() + 0x2000);
    CHECK(m.pages.at(first + 0x1000).writable);
    CHECK(mmu.map(0x1000, 0x3000, 0, 4096)); // replacement and permission downgrade
    CHECK(m.pages.at(first + 0x1000).backing == ram.data() + 0x3000);
    CHECK(!m.pages.at(first + 0x1000).writable);
    CHECK(mmu.select(17)); const auto second = mmu.base();
    CHECK(first != second);
    CHECK(mmu.map(0x1000, 0x4000, 2, 4096));
    CHECK(m.pages.at(first + 0x1000).backing != m.pages.at(second + 0x1000).backing);
    CHECK(mmu.select(1) && mmu.base() == first);
    CHECK(mmu.unmap(0x1400, 1024)); // revoke enclosing 4KB leaf in BOTH contexts
    CHECK(!m.pages.contains(first + 0x1000) && !m.pages.contains(second + 0x1000));
    const auto map_count = m.maps;
    CHECK(!mmu.map(0x1400, 0x2400, 2, 1024));
    CHECK(m.maps == map_count); // never expose unmapped 1KB siblings
    CHECK(mmu.map(0x1000, 0, 2, 0x4000));
    CHECK(mmu.unmap(0x1c00, 0x1400)); // non-power-of-two subrange, outward rounding
    CHECK(!m.pages.contains(first + 0x1000) && !m.pages.contains(first + 0x2000));
    CHECK(m.pages.contains(first + 0x3000) && m.pages.contains(first + 0x4000));
    CHECK(mmu.map(0x8000, 0x00fff000, 2, 8192)); // physical RAM mirror wrap
    CHECK(m.pages.at(first + 0x8000).backing == ram.data() + 0x00fff000);
    CHECK(m.pages.at(first + 0x9000).backing == ram.data());
    CHECK(mmu.map(0xfffff000, 0, 2, 4096));
    CHECK(!mmu.map(0xfffff000, 0, 2, 8192));
    CHECK(mmu.map(0, 0, 2, 4096));
    CHECK(mmu.unmap(0xfffffc00, 2048)); // wrapped invalidation at end of address space
    CHECK(!m.pages.contains(first + 0xfffff000) && !m.pages.contains(first));
    for (unsigned a = 32; a < 46; ++a) CHECK(mmu.select(a));
    m.fail_unmap = true;
    CHECK(!mmu.select(99)); // failed eviction must not publish an owner
    m.fail_unmap = false;
    CHECK(mmu.select(1) && mmu.base() == first);
    CHECK(mmu.select(99) && mmu.base() == first);
    CHECK(!m.pages.contains(first + 0x3000));
    CHECK(mmu.select(17) && mmu.base() == second);
    CHECK(mmu.select(1) && mmu.base() != first); // old ASID has been evicted
    CHECK(mmu.map(0x1000, 0x0c004000, 2, 4096)); // physical alias folds to RAM
    CHECK(m.pages.at(mmu.base() + 0x1000).backing == ram.data() + 0x4000);
    m.fail_map = true;
    CHECK(!mmu.map(0x2000, 0, 2, 4096));
    m.fail_map = false;
    m.fail_unmap = true;
    CHECK(!mmu.flush());
    m.fail_unmap = false;
    CHECK(mmu.flush() && m.pages.empty());
    const auto retained = mmu.base();
    CHECK(mmu.select(1) && mmu.base() == retained); // flush retains ASID residency
    CHECK(!mmu.select(256));
    mmu.initialize(pool, ram.data(), &m, mappings::map, mappings::unmap, mappings::validate);
    m.translations = {{0x1000, {0x2000, 7, true}}, {0x2000, {0x3000, 7, true}}};
    CHECK(mmu.select(1) && mmu.map(0x1000, 0x2000, 2, 8192));
    const auto active = mmu.base();
    CHECK(mmu.select(2) && mmu.map(0x1000, 0x2000, 2, 4096));
    const auto dormant = mmu.base();
    CHECK(mmu.select(1));
    const auto before_ti = m.unmaps;
    CHECK(mmu.invalidate(true));
    CHECK(m.unmaps == before_ti && mmu.stats.kept == 2);
    CHECK(m.pages.contains(dormant + 0x1000)); // not usable until selected
    m.fail_unmap = true;
    CHECK(!mmu.select(2) && mmu.base() == active); // never expose stale ASID on failed eviction
    m.fail_unmap = false;
    CHECK(mmu.select(2) && !m.pages.contains(dormant + 0x1000));
    CHECK(mmu.select(1) && mmu.base() == active);
    CHECK(m.pages.contains(active + 0x1000));
    m.translations[0x1000].pa = 0x4000; // same VA, different PA
    CHECK(mmu.invalidate(true));
    CHECK(!m.pages.contains(active + 0x1000) && m.pages.contains(active + 0x2000));
    m.translations[0x2000].writable = false; // same PA, permission downgrade
    CHECK(mmu.invalidate(true) && !m.pages.contains(active + 0x2000));
    CHECK(mmu.map(0x2000, 0x3000, 0, 4096));
    ++m.translations[0x2000].cookie; // other attributes must match too
    CHECK(mmu.invalidate(true) && !m.pages.contains(active + 0x2000));
    CHECK(mmu.map(0x1000, 0x4000, 2, 4096));
    m.translations.erase(0x1000); // unmapped / unrecognized page table
    m.fail_unmap = true;
    CHECK(!mmu.invalidate(true));
    m.fail_unmap = false;
    CHECK(mmu.invalidate(true) && !m.pages.contains(active + 0x1000));
    CHECK(mmu.map(0x1000, 0x2000, 2, 4096)); // unattested initial mapping never survives TI
    m.translations[0x1000] = {0x2000, 7, true};
    CHECK(mmu.invalidate(true) && !m.pages.contains(active + 0x1000));
    CHECK(mmu.map(0x1000, 0x2000, 2, 4096));
    CHECK(mmu.unmap(0x1400, 1024) && mmu.invalidate(true) && m.pages.empty());
    CHECK(mmu.map(0x1000, 0x2000, 2, 4096));
    CHECK(mmu.invalidate(false) && m.pages.empty()); // off/non-approved keeps eager policy
    std::printf("DC EL1 flat MMU: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
