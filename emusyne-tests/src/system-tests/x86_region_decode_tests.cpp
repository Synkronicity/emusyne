#include "../cpu-tests/x86_execution_config.h"
#include "component/cpu/x86/x86.h"
#include "component/cpu/x86/x86_native_region.h"
#include "helpers/debug.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace X86 {
template<variants V> struct x86_region_test_access {
    static bool generic_shadow_is_bound(core<V> &cpu, u8 opcode, bool prepared_ea) {
        typename core<V>::decoded_cell_build cell{};
        cell.opcode = opcode;
        cell.has_ea = prepared_ea;
        const auto ordinary = cpu.resolve_generic_cell_exec(cell);
        const auto single = cpu.resolve_generic_cell_exec(cell, true);
        cell.prefix_cycles |= core<V>::decoded_cell_shadow_successor;
        const auto protected_successor = cpu.resolve_generic_cell_exec(cell);
        // The normal opcode pointer already encodes whether to consume a
        // shadow. Explicit single-cell execution leaves that to its context.
        return ordinary && protected_successor && ordinary != protected_successor &&
            single == cpu.resolve_generic_cell_exec(cell, true);
    }

    static bool generic_body_is_bound(core<V> &cpu, bool prepared_ea) {
        typename core<V>::decoded_cell_build cell{};
        cell.opcode = 0xF5; // CMC, with observable flag output and no service calls.
        cell.has_ea = prepared_ea;
        cell.ea.base = cell.ea.index = 0xFF;
        // This fixture executes one decoded body, not a cell with a successor.
        // Select that diagnostic policy at binding time, just like native tests.
        auto exec = cpu.resolve_generic_cell_exec(cell, true);
        const auto saved = cpu.opcode_table[0xF5];
        // A compiled CI cell must not consult this execution-time opcode table.
        // SALC is safe but observably wrong here: it changes AL, not CF.
        cpu.opcode_table[0xF5] = &core<V>::ins_salc;
        cpu.cached_chain_active = false;
        cpu.d.opcode = 0xF5;
        cpu.d.has_lock = false;
        cpu.d.cyc = 0;
        cpu.regs.F.CF = 0;
        cpu.regs.AL = 0x55;
        exec(&cpu, &cell);
        const bool bound_ok = cpu.regs.F.CF == 1 && cpu.regs.AL == 0x55 && cpu.d.cyc == 2;
        cpu.regs.F.CF = 0;
        cpu.regs.AL = 0x55;
        cpu.d.cyc = 0;
        cpu.executing_cell = &cell;
        cpu.execute_decoded_cell_once(cell);
        cpu.executing_cell = nullptr;
        cpu.opcode_table[0xF5] = saved;
        return bound_ok && cpu.regs.F.CF == 1 && cpu.regs.AL == 0x55 && cpu.d.cyc == 2;
    }
    struct result {
        bool ok{};
        typename core<V>::decoded_cell_build cell;
        std::array<u32, 15> physical{};
        std::array<u8, 15> bytes{};
    };
    static result decode(core<V> &cpu, u32 pc, const region::snapshot &source) {
        result r;
        r.ok = cpu.decode_region_instruction(pc, r.cell, source, r.physical, r.bytes);
        return r;
    }

    static result architectural(core<V> &cpu, u32 pc, u32 physical_page) {
        result r;
        r.ok = cpu.decode_cached_instruction(pc, r.cell,
            (cpu.segd[SEG_CS].base + pc) & ~4095u, physical_page,
            r.physical, r.bytes, true);
        return r;
    }
    static auto discover(core<V> &cpu, u32 pc, const region::snapshot &source,
                         region::limits budget = {}) {
        return cpu.discover_cached_region(pc, source, budget);
    }

    static auto snapshot(core<V> &cpu, u32 linear, u32 physical) {
        return cpu.snapshot_cached_region(linear, physical);
    }

    static void cached_translation(core<V> &cpu, u32 linear, u32 physical, u8 permissions) {
        auto &entry = cpu.tlb[(linear >> 12) & 2047];
        entry.tag = (linear >> 12) + 1;
        entry.physical_page = physical;
        entry.permissions = permissions;
    }

    static void clear_translation(core<V> &cpu, u32 linear) {
        cpu.tlb[(linear >> 12) & 2047] = {};
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    static std::string trace_ram(core<V> &cpu) {
        cpu.trace_hash_file = tmpfile();
        if (!cpu.trace_hash_file) return {};
        cpu.execution_options.state_trace.blocks = {0,1};
        cpu.execution_options.state_trace.physical_ranges = {{0x5000,4},{0x10000,1}};
        cpu.trace_blocks = 0;
        cpu.trace_note(0, -1, 1);
        fflush(cpu.trace_hash_file);
        rewind(cpu.trace_hash_file);
        char buffer[4096]{};
        const size_t count = fread(buffer, 1, sizeof(buffer), cpu.trace_hash_file);
        fclose(cpu.trace_hash_file);
        cpu.trace_hash_file = nullptr;
        return std::string(buffer, count);
    }
#endif
    static auto materialize(core<V> &cpu, typename core<V>::decoded_region &&region) {
        auto owner = std::make_unique<typename core<V>::decoded_block>();
        if (!cpu.compile_cached_region_cells(*owner, std::move(region))) owner.reset();
        return owner;
    }

    static bool baked_costs_match(const typename core<V>::decoded_block &owner) {
        const auto &region = *owner.region_data();
        for (u32 b = 0; b < region.graph.blocks.size(); ++b) {
            const auto &block = region.graph.blocks[b];
            const auto &edge = owner.cells[region.block_cells[b] + block.nodes.size()];
            if (!block.raw_cycles || edge.immediate0 != block.raw_cycles) return false;
            typename core<V>::cached_insfunc expected = block.successors.size() == 2
                ? &core<V>::template cached_region_edge<true>
                : &core<V>::template cached_region_edge<false>;
            const auto last_slot = region.block_cells[b] + block.nodes.size() - 1;
            const auto &last = owner.cells[last_slot];
            if (last.deferred_eip) expected = &core<V>::template cached_region_edge<false, true>;
            if (edge.exec != expected) return false;
            const auto entry = region.graph.blocks.front().pc;
            for (u32 n : block.nodes) {
                if (owner.cells[region.node_cells[n]].pc_offset !=
                    region.graph.nodes[n].insn.pc - entry) return false;
            }
            if (edge.pc_offset != region.graph.nodes[block.nodes.back()].insn.pc +
                last.length - entry) return false;
        }
        return true;
    }

    static u64 hash(core<V> &cpu, const typename core<V>::decoded_block &owner) {
        return cpu.cached_block_hash(owner);
    }

    static bool overlaps(const typename core<V>::decoded_block &owner, u32 physical, u32 size) {
        return core<V>::code_write_overlaps_owner_source(owner, physical, size);
    }
    struct execution {
        u64 master{}, cycles{};
        u32 retired{}, deferred_cycles{};
        bool materialized{}, prefixes_match{true}, baked_costs_match{},
             resume_consumed{}, resume_rejected{};
    };
    static execution execute(core<V> &cpu, typename core<V>::decoded_region &&region,
                             u64 deadline, u32 resume_pc = UINT32_MAX,
                             u64 prior_cycles = 0, u32 prior_retired = 0,
                             bool resume_pseudo_cell = false) {
        typename core<V>::decoded_block owner;
        execution result;
        if (!cpu.compile_cached_region_cells(owner, std::move(region))) return result;
        result.materialized = true;
        result.baked_costs_match = baked_costs_match(owner);
        cpu.begin_virtual_block();
        result.master = cpu.cycles = prior_cycles;
        cpu.active_cached_block = &owner;
        cpu.cached_chain_active = true;
        cpu.cached_chain_master_cycles = &result.master;
        const i64 next_event = static_cast<i64>(deadline);
        cpu.cached_chain_next_event = &next_event;
        cpu.cached_chain_fallback_deadline = deadline;
        cpu.cached_chain_deadline = deadline;
        cpu.cached_region_checkpoint_cycles = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        cpu.cached_chain_retired = cpu.cached_chain_settled_cells = 0;
#endif
        cpu.cached_chain_settled_cycles = 0;
        const auto &data = *owner.region_data();
        for (const auto &bb : data.graph.blocks) {
            u32 prefix = 0;
            for (u32 n : bb.nodes) {
                const auto *cell = &owner.cells[data.node_cells[n]];
                result.prefixes_match &= cpu.cached_block_cycles_before(cell) == prefix;
                cpu.cached_chain_settled_cycles = prefix / 2;
                // The cold continuation identity is not an already-paid cycle debt.
                // This basic block's full prefix remains pending until its original edge.
                result.prefixes_match &= cpu.cached_block_cycles_before(cell) == prefix;
                cpu.cached_chain_settled_cycles = 0;
                prefix += data.graph.nodes[n].insn.cycles;
            }
        }
        if (resume_pc != UINT32_MAX) {
            u32 index = UINT32_MAX;
            for (u32 n : data.node_cells)
                if (data.sites[n].eip == resume_pc) index = n;
            assert(index != UINT32_MAX);
            const auto site = data.sites[index];
            // The cold native landing normalizes both clocks to completed earlier
            // basic blocks. The resumed CI edge charges this BB exactly once.
            result.deferred_cycles = site.local_cycles;
            assert(prior_cycles >= site.local_cycles);
            result.master -= site.local_cycles;
            cpu.cycles -= site.local_cycles;
            if (resume_pseudo_cell)
                index = data.block_cells.back() + data.graph.blocks.back().nodes.size();
            cpu.regs.EIP = resume_pc;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cpu.cached_chain_retired = prior_retired;
            cpu.cached_chain_settled_cells = site.local_retired;
#endif
            cpu.cached_chain_settled_cycles = site.local_cycles;
            cpu.cached_cell_index = index;
            cpu.cached_cell_offset = cpu.segd[SEG_CS].base + resume_pc - owner.start_linear;
            cpu.native_burst_ci = &owner;
            cpu.native_burst_ci_cell = index;
            cpu.native_memory_reflect_ci_resume_pending = true;
            cpu.run_cached_chain(owner, &result.master, &next_event, deadline);
            result.resume_consumed = cpu.native_memory_reflect_ci_resume_consumed == 1;
            result.resume_rejected = cpu.native_memory_reflect_ci_resume_rejected == 1;
        } else {
            cpu.begin_ci_clock(&result.master);
            cpu.run_cached_ci(owner, 0, true);
        }
        cpu.end_ci_clock();
        result.cycles = cpu.cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        result.retired = cpu.cached_chain_retired;
#endif
        cpu.cached_chain_active = false;
        cpu.cached_chain_master_cycles = nullptr;
        cpu.cached_chain_next_event = nullptr;
        cpu.active_cached_block = nullptr;
        cpu.end_virtual_block();
        return result;
    }

    static bool same(const result &a, const result &b) {
        const auto &x = a.cell, &y = b.cell;
#define SAME(f) if (x.f != y.f) return false
        SAME(exec); SAME(immediate0); SAME(modeled_cycles); SAME(seg_override);
        SAME(length); SAME(opcode); SAME(opcode2); SAME(modrm); SAME(prefix_cycles);
        SAME(osize32); SAME(asize32); SAME(has_lock); SAME(rep); SAME(ci_required_mask);
        SAME(immediate_count); SAME(subop); SAME(has_ea); SAME(has_modrm);
        SAME(deferred_fetch); SAME(ea.displacement); SAME(ea.base); SAME(ea.index);
        SAME(ea.scale); SAME(ea.default_seg); SAME(ea.address32); SAME(ea.is_reg);
        SAME(ea.undefined_sib);
#undef SAME
        return a.ok == b.ok && a.physical == b.physical && a.bytes == b.bytes;
    }
};
}

