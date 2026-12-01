#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include "whp_stage1.h"
#include "helpers/test_env.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace {
constexpr size_t page = 4096, count = 33;
constexpr uint64_t alias = 0x8001ff000ull; // crosses a leaf-table boundary
constexpr size_t large_bytes = 1ull << 21;
struct shared {
    alignas(page) uint64_t first[count][page / 8];
    alignas(page) uint64_t second[count][page / 8];
    volatile unsigned faults{}; // changed asynchronously by the resident fault vector
    size_t active_pages{};
    uint64_t *large_first{};
    bool expect_large{};
    uint64_t split_table_growth{};
};

bool software_tables() {
    constexpr size_t pool_bytes = 64 * page;
    auto *pool = static_cast<uint64_t *>(VirtualAlloc(nullptr, pool_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!pool) return false;
    whp::stage1_tables tables;
    constexpr uint64_t va = (1ull << 30) - page, pa = 0x80000000;
    bool good = tables.initialize(pool, pool_bytes, 0x1000000) &&
        tables.map(va, pa, 3 * page, true, false, false);
    good &= !tables.host_invalidation_pending();
    tables.acknowledge_host_invalidation();
    good &= !tables.host_invalidation_pending() &&
        tables.map(va,pa,3*page,true,false,false) &&
        tables.protect(va,3*page,true,true,false) &&
        tables.unmap(0,page,false) && !tables.host_invalidation_pending();
    uint64_t physical{}, flags{};
    for (unsigned i = 0; good && i < 3; ++i)
        good = tables.translate(va + i * page + 123, physical, flags) &&
               physical == pa + i * page + 123 && (flags & 3) == 3 && (flags >> 63);
    // Simulate the hardware-owned accessed/dirty bits. A mapping no-op must
    // preserve them; changing permissions or backing must still take effect.
    unsigned matched = 0;
    for (size_t i = 0; i < tables.used_bytes() / 8; ++i)
        if (pool[i] == (pa | (1ull << 63) | 3)) { pool[i] |= 0x60; ++matched; }
    good &= matched == 1 && tables.map(va, pa, 3 * page, true, false, false) &&
        tables.translate(va, physical, flags) && (flags & 0x60) == 0x60;
    good &= tables.protect(va, 3 * page, false, false, false) &&
        !tables.translate(va, physical, flags) &&
        tables.protect(va, 3 * page, true, false, false) &&
        tables.translate(va, physical, flags) && physical == pa && !(flags & 2);
    const size_t used = tables.used_bytes();
    // A huge sparse clear must skip absent subtrees and keep allocated tables
    // reusable. Restoring permissions afterward must not resurrect unmapped RAM.
    good &= tables.unmap(0, 1ull << 47, false) &&
        tables.protect(0, 1ull << 47, true, true, false) &&
        !tables.translate(va, physical, flags) && tables.used_bytes() == used &&
        tables.map(va, pa, 3 * page, true, false, false) && tables.used_bytes() == used;
    good &= !tables.map(va + 1, pa, page, true, false, false) &&
        !tables.protect(0, page, false, true, false) &&
        !tables.unmap((1ull << 47) - page, 2 * page, false);
    good &= tables.map((1ull << 47) - page, pa, page, true, false, false) &&
        tables.translate((1ull << 47) - 1, physical, flags) && physical == pa + page - 1;
    // Exhaust a separate four-table pool partway through a >16-page map.
    whp::stage1_tables small;
    good &= small.initialize(pool, 4 * page, 0x1000000);
    constexpr uint64_t tail = (1ull << 21) - 16 * page;
    good &= !small.map(tail, pa, 17 * page, true, false, false) &&
        !small.host_invalidation_pending() &&
        small.translate(tail + 15 * page, physical, flags) && physical == pa + 15 * page &&
        !small.translate(tail + 16 * page, physical, flags) &&
        small.unmap(tail, 17 * page, false) && !small.translate(tail, physical, flags);
    constexpr uint64_t large = 1ull << 21, large_va = 0x1000000000ull;
    good &= tables.initialize(pool, pool_bytes, 0x1000000) &&
        tables.map(large_va, pa, 4 * large, true, false, false, true) &&
        tables.used_bytes() == 3 * page && tables.large_leaf_installs() == 4;
    for (uint64_t offset : {0ull, 123ull, large - 1, large, 4 * large - 1})
        good &= tables.translate(large_va + offset, physical, flags) && physical == pa + offset &&
                (flags & 0x83) == 0x83 && (flags >> 63);
    for(size_t i=0;i<tables.used_bytes()/8;++i)
        if(pool[i] == (pa | (1ull<<63) | 0x83))pool[i] |= 0x60;
    const auto large_used=tables.used_bytes();
    good &= tables.map(large_va+page,pa+page,page,true,false,false) &&
        tables.protect(large_va+page,page,true,true,false) && tables.used_bytes()==large_used &&
        tables.translate(large_va+page,physical,flags) && (flags&0xe0)==0xe0;
    // A single-page remap splits one leaf, preserving adjacent pages and A/D.
    good &= tables.map(large_va+page,pa+8*large,page,false,true,false) &&
        tables.large_leaf_splits()==1 && tables.used_bytes()==large_used+page &&
        tables.translate(large_va+page,physical,flags) && physical==pa+8*large && !(flags&2) && !(flags>>63) &&
        tables.translate(large_va,physical,flags) && physical==pa && (flags&0x63)==0x63 &&
        tables.translate(large_va+2*page,physical,flags) && physical==pa+2*page && (flags&0x63)==0x63;
    // Whole-leaf revocation retains backing without allocating a child. A
    // later partial restore splits it while keeping all other pages revoked.
    good &= tables.protect(large_va+large,large,false,false,false) &&
        tables.used_bytes()==large_used+page && !tables.translate(large_va+large,physical,flags) &&
        tables.protect(large_va+large+page,page,true,false,false) &&
        tables.large_leaf_splits()==2 &&
        tables.translate(large_va+large+page,physical,flags) && physical==pa+large+page && !(flags&2) &&
        !tables.translate(large_va+large,physical,flags) &&
        !tables.translate(large_va+large+2*page,physical,flags);
    good &= tables.unmap(large_va+2*large+page,page,false) && tables.large_leaf_splits()==3 &&
        tables.protect(large_va+2*large+page,page,true,true,false) &&
        !tables.translate(large_va+2*large+page,physical,flags) &&
        tables.translate(large_va+2*large,physical,flags) && physical==pa+2*large;
    const auto split_used=tables.used_bytes();
    good &= tables.unmap(large_va+3*large,large,false) && tables.used_bytes()==split_used &&
        tables.unmap(0,1ull<<47,false) && tables.used_bytes()==split_used;
    // Exhaustion must fail a partial split without destroying the large leaf.
    good &= small.initialize(pool,3*page,0x1000000) &&
        small.map(large_va,pa,large,true,false,false,true);
    small.acknowledge_host_invalidation();
    good &= !small.protect(large_va+page,page,true,false,false) &&
        !small.unmap(large_va+page,page,false) &&
        !small.host_invalidation_pending() &&
        small.translate(large_va+page,physical,flags) && physical==pa+page && (flags&0x83)==0x83 &&
        small.unmap(large_va,large,false) && !small.translate(large_va,physical,flags);
    VirtualFree(pool, 0, MEM_RELEASE);
    std::printf("WHP sparse stage-1 software contracts: %s\n", good ? "PASS" : "FAIL");
    return good;
}

// P=0 is not cached by the hardware, but a refill must not consume a
// pending revocation. Check host-side batching separately from live TLB tests.
bool nonpresent_tables() {
    auto *pool = VirtualAlloc(nullptr, 64 * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!pool) return false;
    unsigned checks = 0, failures = 0;
    auto check = [&](bool result, const char *label, size_t bytes) {
        ++checks;
        if (!result) { ++failures; std::printf("stage-1 %zu %s: FAIL\n", bytes, label); }
    };
    constexpr uint64_t va = 0x1000000000ull, pa = 0x80000000;
    for (size_t bytes : {page, large_bytes}) {
        whp::stage1_tables t;
        const bool large = bytes == large_bytes;
        check(t.initialize(pool, 64 * page, 0x1000000), "initialize", bytes);
        check(t.map(va, pa, bytes, true, false, false, large) &&
              !t.host_invalidation_pending(), "new fill", bytes);
        check(t.map(va, pa, bytes, true, false, false, large) &&
              !t.host_invalidation_pending(), "identical fill", bytes);
        check(t.map(va, pa + large_bytes, bytes, true, false, false, large) &&
              t.host_invalidation_pending(), "present remap", bytes);
        check(t.map(va + 4 * large_bytes, pa, bytes, true, false, false, large) &&
              t.host_invalidation_pending(), "new fill preserves remap", bytes);
        t.acknowledge_host_invalidation();
        check(t.protect(va, bytes, false, false, false) &&
              t.host_invalidation_pending(), "revoke", bytes);
        check(t.protect(va, bytes, true, true, false) &&
              t.host_invalidation_pending(), "restore preserves revoke", bytes);
        t.acknowledge_host_invalidation();
        check(t.protect(va, bytes, false, false, false) &&
              t.host_invalidation_pending(), "revoke again", bytes);
        t.acknowledge_host_invalidation();
        check(t.protect(va, bytes, true, true, false) &&
              !t.host_invalidation_pending(), "restore after acknowledged revoke", bytes);
        check(t.protect(va, bytes, true, false, false) &&
              t.host_invalidation_pending(), "write restriction", bytes);
        t.acknowledge_host_invalidation();
        check(t.protect(va, bytes, true, true, false) &&
              t.host_invalidation_pending(), "present permission change", bytes);
        t.acknowledge_host_invalidation();
        check(t.protect(va, bytes, false, false, false), "revoke before clear", bytes);
        t.acknowledge_host_invalidation();
        check(t.unmap(va, bytes, false) && !t.host_invalidation_pending(),
              "clear revoked backing", bytes);
        check(t.map(va, pa, bytes, true, false, false, large) &&
              !t.host_invalidation_pending(), "refill cleared backing", bytes);
        check(t.unmap(va, bytes, false) && t.host_invalidation_pending(),
              "clear present backing", bytes);
        check(t.map(va, pa, bytes, true, false, false, large) &&
              t.host_invalidation_pending(), "refill preserves clear", bytes);
    }
    whp::stage1_tables t;
    uint64_t physical{}, flags{};
    check(t.initialize(pool,64*page,0x1000000) &&
          t.map(va,pa,large_bytes,true,false,false,true) &&
          t.protect(va,large_bytes,false,false,false), "large revoke", large_bytes);
    t.acknowledge_host_invalidation();
    check(t.protect(va+page,page,true,true,false) && !t.host_invalidation_pending() &&
          t.translate(va+page,physical,flags) && physical==pa+page &&
          !t.translate(va,physical,flags), "revoked large split/restore", page);
    check(t.map(va,pa,page,true,false,false) && !t.host_invalidation_pending(),
          "fill nonpresent split neighbor", page);
    check(t.map(va+page,pa+large_bytes,page,true,false,false) &&
          t.host_invalidation_pending(), "present split remap", page);
    // A failed operation may already have remapped a prefix. Its pending
    // invalidation survives the failure and a subsequent non-present fill.
    constexpr uint64_t tail = large_bytes - 16 * page;
    check(t.initialize(pool,4*page,0x1000000) &&
          t.map(tail,pa,16*page,true,false,false) && !t.host_invalidation_pending(),
          "small pool fill", page);
    check(!t.map(tail,pa+large_bytes,17*page,true,false,false) &&
          t.host_invalidation_pending() && t.translate(tail,physical,flags) &&
          physical==pa+large_bytes, "failed remap preserves committed prefix", page);
    check(t.map(tail-page,pa,page,true,false,false) && t.host_invalidation_pending(),
          "fill preserves failed remap", page);
    VirtualFree(pool,0,MEM_RELEASE);
    std::printf("WHP nonpresent invalidation contracts: %u checks, %u failures\n", checks, failures);
    return failures==0;
}

bool fault(void *opaque, whp::fault_context &context) {
    auto &s = *static_cast<shared *>(opaque);
    const auto first=reinterpret_cast<uint64_t>(s.large_first);
    if(context.address>=first && context.address<first+2*large_bytes) {
        s.faults=s.faults+1;
        const auto address=context.address&~uint64_t{page-1};
        return whp::map_memory(address,reinterpret_cast<void *>(address),page,true);
    }
    if (context.address < alias || context.address >= alias + count * page) return false;
    const size_t i = (context.address - alias) / page;
    s.faults = s.faults + 1;
    return whp::map_memory(alias + i * page, s.first[i], page, true);
}

int payload(void *opaque) {
    auto &s = *static_cast<shared *>(opaque);
    auto *p = reinterpret_cast<volatile uint64_t *>(alias);
    // Exercise both per-page and whole-context invalidation paths, including
    // remapping already-hot translations and faults after permission revocation.
    for (size_t pages : {size_t(1), size_t(16), size_t(17), count}) {
        s.active_pages = pages;
        if (!whp::map_memory(alias, s.first, pages * page, true)) return 1;
        for (size_t i = 0; i < pages; ++i) {
            s.first[i][0] = 0x1000 + i;
            s.second[i][0] = 0x2000 + i;
            if (p[i * page / 8] != s.first[i][0]) return 2;
        }
        if (!whp::map_memory(alias, s.first, pages * page, true) ||
            !whp::map_memory(alias, s.second, pages * page, true)) return 3;
        for (size_t i = 0; i < pages; ++i)
            if (p[i * page / 8] != s.second[i][0]) return 4;
        if (!whp::protect_memory(alias, pages * page, true, false) ||
            !whp::protect_memory(alias, pages * page, true, false)) return 5;
        unsigned previous = s.faults;
        for (size_t i = 0; i < pages; ++i) p[i * page / 8] = 0x3000 + i;
        if (s.faults != previous + pages) return 6;
        for (size_t i = 0; i < pages; ++i)
            if (s.first[i][0] != 0x3000 + i || s.second[i][0] != 0x2000 + i) return 7;
        if (!whp::protect_memory(alias, pages * page, false, false) ||
            !whp::protect_memory(alias, pages * page, true, true)) return 8;
        previous = s.faults;
        for (size_t i = 0; i < pages; ++i)
            if (p[i * page / 8] != s.first[i][0]) return 9;
        if (s.faults != previous || !whp::unmap_memory(alias, pages * page) ||
            !whp::unmap_memory(alias, pages * page)) return 10;
        for (size_t i = 0; i < pages; ++i)
            if (p[i * page / 8] != s.first[i][0]) return 11;
        if (s.faults != previous + pages) return 12;
    }
    // Stable backing starts as two real 2 MiB leaves. Warm them, then change
    // individual pages and prove that neighboring permissions/backing survive.
    auto *large=reinterpret_cast<volatile uint64_t *>(s.large_first);
    const auto address=reinterpret_cast<uint64_t>(s.large_first);
    const auto before=whp::get_memory_stats().table_bytes;
    for(size_t i=0;i<2*large_bytes/page;++i)if(large[i*page/8]!=0x5000+i)return 20;
    unsigned previous=s.faults;
    if(!whp::protect_memory(address+page,page,true,false))return 21;
    large[0]=0x6000;large[page/8]=0x6001;
    if(s.faults!=previous+1 || large[2*page/8]!=0x5002)return 22;
    s.second[0][0]=0xabcdef;
    if(!whp::map_memory(address+page,s.second[0],page,true) || large[page/8]!=0xabcdef)return 23;
    large[page/8]=0xfedcba;
    if(s.second[0][0]!=0xfedcba || !whp::unmap_memory(address+page,page) || large[page/8]!=0x6001 ||
       s.faults!=previous+2 || large[0]!=0x6000 || large[2*page/8]!=0x5002)return 24;
    const auto first_split=whp::get_memory_stats().table_bytes;
    if(first_split!=before+(s.expect_large?page:0))return 25;
    if(!whp::protect_memory(address+large_bytes,large_bytes,false,false) ||
       !whp::protect_memory(address+large_bytes,large_bytes,true,false) ||
       whp::get_memory_stats().table_bytes!=first_split)return 26;
    if(large[large_bytes/8]!=0x5200 || large[(large_bytes+2*page)/8]!=0x5202)return 27;
    large[(large_bytes+page)/8]=0x6201;
    if(s.faults!=previous+3 || !whp::unmap_memory(address+large_bytes+2*page,page) ||
       large[(large_bytes+2*page)/8]!=0x5202 || s.faults!=previous+4 ||
       whp::get_memory_stats().table_bytes!=before+(s.expect_large?2*page:0))return 28;
    s.split_table_growth=whp::get_memory_stats().table_bytes-before;
    return 0;
}
}

