#include "../emusyne-lib/src/component/cpu/x86/diagnostics/memory_timing.h"
#include "../emusyne-lib/src/component/cpu/x86/diagnostics/memory_pressure.h"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <list>
#include <random>

using namespace X86::memory_timing;
static unsigned checks{};
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#condition); std::abort(); } } while (false)

static void rejects(const std::function<void()> &f) {
    bool caught = false;
    try { f(); } catch (const std::invalid_argument &) { caught = true; }
    CHECK(caught);
}

static demand ram(u32 page = 0) {
    demand d;
    d.linear = 0x100000 + page * 4096; d.physical = 0x400000 + page * 4096;
    d.size = 4; d.paging = true; d.pde_address = 0x1000; d.pte_address = 0x2000 + page * 4;
    return d;
}

static void cache_tests() {
    rejects([] { cache c({0, 1, 32}); });
    rejects([] { cache c({5, 2, 32}); });
    rejects([] { cache c({4, 2, 30}); });
    cache c({4, 2, 32});
    CHECK(!c.insert(0).valid); CHECK(!c.insert(64, true).valid);
    CHECK(c.find(0)); // 64 is now the least recently used line in set 0.
    auto victim = c.insert(128);
    CHECK(victim.valid && victim.number == 2 && victim.dirty);
    CHECK(!c.find(64)); CHECK(c.find(0)); CHECK(c.find(128));
    c.insert(32, false, true); c.clear(true);
    CHECK(c.find(32)); CHECK(!c.find(0));
    c.clear(); CHECK(!c.find(32));

    // Compare victim order against an independent list LRU over many random accesses.
    cache random_cache({16, 4, 32});
    std::array<std::list<u32>, 4> reference;
    std::mt19937 rng(0x50325033);
    for (u32 n = 0; n < 20000; ++n) {
        const u32 line = rng() % 80;
        auto &set = reference[line % 4];
        const auto found = std::find(set.begin(), set.end(), line);
        const bool hit = found != set.end();
        CHECK((random_cache.find(line * 32) != nullptr) == hit);
        if (hit) set.erase(found);
        else {
            const auto old = random_cache.insert(line * 32);
            CHECK(old.valid == (set.size() == 4));
            if (set.size() == 4) { CHECK(old.number == set.back()); set.pop_back(); }
        }
        set.push_front(line);
    }
}