using namespace X86;
static u64 checks{}, failures{}, bus_reads{}, bus_writes{};
#define CHECK(x) do { ++checks; if (!(x)) { if (failures++ < 20) \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (false)
static u8 unexpected_read(void *, u32) { ++bus_reads; return 0; }
static void unexpected_write(void *, u32, u8) { ++bus_writes; }

template<variants V> static void test_bound_ci_body() {
    auto cpu = std::make_unique<core<V>>(x86_test::execution);
    CHECK(x86_region_test_access<V>::generic_body_is_bound(*cpu, false));
    CHECK(x86_region_test_access<V>::generic_body_is_bound(*cpu, true));
    for (u8 opcode : {u8(0xF5), u8(0x89), u8(0x8E), u8(0xFB), u8(0x0F), u8(0x8F)})
        for (bool prepared_ea : {false, true})
            CHECK(x86_region_test_access<V>::generic_shadow_is_bound(*cpu, opcode, prepared_ea));
}

template<variants V> static void test_snapshot_capture() {
    using access = x86_region_test_access<V>;
    auto cpu = std::make_unique<core<V>>(x86_test::execution);
    cpu->read8 = unexpected_read;
    cpu->write8 = unexpected_write;
    std::array<u8, 65536> memory{};
    cpu->fast_ram = memory.data();
    cpu->fast_ram_limit = memory.size();
    cpu->regs.CR0 |= 0x80000001u;
    cpu->regs.CR3 = 0x1000;
    cpu->regs.CS = 3;
    cpu->segd[SEG_CS].pl = 3;
    const auto put = [&](u32 p, u32 value) { memcpy(memory.data() + p, &value, 4); };
    put(0x1000, 0x2007);
    put(0x2010, 0x5007);
    put(0x2014, 0x7007);
    memory[0x5000] = 0x90;
    memory[0x7000] = 0xC3;
    memory[0x9000] = 0xCC;
    const auto original = memory;
    auto pages = access::snapshot(*cpu, 0x4000, 0x5000);
    CHECK(pages.size() == 2 && region::snapshot(pages).valid());
    CHECK(pages[0].linear == 0x4000 && pages[0].physical == 0x5000);
    CHECK(pages[1].linear == 0x5000 && pages[1].physical == 0x7000);
    CHECK(pages[0].bytes[0] == 0x90 && pages[1].bytes[0] == 0xC3);
    CHECK(memory == original); // notably no PDE/PTE A/D bits
    CHECK(bus_reads == 0 && bus_writes == 0);
    memory[0x7000] = 0xF4;
    CHECK(pages[1].bytes[0] == 0xC3); // owned bytes, not a live view

    // A cached translation wins even over a now non-present PTE, exactly as fetch.
    access::cached_translation(*cpu, 0x5000, 0x9000, 1);
    put(0x2014, 0);
    pages = access::snapshot(*cpu, 0x4000, 0x5000);
    CHECK(pages.size() == 2 && pages[1].physical == 0x9000 && pages[1].bytes[0] == 0xCC);
    access::cached_translation(*cpu, 0x5000, 0x9000, 0);
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1); // supervisor-only TLB
    cpu->regs.CS = 0;
    cpu->segd[SEG_CS].pl = 0;
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 2);
    cpu->regs.CS = 3;
    cpu->segd[SEG_CS].pl = 3;
    access::clear_translation(*cpu, 0x5000);
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1); // now absent
    put(0x2014, 0x7003);
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1); // PTE denies user
    put(0x2014, 0x7007);
    put(0x1000, 0x2003);
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1); // PDE denies user

    put(0x1000, 0x2007);
    put(0x2014, 0x10007); // code itself outside RAM
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1);
    put(0x1000, 0x10007); // page table outside RAM: must not call the bus
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1);
    cpu->regs.CR3 = 0x10000; // directory outside RAM, same requirement
    CHECK(access::snapshot(*cpu, 0x4000, 0x5000).size() == 1);
    CHECK(access::snapshot(*cpu, 0x4000, 0x10000).empty());
    CHECK(bus_reads == 0 && bus_writes == 0);

    cpu->regs.CR0 &= ~0x80000000u;
    pages = access::snapshot(*cpu, 0x4000, 0x4000);
    CHECK(pages.size() == 2 && pages[1].physical == 0x5000);
    pages = access::snapshot(*cpu, 0xFFFFF000u, 0x5000);
    CHECK(pages.size() == 1 && pages[0].linear == 0xFFFFF000u);
    CHECK(bus_reads == 0 && bus_writes == 0);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const auto before_trace = memory;
    CHECK(access::trace_ram(*cpu).find(" pm=90000000??") != std::string::npos);
    CHECK(memory == before_trace && bus_reads == 0 && bus_writes == 0);