int main() {
    const bool software = software_tables();
    const bool nonpresent = nonpresent_tables();
    if (!software || !nonpresent) return 1;
    auto *s = static_cast<shared *>(VirtualAlloc(nullptr, sizeof(shared), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!s) return 1;
    void *large_allocation=VirtualAlloc(nullptr,3*large_bytes,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    if(!large_allocation) {VirtualFree(s,0,MEM_RELEASE);return 1;}
    s->large_first=reinterpret_cast<uint64_t *>((reinterpret_cast<uintptr_t>(large_allocation)+large_bytes-1)&~uintptr_t{large_bytes-1});
    s->expect_large=!test_env("WHP_LARGE_BACKING") || std::strcmp(test_env("WHP_LARGE_BACKING"),"0")!=0;
    for(size_t i=0;i<2*large_bytes/page;++i)s->large_first[i*page/8]=0x5000+i;
    const bool ready = whp::initialize() && whp::add_memory(s, sizeof(shared), true) &&
                       whp::add_memory(large_allocation,3*large_bytes,true) &&
                       whp::set_fault_handler(s, fault);
    const int result = ready ? whp::enter(payload, s) : -1;
    std::printf("WHP live stable-backing split/remap/revoke: %s large=%u table-growth=%llu\n",
        result==0?"PASS":"FAIL",s->expect_large,(unsigned long long)s->split_table_growth);
    std::printf("WHP sparse/batched mapping payload: %s result=%d pages=%zu faults=%u\n",
                result == 0 ? "PASS" : "FAIL", result, s->active_pages, s->faults);
    const bool stopped = whp::shutdown();
    if (stopped) {VirtualFree(s, 0, MEM_RELEASE);VirtualFree(large_allocation,0,MEM_RELEASE);}
    return result == 0 && stopped ? 0 : 1;
}