static void translation_tests() {
    // Table aliases count distinct virtual mappings; effective U/W permissions
    // include the PDE. Neither a scan nor the timing of it mutates guest memory.
    std::array<std::uint8_t, 12288> physical{};
    const auto put = [&](u32 at, u32 v) {
        for (u32 i = 0; i < 4; ++i) physical[at + i] = v >> (8 * i);
    };
    put(0, 0x1007); put(4, 0x1001); put(8, 0x9007); put(12, 0x400081);
    put(0x1000, 0x2067); put(0x1004, 0x3021); put(0x1008, 0x4060); // last not present
    auto copy = physical;
    const auto pressure = scan_page_tables(0x80000001, 0, 0,
        [&](u32 a, u32 n) -> const std::uint8_t * {
            return a <= physical.size() && n <= physical.size() - a ? physical.data() + a : nullptr;
        });
    CHECK(pressure.directory_present == 4 && pressure.table_references == 3);
    CHECK(pressure.present_pages == 4 && pressure.accessed_pages == 4 && pressure.dirty_pages == 2);
    CHECK(pressure.user_pages == 1 && pressure.writable_pages == 1);
    CHECK(pressure.large_pages == 1 && pressure.unsupported == 1 && pressure.unreadable_tables == 1);
    CHECK(pressure.scanned_bytes == 12288 && physical == copy);
    model m;
    auto d = ram();
    m.access(d);
    CHECK(m.total().dtlb_misses == 1 && m.total().page_walks == 1);
    CHECK(m.total().directory_reads == 1 && m.total().table_reads == 1);
    CHECK(m.total().l1d_misses == 3 && m.total().memory_line_reads == 3);
    const auto first = m.frame();
    CHECK(first.loads == 1 && first.walker_l1_lookups == 2);
    m.access(d);
    auto delta = m.frame();
    CHECK(delta.loads == 1 && delta.dtlb_misses == 0 && delta.l1d_misses == 0);
    CHECK(m.frame().loads == 0);
    d.kind = access_kind::store; m.access(d);
    CHECK(m.total().dtlb_misses == 1); // read and write share a data translation
    d.kind = access_kind::fetch; m.access(d);
    CHECK(m.total().itlb_misses == 1 && m.total().page_walks == 2);
    CHECK(m.total().directory_reads == 1 && m.total().directory_cache_hits == 1);
    CHECK(m.total().l1i_misses == 1 && m.total().l2_misses == 3);
    m.invlpg(d.linear); d.kind = access_kind::load; m.access(d);
    CHECK(m.total().dtlb_misses == 2 && m.total().directory_reads == 2);
    CHECK(m.total().observed_ad_updates == 0); // a walk is not an A transition
    const auto cold_before = m.total();
    m.cold_capture_start(); m.access(d);
    const auto cold_delta = m.total() - cold_before;
    CHECK(cold_delta.dtlb_misses == 1 && cold_delta.l1d_misses == 3);
    CHECK(cold_delta.other_tlb_flushes == 0 && cold_delta.cache_flushes == 0);

    model capacity;
    for (u32 pass = 0; pass < 2; ++pass) for (u32 page = 0; page < 65; ++page)
        capacity.access(ram(page));
    CHECK(capacity.total().dtlb_misses > 65);
    CHECK(capacity.total().observed_ad_updates == 0);

    model globals;
    globals.reload_cr3(0x1000, true);
    auto g = ram(0), local = ram(1); g.global = true;
    globals.access(g); globals.access(local);
    globals.reload_cr3(0x1000, true); // same value still flushes non-global entries
    globals.access(g); globals.access(local);
    CHECK(globals.total().dtlb_misses == 3);
    globals.invlpg(g.linear); globals.access(g);
    CHECK(globals.total().dtlb_misses == 4);
    globals.reload_cr3(0x1000, false); globals.access(g);
    CHECK(globals.total().dtlb_misses == 5);

    model writes;
    writes.access(d);
    auto pte = ram(); pte.linear = pte.physical = 0x2000; pte.paging = false;
    pte.kind = access_kind::store; writes.access(pte); writes.access(d);
    CHECK(writes.total().dtlb_misses == 1); // PTE writes alone do not invalidate TLB

    model physical_alias;
    auto a = ram(0), b = ram(1); b.physical = a.physical;
    physical_alias.access(a); const auto before = physical_alias.total();
    physical_alias.access(b); const auto difference = physical_alias.total() - before;
    CHECK(difference.dtlb_misses == 1 && difference.l1d_misses == 0);
}

static void traffic_tests() {
    model m;
    auto d = ram(); d.paging = false;
    d.linear += 28; d.physical += 28; d.size = 8;
    m.access(d);
    CHECK(m.total().l1d_lookups == 2 && m.total().l1d_misses == 2);
    CHECK(m.total().dtlb_lookups == 0);
    d.kind = access_kind::store; m.access(d);
    m.flush_caches(true);
    CHECK(m.total().memory_line_writebacks == 2);
    m.access(d); m.flush_caches(false);
    CHECK(m.total().memory_line_writebacks == 2); // INVD does not write dirty data

    model updates;
    updates.ad_update(0x2000, 0x400007, 0x400067);
    CHECK(updates.total().observed_ad_updates == 1);
    CHECK(updates.total().observed_a_sets == 1 && updates.total().observed_d_sets == 1);
    CHECK(updates.total().ad_l1_lookups == 1);
    rejects([&] { updates.ad_update(0x2000, 0x400067, 0x400007); });
    rejects([&] { updates.ad_update(0x2000, 0x400007, 0x500007); });
    rejects([&] { updates.ad_update(0x2001, 7, 0x27); });

    model devices;
    auto io = ram(); io.paging = false; io.mmio = true; io.type = memory_type::uncacheable;
    devices.access(io); io.kind = access_kind::store; devices.access(io);
    devices.port(false, 0x3da, 1); devices.port(true, 0x3c0, 1);
    CHECK(devices.total().mmio_reads == 1 && devices.total().mmio_writes == 1);
    CHECK(devices.total().mmio_bytes == 8 && devices.total().l1d_lookups == 0);
    CHECK(devices.total().port_reads == 1 && devices.total().port_writes == 1);
    io.paging = true; io.kind = access_kind::load; devices.access(io);
    CHECK(devices.total().dtlb_misses == 1 && devices.total().walker_l1_lookups == 2);
    CHECK(devices.total().l1d_lookups == 2); // walker reads RAM; MMIO does not pollute cache
    io.type = memory_type::write_back; rejects([&] { devices.access(io); });
    rejects([&] { devices.port(false, 65536, 1); });
    rejects([&] { devices.port(false, 0x3da, 8); });
}