#endif
}

template<variants V> static void test_decode() {
    using access = x86_region_test_access<V>;
    auto cpu = std::make_unique<core<V>>(x86_test::execution);
    cpu->read8 = unexpected_read;
    cpu->write8 = unexpected_write;
    cpu->segd[SEG_CS].base = 0;
    cpu->segd[SEG_CS].limit = UINT32_MAX;
    std::array<region::snapshot_page, 2> pages{};
    pages[0].linear = 0x1000; pages[0].physical = 0x1000;
    pages[1].linear = 0x2000; pages[1].physical = 0x7000;
    const region::snapshot one(std::span{pages}.first(1)), two(pages);
    std::array<u8, 8192> memory{};
    u32 random = 0x24bc3781;
    const auto next = [&] { random = random * 1664525u + 1013904223u; return random; };
    for (bool cs32 : {false, true}) {
        cpu->segd[SEG_CS].db = cs32;
        // Exercise every primary opcode, then random ModR/M, prefixes, immediates,
        // and displacement combinations through BOTH readers of the same decoder.
        for (u32 n = 0; n < 8192; ++n) {
            for (u32 b = 0; b < 15; ++b) pages[0].bytes[b] = next() >> 24;
            if (n < 256) pages[0].bytes[0] = n;
            std::copy(pages[0].bytes.begin(), pages[0].bytes.end(), memory.begin() + 4096);
            cpu->fast_ram = memory.data(); cpu->fast_ram_limit = memory.size();
            const auto reference = access::architectural(*cpu, 0x1000, 0x1000);
            cpu->fast_ram = nullptr; cpu->fast_ram_limit = 0;
            const auto actual = access::decode(*cpu, 0x1000, one);
            CHECK(access::same(reference, actual));
            CHECK(bus_reads == 0 && bus_writes == 0);
        }
    }
    cpu->segd[SEG_CS].db = true;
    cpu->regs.CR0 |= 0x80000001u; // snapshot discovery must not walk these absent PTEs
    pages[0].bytes[4095] = 0xB8; // MOV EAX, imm32: source crosses into noncontiguous PA
    pages[1].bytes[0] = 0x12; pages[1].bytes[1] = 0x34;
    pages[1].bytes[2] = 0x56; pages[1].bytes[3] = 0x78;
    auto r = access::decode(*cpu, 0x1fff, one);
    CHECK(!r.ok && r.cell.deferred_fetch && r.cell.length == 1);
    r = access::decode(*cpu, 0x1fff, two);
    CHECK(r.ok && r.cell.length == 5 && r.cell.immediate0 == 0x78563412u);
    CHECK(r.physical[0] == 0x1fff && r.physical[1] == 0x7000 && r.physical[4] == 0x7003);
    CHECK(bus_reads == 0 && bus_writes == 0);
    cpu->segd[SEG_CS].limit = 0x2001;
    r = access::decode(*cpu, 0x1fff, two);
    CHECK(!r.ok && r.cell.deferred_fetch && r.cell.length == 3);
    CHECK(bus_reads == 0 && bus_writes == 0);
    cpu->segd[SEG_CS].limit = UINT32_MAX;
    std::fill_n(pages[0].bytes.begin(), 15, 0x66);
    r = access::decode(*cpu, 0x1000, one);
    CHECK(!r.ok && r.cell.deferred_fetch && r.cell.length == 15);
    pages[0].bytes[0] = 0x67; pages[0].bytes[1] = 0x66; pages[0].bytes[2] = 0xB8;
    pages[0].bytes[3] = 0xEF; pages[0].bytes[4] = 0xBE;
    r = access::decode(*cpu, 0x1000, one);
    CHECK(r.ok && !r.cell.osize32 && !r.cell.asize32 && r.cell.immediate0 == 0xBEEF);
    cpu->segd[SEG_CS].base = 0x1000;
    r = access::decode(*cpu, 0, one);
    CHECK(r.ok && r.physical[0] == 0x1000);
    // A two-byte feature probe at a page end must not invent the private third
    // byte of the registered 0F FF hypercall protocol.
    cpu->segd[SEG_CS].base = 0;
    pages[0].bytes[4094] = 0x0F; pages[0].bytes[4095] = 0xFF;
    r = access::decode(*cpu, 0x1ffe, one);
    CHECK(r.ok && r.cell.length == 2);
    CHECK(bus_reads == 0 && bus_writes == 0);
    pages[1].linear = pages[0].linear;
    CHECK(!two.valid());
    pages[1].linear = 0x2000; pages[1].physical = 0x7001;
    CHECK(!two.valid());
    CHECK(!region::snapshot({}).valid());
}

