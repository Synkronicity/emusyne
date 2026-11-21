#include "component/cpu/x86/x86.h"
#include "helpers/debug.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include "el1_host.h"
#include "pc_el1.h"

static unsigned checks{}, failures{}, bus_reads{}, bus_writes{};
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; \
    std::fprintf(stderr, "line %u: %s\n", __LINE__, #x); } } while (false)

namespace X86 {
template<variants V> struct x86_region_test_access {
    static void accesses(core<V> &cpu) {
        const auto before = cpu.memory_observer->models[0].total();
        cpu.template cached_write<u32>(SEG_DS, 0x4000, 0x12345678);
        CHECK(cpu.template cached_read<u32>(SEG_DS, 0x4000) == 0x12345678);
        cpu.wr16(SEG_DS, 0x4004, 0xABCD);
        CHECK(cpu.rd16(SEG_DS, 0x4004) == 0xABCD);
        cpu.wr8(SEG_DS, 0x4006, 0x42);
        CHECK(cpu.rd8(SEG_DS, 0x4006) == 0x42);
        auto rmw = cpu.template resolve_rmw<u32>(SEG_DS, 0x4000);
        cpu.commit_rmw(rmw, rmw.value + 1);
        cpu.template staged_stack_write<u32>(cpu.segd[SEG_SS], 0x5000, 0xFEEDBEEF);
        CHECK(cpu.template staged_stack_read<u32>(cpu.segd[SEG_SS], 0x5000) == 0xFEEDBEEF);
        const auto count = cpu.memory_observer->models[0].total() - before;
        CHECK(count.loads == 5 && count.stores == 5); // no nested helper double counting
        CHECK(count.demand_bytes == 30);
        CHECK(cpu.memory_observer->depth == 0);
    }

    static void crossings(core<V> &cpu) {
        const auto before = cpu.memory_observer->models[0].total();
        cpu.wr32(SEG_DS, 0x4FFE, 0x76543210);
        CHECK(cpu.rd32(SEG_DS, 0x4FFE) == 0x76543210);
        const auto count = cpu.memory_observer->models[0].total() - before;
        CHECK(count.demand_bytes == 8); // child pieces only, not parent + children
        CHECK(count.loads == 2 && count.stores == 2);
        CHECK(cpu.memory_observer->depth == 0);
    }

    static void cached_translation(core<V> &cpu, u32 linear, u32 physical) {
        auto &e = cpu.tlb[(linear >> 12) & 2047];
        e.tag = (linear >> 12) + 1; e.physical_page = physical; e.permissions = 7;
    }

    static void run_block(core<V> &cpu, u64 &master) {
        typename core<V>::decoded_block owner;
        cpu.regs.EIP = 0x1000;
        cpu.begin_virtual_block();
        CHECK(cpu.compile_cached_block(owner, 0x1000, 0x1000, 0x1000));
        const i64 due = 1;
        cpu.begin_scheduler_slice(&master, &due, 1);
        cpu.run_cached_chain(owner, &master, &due, 1);
        cpu.end_scheduler_slice();
    }
};
}

using CPU = X86::core<X86::v80686_p3>;
using access = X86::x86_region_test_access<X86::v80686_p3>;
static void initialize(CPU &cpu, u8 *ram, u32 size) {
    cpu.read8 = [](void *, u32) -> u8 { ++bus_reads; return 0; };
    cpu.write8 = [](void *, u32, u8) { ++bus_writes; };
    cpu.fast_ram = ram; cpu.fast_ram_limit = size;
    cpu.regs.CR0 = 1; cpu.regs.CR3 = cpu.regs.CR4 = 0;
    cpu.regs.CS = 0; cpu.regs.F.unpack(2);
    for (auto &s : cpu.segd) {
        s.base = 0; s.limit = UINT32_MAX; s.valid = true; s.wr = true;
        s.db = true; s.flat = true; s.flat_write = true; s.ed = false; s.pl = 0;
    }
    cpu.d.asize32 = cpu.d.osize32 = true;
    cpu.set_native_enabled(false);
}

static int run_tests(void *opaque) {
    const auto *output = static_cast<const char *>(opaque);
    dbg_init(); dbg.do_debug = 0;
    std::array<u8, 65536> ram{};
    auto cpu = std::make_unique<CPU>();
    initialize(*cpu, ram.data(), ram.size());
    cpu->memory_observer = std::make_unique<X86::memory_timing::observer>(output);
    access::accesses(*cpu);
    access::crossings(*cpu);
    CHECK(bus_reads == 0 && bus_writes == 0);

    // Pure metadata must not set A/D or trigger guest/device reads.
    const auto put = [&](u32 p, u32 value) { std::memcpy(ram.data() + p, &value, 4); };
    put(0x1000, 0x2007); put(0x2010, 0x5007);
    cpu->regs.CR0 = 0x80000001; cpu->regs.CR3 = 0x1000;
    X86::memory_timing::demand d;
    d.linear = 0x4000; d.size = 4;
    const auto snapshot = ram;
    CHECK(cpu->describe_memory_timing(d));
    CHECK(d.physical == 0x5000 && d.pde_address == 0x1000 && d.pte_address == 0x2010);
    CHECK(ram == snapshot && bus_reads == 0 && bus_writes == 0);
    // A full passive table scan must preserve A/D and never read device memory.
    auto tables = X86::memory_timing::scan_page_tables(cpu->regs.CR0, cpu->regs.CR3, 0,
        [&](u32 address, u32 size) -> const u8 * {
            return address <= ram.size() && size <= ram.size() - address ? ram.data() + address : nullptr;
        });
    CHECK(tables.directory_present == 1 && tables.table_references == 1);
    CHECK(tables.present_pages == 1 && tables.accessed_pages == 0 && tables.dirty_pages == 0);
    CHECK(tables.user_pages == 1 && tables.writable_pages == 1 && tables.scanned_bytes == 8192);
    CHECK(ram == snapshot && bus_reads == 0 && bus_writes == 0);
    unsigned forbidden_reads{};
    const auto no_read = [&](u32, u32) -> const u8 * { ++forbidden_reads; return nullptr; };
    tables = X86::memory_timing::scan_page_tables(1, 0x1000, 0, no_read);
    CHECK(!tables.paging && !forbidden_reads);
    tables = X86::memory_timing::scan_page_tables(0x80000001, 0x1000, 0x20, no_read);
    CHECK(tables.unsupported && !forbidden_reads);
    tables = X86::memory_timing::scan_page_tables(0x80000001, 0x1000, 0, no_read);
    CHECK(tables.unreadable_tables == 1 && forbidden_reads == 1);
    access::cached_translation(*cpu, 0x4000, 0x6000);
    CHECK(cpu->describe_memory_timing(d) && d.physical == 0x6000);
    cpu->regs.CR3 = 0x10000;
    CHECK(!cpu->describe_memory_timing(d) && bus_reads == 0);
    cpu->regs.CR0 = 1;

    // BIOS instruction fetches are UC instruction traffic, not MMIO data.
    X86::memory_timing::demand rom;
    rom.kind = X86::memory_timing::access_kind::fetch;
    rom.linear = 0xfffffff0; rom.size = 1;
    CHECK(cpu->describe_memory_timing(rom) && !rom.mmio &&
          rom.type == X86::memory_timing::memory_type::uncacheable);
    cpu->memory_observer->models[0].access(rom);

    // A nonlocal guest exception cancels an unfinished scope. It must not
    // suppress the first access of the handler or corrupt nesting afterwards.
    const auto before = cpu->memory_observer->models[0].total().loads;
    auto abandoned = cpu->begin_memory_timing(0x4000, 4, false);
    cpu->memory_observer->fault();
    cpu->end_memory_timing(abandoned);
    cpu->end_memory_timing(cpu->begin_memory_timing(0x4000, 4, false));
    CHECK(cpu->memory_observer->models[0].total().loads == before + 1);
    CHECK(cpu->memory_observer->faulted_scopes == 1 && cpu->memory_observer->depth == 0);

    // Native raw leaf hooks count one successful access, using the contiguous 4K aperture.
    cpu->host_mmu_window = ram.data(); cpu->host_mmu_write_window = ram.data();
    const auto raw_before = cpu->memory_observer->models[0].total();
    X86::ci_fault::store<u32>(cpu.get(), nullptr, ram.data() + 0x6000, 0xCAFEBABEu);
    CHECK(X86::ci_fault::load<u32>(cpu.get(), nullptr, ram.data() + 0x6000) == 0xCAFEBABE);
    const auto raw_count = cpu->memory_observer->models[0].total() - raw_before;
    CHECK(raw_count.loads == 1 && raw_count.stores == 1 && raw_count.demand_bytes == 8);
    // EL1's ordinary native operand may span two host-aperture 4K leaves.
    // No checked children execute in this case; both pieces must be observed.
    const auto cross_before = cpu->memory_observer->models[0].total();
    X86::ci_fault::store<u32>(cpu.get(), nullptr, ram.data() + 0x6FFE, 0xF00DBAADu);
    CHECK(X86::ci_fault::load<u32>(cpu.get(), nullptr, ram.data() + 0x6FFE) == 0xF00DBAADu);
    const auto cross_count = cpu->memory_observer->models[0].total() - cross_before;
    CHECK(cross_count.loads == 2 && cross_count.stores == 2 && cross_count.demand_bytes == 8);
    CHECK(cpu->memory_observer->depth == 0);
    cpu->host_mmu_window = reinterpret_cast<u8 *>(0x1000000000ull); // disjoint synthetic read window
    const auto write_alias_read = cpu->begin_memory_timing_raw(ram.data() + 0x6000, 4, false);
    CHECK(write_alias_read.raw && write_alias_read.access.linear == 0x6000);
    cpu->end_memory_timing(write_alias_read);
    cpu->host_mmu_window = nullptr; cpu->host_mmu_write_window = nullptr;

    // First fetch, a host retry, then retirement and a genuine loop iteration.
    auto &o = *cpu->memory_observer;
    const auto fetch_before = o.models[0].total().fetches;
    cpu->memory_timing_fetch(0x3000, 3);
    cpu->memory_timing_fetch(0x3000, 3);
    cpu->note_ci_profile_retire(0x90, 0);
    cpu->memory_timing_fetch(0x3000, 3);
    CHECK(o.models[0].total().fetches == fetch_before + 2);
    cpu->note_ci_profile_retire(0x90, 0);

    // Same actual CI block with/without observation: identical state and cycles.
    const u8 code[] = {0xA1,0,0x40,0,0, 0x83,0xC0,1, 0xA3,4,0x40,0,0, 0xEB,0xF1};
    std::memcpy(ram.data() + 0x1000, code, sizeof code);
    auto control_ram = ram;
    auto control = std::make_unique<CPU>();
    initialize(*control, control_ram.data(), control_ram.size());
    cpu->regs.CR3 = 0;
    u64 measured_cycles{}, control_cycles{};
    const auto block_before = o.models[0].total();
    access::run_block(*cpu, measured_cycles);
    access::run_block(*control, control_cycles);
    CHECK(measured_cycles == control_cycles && measured_cycles > 0);
    CHECK(cpu->regs.EAX == control->regs.EAX && cpu->regs.EIP == control->regs.EIP);
    CHECK(ram == control_ram);
    const auto block_count = o.models[0].total() - block_before;
    CHECK(block_count.fetches == 4 && block_count.loads == 1 && block_count.stores == 1);
    CHECK(o.unsupported == 0);
    // Fixed-size port census separates widths, directions, PCs and address spaces.
    o.fetch_pc = 0x12345678;
    o.port(false, 0x40, 1, 0x1000); o.port(false, 0x40, 1, 0x1000);
    o.port(false, 0x40, 2, 0x1000); o.port(true, 0x40, 1, 0x1000);
    o.port(false, 0x40, 1, 0x2000);
    o.fetch_pc++;
    o.port(false, 0x40, 1, 0x1000);
    unsigned occupied{}; u64 port_sum{};
    for (const auto &site : o.ports) if (site.count) { ++occupied; port_sum += site.count; }
    CHECK(occupied == 5 && port_sum == 6 && o.port_overflow == 0);
    CHECK(o.models[0].total().port_reads == 5 && o.models[0].total().port_writes == 1);

    // Separated capture windows start cold; frame boundaries within a window do not.
    o.parse_intervals("0:2,4:6");
    o.frame(1, 100);
    CHECK(o.active && o.ports[0].count == 0);
    o.frame(2, 200); CHECK(!o.active);
    o.frame(3, 300); CHECK(!o.active);
    o.frame(4, 400); CHECK(o.active && !o.fetch_unretired);
    o.frame(5, 500); CHECK(o.active);
    o.frame(6, 600); CHECK(!o.active && o.finished && o.frame_rows == 4);
    o.frame(7, 700); CHECK(o.frame_rows == 4);
    for (const char *bad : {"", "2:2", "4:3", "0:4,3:5", "0:1,", "0", "-1:4", "0:4x"}) {
        bool rejected{};
        try { o.parse_intervals(bad); } catch (const std::invalid_argument &) { rejected = true; }
        CHECK(rejected);
    }
    o.finish(true);
    std::printf("memory observer: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2; // unique, nonexistent diagnostic output path
#if defined(__APPLE__) && defined(__aarch64__)
    // The parser rejection matrix uses C++ exception strings; resolve their
    // lazy runtime initialization before capturing the EL1 process identity.
    try { throw std::invalid_argument("initialize exception runtime"); }
    catch (const std::invalid_argument &) {}
    if (!el1::prepare_pc_memory()) return 2;
    const int result = el1::enter(run_tests, argv[1]);
    return el1::shutdown() ? result : 1;
#else
    return run_tests(argv[1]);
#endif
}