static void inclusive_tests() {
    configuration small{"test"};
    small.l1i = small.l1d = {2, 2, 32}; small.l2 = {2, 2, 32};
    model m(small);
    auto a = ram(); a.paging = false;
    a.linear = a.physical = 0x4000; a.kind = access_kind::store; m.access(a);
    a.kind = access_kind::fetch; m.access(a); // same physical line in I and D caches
    a.kind = access_kind::load; a.linear = a.physical = 0x4020; m.access(a);
    a.linear = a.physical = 0x4040; m.access(a); // lower eviction invalidates both upper copies
    CHECK(m.total().inclusion_invalidations == 2);
    CHECK(m.total().memory_line_writebacks == 1);
    m.flush_caches(true); CHECK(m.total().memory_line_writebacks == 1);

    configuration upper{"test"};
    upper.l1d = {1, 1, 32}; upper.l2 = {4, 4, 32};
    model w(upper); a.kind = access_kind::store;
    a.linear = a.physical = 0x4000; w.access(a);
    a.linear = a.physical = 0x4020; w.access(a);
    CHECK(w.total().l1_writebacks == 1 && w.total().memory_line_writebacks == 0);
    w.flush_caches(true); CHECK(w.total().memory_line_writebacks == 2);

    // Repeated mixed I/D writes and capacity evictions must keep inclusion valid.
    model fuzz(upper);
    std::mt19937 random(0xcac4e);
    for (u32 n = 0; n < 5000; ++n) {
        a.linear = a.physical = 0x4000 + (random() % 12) * 32;
        a.kind = static_cast<access_kind>(random() % 3);
        fuzz.access(a);
        if (n % 71 == 0) fuzz.flush_caches(true);
    }
    fuzz.flush_caches(true);
    CHECK(fuzz.total().fetches + fuzz.total().loads + fuzz.total().stores == 5000);
}

static void validation_tests() {
    model m;
    auto a = ram(); a.size = 0; rejects([&] { m.access(a); });
    a = ram(); a.size = 4097; rejects([&] { m.access(a); });
    a = ram(); a.linear += 4095; a.physical += 4095; rejects([&] { m.access(a); });
    a = ram(); ++a.physical; rejects([&] { m.access(a); });
    a = ram(); ++a.pte_address; rejects([&] { m.access(a); });
    CHECK(m.total().loads == 0); // rejected input never partly updates model state
    CHECK(configuration::pentium2().l2.entries * 32 == 512 * 1024);
    CHECK(configuration::katmai().l2.ways == 4);
    CHECK(configuration::coppermine().l2.entries * 32 == 256 * 1024);
    CHECK(configuration::coppermine().l2.ways == 8);
}

static void preset_capacity_tests() {
    model p2(configuration::pentium2()), katmai(configuration::katmai()),
        coppermine(configuration::coppermine());
    // The same 320-KiB streaming working set fits the 512-KiB lower cache but
    // thrashes the 256-KiB one. This verifies geometry, not relative CPU speed.
    demand d; d.size = 4;
    for (u32 pass = 0; pass < 2; ++pass) for (u32 offset = 0; offset < 320 * 1024; offset += 32) {
        d.linear = d.physical = 0x400000 + offset;
        p2.access(d); katmai.access(d); coppermine.access(d);
    }
    CHECK(p2.total().l2_misses == 10240);
    CHECK(katmai.total().l2_misses == p2.total().l2_misses);
    CHECK(coppermine.total().l2_misses == 20480);
    CHECK(p2.total().dtlb_misses == 0 && coppermine.total().dtlb_misses == 0);
}

int main() {
    cache_tests(); translation_tests(); traffic_tests(); inclusive_tests(); validation_tests();
    preset_capacity_tests();
    std::printf("P6 memory timing: %u checks passed\n", checks);
}