template<variants V> static void test_graph() {
    using access = x86_region_test_access<V>;
    auto cpu = std::make_unique<core<V>>(x86_test::execution);
    cpu->read8 = unexpected_read; cpu->write8 = unexpected_write;
    cpu->regs.CR0 |= 0x80000001u;
    cpu->segd[SEG_CS].base = 0; cpu->segd[SEG_CS].db = true;
    cpu->segd[SEG_CS].limit = UINT32_MAX;
    std::array<region::snapshot_page, 2> pages{};
    pages[0].linear = 0x1000; pages[0].physical = 0x5000;
    pages[1].linear = 0x2000; pages[1].physical = 0x9000;
    const region::snapshot source(pages);
    const auto put = [&](u32 pc, std::initializer_list<u8> bytes) {
        for (u8 byte : bytes) {
            pages[(pc - 0x1000) >> 12].bytes[pc & 4095u] = byte;
            ++pc;
        }
    };
    // No 64-cell ceiling splits graph discovery, including x87.
    for (u32 n = 0; n < 100; ++n) put(0x1000 + n * 2, {0xD9, 0xEE}); // FLDZ
    put(0x10c8, {0xC3});
    auto r = access::discover(*cpu, 0x1000, source);
    CHECK(r.graph.blocks.size() == 1 && r.graph.nodes.size() == 101);
    CHECK(r.instructions.size() == r.graph.nodes.size());
    CHECK(r.graph.spans.size() == 1 && r.graph.spans[0].length == 201);
    for (u32 n = 0; n < r.instructions.size(); ++n) {
        CHECK(r.instructions[n].cell.length == r.graph.nodes[n].insn.length);
        CHECK(r.instructions[n].physical_bytes[0] == 0x5000 + n * 2);
    }
    // Compare -> FNSTSW/TEST -> conditional diamond: both arms and exact join.
    put(0x1000, {0xD8, 0xD1, 0xDF, 0xE0, 0xF6, 0xC4, 1, 0x74, 7});
    put(0x1009, {0xB8, 1, 0, 0, 0, 0xEB, 5});
    put(0x1010, {0xB8, 2, 0, 0, 0, 0xC3});
    r = access::discover(*cpu, 0x1000, source);
    CHECK(r.graph.blocks.size() == 4);
    CHECK(r.graph.nodes.size() == 8);
    CHECK(r.graph.blocks[0].successors.size() == 2);
    CHECK(r.graph.blocks[0].successors[0].pc == 0x1009);
    CHECK(r.graph.blocks[0].successors[1].pc == 0x1010);
    CHECK(!r.graph.blocks[0].successors[0].checkpoint);
    CHECK(!r.graph.blocks[0].successors[1].checkpoint);
    // Backedge splits an already decoded stream at an exact instruction boundary.
    put(0x1000, {0x90, 0x90, 0x75, 0xFD, 0xC3});
    r = access::discover(*cpu, 0x1000, source);
    CHECK(r.graph.blocks.size() == 3 && r.graph.nodes.size() == 4);
    CHECK(r.graph.blocks[1].pc == 0x1001);
    CHECK(r.graph.blocks[1].successors[1].pc == 0x1001);
    CHECK(r.graph.blocks[1].successors[1].checkpoint);
    // Misaligned overlapping target stays external, not an interior cell pointer.
    put(0x1000, {0xB8, 0, 0, 0, 0, 0x75, 0xFB, 0xC3});
    r = access::discover(*cpu, 0x1000, source);
    CHECK(r.graph.blocks[0].successors[1].reason == region::stop::overlap);
    // A taken target outside the immutable sources is not translated to discover it.
    put(0x1000, {0x0F, 0x84, 0xFA, 0x2F, 0, 0, 0xC3});
    r = access::discover(*cpu, 0x1000, source);
    CHECK(r.graph.nodes.size() == 2);
    CHECK(r.graph.blocks[0].successors[1].pc == 0x4000);
    CHECK(r.graph.blocks[0].successors[1].reason == region::stop::outside_policy);
    // An available straddler continues into the second source page. Missing
    // suffix bytes stay unavailable metadata, never an eagerly delivered #PF.
    put(0x1fff, {0xB8, 0x78, 0x56, 0x34, 0x12, 0x90, 0xC3});
    r = access::discover(*cpu, 0x1fff, source);
    CHECK(r.graph.blocks.size() == 1 && r.graph.nodes.size() == 3);
    CHECK(r.instructions[0].physical_bytes[0] == 0x5fff);
    CHECK(r.instructions[0].physical_bytes[1] == 0x9000);
    CHECK(r.instructions[1].physical_bytes[0] == 0x9004);
    r = access::discover(*cpu, 0x1fff, region::snapshot(std::span{pages}.first(1)));
    CHECK(r.graph.nodes.empty() && r.graph.entry_failure == region::stop::unavailable);
    CHECK(bus_reads == 0 && bus_writes == 0);
}

template<variants V> static void test_execution() {
    using access = x86_region_test_access<V>;
    std::array<region::snapshot_page, 1> pages{};
    pages[0].linear = pages[0].physical = 0x1000;
    const auto put = [&](std::initializer_list<u8> bytes) {
        pages[0].bytes.fill(0xCC);
        std::copy(bytes.begin(), bytes.end(), pages[0].bytes.begin());
    };
    const auto fresh = [] {
        auto cpu = std::make_unique<core<V>>(x86_test::execution);
        cpu->segd[SEG_CS].base = 0;
        cpu->segd[SEG_CS].limit = UINT32_MAX;
        cpu->segd[SEG_CS].db = true;
        cpu->regs.EIP = 0x1000;
        cpu->read8 = unexpected_read; cpu->write8 = unexpected_write;
        return cpu;
    };
    for (u32 condition : {0u, 1u}) {
        // TEST/JZ diamond, distinct MOVs, joined INC, external JMP3000.
        put({0x85,0xD2,0x74,0x07,0xB8,11,0,0,0,0xEB,0x05,
             0xB8,22,0,0,0,0x43,0xE9,0xEA,0x1F,0,0});
        auto cpu = fresh(); cpu->regs.EDX = condition; cpu->regs.EBX = 2;
        auto region = access::discover(*cpu, 0x1000, region::snapshot(pages), {4096,64,136363});
        u64 expected_cycles = 0;
        for (const auto &n : region.graph.nodes) {
            const bool skipped = condition ? n.insn.pc == 0x100B
                : n.insn.pc == 0x1004 || n.insn.pc == 0x1009;
            if (!skipped) expected_cycles += n.insn.cycles;
        }
        const auto result = access::execute(*cpu, std::move(region), 1);
        CHECK(result.materialized);
        CHECK(result.prefixes_match);
        CHECK(result.baked_costs_match);
        CHECK(cpu->regs.EAX == (condition ? 11u : 22u) && cpu->regs.EBX == 3);
        CHECK(cpu->regs.EIP == 0x3000);
        CHECK(result.master == expected_cycles && result.cycles == expected_cycles);
        CHECK(result.retired == x86_test::expected_retirement(condition ? 6u : 5u));
    }
    for (bool early : {false, true}) {
        // Three iterations, with a shared scheduler checkpoint on the taken backedge.
        put({0xB9,3,0,0,0,0x40,0x49,0x75,0xFC,0xE9,0xF2,0x1F,0,0});
        auto cpu = fresh(); cpu->regs.EAX = 0;
        auto region = access::discover(*cpu, 0x1000, region::snapshot(pages), {4096,64,136363});
        u64 expected = 0;
        for (const auto &n : region.graph.nodes) {
            if (early && n.insn.pc == 0x1009) continue;
            const u32 repetitions = !early && n.insn.pc >= 0x1005 && n.insn.pc <= 0x1007 ? 3 : 1;
            expected += repetitions * n.insn.cycles;
        }
        const auto result = access::execute(*cpu, std::move(region), early ? 1 : expected);
        CHECK(result.materialized && result.prefixes_match);
        CHECK(result.baked_costs_match);
        CHECK(cpu->regs.EAX == (early ? 1u : 3u) && cpu->regs.ECX == (early ? 2u : 0u));
        CHECK(cpu->regs.EIP == (early ? 0x1005u : 0x3000u));
        CHECK(result.master == expected && result.cycles == expected);
        CHECK(result.retired == x86_test::expected_retirement(early ? 4u : 11u));
    }
    // A self-loop uses the same baked cost regardless of its entry clock.
    put({0xEB,0xFE});
    for (u64 entry_time : {0ull, 1000ull, 0x100000000ull}) {
        auto cpu = fresh();
        auto loop = access::discover(*cpu, 0x1000, region::snapshot(pages), {4096,64,136363});
        CHECK(loop.instructions.size() == 1);
        CHECK(loop.instructions[0].cell.modeled_cycles == 1);
        CHECK(loop.graph.nodes[0].insn.cycles == 1 && loop.graph.blocks[0].raw_cycles == 1);
        const auto result = access::execute(*cpu, std::move(loop), entry_time + 1,
                                             UINT32_MAX, entry_time);
        CHECK(result.materialized && result.baked_costs_match && result.master == entry_time + 1 &&
              result.cycles == entry_time + 1);
        CHECK(result.retired == x86_test::expected_retirement(1) && cpu->regs.EIP == 0x1000);
    }
    for (bool pseudo : {false, true}) {
        // Three jumps, then MOV/INC/JMP: the INC arena slot is >= instruction_count because
        // preceding basic blocks each have an edge cell. Recovery uses the executed local
        // prefix, not the flattened slot number and not a sum across skipped gap bytes.
        put({0xEB,2,0xCC,0xCC,0xEB,2,0xCC,0xCC,0xEB,2,0xCC,0xCC,
             0xB8,7,0,0,0,0x43,0xE9,0xE9,0x1F,0,0});
        auto recovered = fresh();
        recovered->regs.EAX = 7; recovered->regs.EBX = 9;
        auto graph = access::discover(*recovered, 0x1000, region::snapshot(pages),
                                      {4096,64,136363});
        CHECK(graph.graph.nodes.size() == 6 && graph.graph.blocks.size() == 4);
        u64 before = 0, total = 0, pending = 0;
        for (const auto &node : graph.graph.nodes) {
            total += node.insn.cycles;
            if (node.insn.pc < 0x1011) before += node.insn.cycles;
            if (node.insn.pc == 0x100C) pending = node.insn.cycles;
        }
        const auto resumed = access::execute(*recovered, std::move(graph), 1,
                                             0x1011, before, 3, pseudo);
        CHECK(resumed.materialized && resumed.prefixes_match);
        CHECK(resumed.baked_costs_match);
        CHECK(resumed.resume_consumed == !pseudo && resumed.resume_rejected == pseudo);
        CHECK(recovered->regs.EAX == 7 && recovered->regs.EBX == (pseudo ? 9u : 10u));
        CHECK(recovered->regs.EIP == (pseudo ? 0x1011u : 0x3000u));
        CHECK(resumed.retired == x86_test::expected_retirement(pseudo ? 3u : 6u));
        CHECK(resumed.deferred_cycles == pending);
        CHECK(resumed.master == (pseudo ? before - pending : total));
        CHECK(resumed.cycles == (pseudo ? before - pending : total));
    }
    CHECK(bus_reads == 0 && bus_writes == 0);
}

template<variants V> static void test_native_snapshot() {
    using access = x86_region_test_access<V>;
    auto cpu = std::make_unique<core<V>>(x86_test::execution);
    cpu->segd[SEG_CS].base = 0;
    cpu->segd[SEG_CS].limit = UINT32_MAX;
    cpu->segd[SEG_CS].db = true;
    cpu->read8 = unexpected_read; cpu->write8 = unexpected_write;
    std::array<region::snapshot_page, 1> pages{};
    pages[0].linear = pages[0].physical = 0x1000;
    const std::vector<std::vector<u8>> programs{
        {0x85,0xD2,0x74,0x07,0xB8,11,0,0,0,0xEB,0x05,
         0xB8,22,0,0,0,0x43,0xE9,0xEA,0x1F,0,0}, // diamond
        {0xB9,3,0,0,0,0x40,0x49,0x75,0xFC,0xE9,0xF2,0x1F,0,0}, // loop
        {0xEB,2,0xCC,0xCC,0xEB,2,0xCC,0xCC,0xEB,2,0xCC,0xCC,
         0xB8,7,0,0,0,0x43,0xE9,0xE9,0x1F,0,0}, // CI index exceeds icount
    };
    for (const auto &program : programs) {
        pages[0].bytes.fill(0xCC);
        std::copy(program.begin(), program.end(), pages[0].bytes.begin());
        auto decoded = access::discover(*cpu, 0x1000, region::snapshot(pages), {4096,64,136363});
        auto owner = access::materialize(*cpu, std::move(decoded));
        CHECK(owner != nullptr);
        if (!owner) continue;
        using cell_type = typename std::remove_reference_t<decltype(owner->cells)>::value_type;
        std::vector<cell_type> cells;
        native_region_layout layout;
        CHECK(snapshot_native_region(*owner, cells, layout));
        CHECK(cells.size() == owner->instruction_count);
        CHECK(layout.sites.size() == cells.size());
        const auto &original = *owner->region_data();
        CHECK(layout.blocks.size() == original.graph.blocks.size());
        u32 ordinal = 0;
        for (u32 b = 0; b < layout.blocks.size(); ++b) {
            const auto &block = layout.blocks[b];
            const auto &expected = original.graph.blocks[b];
            CHECK(block.first == ordinal && block.count == expected.nodes.size());
            CHECK(block.raw_cycles == expected.raw_cycles);
            CHECK(block.successors.size() == expected.successors.size());
            for (u32 n = 0; n < block.successors.size(); ++n) {
                const auto &edge = block.successors[n];
                const auto &source = expected.successors[n];
                CHECK(edge.guest_offset == source.pc - 0x1000);
                CHECK(edge.block == source.block && edge.reason == source.reason);
                CHECK(edge.checkpoint == source.checkpoint);
            }
            for (u32 node : expected.nodes) {
                const auto &site = layout.sites[ordinal];
                const auto &instruction = original.graph.nodes[node].insn;
                const auto &ci = original.sites[original.node_cells[node]];
                CHECK(site.ci_cell == original.node_cells[node]);
                CHECK(layout.has_ci_cell(site.ci_cell));
                CHECK(site.guest_offset == instruction.pc - 0x1000);
                CHECK(site.next_offset == site.guest_offset + instruction.length);
                CHECK(site.local_cycles == ci.local_cycles && site.local_retired == ci.local_retired);
                CHECK(site.block == b && cells[ordinal].exec == owner->cells[site.ci_cell].exec);
                ++ordinal;
            }
        }
        for (u32 n = 0; n < owner->cells.size() + 1; ++n)
            CHECK(layout.has_ci_cell(n) == owner->instruction_slot(n));
        // Reject corrupted recovery metadata atomically, preserving the previous snapshot.
        const auto saved_cells = cells;
        const auto saved_sites = layout.sites;
        auto &changed = owner->region_data()->sites[layout.sites.back().ci_cell];
        ++changed.local_retired;
        CHECK(!snapshot_native_region(*owner, cells, layout));
        CHECK(cells.size() == saved_cells.size() && layout.sites.size() == saved_sites.size());
        for (u32 n = 0; n < cells.size(); ++n) {
            CHECK(cells[n].exec == saved_cells[n].exec);
            CHECK(layout.sites[n].ci_cell == saved_sites[n].ci_cell);
        }
        --changed.local_retired;
        // Snapshot lifetime is independent of the mutable owner and graph vectors.
        owner.reset();
        CHECK(layout.blocks.front().first == 0 && cells.front().length == saved_cells.front().length);
    }
    CHECK(bus_reads == 0 && bus_writes == 0);
}

template<variants V> static void test_region_sources() {
    using access = x86_region_test_access<V>;
    for (u32 shape = 0; shape < 3; ++shape) {
        auto cpu = std::make_unique<core<V>>(x86_test::execution);
        cpu->segd[SEG_CS].base = 0; cpu->segd[SEG_CS].db = true;
        cpu->segd[SEG_CS].limit = UINT32_MAX;
        std::array<region::snapshot_page, 2> pages{};
        pages[0].linear = 0x1000; pages[0].physical = 0x5000;
        pages[1].linear = 0x2000; pages[1].physical = shape == 2 ? 0x5000 : 0x9000;
        const auto put = [&](u32 pc, std::initializer_list<u8> bytes) {
            for (u8 value : bytes) {
                pages[(pc - 0x1000) >> 12].bytes[pc & 4095u] = value;
                ++pc;
            }
        };
        const u32 entry = shape ? 0x1ffe : 0x1000;
        if (!shape) {
            put(entry, {0xEB,0x0E}); // JMP1010; the skipped14bytes are not dependencies
            put(0x1010, {0xB8,1,2,3,4,0xC3});
        } else {
            put(entry, {0xE9,0x0D,0,0,0}); // straddling JMP2010, noncontiguous or aliased PA
            put(0x2010, {0xC3});
        }
        auto decoded = access::discover(*cpu, entry, region::snapshot(pages), {4096,64,136363});
        std::vector<u8> memory(0x10000);
        // Copy only decoded bytes so two virtual aliases cannot clobber each other's snapshot.
        for (const auto &instruction : decoded.instructions)
            for (u32 n = 0; n < instruction.cell.length; ++n)
                memory[instruction.physical_bytes[n]] = instruction.code_bytes[n];
        cpu->fast_ram = memory.data(); cpu->fast_ram_limit = memory.size();
        cpu->read8 = unexpected_read; cpu->write8 = unexpected_write;
        cpu->regs.EIP = entry;
        cpu->begin_virtual_block(); // allocate real reverse-owner/coverage storage
        auto owner = access::materialize(*cpu, std::move(decoded));
        CHECK(owner != nullptr);
        if (!owner) { cpu->end_virtual_block(); continue; }
        const auto &data = *owner->region_data();
        CHECK(owner->page_count == (shape ? 2u : 1u));
        CHECK(data.sources.size() == (shape ? 3u : 2u));
        CHECK(owner->dispatch_source_count() == data.sources.size());
        CHECK(owner->dispatch_primary_bytes() == data.sources.front().length);
        for (u32 n = 0; n < owner->dispatch_source_count(); ++n) {
            const auto publication = owner->dispatch_source(n);
            const auto &source = data.sources[n];
            CHECK(publication.physical_page == source.physical >> 12);
            CHECK(publication.linear_page == (owner->start_linear + source.offset) >> 12);
            CHECK(publication.begin == (source.physical & 4095u));
            CHECK(publication.end - publication.begin == source.length);
        }
        CHECK(access::hash(*cpu, *owner) == owner->code_hash);
        u32 bytes = 0;
        owner->visit_source_spans([&](u32 offset, u32 physical, u32 length) {
            CHECK(length && ((physical & 4095u) + length <= 4096));
            CHECK(offset + length <= owner->byte_span);
            bytes += length;
            CHECK(access::overlaps(*owner, physical, length));
        });
        CHECK(bytes == (shape ? 6u : 8u));
        const u32 gap = shape ? pages[1].physical + 8 : 0x5008;
        CHECK(!access::overlaps(*owner, gap, 1));
        CHECK(!access::overlaps(*owner, owner->physical_start, 0));
        memory[gap] ^= 0xAA;
        CHECK(access::hash(*cpu, *owner) == owner->code_hash);
        const u32 changed = shape ? pages[1].physical + 1 : 0x5012;
        memory[changed] ^= 1;
        CHECK(access::hash(*cpu, *owner) != owner->code_hash);
        cpu->end_virtual_block();
    }
    CHECK(bus_reads == 0 && bus_writes == 0);
}

int main() {
    dbg_init();
    x86_test::execution.native = false;
    test_bound_ci_body<v80586>();
    test_bound_ci_body<v80686_p2>();
    test_bound_ci_body<v80686_p3>();
    test_snapshot_capture<v80586>();
    test_snapshot_capture<v80686_p2>();
    test_snapshot_capture<v80686_p3>();
    test_decode<v80586>();
    test_decode<v80686_p2>();
    test_decode<v80686_p3>();
    test_graph<v80586>();
    test_graph<v80686_p2>();
    test_graph<v80686_p3>();
    test_execution<v80586>();
    test_execution<v80686_p2>();
    test_execution<v80686_p3>();
    test_native_snapshot<v80586>();
    test_native_snapshot<v80686_p2>();
    test_native_snapshot<v80686_p3>();
    test_region_sources<v80586>();
    test_region_sources<v80686_p2>();
    test_region_sources<v80686_p3>();
    std::printf("x86 region decoder: %llu checks, %llu failures\n",
        static_cast<unsigned long long>(checks), static_cast<unsigned long long>(failures));
    return failures ? 1 : 0;
}
